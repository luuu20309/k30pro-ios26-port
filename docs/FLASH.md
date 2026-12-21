# 刷入与实机调试指南（Redmi K30 Pro iOS 26.6.2）

**中文** | [English](FLASH.en.md) | [返回首页](../README.md)

---

## ⚠️ 重要分区警告（务必先看）

双系统 `darwin` 分区布局为：
- **`[0 .. 16 GiB)`**：iOS 26 只读 APFS 系统卷（`rootdev=ufs_darwin`）
- **`[16 GiB .. 64 GiB)`**：`/private/var` 持久化数据卷（`darwin_var`）

> **严禁执行 `fastboot flash darwin ...`！** `fastboot` 擦写 `darwin` 分区会直接清空 16 GiB 偏移处的 `darwin_var` 持久化分区。更新系统卷时请务必通过 TWRP 仅写入分区起始 0 偏移（不擦除 16 GiB 之后的数据）。

---

## 1. 临时引导测试 `boot.img`（推荐，零风险）

在手机进入 Android Fastboot 模式后执行：

```bash
fastboot devices
fastboot boot boot-lmi-ios26-gpu-670-async-pac-jit.img
```

- 仅从内存临时引导，重启后自动恢复原 `boot` 分区。
- 强烈建议每次修改内核后先用 `fastboot boot` 验证，并在本地保留一份已验证稳定的 `boot.img` 备份。

## 2. 固化刷入 `boot` 分区（确认稳定后）

```bash
fastboot flash boot boot-lmi-ios26-gpu-670-async-pac-jit.img
fastboot reboot
```

## 3. 通过 TWRP 安全写入 iOS 26 APFS 系统卷

1. 临时引导 TWRP（不覆盖原 Recovery）：
   ```bash
   fastboot boot twrp-lmi.img
   ```
2. 通过 `adb push` 或直接流式写入 `darwin` 分区前 16 GiB 区域（假设 `darwin` 分区路径为 `/dev/block/by-name/darwin`）：
   ```bash
   adb exec-in "dd of=/dev/block/by-name/darwin bs=4M conv=fsync" < ios26-full-zh.apfs
   ```
   > 只覆写前 ~9.88 GiB，16 GiB 偏移之后的 `darwin_var` 保持完好无损。

## 4. 拉取实时内核 / Wi-Fi / GPU USB 日志（`xnuloader`）

进入 iOS 26 后，USB 会以序列号 `xnuloader` 枚举为 fastboot 调试通道。拉取实时日志前**务必先查询 `getvar result`**，防止覆盖 panic 现场日志：

```bash
# 1. 先检查状态
fastboot -s xnuloader getvar result

# 2. 若返回 "result: returned ..."（内核已返回 loader），直接拉取：
fastboot -s xnuloader get_staged live.log

# 3. 若返回 "result: idle"（系统正常运行中），先触发快照再拉取：
fastboot -s xnuloader oem log
fastboot -s xnuloader get_staged live.log
```

## 5. Wi-Fi 关键日志检查点

在 `live.log` 中看到以下关键字即表示 QCA6390 与 iOS 26 `wifid` 全链路正常：
- `LMI RPMH: all 7 QCA6390/PCIe0 rails powered on`
- `LMI PCIe: endpoint PCI ID = 0x110117cb`
- `LMI SMMU: stream 0x1c01 active`
- `LMI Wi-Fi: MHI Mission+IPCR errno=0`
- `LMI Wi-Fi: post-cal firmware restart returned 0`
- `lx: 268 ms after its start the driver IS UP ... "unified ready"`
- `LMI Wi-Fi: station ready for iOS 26 Wi-Fi`
- `RedwoodWLAN: IODeviceTree:/wlan attached=1`
- `EXECDBG: loading /usr/sbin/wifid`
