# Redmi K30 Pro (`lmi` / SM8250) — iOS 26.6.2 (`23G90`) Port Sources & Driver Patches

[中文](README.md) | **English**

> Kernel drivers, performance patches, QCA6390 Wi-Fi port, and build scripts for running **iOS 26.6.2 (`23G90`)** on **Redmi K30 Pro / Zoom Edition (`lmi` / `lmipro`, Snapdragon 865 SM8250 / Kona, Adreno 650, QCA6390 Wi-Fi/BT, ARMv8.2-A without hardware `FEAT_PAuth`)**.
>
> **Compliance Notice**: This repository contains **open-source code, driver porting patches, and build scripts only**. No Apple proprietary system images (IPSW, `system.apfs`, `dyld_shared_cache`), `boot.img`, or Qualcomm/Xiaomi closed-source firmware blobs (`a650_*`, `amss20.bin`, `m3.bin`, `bd_j1gl.elf`, `regdb.bin`) are distributed here. Users must extract them from official firmware and their own device.

### Separate Guides
- **Build Guide**: [docs/BUILD.en.md](docs/BUILD.en.md) | [docs/BUILD.md](docs/BUILD.md)
- **Flashing & Live Debugging Guide**: [docs/FLASH.en.md](docs/FLASH.en.md) | [docs/FLASH.md](docs/FLASH.md)

---

## 1. Real-Device Status & Latest Progress (2026-12-21)

| Subsystem | Status | Verified On-Device Details |
| --- | --- | --- |
| **Battery & Power Management (PM8150B + `powerd`)** | ✅ Verified on Device (Latest) | **Status bar battery percentage, charging bolt, and Settings → Battery work live.** Ported K30 Pro PM8150B FG-Gen4 + SMB5 SPMI telemetry (`0x240`/`0x241`/`0x210`/`0x213`, enabled by default, `kern.lmi.battery_*` sysctls) and upgraded `LMIPowerSource` (`IOPMPowerSource`) with full iOS 26 properties (`FullyCharged`, `InstantAmperage`, `Temperature`, `DesignCapacity=4700`, `AdapterDetails`) for native `powerd`. |
| **Rear Flashlight (PM8150L + Control Center / Lock Screen)** | ✅ Verified on Device (Latest) | **Control Center and Lock Screen flashlight toggle & brightness levels physically drive the rear LED.** Implemented PM8150L 3-channel QPNP Flash LED driver over SM8250 SPMI Arbiter v5 (`ppid=0x5d3 ch=97 subtype=0x04`, allowlisted read-back-verified writes, 45 °C thermal guard, timeout & panic quiesce), published `IODeviceTree:/product/camera flash=1`, `/dev/lmi-torch`, and `kern.lmi.torch`, plus `arm64e` `liblmi-torch.dylib` injected into `SpringBoard` to bridge `AVFlashlight`. |
| **Wi-Fi (QCA6390 + `ath11k`)** | ✅ Verified on Device | **Wi-Fi toggle in Settings turns on, scans nearby networks, and connects.** Full bring-up verified: 7 RPMh rails (APSS DRV2), PCIe0 + Kona QMP PHY enumeration (`0x17cb:0x1101`), Apps SMMU Stream `0x1c01`, MHI SBL/AMSS firmware load, cold-boot calibration (`mode 7`) + firmware restart, Mission Mode (`mode 0`), IPCR/QRTR flow control (`RESUME_TX=7` + immediate deferred dispatch), `ath11k` (`qca6390 hw2.0`, `unified ready`, CN 2.4/5 GHz 13 channels each, NAPI 64-frame single-budget anti-freeze fix, `m3.bin` size tolerance), `en0`, `RedwoodWLAN` + `IODeviceTree:/wlan` node, and native `/usr/sbin/wifid`. |
| **GPU Acceleration & PAC JIT Optimization** | ✅ Verified on Device | Adreno 650 hardware compositing; `osfmk/arm64/sleh.c` extends single-instruction atomic PAC JIT to `dyld_shared_cache` and ad-hoc GPU libraries `libannibalemetal.dylib` (699 insns) & `libannibaleair.dylib` (21,884 insns) with concurrent stale-I-cache retry; 6-instruction FNV-1a hash hot-patch in `libannibaleair.dylib` (`_buffer_texture_upload` & `_mirror_read`, 8B → 128B stride, 1-cycle shift-add) cuts `backboardd refresh` from `284 ms` down to `0.13–2.9 ms` for smooth UI and app-launch animations. |
| **CPU Core Pinning & Tri-Cluster EPSS Scaling** | ✅ Verified on Device | SM8250 tri-cluster EPSS frequency scaling (4× 1.80 GHz LITTLE / 3× 2.42 GHz Big / 1× 2.84 GHz Prime) + `star_steer_to_a77()` in `star_platform_stubs.c` pinning `backboardd` to Prime/Big cores (CPU 7 / 5) and `SpringBoard` to Big cores (CPU 6 / 4) to prevent slow A55 LITTLE-core scheduling stalls. |
| **Status Bar, Home Indicator & Native Identity** | ✅ Verified on Device | `fbwidth=1125 fbheight=2436` + `artwork-device-subtype=2436` eliminates the top red `rdar:45025538` bar and restores the normal time/status bar and Face ID Home Indicator; `PE_init_platform` patches DeviceTree to native iOS 26 `V57 / V57AP / iPhone18,3` (`chip-id=0x8150`, `board-id=0x08`, `platform-name=t8150`), eliminating the `D22.Default.plist` alert. |
| **Full System Apps, zh-Hans & Wallpapers** | ✅ Verified on Device | Full 9.88 GiB iOS 26.6.2 APFS root volume (259 system apps including merged `staged_system_apps`, Simplified Chinese, `MobileAsset/PreinstalledAssetsV2` wallpapers); depth-7 `LaunchServices-*.csstore` purge fixed; all apps appear and open normally, wallpapers apply cleanly. |
| **Settings → General → About** | ✅ Verified on Device | `apfs_vnops.c` masks `com.apple.cache_delete.public` in `launchd.plist` during APFS page-in, fixing the `deleted` hang so "About" opens instantaneously. |
| **Display Brightness Control** | ✅ Verified on Device | System brightness slider adjusts panel brightness smoothly. |
| **Touch & Hardware Buttons** | ✅ Verified on Device | FT3518 touch, Power, and Volume buttons work reliably. |
| **Bluetooth (QCA6390 BT)** | ⬜ Planned | To be ported from `k30pro-ios-por` and `k60pro-ios26-adaptation`. |
| **Speaker Audio (TFA9874 + ADSP)** | ⬜ Planned | To be ported from `k30pro-ios-por` (SD0 / gpio139 + NORTH/WEST TLMM tiles). |
| **Rear Main Camera (IMX686)** | ⬜ Planned | Planned for a future milestone. |

---

## 2. Driver Origins & Upstream Repositories

| Driver / Module | Local Path | Upstream Repository | Notes |
| --- | --- | --- | --- |
| **iOS 26 XNU Wi-Fi Stack (`en0` / `Apple80211` / `RedwoodWLAN` / `QMI` / `wifi/lx`)** | `kernel/bsd/dev/lmi/wifi/redwood_*.c`<br>`kernel/bsd/sys/redwood_*.h`<br>`kernel/iokit/Kernel/RedwoodWLAN.cpp`<br>`wifi/lx/src/lx_bus.c` | [1527183723/k60pro-ios26-adaptation](https://github.com/1527183723/k60pro-ios26-adaptation) | iOS 26 (`xnu-12377`) `en0` KPI, `SIOCGA80211`/`SIOCSA80211`, `RedwoodWLAN` IOKit service, QMI codec, and `ath11k` wrapper layer; extended with `IODeviceTree:/wlan` to satisfy `com.apple.wifid`'s `_LimitLoadToDeviceTree`. |
| **SM8250 / QCA6390 PCIe0 + MHI + RPMh + SMMU** | `kernel/bsd/dev/lmi/wifi/umi_pcie.c`<br>`kernel/bsd/dev/lmi/wifi/umi_pcie_phy.h`<br>`kernel/bsd/dev/lmi/wifi/umi_mhi.c`<br>`kernel/bsd/dev/lmi/wifi/lmi_wifi_rpmh.c`<br>`kernel/bsd/dev/lmi/wifi/lmi_wifi_smmu.c` | [Liquidation0619/hakios-thyme-mi10s](https://github.com/Liquidation0619/hakios-thyme-mi10s)<br>[oosexgang/hakios-xnu-kernel](https://github.com/oosexgang/hakios-xnu-kernel) | SM8250 APSS DRV2 RPMh voting, Kona QMP PCIe0 PHY init table, BDF-to-SID `0x1c01`, MHI BHI/BHIE transport, Apps SMMU context, and GIC MSI (`0x17a10040`, SPI 768..799). |
| **K30 Pro (`lmi`) Battery, Flashlight & Hardware Fixes** | `kernel/bsd/dev/lmi/lmi_buttons.c`<br>`kernel/bsd/dev/lmi/lmi_torch.c`<br>`kernel/iokit/Kernel/IOPMPowerSource.cpp`<br>`userland/liblmi-torch.m`<br>`kernel/bsd/dev/lmi/wifi/lmi_wifi_*.c` | [lanyueliang12/k30pro-ios-por](https://github.com/lanyueliang12/k30pro-ios-por)<br>[1527183723/k60pro-ios26-adaptation](https://github.com/1527183723/k60pro-ios26-adaptation) | K30 Pro PM8150B FG-Gen4 + SMB5 battery polling, iOS 26 `IOPMPowerSource` properties, PM8150L 3-ch flashlight driver (`0x5d3`) + `SpringBoard` `AVFlashlight` bridge, plus Wi-Fi `m3.bin` tolerance, NAPI 64-frame budget fix, and `lx_irq_runs` yield. |
| **Adreno 650 GPU Low-Level Driver** | `kernel/bsd/dev/lmi/adreno650/`<br>`kernel/bsd/dev/lmi/lmi_gpu_*.c` | [Fsasdddd/lmi-uefi-touch-gpu](https://github.com/Fsasdddd/lmi-uefi-touch-gpu) | SM8250 Adreno 650 init, RSCC DRV0 RPMh voting, GMU/HFI bring-up, and async desktop submission. |
| **Linux `ath11k` Driver** | Fetched by `wifi/build-ath11k-lmi.sh` | [Linux 7.0.14 (`drivers/net/wireless/ath/ath11k`)](https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-7.0.14.tar.xz) | BSD-3-Clause-Clear / ISC; compiled into a single relocatable `ath11k.o` linked into XNU. |
| **FreeBSD LinuxKPI Headers** | Fetched by `wifi/build-ath11k-lmi.sh` | [FreeBSD 15.1-RELEASE (`src.txz`)](https://download.freebsd.org/releases/amd64/15.1-RELEASE/src.txz) | BSD-2-Clause; LinuxKPI headers only. |

---

## 3. Repository Layout

```text
.
├── README.md                          # Chinese Overview
├── README.en.md                       # English Overview
├── docs/
│   ├── BUILD.md / BUILD.en.md         # Bilingual Build Guides (ath11k / kernel / APFS rootfs)
│   └── FLASH.md / FLASH.en.md         # Bilingual Flashing & Live Debug Guides
├── kernel/
│   ├── bsd/dev/lmi/                   # Adreno 650 GPU, touch, buttons, PM8150B battery, PM8150L torch, cpufreq, QCA6390 Wi-Fi
│   ├── bsd/sys/                       # redwood_{lx,net,qmi,qrtr,sta}.h
│   └── iokit/Kernel/                  # RedwoodWLAN.cpp, IOPMPowerSource.cpp (LMIPowerSource + /product/camera flash)
├── userland/
│   └── liblmi-torch.m                 # arm64e SpringBoard AVFlashlight -> /dev/lmi-torch bridge
├── patches/kernel/
│   └── k30pro-ios26-core-fixes.patch  # sleh.c / star_platform_stubs.c / apfs_vnops.c / vfs_syscalls.c / annibale_input.c / kern_exec.c
├── wifi/
│   ├── build-ath11k-lmi.sh            # Builds QCA6390 ath11k.o
│   └── lx/src/lx_bus.c                # QCA6390 PCIe (wifi_umi=1) + NAPI 64-frame budget + cold-boot fwreset
└── scripts/
    ├── build_boot_img.py              # Incremental kernel compile, kalloc backfill, boot.img repack & static verification
    └── build_full_ios26_apfs.py       # Full iOS 26 APFS root volume builder
```
