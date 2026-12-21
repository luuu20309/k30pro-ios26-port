# Flashing & Live Debugging Guide (Redmi K30 Pro iOS 26.6.2)

[中文](FLASH.md) | **English** | [Back to README](../README.en.md)

---

## ⚠️ Critical Partition Warning

The dual-boot `darwin` partition layout is:
- **`[0 .. 16 GiB)`**: Read-only iOS 26 APFS system root (`rootdev=ufs_darwin`)
- **`[16 GiB .. 64 GiB)`**: Persistent `/private/var` volume (`darwin_var`)

> **NEVER run `fastboot flash darwin ...`!** Flashing via `fastboot` wipes the entire `darwin` partition and destroys `darwin_var` at the 16 GiB offset. Always write the APFS system image from offset 0 via TWRP so data beyond 16 GiB remains untouched.

---

## 1. Temporary Boot Testing (Recommended, Zero Risk)

Reboot the phone into Android Fastboot mode and run:

```bash
fastboot devices
fastboot boot boot-lmi-ios26-gpu-670-async-pac-jit.img
```

- Boots directly from RAM without touching the `boot` partition.
- Always keep a known-good backup `boot.img` and test every new kernel build with `fastboot boot` first.

## 2. Permanent `boot` Partition Flash

Once verified stable:

```bash
fastboot flash boot boot-lmi-ios26-gpu-670-async-pac-jit.img
fastboot reboot
```

## 3. Writing the iOS 26 APFS System Volume Safely via TWRP

1. Boot TWRP temporarily:
   ```bash
   fastboot boot twrp-lmi.img
   ```
2. Stream the APFS image into offset 0 of `/dev/block/by-name/darwin`:
   ```bash
   adb exec-in "dd of=/dev/block/by-name/darwin bs=4M conv=fsync" < ios26-full-zh.apfs
   ```
   > This writes only the first ~9.88 GiB, leaving `darwin_var` at the 16 GiB offset completely intact.

## 4. Fetching Live Kernel / Wi-Fi / GPU USB Logs (`xnuloader`)

While iOS 26 is running, USB exposes a fastboot debug endpoint with serial `xnuloader`. **Always check `getvar result` before running `oem log`** so you never overwrite a panic/return log:

```bash
# 1. Check loader state first
fastboot -s xnuloader getvar result

# 2. If "result: returned ...", fetch directly without oem log:
fastboot -s xnuloader get_staged live.log

# 3. If "result: idle" (normal live boot), snapshot then fetch:
fastboot -s xnuloader oem log
fastboot -s xnuloader get_staged live.log
```

## 5. QCA6390 Wi-Fi Healthy Boot Checkpoints

In `live.log`, look for these milestones confirming full hardware + `wifid` bring-up:
- `LMI RPMH: all 7 QCA6390/PCIe0 rails powered on`
- `LMI PCIe: endpoint PCI ID = 0x110117cb`
- `LMI SMMU: stream 0x1c01 active`
- `LMI Wi-Fi: MHI Mission+IPCR errno=0`
- `LMI Wi-Fi: post-cal firmware restart returned 0`
- `lx: 268 ms after its start the driver IS UP ... "unified ready"`
- `LMI Wi-Fi: station ready for iOS 26 Wi-Fi`
- `RedwoodWLAN: IODeviceTree:/wlan attached=1`
- `EXECDBG: loading /usr/sbin/wifid`
