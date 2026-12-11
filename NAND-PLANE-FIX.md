# 2-plane SPI-NAND 平面选择位修复（BootWeb v3.2）

## 芯片

MT29F2G01ABAGDWB（Micron，SLC 2Gb）
- page 2176 B = 2048 + 128 OOB，block = 64 pages（128 KiB + 8 KiB）
- **2 planes × 1024 blocks/plane**（共 2048 块），片内 cache 因此是 4352 B
  （2 × 2176）

## 症状

- BootWeb 烧写时奇数块（block 45/47/49/51…）全部 “write/verify failed (st=0x00)”，
  被当成坏块跳过；只有偶数块能写进去。
- Linux 侧回读：BootWeb 写偶数块的数据在，奇数块仍是 `FF` ⇒ **写入根本没落地**。
- 用 BootWeb 读奇数块的已有页，读回的是**上一页的陈旧内容**（0x13 似乎被忽略）。
- `ctl mode bootweb`（状态写在第 51 块，奇数）BootWeb 读不到，单次引导失效。
- 同一颗芯片在 Linux 下 ubinfo/读写一切正常。

## 根因

行地址本身没错：`row = block*64 + page` 展开就是
`((block>>1)<<7) | ((block&1)<<6) | page`，即块号 bit0 正好落在 **RA6**，
和数据手册“RA6 选择 plane”一致（所以“把块号拆成平面内块号再 <<6”的改法是错的，
应 <<7，结果与现状等价）。

真正缺的是**列地址里的 plane select 位**：片内 4352 B cache 的第二平面位于
**列地址 bit12（0x1000）**。原驱动三处都没加这个偏移：

| 操作 | 原列地址 | 应为 |
| --- | --- | --- |
| PAGE READ 后的 READ FROM CACHE (0x03) | 0 | `block&1 ? 0x1000 : 0` |
| PROGRAM LOAD (0x02) | 0 | `block&1 ? 0x1000 : 0` |
| 坏块标记 OOB 读取 (0x03 @ 2048) | 2048 | `+0x1000` |

所以奇数块：0x13 把 page 载入 cache 上半区，0x03 却从下半区读 → 读到上一页；
0x02 把数据写进下半区，0x10 却用上半区内容编程 → 实际写入 `FF`（擦除态）。

（同类机制在 Linux 里叫 `SPINAND_HAS_PROG_PLANE_SELECT_BIT` /
`SPINAND_HAS_READ_PLANE_SELECT_BIT`，Macronix/Winbond 的 2-plane 器件都是
“plane select 位插进列地址”。）

## 修复

`bootweb/hw.h`：

```c
#define NAND_PLANE_COL(block)	(((block) & 1U) ? 0x1000U : 0x0U)
```

`bootweb/hw.c` 三处改用 `NAND_PLANE_COL(block)`：`nand_read_page_ex`、
`nand_write_page`、`nand_block_is_bad`。

## 验证

1. 自检（BootWeb 内）：块 48（偶）写 0x3C、块 49（奇）写 0xE7，回读
   `PASS bad=0`；真实奇数块 437 的 EC 头读出 `55 42 49 23`（`UBI#`）。
2. Linux 独立回读 `/dev/mtd6`：blk48 pg2 = `3c…`，**blk49 pg2 = `e7…`**（奇数块写入已落地）。
3. 端到端：`POST /api/rebuild_ubi` → `POST /api/flash`（factory-ubi，
   10,878,976 B）返回“固件写入并校验完成”；重启进 OpenWrt 6.18.64：
   `Total amount of logical eraseblocks: 1612`、`Count of bad physical eraseblocks: 0`、
   overlay 164.4 MiB 可用。
4. `ctl mode bootweb` 单次引导恢复正常（状态块 51 为奇数，正是原来读不到的那块）。

## 顺带清理

v3.2 移除了全部临时诊断代码：`/api/nandtest`、`/api/diag` 中的探针、
`nand_selftest()`、`nand_probe_*()`、`nand_raw_read_row*()`、`nand_probe_report()`。
