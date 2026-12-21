# 构建指南（Redmi K30 Pro iOS 26.6.2）

**中文** | [English](BUILD.en.md) | [返回首页](../README.md)

---

## 1. 环境准备（macOS Apple Silicon / Xcode）

- macOS + Xcode 命令行工具（`xcrun clang`、`xcrun nm`、`xcrun strip`）
- Python 3.10+
- XNU 交叉构建依赖（`xnu-deps`，包含 `ld64` 与 SDK）及基于 iOS 26 的 XNU 内核源码树（参考 [1527183723/k60pro-ios26-adaptation](https://github.com/1527183723/k60pro-ios26-adaptation)）

## 2. 准备自提闭源固件（构建前必需）

请从本人的 Redmi K30 Pro Android `/vendor/firmware` 分区提取以下闭源固件，放置于对应目录（本仓库不分发闭源固件）：

- **QCA6390 Wi-Fi 固件** → `firmware/qca6390/`：
  - `amss20.bin`
  - `m3.bin`
  - `bd_j1gl.elf`
  - `regdb.bin`
- **Adreno 650 GPU 固件**（打包至 `ramdisk` 的 `/fw/`）：
  - `a650_gmu.bin`、`a650_sqe.fw`、`a650_zap.mdt`、`a650_zap.b02`

## 3. 合入内核源码与补丁

1. 将本仓库 `kernel/bsd/dev/lmi/`、`kernel/bsd/sys/redwood_*.h` 和 `kernel/iokit/Kernel/RedwoodWLAN.cpp` 复制到 XNU 源码树对应目录。
2. 应用核心优化补丁（GPU PAC JIT、`libannibaleair` 6 指令哈希热补丁、CPU 核心绑定、`cache_delete` 修复等）：
   ```bash
   git apply patches/kernel/k30pro-ios26-core-fixes.patch
   ```
3. 确认 `kernel/bsd/dev/lmi/wifi/lmi_wifi_fw.S` 中 `.incbin` 指向你本地提取的 `firmware/qca6390/` 路径。

## 4. 编译 QCA6390 专用 `ath11k.o`

1. 从 [1527183723/k60pro-ios26-adaptation](https://github.com/1527183723/k60pro-ios26-adaptation) 获取基础 `wifi/lx/` 目录，并用本仓库的 `wifi/lx/src/lx_bus.c` 覆盖。
2. 按你的本地路径调整 `wifi/build-ath11k-lmi.sh` 顶部的 `B` / `XNU_SRC` / `LD` 变量并运行：
   ```bash
   chmod +x wifi/build-ath11k-lmi.sh
   ./wifi/build-ath11k-lmi.sh
   ```
3. 脚本会自动拉取并校验 Linux 7.0.14 `ath11k` 与 FreeBSD 15.1 LinuxKPI 头文件，输出静态可重定位目标文件 `out/ath11k.o`（约 704 KB，内置 64 MB DMA 池、QCA6390 PCIe 窗口、NAPI 64 帧预算与冷启动校准重启）。

## 5. 编译内核并打包 `boot.img`

运行 `scripts/build_boot_img.py`（根据本地目录调整脚本顶部路径）：
```bash
python3 scripts/build_boot_img.py
```

脚本会自动完成：
1. 增量编译核心内核对象、QCA6390 Wi-Fi 全部 `.c`/`.S` 对象、`RedwoodWLAN.cpp`，并与 `ath11k.o` 链接；
2. 注入 `PE_init_platform` 的 `V57 / V57AP / iPhone18,3` 机型标识补丁与 `fbwidth=1125 fbheight=2436` + `lmi_wifi=1` 启动参数；
3. 自动运行 `stage8-kalloc-backfill.py` 回填 `__DATA` / `__DATA_CONST` 节区常量并二次链接校验；
4. 校验 EFI、DTB、ramdisk、Mach-O 入口、关键符号和 Boot ID，输出最终 `boot.img`。

## 6. 构建完整 iOS 26 APFS 系统镜像（可选）

若需从官方 iOS 26.6.2 (`23G90`) IPSW 构建包含全部系统应用、简体中文和壁纸资源的 9.88 GiB APFS 系统卷：
1. 在 macOS 上只读挂载 `os.dmg` 与 `systemos.dmg`；
2. 运行：
   ```bash
   python3 scripts/build_full_ios26_apfs.py
   ```
   输出镜像体积约 `9.88 GiB`（小于 `darwin` 分区前 16 GiB 系统卷上限）。
