<div align="center">
  <img src="assets/logo.svg" alt="USBoot Logo" width="132" height="132" />
  <h1>USBoot</h1>
  <p><strong>Diskless Android 16 (LineageOS 23.2) Boot &amp; eMMC Rescue Toolkit for Xiaomi Redmi 5 Plus (<code>vince</code>)</strong></p>

  <p>
    <a href="https://github.com/theatlasteam/USBoot/releases/latest">
      <img src="https://img.shields.io/github/v/release/theatlasteam/USBoot?style=for-the-badge&color=6200EE&logo=github" alt="Release" />
    </a>
    <img src="https://img.shields.io/badge/Android-16%20(LineageOS%2023.2)-03DAC6?style=for-the-badge&logo=android&logoColor=000000" alt="Android 16" />
    <img src="https://img.shields.io/badge/Device-Redmi%205%20Plus%20(vince)-167C80?style=for-the-badge&logo=xiaomi&logoColor=white" alt="Device vince" />
    <img src="https://img.shields.io/badge/WebUI-Material%20Design%202-6200EE?style=for-the-badge&logo=materialdesign&logoColor=white" alt="Material Design 2" />
    <img src="https://img.shields.io/badge/Python-3.9%2B%20(Zero%20Deps)-3776AB?style=for-the-badge&logo=python&logoColor=white" alt="Python 3" />
    <a href="LICENSE">
      <img src="https://img.shields.io/badge/License-MIT-2E7D32?style=for-the-badge" alt="MIT License" />
    </a>
  </p>

  <p>
    <strong>English</strong> &bull; <a href="README.ru.md">Русская версия (README.ru.md)</a>
  </p>
</div>

---

USBoot revives **Xiaomi Redmi 5 Plus (`vince`)** devices with worn-out or permanently read-only internal eMMC (`pre_eol_info: 0x03` / `life_time: 0x0b`, commonly seen on SK Hynix `HCG8a4` chips) by booting **LineageOS 23.2 (Android 16)** from:

| Mode | Storage Target | Status | Notes |
| :--- | :--- | :--- | :--- |
| **PC Stream** | `loop0` / `loop1` / `loop2` over USB RNDIS | **Verified** | Completely diskless — 256 KB writeback-cached FUSE streamer from your PC |
| **USB OTG** | External USB flash drive / SSD (`sda*`) | **Supported** | Boots `/system`, `/vendor`, `/data` from an OTG drive |
| **microSD** | `mmcblk1p1` / `p2` / `p4` | **Experimental** | Wired into `USBoot.img` (not yet tested on physical SD hardware) |

> **Untethered vs. Tethered:** If your eMMC is at `0x0a`/`0x0b` and still accepts writes, flashing `USBoot.img` to `boot` once makes microSD boot **untethered**. If your eMMC is already locked read-only (`0x03`), boot tethered via `fastboot boot USBoot.img` from a PC or another phone via USB-OTG.

Internal read-only `modem`, `dsp`, and `persist` (`ro,noload`) are mounted automatically so your phone's original Wi-Fi, Bluetooth, cellular/IMEI, sensors, and camera remain intact.

---

## Features

- **Pre-Init LVGL Touch Menu (`usboot-ui/`)**: Static `aarch64-linux-musl` init binary with touch UI, LiveBoot kmsg overlay, USB RNDIS setup, dynamic `fstab.qcom` patching, and writable `/metadata` `tmpfs` for Android 16 `aconfigd`.
- **Network Namespace Isolation**: Moves `rndis0`/`usb0` into a private `CLONE_NEWNET` namespace so Android's `netd` cannot blackhole the USB block-stream connection during boot.
- **Live Root Debug Shell (`192.168.42.2:10811`)**: Chrooted into Android's rootfs with `AID_LOG` for live `logcat`, diagnostics, and eMMC EFS/persist backups.
- **USBoot Studio (Material Design 2 WebUI)**: Zero-dependency Python 3 server (`usboot_webui.py`) powered by Google's official `material-components-web@14`, featuring **English & Russian UI**, Dark Mode, live Read/Write MB/s telemetry, real-time kmsg/logcat viewer, interactive root shell, one-click `fastboot boot`, and an eMMC partition inspector/backup tool.

---

## Quick Start (PC Stream Mode)

### 1. Download & Prepare Images
1. Download `USBoot.img` from **[GitHub Releases](https://github.com/theatlasteam/USBoot/releases/latest)** and place it in this folder.
2. Extract raw `system.img` and `vendor.img` from your `vince` LineageOS ZIP (using `brotli` + `sdat2img.py`).
3. Create a blank sparse `userdata.img` right inside **USBoot Studio** (click **New Userdata**).

### 2. Launch USBoot Studio (WebUI)
```bash
python3 usboot_webui.py
```
Open **`http://127.0.0.1:8080`** in your browser (use the top bar to switch **EN / RU** or toggle Dark Mode).

### 3. Boot Your Phone
1. Put your Redmi 5 Plus into **Fastboot** (`Vol- + Power`) and click **Fastboot Boot** in the WebUI (or run `fastboot boot USBoot.img`).
2. On the phone's USBoot touch menu, tap **`ENABLE USB NET (192.168.42.2)`**.
3. Configure the USB RNDIS interface on your PC (the WebUI generates the exact copyable command for your detected interface):
   - **Linux**: `sudo ip addr replace 192.168.42.1/24 dev usb0 && sudo ip link set usb0 up`
   - **Windows**: Network Connections → Remote NDIS Compatible Device → IPv4 `192.168.42.1`, mask `255.255.255.0`.
4. Click **Start PC Stream** in the WebUI, then tap **`BOOT FROM PC STREAM`** on the phone.

*(Prefer CLI only? Run `python3 usboot_stream.py --system system.img --vendor vendor.img --userdata userdata.img`.)*

---

## Technical Architecture

To boot a `user` (`ro.debuggable=0`) Android 16 ROM cleanly over FUSE/USB without writing to internal eMMC, `USBoot.img` pairs the custom `init` with two minimal ARM64 kernel binary patches:

- **SELinux Permissive Patch** (`sel_write_enforce` @ `0x46e938`): Keeps the kernel permissive when `/system/bin/init` calls `security_setenforce(1)` on `user` builds, preventing `EACCES` kills on the FUSE daemon and debug shell.
- **FUSE Abort Protection** (`fuse_conn_abort_write` @ `0x3bc65c`): Prevents `vdc volume abort_fuse` (triggered on `zygote` restarts) from tearing down the live PC Stream rootfs.
- **Writable `/metadata` `tmpfs`**: Mounted before `execve("/init.real")` so `SwitchRoot` `MS_MOVE`s it into Android's rootfs before `aconfigd` initializes flag storage.

---

## License

MIT — see [LICENSE](LICENSE).
