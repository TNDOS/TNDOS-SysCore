# NVMe 接口抽象 —— 设计（2026-12）

## 为什么现在必须做

```
nvme.c 现在 40 KB，一个文件里塞了四件事：
  · PCI 探测 + MMIO 映射
  · 管理队列（Identify、Create IO Queues）
  · IO 队列（提交 / 轮询完成）
  · 把 namespace 变成一个块设备

后果（都已经踩过）：
  · 只认 nsid 1        -> 虚拟机的第二块盘看不见
  · 全局 ctx          -> 两块盘串数据
  · 一块控制器一块盘   -> 多 namespace 时不知道谁是谁

而且**阵列那种情况没有位置可插**：RAID 卷不是我们的 namespace，
它是一个「已经替你合好的扇区区间」。
```

## 三层

```
传输层  NVME_CTRL       MMIO 基址、CAP/VS、管理队列、IO 队列、doorbell
        AHCI_PORT       端口、命令表、FIS、PRDT

设备层  NVME_NS         nsid -> (ctrl, nsid, 容量)
        RAID_VOL        卷 -> (底层 ctrl 列表, lba 映射, 容量)
        PART            分区 -> (父设备, 偏移, 容量)

接口层  TND_STORAGE     只有 Read/Write/Sectors/Recover
                        内核的 blk 层只认它
```

**判据**：**接口层之下可以有任意实现，接口层之上不许出现「nvme」这个词** ✓

## 迁移步骤（每次只动一步，每步都能跑）

```
1  加 include/tnd_storage.h（已加）—— 只有类型，不改任何代码
2  内核加 tnd_storage_register()，内部转成 blk_register
   （驱动暂时不改，两条路并存）
3  nvme.c 拆出 nvme_ctrl_*（传输）与 nvme_ns_*（设备）
   namespace 枚举逻辑保持不动，只换调用点
4  nvme.c 改用 tnd_storage_register，删掉自己的 blk_register 调用
5  ahci.c 同样改（它是单盘，最简单，用来验证接口是否够用）
6  加 raid 后端：先用「固件已经呈现的卷」写一个假后端（只读也认），
   验证「非 NVMe 路径也能挂上」这件事本身
```

## 接口的几条硬约束（写进头文件了）

```
① 读写第一个参数是 Ctx —— 不许有全局「当前设备」
② 错误码与 blk 层同一套（-1..-7），不另立门户
③ Sectors = 0 表示「不知道」；此时 blk 层不做越界检查
④ SectorSize 只接受 512；别的值直接拒绝，不猜
⑤ Recover 可选：返回 0 表示「复位过了，可以重试一次」
```

## 还没定的（等外援或等真机）

```
· 队列深度：现在一命令一轮询，NCQ / 多队列以后再说
· 中断：暂时没有，全靠轮询（简单、可预测）
· 阵列：Intel RST 的卷在 UEFI 下常常直接以块设备出现，
  我们可能只需要「透传一层」，但要看机器
```