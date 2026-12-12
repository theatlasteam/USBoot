#!/usr/bin/env python3
"""
Builds ultra-lightweight RAM-bootable LineageOS images (system-ram.img + vendor-ram.img)
rootlessly using debugfs + e2fsck + resize2fs (preserving all SELinux xattrs & permissions).
"""
import os
import shutil
import subprocess
import sys

STRIP_DIRS = [
    # Keep almost the entire usable ROM (WebView, Jelly Browser, Aperture Camera, Glimpse Gallery,
    # Twelve Music, ExactCalculator, DeskClock, Etar Calendar, Recorder, Contacts, Dialer, Messaging,
    # FMRadio, AudioFX) while stripping ONLY genuine bloat, Trust/LineageParts, SetupWizard & huge CJK fonts!
    "/system/product/app/ApertureLensLauncher",
    "/system/product/app/Backgrounds",
    "/system/product/app/Camelot",
    "/system/product/app/Gallery2",
    "/system/product/app/PhotoTable",
    "/system/product/app/PowerOffAlarm",
    "/system/product/app/ThemesStub",
    # Product priv-apps (bloat only)
    "/system/product/priv-app/HotwordEnrollmentOKGoogleHEXAGON_WIDEBAND",
    "/system/product/priv-app/HotwordEnrollmentXGoogleHEXAGON_WIDEBAND",
    "/system/product/priv-app/ImsServiceEntitlement",
    "/system/product/priv-app/SettingsIntelligence",
    # System apps (bloat only)
    "/system/app/BasicDreams",
    "/system/app/BluetoothMidiService",
    "/system/app/BookmarkProvider",
    "/system/app/CameraExtensionsProxy",
    "/system/app/EasterEgg",
    "/system/app/FmRecordingsProvider",
    "/system/app/PrintRecommendationService",
    "/system/app/PrintSpooler",
    "/system/app/SimAppDialog",
    "/system/app/Stk",
    "/system/app/WallpaperBackup",
    # System priv-apps (bloat only)
    "/system/priv-app/BackupRestoreConfirmation",
    "/system/priv-app/BlockedNumberProvider",
    "/system/priv-app/BuiltInPrintService",
    "/system/priv-app/CallLogBackup",
    "/system/priv-app/CellBroadcastLegacyApp",
    "/system/priv-app/DeviceAsWebcam",
    "/system/priv-app/DeviceDiagnostics",
    "/system/priv-app/DynamicSystemInstallationService",
    "/system/priv-app/E2eeContactKeysProvider",
    "/system/priv-app/LiveWallpapersPicker",
    "/system/priv-app/LocalTransport",
    "/system/priv-app/ManagedProvisioning",
    "/system/priv-app/ONS",
    "/system/priv-app/PrivateSpace",
    "/system/priv-app/SharedStorageBackup",
    "/system/priv-app/XiaomiParts",
    # system_ext bloat (skip setup wizard + Trust/LineageParts + Updater + Seedvault)
    "/system/system_ext/priv-app/AvatarPicker",
    "/system/system_ext/priv-app/EmergencyInfo",
    "/system/system_ext/priv-app/LineageParts",
    "/system/system_ext/priv-app/LineageSetupWizard",
    "/system/system_ext/priv-app/QuickAccessWallet",
    "/system/system_ext/priv-app/Seedvault",
    "/system/system_ext/priv-app/StatementService",
    "/system/system_ext/priv-app/Updater",
    "/system/system_ext/app/AccessibilityMenu",
    "/system/system_ext/app/DeviceInfo",
    "/system/system_ext/app/LocalContactsBackup",
    "/system/system_ext/app/Profiles",
    "/system/system_ext/app/WAPPushManager",
    # Huge CJK font collections (56 MB!) & extra ringtones/alarms
    "/system/fonts/NotoSansCJK-Regular.ttc",
    "/system/fonts/NotoSerifCJK-Regular.ttc",
    "/system/product/media/audio/ringtones",
    "/system/product/media/audio/alarms",
]

PROVISION_RC = """# USBoot RAM Boot: enable 2 GB LZ4 ZRAM swap early so tmpfs + Android apps never OOM-kill
on post-fs-data
    write /sys/block/zram0/comp_algorithm lz4
    write /sys/block/zram0/disksize 2147483648
    exec - root root -- /system/bin/mkswap /dev/block/zram0
    exec - root root -- /system/bin/swapon /dev/block/zram0
    write /proc/sys/vm/swappiness 100

# Auto-mark device provisioned so navbar, Home, Quick Settings & Settings work immediately
on property:sys.boot_completed=1
    exec_background - root root -- /system/bin/sh -c "settings put global device_provisioned 1; settings put secure user_setup_complete 1"
"""

def debugfs_list_recursive(img, path, files, dirs):
    res = subprocess.run(
        ["debugfs", "-R", f"ls -p {path}", img],
        capture_output=True, text=True
    )
    if res.returncode != 0:
        return
    entries = []
    for line in res.stdout.splitlines():
        if not line.startswith("/"):
            continue
        parts = line.split("/")
        if len(parts) < 7:
            continue
        mode = parts[2]
        name = parts[5]
        if name in (".", "..", ""):
            continue
        full = f"{path}/{name}"
        if mode.startswith("04"):
            entries.append((True, full))
        else:
            entries.append((False, full))
    for is_dir, full in entries:
        if is_dir:
            debugfs_list_recursive(img, full, files, dirs)
            dirs.append(full)
        else:
            files.append(full)

def strip_image(src, dst, strip_list, inject_provision=False):
    print(f"Copying {src} -> {dst}...")
    shutil.copyfile(src, dst)
    if strip_list:
        files, dirs = [], []
        for target in strip_list:
            before_f, before_d = len(files), len(dirs)
            debugfs_list_recursive(dst, target, files, dirs)
            if len(files) == before_f and len(dirs) == before_d:
                # Could be a single file or empty dir: try rm then rmdir
                files.append(target)
                dirs.append(target)
            else:
                dirs.append(target)
        cmds = [f'rm "{f}"' for f in files] + [f'rmdir "{d}"' for d in dirs]
        if inject_provision:
            rc_tmp = "/tmp/usboot_ram_provision.rc"
            with open(rc_tmp, "w") as rfp:
                rfp.write(PROVISION_RC)
            rc_dst = "/system/etc/init/usboot_ram_provision.rc"
            cmds.extend([
                f'rm "{rc_dst}"',
                f'write "{rc_tmp}" "{rc_dst}"',
                f'set_inode_field "{rc_dst}" mode 0100644',
                f'set_inode_field "{rc_dst}" uid 0',
                f'set_inode_field "{rc_dst}" gid 0',
                f'ea_set "{rc_dst}" security.selinux "u:object_r:system_file:s0\\000"',
            ])
        print(f"Removing {len(files)} files & {len(dirs)} dirs from {dst}...")
        script_path = "/tmp/usboot_strip.cmds"
        with open(script_path, "w") as fp:
            fp.write("\n".join(cmds) + "\n")
        subprocess.run(["debugfs", "-w", "-f", script_path, dst],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        os.unlink(script_path)
    print(f"Running e2fsck + resize2fs -M on {dst}...")
    subprocess.run(["e2fsck", "-f", "-y", dst], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    subprocess.run(["resize2fs", "-M", dst], check=True)
    # Truncate image file to exact ext4 filesystem size
    out = subprocess.check_output(["dumpe2fs", "-h", dst], text=True, stderr=subprocess.DEVNULL)
    blk_cnt = blk_sz = 0
    for line in out.splitlines():
        if line.startswith("Block count:"):
            blk_cnt = int(line.split(":")[1].strip())
        elif line.startswith("Block size:"):
            blk_sz = int(line.split(":")[1].strip())
    if blk_cnt and blk_sz:
        new_sz = blk_cnt * blk_sz
        os.truncate(dst, new_sz)
        print(f"Final {dst}: {new_sz / (1024*1024):.1f} MB ({blk_cnt} blocks)")

if __name__ == "__main__":
    strip_image("system.img", "system-ram.img", STRIP_DIRS, inject_provision=True)
    if not os.path.exists("vendor-ram.img") or "--all" in sys.argv:
        strip_image("vendor.img", "vendor-ram.img", [])
    print("RAM_ROM_READY")
