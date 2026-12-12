#!/usr/bin/env python3
"""
USBoot Studio — Material 3 Expressive WebUI & PC Stream Server
Diskless Android boot & eMMC recovery toolkit for dead/RO-eMMC devices (Redmi 5 Plus / vince).

Zero external Python dependencies (Python 3.9+ stdlib only).
Usage:
    python3 usboot_webui.py [--web-port 8080] [--stream-port 10809] [--log-port 10810]
"""

import argparse
import collections
import errno
import json
import mimetypes
import os
import platform
import queue
import shutil
import socket
import struct
import subprocess
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse

MAGIC = b"USBT"
OP_READ = 1
OP_WRITE = 2
OP_FLUSH = 3
OP_READ_SPARSE = 4

BASE_DIR = os.path.dirname(os.path.abspath(__file__))
WEBUI_DIR = os.path.join(BASE_DIR, "webui")
ASSETS_DIR = os.path.join(BASE_DIR, "assets")
BACKUP_DIR = os.path.join(BASE_DIR, "efs_backup")
PHONE_IP = "192.168.42.2"
SHELL_PORT = 10811


def detect_usb_ifaces() -> list[dict]:
    """Detect USB RNDIS / tether network interfaces with link state on Linux/Windows."""
    sys_name = platform.system()
    found = []
    if sys_name == "Linux":
        net_dir = "/sys/class/net"
        if os.path.isdir(net_dir):
            for name in sorted(os.listdir(net_dir)):
                is_usb = name.startswith(("usb", "rndis")) or ("u" in name and name.startswith("enp"))
                if not is_usb:
                    dev_link = os.path.join(net_dir, name, "device")
                    if os.path.islink(dev_link) and "usb" in os.path.realpath(dev_link):
                        is_usb = True
                if is_usb:
                    oper = "unknown"
                    try:
                        with open(os.path.join(net_dir, name, "operstate"), "r") as f:
                            oper = f.read().strip()
                    except OSError:
                        pass
                    found.append({"name": name, "state": oper})
    elif sys_name == "Windows":
        try:
            res = subprocess.run(
                ["powershell", "-NoProfile", "-Command",
                 "Get-NetAdapter | Where-Object { $_.InterfaceDescription -match 'RNDIS|Android|USB' } | Select-Object -ExpandProperty Name"],
                capture_output=True, text=True, timeout=4,
            )
            for ln in res.stdout.splitlines():
                if ln.strip():
                    found.append({"name": ln.strip(), "state": "detected"})
        except Exception:
            pass
    return found


def file_sizes(path: str) -> tuple[int, int]:
    """Return (apparent_bytes, actual_disk_bytes) for sparse-aware reporting."""
    st = os.stat(path)
    actual = getattr(st, "st_blocks", 0) * 512
    if actual <= 0:
        actual = st.st_size
    return st.st_size, min(actual, st.st_size)


def list_img_files() -> list[dict]:
    items = []
    for entry in sorted(os.listdir(BASE_DIR)):
        full = os.path.join(BASE_DIR, entry)
        if os.path.isfile(full) and entry.endswith((".img", ".bin")):
            items.append({"name": entry, "size": os.path.getsize(full)})
    return items


def list_backups() -> list[dict]:
    if not os.path.isdir(BACKUP_DIR):
        return []
    items = []
    for entry in sorted(os.listdir(BACKUP_DIR)):
        full = os.path.join(BACKUP_DIR, entry)
        if os.path.isfile(full):
            items.append({
                "name": entry,
                "size": os.path.getsize(full),
                "mtime": int(os.path.getmtime(full)),
            })
    return items


def run_phone_shell(cmd: str, timeout: float = 8.0) -> tuple[bool, str]:
    try:
        s = socket.create_connection((PHONE_IP, SHELL_PORT), timeout=timeout)
        s.settimeout(timeout)
        s.sendall((cmd.rstrip("\n") + "\n").encode("utf-8"))
        s.shutdown(socket.SHUT_WR)
        chunks = []
        while True:
            c = s.recv(65536)
            if not c:
                break
            chunks.append(c)
        s.close()
        return True, b"".join(chunks).decode("utf-8", errors="replace")
    except Exception as e:
        return False, str(e)


def recv_exact(conn: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = conn.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("Client disconnected")
        buf.extend(chunk)
    return bytes(buf)


def recv_exact_into(conn: socket.socket, mv: memoryview, n: int) -> None:
    got = 0
    while got < n:
        r = conn.recv_into(mv[got:n])
        if r == 0:
            raise ConnectionError("Client disconnected")
        got += r


class EventHub:
    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._subs: list[queue.Queue] = []

    def subscribe(self) -> queue.Queue:
        q: queue.Queue = queue.Queue(maxsize=256)
        with self._lock:
            self._subs.append(q)
        return q

    def unsubscribe(self, q: queue.Queue) -> None:
        with self._lock:
            if q in self._subs:
                self._subs.remove(q)

    def publish(self, event_type: str, payload: dict) -> None:
        msg = f"event: {event_type}\ndata: {json.dumps(payload)}\n\n"
        with self._lock:
            dead = []
            for q in self._subs:
                try:
                    q.put_nowait(msg)
                except queue.Full:
                    try:
                        q.get_nowait()
                        q.put_nowait(msg)
                    except Exception:
                        dead.append(q)
            for q in dead:
                if q in self._subs:
                    self._subs.remove(q)


class StreamManager:
    def __init__(self, hub: EventHub, host: str, stream_port: int, log_port: int) -> None:
        self.hub = hub
        self.host = host
        self.stream_port = stream_port
        self.log_port = log_port

        self._lock = threading.Lock()
        self.running = False
        self.connected = False
        self.client_addr = ""
        self.stop_event = threading.Event()
        self.srv_sock: socket.socket | None = None
        self.udp_sock: socket.socket | None = None
        self.client_sock: socket.socket | None = None

        self.config = {
            "system": "system.img",
            "vendor": "vendor.img",
            "userdata": "userdata.img",
            "boot_img": "USBoot.img",
            "system_ro": True,
            "vendor_ro": False,
            "userdata_ro": False,
        }

        self.stats = {
            "read_bytes": 0,
            "write_bytes": 0,
            "mbps": 0.0,
            "active_disk": "idle",
            "ops": 0,
            "started_at": 0,
        }
        self.log_buffer: collections.deque = collections.deque(maxlen=4000)

    def _resolve_path(self, p: str) -> str:
        return p if os.path.isabs(p) else os.path.join(BASE_DIR, p)

    def _append_log(self, source: str, text: str) -> None:
        ts = time.strftime("%H:%M:%S")
        entry = {"ts": ts, "source": source, "text": text}
        self.log_buffer.append(entry)
        self.hub.publish("log", entry)

    def get_state(self) -> dict:
        imgs = {}
        for key in ("system", "vendor", "userdata", "boot_img"):
            p = self._resolve_path(self.config[key])
            exists = os.path.isfile(p)
            sz, disk = file_sizes(p) if exists else (0, 0)
            imgs[key] = {
                "path": self.config[key],
                "exists": exists,
                "size": sz,
                "disk_usage": disk,
            }
        return {
            "running": self.running,
            "connected": self.connected,
            "client_addr": self.client_addr,
            "stream_port": self.stream_port,
            "log_port": self.log_port,
            "config": self.config,
            "images": imgs,
            "stats": self.stats,
            "usb_ifaces": detect_usb_ifaces(),
            "platform": platform.system(),
            "available_imgs": list_img_files(),
            "backups": list_backups(),
        }

    def update_config(self, data: dict) -> tuple[bool, str]:
        with self._lock:
            if self.running:
                return False, "Stop the PC Stream server before changing partition images."
            for k in ("system", "vendor", "userdata", "boot_img"):
                if k in data and isinstance(data[k], str) and data[k].strip():
                    self.config[k] = data[k].strip()
            for k in ("system_ro", "vendor_ro", "userdata_ro"):
                if k in data:
                    self.config[k] = bool(data[k])
        self.hub.publish("state", self.get_state())
        return True, "Configuration updated."

    def start(self, override_cfg: dict | None = None) -> tuple[bool, str]:
        if override_cfg:
            ok, msg = self.update_config(override_cfg)
            if not ok:
                return False, msg

        with self._lock:
            if self.running:
                return False, "PC Stream server is already running."

            paths = [
                self._resolve_path(self.config["system"]),
                self._resolve_path(self.config["vendor"]),
                self._resolve_path(self.config["userdata"]),
            ]
            for label, p in zip(("system", "vendor", "userdata"), paths):
                if not os.path.isfile(p):
                    return False, f"Missing {label} image: {p}"

            ro_flags = [
                bool(self.config["system_ro"]),
                bool(self.config["vendor_ro"]),
                bool(self.config["userdata_ro"]),
            ]

            try:
                files = [
                    open(paths[0], "rb" if ro_flags[0] else "r+b"),
                    open(paths[1], "rb" if ro_flags[1] else "r+b"),
                    open(paths[2], "rb" if ro_flags[2] else "r+b"),
                ]
            except OSError as e:
                return False, f"Failed to open partition image: {e}"

            try:
                srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                srv.bind((self.host, self.stream_port))
                srv.listen(2)
                srv.settimeout(1.0)
            except OSError as e:
                for f in files:
                    f.close()
                return False, f"Cannot bind TCP :{self.stream_port} ({e}). Stop any existing usboot_stream.py first."

            try:
                udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                udp.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                udp.bind((self.host, self.log_port))
                udp.settimeout(1.0)
            except OSError as e:
                srv.close()
                for f in files:
                    f.close()
                return False, f"Cannot bind UDP :{self.log_port} ({e})."

            self.srv_sock = srv
            self.udp_sock = udp
            self.stop_event.clear()
            self.running = True
            self.connected = False
            self.client_addr = ""
            self.stats = {
                "read_bytes": 0,
                "write_bytes": 0,
                "mbps": 0.0,
                "active_disk": "waiting",
                "ops": 0,
                "started_at": int(time.time()),
            }

            sizes = [os.path.getsize(p) for p in paths]
            threading.Thread(
                target=self._tcp_loop,
                args=(srv, files, sizes, paths, ro_flags),
                daemon=True,
            ).start()
            threading.Thread(
                target=self._udp_loop,
                args=(udp,),
                daemon=True,
            ).start()

        self._append_log("system", f"PC Stream started on TCP :{self.stream_port} / UDP :{self.log_port}")
        self.hub.publish("state", self.get_state())
        return True, "PC Stream server started."

    def stop(self) -> tuple[bool, str]:
        with self._lock:
            if not self.running:
                return False, "Server is not running."
            self.stop_event.set()
            self.running = False
            self.connected = False
            for sock in (self.client_sock, self.srv_sock, self.udp_sock):
                if sock:
                    try:
                        sock.close()
                    except OSError:
                        pass
            self.client_sock = None
            self.srv_sock = None
            self.udp_sock = None
            self.stats["mbps"] = 0.0
            self.stats["active_disk"] = "idle"
        self._append_log("system", "PC Stream server stopped.")
        self.hub.publish("state", self.get_state())
        return True, "PC Stream server stopped."

    def _udp_loop(self, udp: socket.socket) -> None:
        log_file = os.path.join(BASE_DIR, "pc_stream_kmsg.log")
        with open(log_file, "a", encoding="utf-8", errors="replace", buffering=1) as lf:
            lf.write(f"\n--- USBoot Studio Log Session ({time.strftime('%Y-%m-%d %H:%M:%S')}) ---\n")
            while not self.stop_event.is_set():
                try:
                    data, _ = udp.recvfrom(8192)
                except socket.timeout:
                    continue
                except OSError:
                    break
                text = data.decode("utf-8", errors="replace")
                lf.write(text)
                for line in text.splitlines():
                    clean = line.strip()
                    if not clean:
                        continue
                    if ";" in clean[:48]:
                        clean = clean.split(";", 1)[1]
                    low = clean.lower()
                    if "[logcat]" in low:
                        src = "logcat"
                    elif "error" in low or "fail" in low or "fatal" in low or "panic" in low:
                        src = "error"
                    elif "init:" in low:
                        src = "init"
                    else:
                        src = "kernel"
                    self._append_log(src, clean)

    def _tcp_loop(self, srv: socket.socket, files, sizes, paths, ro_flags) -> None:
        try:
            while not self.stop_event.is_set():
                try:
                    conn, addr = srv.accept()
                except socket.timeout:
                    continue
                except OSError:
                    break
                self.client_sock = conn
                with conn:
                    self._serve_client(conn, addr, files, sizes, paths, ro_flags)
                self.client_sock = None
        finally:
            for f in files:
                try:
                    f.close()
                except OSError:
                    pass

    def _serve_client(self, conn: socket.socket, addr, files, sizes, paths, ro_flags) -> None:
        conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        try:
            conn.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024 * 1024)
            conn.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 1024 * 1024)
        except OSError:
            pass

        self.connected = True
        self.client_addr = f"{addr[0]}:{addr[1]}"
        self._append_log("system", f"Phone connected from {self.client_addr}")
        self.hub.publish("state", self.get_state())

        try:
            magic = recv_exact(conn, 4)
            if magic != MAGIC:
                self._append_log("error", f"Bad handshake magic: {magic!r}")
                return
            conn.sendall(MAGIC + struct.pack("<QQQ", sizes[0], sizes[1], sizes[2]))
            self._append_log(
                "system",
                f"Handshake OK — system={sizes[0]//(1024**2)}MB, vendor={sizes[1]//(1024**2)}MB, userdata={sizes[2]//(1024**2)}MB",
            )

            fds = [f.fileno() for f in files]
            hdr_buf = bytearray(14)
            hdr_mv = memoryview(hdr_buf)
            w_buf = bytearray(262144)
            w_mv = memoryview(w_buf)
            ok_hdr = struct.pack("<i", 0)
            err_inval = struct.pack("<i", -errno.EINVAL)
            err_rofs = struct.pack("<i", -errno.EROFS)
            err_nosys = struct.pack("<i", -errno.ENOSYS)
            unpack_hdr = struct.Struct("<BBQI").unpack
            disk_labels = ["system", "vendor", "userdata"]

            total_read = 0
            total_write = 0
            ops = 0
            last_tick = time.monotonic()
            last_bytes = 0

            while not self.stop_event.is_set():
                recv_exact_into(conn, hdr_mv, 14)
                op, disk_id, offset, length = unpack_hdr(hdr_buf)
                if disk_id > 2:
                    conn.sendall(err_inval)
                    continue

                fd = fds[disk_id]
                disk_name = disk_labels[disk_id]
                ops += 1

                if op == OP_READ:
                    data = os.pread(fd, length, offset)
                    if len(data) < length:
                        data = data + b"\x00" * (length - len(data))
                    conn.sendall(ok_hdr + data)
                    total_read += length
                elif op == OP_READ_SPARSE:
                    data = os.pread(fd, length, offset)
                    if len(data) < length:
                        data = data + b"\x00" * (length - len(data))
                    if data == (b"\x00" * length):
                        conn.sendall(struct.pack("<i", 2))
                    else:
                        conn.sendall(ok_hdr + data)
                        total_read += length
                elif op == OP_WRITE:
                    if length > len(w_buf):
                        w_buf = bytearray(length)
                        w_mv = memoryview(w_buf)
                    if length > 0:
                        recv_exact_into(conn, w_mv, length)
                    if ro_flags[disk_id]:
                        conn.sendall(err_rofs)
                    else:
                        if length > 0:
                            os.pwrite(fd, w_mv[:length], offset)
                        conn.sendall(ok_hdr)
                        total_write += length
                elif op == OP_FLUSH:
                    conn.sendall(ok_hdr)
                else:
                    conn.sendall(err_nosys)

                now = time.monotonic()
                if now - last_tick >= 0.5:
                    cur_bytes = total_read + total_write
                    mbps = (cur_bytes - last_bytes) / ((now - last_tick) * 1024 * 1024)
                    self.stats.update({
                        "read_bytes": total_read,
                        "write_bytes": total_write,
                        "mbps": round(mbps, 2),
                        "active_disk": disk_name,
                        "ops": ops,
                    })
                    self.hub.publish("telemetry", self.stats)
                    last_tick = now
                    last_bytes = cur_bytes

        except (ConnectionError, OSError):
            self._append_log("system", f"Phone disconnected ({self.client_addr})")
        finally:
            self.connected = False
            self.client_addr = ""
            self.stats["mbps"] = 0.0
            self.stats["active_disk"] = "waiting" if self.running else "idle"
            self.hub.publish("state", self.get_state())


def make_handler(manager: StreamManager, hub: EventHub):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):
            pass

        def _send_json(self, code: int, obj: dict) -> None:
            body = json.dumps(obj).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def _read_json(self) -> dict:
            length = int(self.headers.get("Content-Length", "0") or 0)
            if length <= 0:
                return {}
            raw = self.rfile.read(length)
            try:
                return json.loads(raw.decode("utf-8"))
            except Exception:
                return {}

        def do_GET(self):
            parsed = urlparse(self.path)
            path = parsed.path

            if path == "/api/state":
                self._send_json(200, manager.get_state())
                return

            if path == "/api/logs":
                self._send_json(200, {"logs": list(manager.log_buffer)})
                return

            if path == "/api/events":
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Cache-Control", "no-cache")
                self.send_header("Connection", "keep-alive")
                self.end_headers()
                q = hub.subscribe()
                try:
                    init_msg = f"event: state\ndata: {json.dumps(manager.get_state())}\n\n"
                    self.wfile.write(init_msg.encode("utf-8"))
                    self.wfile.flush()
                    while True:
                        try:
                            msg = q.get(timeout=15)
                            self.wfile.write(msg.encode("utf-8"))
                            self.wfile.flush()
                        except queue.Empty:
                            self.wfile.write(b": ping\n\n")
                            self.wfile.flush()
                except (BrokenPipeError, ConnectionResetError, OSError):
                    pass
                finally:
                    hub.unsubscribe(q)
                return

            if path == "/api/fastboot/devices":
                fb = shutil.which("fastboot")
                if not fb:
                    self._send_json(200, {"ok": False, "devices": [], "error": "fastboot not found in PATH"})
                    return
                try:
                    res = subprocess.run([fb, "devices"], capture_output=True, text=True, timeout=5)
                    lines = [ln.strip() for ln in res.stdout.splitlines() if ln.strip()]
                    self._send_json(200, {"ok": True, "devices": lines})
                except Exception as e:
                    self._send_json(200, {"ok": False, "devices": [], "error": str(e)})
                return

            if path == "/api/phone/status":
                cmd = (
                    'echo "boot_completed=$(getprop sys.boot_completed)";'
                    'echo "bootanim=$(getprop init.svc.bootanim)";'
                    'echo "android=$(getprop ro.build.version.release)";'
                    'echo "sdk=$(getprop ro.build.version.sdk)";'
                    'echo "device=$(getprop ro.product.device)";'
                    'echo "emmc_name=$(cat /sys/block/mmcblk0/device/name 2>/dev/null)";'
                    'echo "emmc_life=$(cat /sys/block/mmcblk0/device/life_time 2>/dev/null)";'
                    'echo "emmc_eol=$(cat /sys/block/mmcblk0/device/pre_eol_info 2>/dev/null)";'
                    'echo "uptime=$(cut -d. -f1 /proc/uptime 2>/dev/null)"'
                )
                ok, out = run_phone_shell(cmd, timeout=4.0)
                if not ok:
                    self._send_json(200, {"online": False, "error": out})
                    return
                info = {}
                for ln in out.splitlines():
                    if "=" in ln:
                        k, v = ln.split("=", 1)
                        info[k.strip()] = v.strip()
                self._send_json(200, {"online": True, "info": info})
                return

            if path == "/api/phone/partitions":
                cmd = (
                    'for dev in /dev/block/bootdevice/by-name/*; do '
                    'name=$(basename "$dev"); '
                    'sz=$(blockdev --getsize64 "$dev" 2>/dev/null); '
                    'if dd if="$dev" of=/dev/null bs=65536 count=1 2>/dev/null; then st=OK; else st=ERR; fi; '
                    'echo "$name|$sz|$st"; '
                    'done'
                )
                ok, out = run_phone_shell(cmd, timeout=15.0)
                if not ok:
                    self._send_json(200, {"ok": False, "error": out, "partitions": []})
                    return
                parts = []
                for ln in out.splitlines():
                    bits = ln.strip().split("|")
                    if len(bits) == 3:
                        parts.append({
                            "name": bits[0],
                            "size": int(bits[1]) if bits[1].isdigit() else 0,
                            "status": bits[2],
                        })
                self._send_json(200, {"ok": True, "partitions": parts})
                return

            if path == "/logo.svg":
                logo_path = os.path.join(ASSETS_DIR, "logo.svg")
                if not os.path.isfile(logo_path):
                    self.send_error(404, "Logo not found")
                    return
                with open(logo_path, "rb") as f:
                    data = f.read()
                self.send_response(200)
                self.send_header("Content-Type", "image/svg+xml")
                self.send_header("Content-Length", str(len(data)))
                self.send_header("Cache-Control", "no-cache")
                self.end_headers()
                self.wfile.write(data)
                return

            # Static files
            rel = "index.html" if path in ("/", "") else path.lstrip("/")
            full = os.path.normpath(os.path.join(WEBUI_DIR, rel))
            if not full.startswith(WEBUI_DIR) or not os.path.isfile(full):
                self.send_error(404, "Not found")
                return
            ctype, _ = mimetypes.guess_type(full)
            with open(full, "rb") as f:
                data = f.read()
            self.send_response(200)
            self.send_header("Content-Type", ctype or "application/octet-stream")
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Cache-Control", "no-cache")
            self.end_headers()
            self.wfile.write(data)

        def do_POST(self):
            path = urlparse(self.path).path
            body = self._read_json()

            if path == "/api/config":
                ok, msg = manager.update_config(body)
                self._send_json(200 if ok else 400, {"ok": ok, "message": msg, "state": manager.get_state()})
                return

            if path == "/api/stream/start":
                ok, msg = manager.start(body if body else None)
                self._send_json(200 if ok else 400, {"ok": ok, "message": msg, "state": manager.get_state()})
                return

            if path == "/api/stream/stop":
                ok, msg = manager.stop()
                self._send_json(200 if ok else 400, {"ok": ok, "message": msg, "state": manager.get_state()})
                return

            if path == "/api/userdata/create":
                filename = os.path.basename(body.get("filename", "userdata.img").strip() or "userdata.img")
                size_gb = max(1, min(128, int(body.get("size_gb", 4))))
                target = os.path.join(BASE_DIR, filename)
                try:
                    with open(target, "wb") as f:
                        f.truncate(size_gb * 1024 * 1024 * 1024)
                    mkfs = shutil.which("mkfs.ext4") or shutil.which("mke2fs")
                    if mkfs:
                        subprocess.run([mkfs, "-F", "-L", "userdata", target], check=True, capture_output=True)
                    hub.publish("state", manager.get_state())
                    self._send_json(200, {"ok": True, "message": f"Created {size_gb} GB sparse ext4 image: {filename}"})
                except Exception as e:
                    self._send_json(500, {"ok": False, "message": str(e)})
                return

            if path == "/api/userdata/resize":
                if manager.running:
                    self._send_json(400, {"ok": False, "message": "Stop PC Stream before resizing userdata.img!"})
                    return
                filename = os.path.basename(body.get("filename", manager.config["userdata"]).strip() or "userdata.img")
                new_gb = max(1, min(128, int(body.get("size_gb", 16))))
                target = os.path.join(BASE_DIR, filename)
                if not os.path.isfile(target):
                    self._send_json(404, {"ok": False, "message": f"Image not found: {filename}"})
                    return
                new_bytes = new_gb * 1024 * 1024 * 1024
                cur_bytes = os.path.getsize(target)
                e2fsck = shutil.which("e2fsck")
                resize2fs = shutil.which("resize2fs")
                if not resize2fs:
                    self._send_json(400, {"ok": False, "message": "resize2fs not found (install e2fsprogs)"})
                    return
                try:
                    if e2fsck:
                        r = subprocess.run([e2fsck, "-f", "-y", target], capture_output=True, text=True, timeout=60)
                        if r.returncode not in (0, 1, 2):
                            self._send_json(400, {"ok": False, "message": f"e2fsck failed: {(r.stderr or r.stdout).strip()}"})
                            return
                    if new_bytes >= cur_bytes:
                        with open(target, "r+b") as f:
                            f.truncate(new_bytes)
                        r = subprocess.run([resize2fs, target], capture_output=True, text=True, timeout=60)
                        if r.returncode != 0:
                            self._send_json(400, {"ok": False, "message": f"resize2fs failed: {(r.stderr or r.stdout).strip()}"})
                            return
                    else:
                        r = subprocess.run([resize2fs, target, f"{new_gb}G"], capture_output=True, text=True, timeout=60)
                        if r.returncode != 0:
                            self._send_json(400, {"ok": False, "message": f"Cannot shrink to {new_gb} GB: {(r.stderr or r.stdout).strip()}"})
                            return
                        with open(target, "r+b") as f:
                            f.truncate(new_bytes)
                    sz, disk = file_sizes(target)
                    hub.publish("state", manager.get_state())
                    self._send_json(200, {
                        "ok": True,
                        "message": f"Resized {filename} to {new_gb} GB losslessly (actual disk usage: {disk / (1024**3):.2f} GB)",
                        "size": sz,
                        "disk_usage": disk,
                    })
                except Exception as e:
                    self._send_json(500, {"ok": False, "message": str(e)})
                return

            if path == "/api/fastboot/boot":
                fb = shutil.which("fastboot")
                if not fb:
                    self._send_json(400, {"ok": False, "message": "fastboot binary not found in PATH"})
                    return
                img = body.get("boot_img", manager.config["boot_img"])
                full = img if os.path.isabs(img) else os.path.join(BASE_DIR, img)
                if not os.path.isfile(full):
                    self._send_json(400, {"ok": False, "message": f"Boot image not found: {img}"})
                    return
                try:
                    res = subprocess.run([fb, "boot", full], capture_output=True, text=True, timeout=30)
                    out = (res.stdout + "\n" + res.stderr).strip()
                    self._send_json(200 if res.returncode == 0 else 400, {"ok": res.returncode == 0, "message": out or "Booted."})
                except Exception as e:
                    self._send_json(500, {"ok": False, "message": str(e)})
                return

            if path == "/api/phone/shell":
                cmd = str(body.get("command", "")).strip()
                if not cmd:
                    self._send_json(400, {"ok": False, "output": "Empty command"})
                    return
                ok, out = run_phone_shell(cmd, timeout=15.0)
                self._send_json(200, {"ok": ok, "output": out})
                return

            if path == "/api/phone/action":
                act = body.get("action", "")
                cmds = {
                    "reboot": "reboot",
                    "reboot_bootloader": "reboot bootloader",
                    "reboot_recovery": "reboot recovery",
                    "patch_metadata": (
                        "mount | grep -q ' /metadata ' || mount -t tmpfs -o mode=0755,size=64m tmpfs /metadata; "
                        "mkdir -p /metadata/aconfig/flags /metadata/aconfig/maps /metadata/aconfig/boot; "
                        "chown -R 0:1000 /metadata/aconfig; chmod 0775 /metadata/aconfig /metadata/aconfig/maps /metadata/aconfig/boot; "
                        "chmod 0770 /metadata/aconfig/flags; /system/bin/aconfigd-system platform-init && echo PATCHED_OK"
                    ),
                    "mount_modem": (
                        "mkdir -p /mnt/vendor/persist; "
                        "mount -t vfat -o ro,shortname=lower,uid=1000,gid=1000,dmask=227,fmask=337 /dev/block/bootdevice/by-name/modem /vendor/firmware_mnt 2>&1; "
                        "mount -t ext4 -o ro,noload,nosuid,nodev /dev/block/bootdevice/by-name/dsp /vendor/dsp 2>&1; "
                        "mount -t ext4 -o ro,noload,nosuid,nodev /dev/block/bootdevice/by-name/persist /mnt/vendor/persist 2>&1; "
                        "echo MOUNT_DONE"
                    ),
                }
                if act not in cmds:
                    self._send_json(400, {"ok": False, "message": f"Unknown action: {act}"})
                    return
                ok, out = run_phone_shell(cmds[act], timeout=10.0)
                self._send_json(200, {"ok": ok, "message": out.strip() or f"Action '{act}' sent."})
                return

            if path == "/api/phone/backup":
                names = body.get("partitions", ["modemst1", "modemst2", "fsg", "fsc", "persist"])
                os.makedirs(BACKUP_DIR, exist_ok=True)
                results = []
                for p in names:
                    safe = "".join(ch for ch in str(p) if ch.isalnum() or ch in ("_", "-"))
                    if not safe:
                        continue
                    try:
                        s = socket.create_connection((PHONE_IP, SHELL_PORT), timeout=30)
                        s.sendall(f"cat /dev/block/bootdevice/by-name/{safe}\n".encode("utf-8"))
                        s.shutdown(socket.SHUT_WR)
                        out_path = os.path.join(BACKUP_DIR, f"{safe}.img")
                        total = 0
                        with open(out_path, "wb") as f:
                            while True:
                                c = s.recv(65536)
                                if not c:
                                    break
                                f.write(c)
                                total += len(c)
                        s.close()
                        results.append({"name": safe, "bytes": total, "ok": total > 0})
                    except Exception as e:
                        results.append({"name": safe, "bytes": 0, "ok": False, "error": str(e)})
                hub.publish("state", manager.get_state())
                self._send_json(200, {"ok": True, "results": results, "backups": list_backups()})
                return

            self.send_error(404, "Unknown endpoint")

    return Handler


def main():
    ap = argparse.ArgumentParser(description="USBoot Studio — Material 3 Expressive WebUI & PC Stream Server")
    ap.add_argument(
        "--host", "--web-host", dest="web_host", nargs="?", const="0.0.0.0", default="127.0.0.1",
        help="Expose WebUI to LAN (binds 0.0.0.0 if no IP given; default: 127.0.0.1)",
    )
    ap.add_argument("--web-port", type=int, default=8080, help="WebUI HTTP port (default: 8080)")
    ap.add_argument("--stream-host", default="0.0.0.0", help="PC Stream bind host (default: 0.0.0.0)")
    ap.add_argument("--stream-port", type=int, default=10809, help="PC Stream TCP port (default: 10809)")
    ap.add_argument("--log-port", type=int, default=10810, help="UDP kmsg log port (default: 10810)")
    args = ap.parse_args()

    hub = EventHub()
    manager = StreamManager(hub, args.stream_host, args.stream_port, args.log_port)
    httpd = ThreadingHTTPServer((args.web_host, args.web_port), make_handler(manager, hub))

    print("=" * 64)
    print("  USBoot Studio (Material 3 Expressive WebUI)")
    if args.web_host == "0.0.0.0":
        lan_ip = None
        try:
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
                s.connect(("8.8.8.8", 80))
                lan_ip = s.getsockname()[0]
        except OSError:
            pass
        print(f"  Local:   http://127.0.0.1:{args.web_port}")
        if lan_ip:
            print(f"  Network: http://{lan_ip}:{args.web_port}")
        else:
            print(f"  Network: http://0.0.0.0:{args.web_port}")
    else:
        print(f"  Open in browser: http://{args.web_host}:{args.web_port}")
    print("=" * 64)
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        print("\n[*] Shutting down USBoot Studio...")
        manager.stop()
        httpd.server_close()


if __name__ == "__main__":
    main()
