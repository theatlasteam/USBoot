# USBoot — Diskless Android Boot & eMMC Rescue for Redmi 5 Plus (`vince`)

**[Русская версия (README.ru.md)](README.ru.md)**

USBoot revives **Xiaomi Redmi 5 Plus (`vince`)** devices with worn-out or permanently read-only internal eMMC (`pre_eol_info: 0x03` / `life_time: 0x0b`, commonly seen on SK Hynix `HCG8a4` chips) by booting **LineageOS 23.2 (Android 16)** from:

1. **PC Stream Mode (Verified end-to-end)** — Completely diskless boot over USB RNDIS using a custom 256 KB writeback-cached FUSE block streamer (`loop0`/`loop1`/`loop2`). No external drive or SD card required.
2. **USB OTG Drive Mode** — Boot `/system`, `/vendor`, `/data` from an external USB flash drive / SSD.
3. **microSD Mode (Experimental / Untested on hardware yet)** — Boot `/system`, `/vendor`, `/data` from `mmcblk1p1`/`p2`/`p4`. *(If your eMMC is at `0x0a`/`0x0b` and still accepts writes, flashing `USBoot.img` to `boot` once makes microSD boot untethered; if your eMMC is already locked read-only at `0x03`, boot tethered via `fastboot boot USBoot.img`.)*

Internal read-only `modem`, `dsp`, and `persist` (`ro,noload`) are preserved and mounted automatically so Wi-Fi, Bluetooth, cellular/IMEI, sensors, and camera stay intact.

---

## Features

- **Pre-init LVGL Touch Menu (`usboot-ui/`)**: Static `aarch64-linux-musl` init binary with touch UI, LiveBoot kmsg overlay, USB RNDIS setup, and dynamic `fstab.qcom` + `/metadata` `tmpfs` injection for Android 16 `aconfigd`.
- **Network Namespace Isolation**: Moves `rndis0`/`usb0` into a private `CLONE_NEWNET` namespace so Android's `netd` cannot blackhole the USB block-stream connection during boot.
- **Live Root Debug Shell (`192.168.42.2:10811`)**: Chrooted into Android's rootfs with `AID_LOG` for live `logcat`, diagnostics, and eMMC EFS/persist backups.
- **USBoot Studio (Material Design 2 WebUI)**: Zero-dependency Python 3 server (`usboot_webui.py`) with an official Material Components for the Web (`material-components-web@14`) interface, **English & Russian UI**, Dark Mode, live Read/Write MB/s telemetry, live kmsg/logcat viewer, interactive root shell, Fastboot boot button, and eMMC partition inspector/backup tool.

---

## Quick Start (PC Stream Mode)

### 1. Download & Prepare Images
1. Download `USBoot.img` from the **[GitHub Releases](../../releases)** page and place it in this folder.
2. Extract raw `system.img` and `vendor.img` from your `vince` LineageOS ZIP (using `brotli` + `sdat2img.py`).
3. Create a blank sparse `userdata.img` right inside **USBoot Studio** (or via `python3 usboot_stream.py`).

### 2. Launch USBoot Studio (WebUI)
```bash
python3 usboot_webui.py
```
Open **`http://127.0.0.1:8080`** in your browser (supports **EN / RU** toggle and Dark Mode in the top bar).

### 3. Boot Your Phone
1. Put your Redmi 5 Plus into **Fastboot** (`Vol- + Power`) and click **Fastboot Boot** in the WebUI (or run `fastboot boot USBoot.img`).
2. On the phone's USBoot touch menu, tap **`ENABLE USB NET (192.168.42.2)`**.
3. Configure the USB RNDIS interface on your PC (the WebUI shows the exact copyable command for your detected interface):
   - **Linux**: `sudo ip addr replace 192.168.42.1/24 dev usb0 && sudo ip link set usb0 up`
   - **Windows**: Network Connections → Remote NDIS Compatible Device → IPv4 `192.168.42.1`, mask `255.255.255.0`.
4. Click **Start PC Stream** in the WebUI, then tap **`BOOT FROM PC STREAM`** on the phone.

*(Prefer CLI only? Run `python3 usboot_stream.py --system system.img --vendor vendor.img --userdata userdata.img`.)*

---

## Technical Architecture

To boot a `user` (`ro.debuggable=0`) Android 16 ROM cleanly over FUSE/USB without touching internal eMMC writes, `USBoot.img` includes two minimal ARM64 kernel patches alongside the custom `init`:

- **SELinux Permissive Patch** (`sel_write_enforce` @ `0x46e938`): Keeps kernel permissive even when `/system/bin/init` calls `security_setenforce(1)` on `user` builds, preventing `EACCES` kills on the FUSE daemon and debug shell.
- **FUSE Abort Protection** (`fuse_conn_abort_write` @ `0x3bc65c`): Prevents `vdc volume abort_fuse` (triggered on `zygote` restarts) from tearing down the live PC Stream rootfs.
- **Writable `/metadata` `tmpfs`**: Mounted before `execve("/init.real")` so `SwitchRoot` `MS_MOVE`s it into Android's rootfs before `aconfigd` initializes flag storage.

---

## License

MIT — see [LICENSE](LICENSE).
