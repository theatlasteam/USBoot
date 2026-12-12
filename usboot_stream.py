#!/usr/bin/env python3
"""
USBoot PC Stream CLI — Diskless LineageOS Boot Server for Redmi 5 Plus (vince)

Serves system.img, vendor.img, and userdata.img over USB RNDIS TCP (port 10809)
to USBoot's built-in /dev/fuse + loop0/1/2 engine. No external disk required!

Usage:
    python3 usboot_stream.py --system system.img --vendor vendor.img --userdata userdata.img
    python3 usboot_stream.py --prepare-userdata 4G
"""

import argparse
import errno
import os
import platform
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time

MAGIC = b"USBT"
OP_READ = 1
OP_WRITE = 2
OP_FLUSH = 3
OP_READ_SPARSE = 4


def udp_log_listener(host: str, log_port: int, log_file: str, show_all: bool) -> None:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind((host, log_port))
    keywords = (
        "[usboot", "===", "init:", "libfs_mgr", "ext4", "fuse", "loop",
        "error", "fail", "fatal", "panic", "avc:", "denied", "selinux", "mount",
    )
    with open(log_file, "a", encoding="utf-8", errors="replace", buffering=1) as lf:
        lf.write(f"\n--- USBoot PC Log Session ({time.strftime('%Y-%m-%d %H:%M:%S')}) ---\n")
        while True:
            try:
                data, _ = sock.recvfrom(8192)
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
                if show_all or "[logcat]" in low or "[usboot-" in low or any(k in low for k in keywords):
                    sys.stdout.write(f"\r\033[K[PHONE] {clean}\n")
                    sys.stdout.flush()


def recv_exact(conn: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = conn.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("Client disconnected")
        buf.extend(chunk)
    return bytes(buf)


def create_userdata_img(path: str, size_gb: int) -> None:
    print(f"[+] Creating {size_gb} GB sparse ext4 image at {path}...")
    with open(path, "wb") as f:
        f.truncate(size_gb * 1024 * 1024 * 1024)
    mkfs = shutil.which("mkfs.ext4") or shutil.which("mke2fs")
    if mkfs:
        subprocess.run([mkfs, "-F", "-L", "userdata", path], check=True)
        print(f"[+] Formatted {path} as ext4.")
    else:
        print(f"[!] mkfs.ext4 not found on this OS — created raw sparse file {path}.")
        print("    Format it with ext4 on Linux/WSL before first boot.")


def detect_linux_usb_ifaces() -> list[str]:
    if platform.system() != "Linux":
        return []
    found = []
    net_dir = "/sys/class/net"
    if not os.path.isdir(net_dir):
        return []
    for name in sorted(os.listdir(net_dir)):
        if name.startswith(("usb", "rndis")) or ("u" in name and name.startswith("enp")):
            found.append(name)
    return found


def recv_exact_into(conn: socket.socket, mv: memoryview, n: int) -> None:
    got = 0
    while got < n:
        r = conn.recv_into(mv[got:n])
        if r == 0:
            raise ConnectionError("Client disconnected")
        got += r


def serve_client(conn: socket.socket, addr, files, sizes, names, ro_flags):
    conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    try:
        conn.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024 * 1024)
        conn.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 1024 * 1024)
    except OSError:
        pass
    print(f"\n[+] Phone connected from {addr[0]}:{addr[1]}")

    magic = recv_exact(conn, 4)
    if magic != MAGIC:
        print(f"[!] Bad handshake magic: {magic!r}")
        return

    conn.sendall(MAGIC + struct.pack("<QQQ", sizes[0], sizes[1], sizes[2]))
    print(
        f"[+] Handshake OK — streaming:\n"
        f"    loop0 (system)  : {names[0]} ({sizes[0] / (1024**2):.1f} MB) {'[RO]' if ro_flags[0] else '[RW]'}\n"
        f"    loop1 (vendor)  : {names[1]} ({sizes[1] / (1024**2):.1f} MB) {'[RO]' if ro_flags[1] else '[RW]'}\n"
        f"    loop2 (userdata): {names[2]} ({sizes[2] / (1024**2):.1f} MB) {'[RO]' if ro_flags[2] else '[RW]'}"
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

    total_read = 0
    total_write = 0
    last_print = time.monotonic()
    last_bytes = 0
    last_disk = "system"
    disk_labels = ["system", "vendor", "userdata"]
    recent_ops = []

    try:
        while True:
            recv_exact_into(conn, hdr_mv, 14)
            op, disk_id, offset, length = unpack_hdr(hdr_buf)
            if disk_id > 2:
                conn.sendall(err_inval)
                continue

            fd = fds[disk_id]
            last_disk = disk_labels[disk_id]
            recent_ops.append((op, last_disk, offset, length))
            if len(recent_ops) > 10:
                recent_ops.pop(0)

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
            if now - last_print >= 1.0:
                cur_bytes = total_read + total_write
                mbps = (cur_bytes - last_bytes) / ((now - last_print) * 1024 * 1024)
                sys.stdout.write(
                    f"\r[STREAM] Read: {total_read/(1024**2):6.1f} MB | "
                    f"Write: {total_write/(1024**2):5.1f} MB | "
                    f"{mbps:5.2f} MB/s | active: {last_disk:<8}"
                )
                sys.stdout.flush()
                last_print = now
                last_bytes = cur_bytes
    except ConnectionError:
        print(
            f"\n[*] Phone disconnected (Read: {total_read/(1024**2):.2f} MB, "
            f"Write: {total_write/(1024**2):.2f} MB, last disk: {last_disk})."
        )
        print("[*] Last block ops:")
        op_names = {1: "READ", 2: "WRITE", 3: "FLUSH"}
        for op, dk, off, ln in recent_ops:
            print(f"    {op_names.get(op, op):5s} {dk:<8} off=0x{off:x} len={ln}")


def main():
    ap = argparse.ArgumentParser(description="USBoot PC Stream Server (diskless LineageOS boot)")
    ap.add_argument("--system", default="system.img", help="Path to raw ext4 system.img")
    ap.add_argument("--vendor", default="vendor.img", help="Path to raw ext4 vendor.img")
    ap.add_argument("--userdata", default="userdata.img", help="Path to raw ext4 userdata.img")
    ap.add_argument("--create-userdata-gb", type=int, default=4,
                    help="Auto-create userdata.img of this size (GB) if missing (default: 4)")
    ap.add_argument("--host", default="0.0.0.0", help="Bind address (default: 0.0.0.0)")
    ap.add_argument("--port", type=int, default=10809, help="TCP block port (default: 10809)")
    ap.add_argument("--log-port", type=int, default=10810, help="UDP log stream port (default: 10810)")
    ap.add_argument("--log-file", default="pc_stream_kmsg.log", help="File to save all streamed phone logs")
    ap.add_argument("--all-logs", action="store_true", help="Print every kmsg line to terminal (default: key/error lines)")
    args = ap.parse_args()

    if not os.path.exists(args.userdata) and args.create_userdata_gb > 0:
        create_userdata_img(args.userdata, args.create_userdata_gb)

    paths = [args.system, args.vendor, args.userdata]
    for label, p in zip(["system", "vendor", "userdata"], paths):
        if not os.path.isfile(p):
            print(f"[!] Missing {label} image: {p}")
            if label == "system":
                print("    Tip: extract system.img from lineage-vince.zip using brotli + sdat2img.py")
            sys.exit(1)

    ro_flags = [True, False, False]  # system RO, vendor RW (for fstab.qcom patch), userdata RW
    files = [
        open(paths[0], "rb"),
        open(paths[1], "r+b"),
        open(paths[2], "r+b"),
    ]
    sizes = [os.path.getsize(p) for p in paths]

    print("=" * 64)
    print("  USBoot PC Stream CLI — Diskless Boot Server")
    print("=" * 64)
    print("1. On the phone, tap 'ENABLE USB NET (192.168.42.2)'")
    if platform.system() == "Linux":
        ifaces = detect_linux_usb_ifaces()
        iface_hint = ifaces[0] if ifaces else "usb0"
        print(f"2. Configure PC USB RNDIS IP (detected: {ifaces or 'none yet'}):")
        print(f"   sudo ip addr replace 192.168.42.1/24 dev {iface_hint} && sudo ip link set {iface_hint} up")
    else:
        print("2. On Windows, open Network Connections -> Remote NDIS Compatible Device -> IPv4:")
        print("   IP: 192.168.42.1   Subnet: 255.255.255.0")
    print(f"3. Tap 'BOOT FROM PC STREAM' on the phone (TCP :{args.port}, UDP logs :{args.log_port} -> {args.log_file})")
    print("=" * 64)

    t_log = threading.Thread(
        target=udp_log_listener,
        args=(args.host, args.log_port, args.log_file, args.all_logs),
        daemon=True,
    )
    t_log.start()

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((args.host, args.port))
    srv.listen(2)

    try:
        while True:
            conn, addr = srv.accept()
            with conn:
                serve_client(conn, addr, files, sizes, paths, ro_flags)
    except KeyboardInterrupt:
        print("\n[*] Shutting down PC Stream server...")
    finally:
        srv.close()
        for f in files:
            f.close()


if __name__ == "__main__":
    main()
