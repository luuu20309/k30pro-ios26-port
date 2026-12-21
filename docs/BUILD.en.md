# Build Guide (Redmi K30 Pro iOS 26.6.2)

[中文](BUILD.md) | **English** | [Back to README](../README.en.md)

---

## 1. Prerequisites (macOS Apple Silicon + Xcode)

- macOS with Xcode Command Line Tools (`xcrun clang`, `xcrun nm`, `xcrun strip`)
- Python 3.10+
- XNU cross-build dependencies (`xnu-deps` with `ld64` & SDK) and an iOS 26 XNU kernel tree (see [1527183723/k60pro-ios26-adaptation](https://github.com/1527183723/k60pro-ios26-adaptation))

## 2. Extract Proprietary Firmware (Required Before Building)

Extract the following closed-source firmware blobs from your own Redmi K30 Pro Android `/vendor/firmware` partition (not distributed in this repo):

- **QCA6390 Wi-Fi firmware** → `firmware/qca6390/`:
  - `amss20.bin`
  - `m3.bin`
  - `bd_j1gl.elf`
  - `regdb.bin`
- **Adreno 650 GPU firmware** (staged under `/fw/` in the ramdisk):
  - `a650_gmu.bin`, `a650_sqe.fw`, `a650_zap.mdt`, `a650_zap.b02`

## 3. Apply Kernel Drivers & Core Patches

1. Copy `kernel/bsd/dev/lmi/`, `kernel/bsd/sys/redwood_*.h`, and `kernel/iokit/Kernel/RedwoodWLAN.cpp` into the corresponding paths of your XNU tree.
2. Apply the core K30 Pro iOS 26 patchset (GPU PAC JIT, `libannibaleair` 6-insn hash hot-patch, CPU core pinning, `cache_delete` About fix, etc.):
   ```bash
   git apply patches/kernel/k30pro-ios26-core-fixes.patch
   ```
3. Ensure `.incbin` paths in `kernel/bsd/dev/lmi/wifi/lmi_wifi_fw.S` point to your local `firmware/qca6390/` directory.

## 4. Build QCA6390 `ath11k.o`

1. Obtain the base `wifi/lx/` tree from [1527183723/k60pro-ios26-adaptation](https://github.com/1527183723/k60pro-ios26-adaptation) and replace `wifi/lx/src/lx_bus.c` with the patched version from this repo.
2. Adjust `B`, `XNU_SRC`, and `LD` at the top of `wifi/build-ath11k-lmi.sh`, then run:
   ```bash
   chmod +x wifi/build-ath11k-lmi.sh
   ./wifi/build-ath11k-lmi.sh
   ```
3. The script fetches and SHA256-verifies Linux 7.0.14 `ath11k` + FreeBSD 15.1 LinuxKPI headers, and produces `out/ath11k.o` (~704 KB, built with 64 MB DMA pool, QCA6390 PCIe windowing, NAPI 64-frame budget, and cold-boot calibration restart).

## 5. Compile Kernel & Repack `boot.img`

Update the local paths at the top of `scripts/build_boot_img.py` and run:
```bash
python3 scripts/build_boot_img.py
```

The script automatically:
1. Incrementally compiles modified kernel objects, all QCA6390 Wi-Fi `.c`/`.S` files, `RedwoodWLAN.cpp`, and links `ath11k.o`.
2. Injects `V57 / V57AP / iPhone18,3` identity patching in `PE_init_platform` along with `fbwidth=1125 fbheight=2436` and `lmi_wifi=1` boot-args.
3. Backfills `kalloc` section constants (`stage8-kalloc-backfill.py`) and re-links to verify exact match.
4. Statically verifies EFI, DTB, ramdisk, Mach-O entry, required symbols, and Boot ID before writing `boot.img`.

## 6. Build Full iOS 26 APFS Root Volume (Optional)

To build the 9.88 GiB APFS root image containing all 259 system apps, Simplified Chinese localization, and `PreinstalledAssetsV2` wallpapers from an official iOS 26.6.2 (`23G90`) IPSW:
1. Mount `os.dmg` and `systemos.dmg` read-only on macOS.
2. Run:
   ```bash
   python3 scripts/build_full_ios26_apfs.py
   ```
   The resulting APFS image is ~9.88 GiB (fitting cleanly within the first 16 GiB system window of the `darwin` partition).
