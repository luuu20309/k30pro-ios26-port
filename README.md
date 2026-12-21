# Redmi K30 Pro (`lmi` / SM8250) — iOS 26.6.2 (`23G90`) 移植源码与驱动补丁集 / Port Sources & Driver Patches

[中文说明](#中文说明) | [English](#english) | [构建指南 / Build Guide](docs/BUILD.md) | [刷入指南 / Flash Guide](docs/FLASH.md)

---

## 中文说明

> 在 **Redmi K30 Pro / 变焦版（`lmi` / `lmipro`，骁龙 865 SM8250 / Kona，Adreno 650，QCA6390 Wi-Fi/BT，ARMv8.2-A 无硬件 `FEAT_PAuth`）** 上移植运行 **iOS 26.6.2 (`23G90`)** 的内核驱动、性能优化补丁、Wi-Fi 移植代码与构建脚本。
>
> **合规声明**：本仓库**仅包含开源代码、驱动移植补丁与构建脚本**，不包含任何 Apple 闭源系统镜像（IPSW、`system.apfs`、`dyld_shared_cache`）、`boot.img` 或高通/小米闭源固件（`a650_*`、`amss20.bin`、`m3.bin`、`bd_j1gl.elf`、`regdb.bin`）。使用者需从官方固件及本人设备自行提取。

### 独立文档指南
- **构建指南**：[docs/BUILD.md](docs/BUILD.md)（中文） / [docs/BUILD.en.md](docs/BUILD.en.md)（English）
- **刷入与实机调试指南**：[docs/FLASH.md](docs/FLASH.md)（中文） / [docs/FLASH.en.md](docs/FLASH.en.md)（English）

### 一、实机状态与最新进度（2026-12-21）

| 模块 | 当前状态 | 实机验证详情 |
| --- | --- | --- |
| **电量显示与电源管理（PM8150B + `powerd`）** | ✅ 已完成并实机验证（最新进度） | **状态栏实时电量百分比、充电闪电图标与「设置 → 电池」已正常工作**。移植 K30 Pro PM8150B FG-Gen4 + SMB5 SPMI 电量/电压/电流/温度/USB 插入轮询（`0x240`/`0x241`/`0x210`/`0x213`，默认开启，导出 `kern.lmi.battery_*`），补全 iOS 26 `LMIPowerSource` (`IOPMPowerSource`) 全套属性（`FullyCharged`、`InstantAmperage`、`Temperature`、`DesignCapacity=4700`、`AdapterDetails`）供 `powerd` 原生消费 |
| **背面手电筒（PM8150L + 控制中心/锁屏开关）** | ✅ 已完成并实机验证（最新进度） | **控制中心与锁屏手电筒开关及亮度调档已可真实点亮/熄灭背面闪光灯**。实现 SM8250 SPMI Arbiter v5 下的 PM8150L 3 通道 QPNP Flash LED 驱动（`ppid=0x5d3 ch=97 subtype=0x04`，带寄存器白名单、写后回读校验、45 °C 电池温控、超时保护与关机自动熄灭），发布 `IODeviceTree:/product/camera flash=1`、`/dev/lmi-torch` 与 `kern.lmi.torch`，并通过 `arm64e` 桥接库 `liblmi-torch.dylib` 注入 `SpringBoard` 接管 `AVFlashlight` |
| **Wi-Fi（QCA6390 + `ath11k`）** | ✅ 已完成并实机验证 | **设置中 Wi-Fi 开关已可正常打开、搜索周围网络并连接**。完整打通 7 路 RPMh 供电轨、PCIe0 + Kona QMP PHY 枚举（`0x17cb:0x1101`）、Apps SMMU Stream `0x1c01`、MHI SBL/AMSS 固件加载、冷启动校准 (`mode 7`) + 固件重启、Mission Mode (`mode 0`)、IPCR/QRTR 流控（`RESUME_TX=7` + 延迟队列即时派发）、`ath11k` (`qca6390 hw2.0`, `unified ready`, CN 2.4G/5G 双频各 13 信道，含 NAPI 单轮 64 帧防卡死补丁与 `m3.bin` 长度容错）、`en0` 网卡、`RedwoodWLAN` + `IODeviceTree:/wlan` 节点挂载及原生 `/usr/sbin/wifid` 启动 |
| **GPU 硬件加速与 PAC JIT 深度优化** | ✅ 已完成并实机验证 | Adreno 650 硬件合成；`osfmk/arm64/sleh.c` 扩展原子单指令 PAC JIT 至 `dyld_shared_cache` 及 ad-hoc 驱动镜像 `libannibalemetal.dylib`（699 条）与 `libannibaleair.dylib`（21,884 条）并修复多核陈旧 I-Cache 竞态；在镜像注册时对 `libannibaleair.dylib` 的 `_buffer_texture_upload` 与 `_mirror_read` 实施 6 指令 FNV-1a 哈希热补丁（步长 8B → 128B，乘法改单周期移位加），将 `backboardd refresh` 从 `284 ms` 压低至 `0.13–2.9 ms`，桌面滑动与启动应用动画流畅 |
| **CPU 核心调度与三集群 EPSS 调频优化** | ✅ 已完成并实机验证 | 启用 SM8250 三集群 EPSS 调频（4 小核 1.80 GHz / 3 大核 2.42 GHz / 1 超大核 2.84 GHz），并在 `star_platform_stubs.c` 中实现 `star_steer_to_a77()` 将 `backboardd` 绑定至 Prime/Big 核心（CPU 7 / 5）、`SpringBoard` 绑定至 Big 核心（CPU 6 / 4），避免 UI 关键线程落入慢速 A55 小核 |
| **状态栏、Face ID 小白条与机型标识恢复** | ✅ 已完成并实机验证 | 帧缓冲设为 `fbwidth=1125 fbheight=2436` 搭配 `artwork-device-subtype=2436`，彻底消除屏幕顶部 `rdar:45025538` 红色警示条，恢复正常时间/状态栏与底部 Face ID 小白条手势；`PE_init_platform` 将 DeviceTree 修正为原生 iOS 26 机型 `V57 / V57AP / iPhone18,3`（`chip-id=0x8150`、`board-id=0x08`、`platform-name=t8150`），消除 `D22.Default.plist` 弹窗 |
| **完整系统应用、简体中文与壁纸** | ✅ 已完成并实机验证 | 9.88 GiB 完整 iOS 26.6.2 APFS 系统卷（合并全部 259 个系统应用、简体中文、`MobileAsset/PreinstalledAssetsV2` 壁纸资源），修复深度 7 的 `LaunchServices-*.csstore` 缓存清理，应用图标正常显示并可打开，壁纸可正常设置生效 |
| **设置 → 通用 → 关于本机** | ✅ 已完成并实机验证 | `apfs_vnops.c` 按页加载阶段屏蔽 `launchd.plist` 中 `com.apple.cache_delete.public`，彻底解决点击「关于本机」卡死无响应的问题，现可秒开 |
| **屏幕亮度调节** | ✅ 已完成并实机验证 | 系统亮度滑块可正常调节面板亮度 |
| **触控与实体按键** | ✅ 已完成并实机验证 | FT3518 触控、电源键与音量键均正常工作 |
| **蓝牙（QCA6390 BT）** | ⬜ 未开始 | 计划参考 `k30pro-ios-por` 与 `k60pro-ios26-adaptation` 移植 |
| **外放音频（TFA9874 + ADSP）** | ⬜ 未开始 | 计划参考 `k30pro-ios-por` 移植（SD0 / gpio139 + NORTH/WEST tile 分离） |
| **后置主摄相机（IMX686）** | ⬜ 未开始 | 计划后续移植 |

### 二、驱动来源与上游参考仓库清单

| 驱动 / 模块 | 本地路径 | 上游参考仓库地址 | 说明 |
| --- | --- | --- | --- |
| **iOS 26 XNU Wi-Fi 网络栈 (`en0` / `Apple80211` / `RedwoodWLAN` / `QMI` / `wifi/lx`)** | `kernel/bsd/dev/lmi/wifi/redwood_*.c`<br>`kernel/bsd/sys/redwood_*.h`<br>`kernel/iokit/Kernel/RedwoodWLAN.cpp`<br>`wifi/lx/src/lx_bus.c` | [1527183723/k60pro-ios26-adaptation](https://github.com/1527183723/k60pro-ios26-adaptation) | iOS 26 (`xnu-12377`) 侧 `en0` 网卡 KPI、`SIOCGA80211`/`SIOCSA80211`、`RedwoodWLAN` IOKit 暴露、QMI 编解码及 `ath11k` 编译层；新增 `IODeviceTree:/wlan` 节点以满足 `com.apple.wifid` 的 `_LimitLoadToDeviceTree` 检查 |
| **SM8250 / QCA6390 PCIe0 + MHI + RPMh + SMMU 驱动栈** | `kernel/bsd/dev/lmi/wifi/umi_pcie.c`<br>`kernel/bsd/dev/lmi/wifi/umi_pcie_phy.h`<br>`kernel/bsd/dev/lmi/wifi/umi_mhi.c`<br>`kernel/bsd/dev/lmi/wifi/lmi_wifi_rpmh.c`<br>`kernel/bsd/dev/lmi/wifi/lmi_wifi_smmu.c` | [Liquidation0619/hakios-thyme-mi10s](https://github.com/Liquidation0619/hakios-thyme-mi10s)<br>[oosexgang/hakios-xnu-kernel](https://github.com/oosexgang/hakios-xnu-kernel) | SM8250 APSS DRV2 RPMh 供电、Kona QMP PCIe0 PHY 初始化表、QCA6390 BDF-to-SID `0x1c01`、MHI BHI/BHIE 固件传输、Apps SMMU 上下文与 GIC MSI (`0x17a10040`, SPI 768..799) |
| **K30 Pro (`lmi`) iOS 16 硬件适配、电量与手电筒参考** | `kernel/bsd/dev/lmi/lmi_buttons.c`<br>`kernel/bsd/dev/lmi/lmi_torch.c`<br>`kernel/iokit/Kernel/IOPMPowerSource.cpp`<br>`userland/liblmi-torch.m`<br>`kernel/bsd/dev/lmi/wifi/lmi_wifi_*.c` | [lanyueliang12/k30pro-ios-por](https://github.com/lanyueliang12/k30pro-ios-por)<br>[1527183723/k60pro-ios26-adaptation](https://github.com/1527183723/k60pro-ios26-adaptation) | K30 Pro PM8150B FG-Gen4 + SMB5 电量轮询、iOS 26 `IOPMPowerSource` 属性适配、PM8150L 3 通道手电筒驱动（`0x5d3`）与 `SpringBoard` `AVFlashlight` 桥接，以及 Wi-Fi `m3.bin` 长度容错、NAPI 64 帧防卡死与 `lx_irq_runs` 调度让出 |
| **Adreno 650 GPU 底层驱动（GMU / RPMh / ZAP / Ring）** | `kernel/bsd/dev/lmi/adreno650/`<br>`kernel/bsd/dev/lmi/lmi_gpu_*.c` | [Fsasdddd/lmi-uefi-touch-gpu](https://github.com/Fsasdddd/lmi-uefi-touch-gpu) | SM8250 Adreno 650 硬件初始化、RSCC DRV0 RPMh 投票、GMU/HFI 启动与桌面异步提交管线 |
| **Linux `ath11k` 无线驱动本体** | 通过 `wifi/build-ath11k-lmi.sh` 拉取 | [Linux 7.0.14 (`drivers/net/wireless/ath/ath11k`)](https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-7.0.14.tar.xz) | BSD-3-Clause-Clear / ISC 协议，`build-ath11k-lmi.sh` 结合 `wifi/lx` 编译为 `ath11k.o` 静态链入 XNU |
| **FreeBSD LinuxKPI 头文件** | 通过 `wifi/build-ath11k-lmi.sh` 拉取 | [FreeBSD 15.1-RELEASE (`src.txz`)](https://download.freebsd.org/releases/amd64/15.1-RELEASE/src.txz) | BSD-2-Clause 协议，仅用于编译 `ath11k` 所需的 LinuxKPI 头文件 |

---

## English

> Kernel drivers, performance patches, QCA6390 Wi-Fi port, and build scripts for running **iOS 26.6.2 (`23G90`)** on **Redmi K30 Pro / Zoom Edition (`lmi` / `lmipro`, Snapdragon 865 SM8250 / Kona, Adreno 650, QCA6390 Wi-Fi/BT, ARMv8.2-A without hardware `FEAT_PAuth`)**.
>
> **Compliance Notice**: This repository contains **open-source code, driver porting patches, and build scripts only**. No Apple proprietary system images (IPSW, `system.apfs`, `dyld_shared_cache`), `boot.img`, or Qualcomm/Xiaomi closed-source firmware blobs (`a650_*`, `amss20.bin`, `m3.bin`, `bd_j1gl.elf`, `regdb.bin`) are distributed here. Users must extract them from official firmware and their own device.

### Separate Guides
- **Build Guide**: [docs/BUILD.en.md](docs/BUILD.en.md) (English) / [docs/BUILD.md](docs/BUILD.md) (中文)
- **Flashing & Live Debugging Guide**: [docs/FLASH.en.md](docs/FLASH.en.md) (English) / [docs/FLASH.md](docs/FLASH.md) (中文)

### 1. Real-Device Status & Latest Progress (2026-12-21)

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

### 2. Driver Origins & Upstream Repositories

| Driver / Module | Local Path | Upstream Repository | Notes |
| --- | --- | --- | --- |
| **iOS 26 XNU Wi-Fi Stack (`en0` / `Apple80211` / `RedwoodWLAN` / `QMI` / `wifi/lx`)** | `kernel/bsd/dev/lmi/wifi/redwood_*.c`<br>`kernel/bsd/sys/redwood_*.h`<br>`kernel/iokit/Kernel/RedwoodWLAN.cpp`<br>`wifi/lx/src/lx_bus.c` | [1527183723/k60pro-ios26-adaptation](https://github.com/1527183723/k60pro-ios26-adaptation) | iOS 26 (`xnu-12377`) `en0` KPI, `SIOCGA80211`/`SIOCSA80211`, `RedwoodWLAN` IOKit service, QMI codec, and `ath11k` wrapper layer; extended with `IODeviceTree:/wlan` to satisfy `com.apple.wifid`'s `_LimitLoadToDeviceTree`. |
| **SM8250 / QCA6390 PCIe0 + MHI + RPMh + SMMU** | `kernel/bsd/dev/lmi/wifi/umi_pcie.c`<br>`kernel/bsd/dev/lmi/wifi/umi_pcie_phy.h`<br>`kernel/bsd/dev/lmi/wifi/umi_mhi.c`<br>`kernel/bsd/dev/lmi/wifi/lmi_wifi_rpmh.c`<br>`kernel/bsd/dev/lmi/wifi/lmi_wifi_smmu.c` | [Liquidation0619/hakios-thyme-mi10s](https://github.com/Liquidation0619/hakios-thyme-mi10s)<br>[oosexgang/hakios-xnu-kernel](https://github.com/oosexgang/hakios-xnu-kernel) | SM8250 APSS DRV2 RPMh voting, Kona QMP PCIe0 PHY init table, BDF-to-SID `0x1c01`, MHI BHI/BHIE transport, Apps SMMU context, and GIC MSI (`0x17a10040`, SPI 768..799). |
| **K30 Pro (`lmi`) Battery, Flashlight & Hardware Fixes** | `kernel/bsd/dev/lmi/lmi_buttons.c`<br>`kernel/bsd/dev/lmi/lmi_torch.c`<br>`kernel/iokit/Kernel/IOPMPowerSource.cpp`<br>`userland/liblmi-torch.m`<br>`kernel/bsd/dev/lmi/wifi/lmi_wifi_*.c` | [lanyueliang12/k30pro-ios-por](https://github.com/lanyueliang12/k30pro-ios-por)<br>[1527183723/k60pro-ios26-adaptation](https://github.com/1527183723/k60pro-ios26-adaptation) | K30 Pro PM8150B FG-Gen4 + SMB5 battery polling, iOS 26 `IOPMPowerSource` properties, PM8150L 3-ch flashlight driver (`0x5d3`) + `SpringBoard` `AVFlashlight` bridge, plus Wi-Fi `m3.bin` tolerance, NAPI 64-frame budget fix, and `lx_irq_runs` yield. |
| **Adreno 650 GPU Low-Level Driver** | `kernel/bsd/dev/lmi/adreno650/`<br>`kernel/bsd/dev/lmi/lmi_gpu_*.c` | [Fsasdddd/lmi-uefi-touch-gpu](https://github.com/Fsasdddd/lmi-uefi-touch-gpu) | SM8250 Adreno 650 init, RSCC DRV0 RPMh voting, GMU/HFI bring-up, and async desktop submission. |
| **Linux `ath11k` Driver** | Fetched by `wifi/build-ath11k-lmi.sh` | [Linux 7.0.14 (`drivers/net/wireless/ath/ath11k`)](https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-7.0.14.tar.xz) | BSD-3-Clause-Clear / ISC; compiled into a single relocatable `ath11k.o` linked into XNU. |
| **FreeBSD LinuxKPI Headers** | Fetched by `wifi/build-ath11k-lmi.sh` | [FreeBSD 15.1-RELEASE (`src.txz`)](https://download.freebsd.org/releases/amd64/15.1-RELEASE/src.txz) | BSD-2-Clause; LinuxKPI headers only. |

---

## 目录结构 / Repository Layout

```text
.
├── README.md                          # 中英双语主页 / Bilingual Overview
├── README.en.md                       # English Standalone README
├── docs/
│   ├── BUILD.md / BUILD.en.md         # 中英双语构建指南 / Bilingual Build Guides
│   └── FLASH.md / FLASH.en.md         # 中英双语刷入与调试指南 / Bilingual Flash & Debug Guides
├── kernel/
│   ├── bsd/dev/lmi/                   # Adreno 650 GPU, touch, buttons, PM8150B battery, PM8150L torch, cpufreq, QCA6390 Wi-Fi
│   ├── bsd/sys/                       # redwood_{lx,net,qmi,qrtr,sta}.h
│   └── iokit/Kernel/                  # RedwoodWLAN.cpp, IOPMPowerSource.cpp (LMIPowerSource + /product/camera flash)
├── userland/
│   └── liblmi-torch.m                 # arm64e SpringBoard AVFlashlight -> /dev/lmi-torch bridge
├── patches/kernel/
│   └── k30pro-ios26-core-fixes.patch  # sleh.c / star_platform_stubs.c / apfs_vnops.c / vfs_syscalls.c / annibale_input.c / kern_exec.c
├── wifi/
│   ├── build-ath11k-lmi.sh            # QCA6390 ath11k.o build script
│   └── lx/src/lx_bus.c                # QCA6390 PCIe (wifi_umi=1) + NAPI 64-frame budget + cold-boot fwreset
└── scripts/
    ├── build_boot_img.py              # Incremental kernel compile, kalloc backfill, boot.img repack & static verification
    └── build_full_ios26_apfs.py       # Full iOS 26 APFS root volume builder
```
