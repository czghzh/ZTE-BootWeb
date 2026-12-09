# ZTE-BootWeb —  U-Boot 恢复台

**ZTE-BootWeb** 是专为光猫 **ZTE **（主控 `ZX279131` 双核 Cortex-A53 @ 900 MHz，512 MiB DDR，256 MiB SPI-NAND）编写的**免拆机、裸机运行**极简引导器与 Web 恢复控制台（类 Breed / 网页不死 U-Boot 体验），以及配套的 Windows / Linux 免拆安装工具。

> 相关固件源码仓库：https://github.com/czghzh/openwrt

---

## 界面预览

### 1. Windows 一键刷机工具

![ZTE-BootWeb Windows 一键刷机工具](docs/windows-flasher-ui.png)

### 2. ZTE BootWeb 网页恢复台

![ZTE BootWeb 恢复台](docs/bootweb-ui.jpg)

---

## 核心特性

1. **免拆安装、零变砖写保护**：
   - 不替换原厂 RSA 校验链中的 `bootrom`（`mtd0`）与原厂 `u-boot` 代码主体（`mtd1[0..0xA0000)`），仅将约 `50 KiB` 的裸机 `bootweb.uImage` 写入空闲 `middleware`（`mtd6`）分区，并在 `mtd1+0xA0000` 环境变量区配置引导指令与 `.flags=bootcmd:sr` 保护锁护栏。
   - 内核与闪存驱动内置物理块写保护白名单，严格禁止擦写 `mtd0`、`mtd1` 代码段、`mtd2`、`mtd3`（设备参数）、`mtd4`（Wi-Fi 校准）、`mtd5`（原厂配置）与 `mtd7`（原厂 `kernel1`）。
2. **开箱即用四口千兆网页恢复台（`http://192.168.1.1/`）**：
   - 裸机直接驱动 `ZX279131` 交换机 / PP DMA / MDIO（自动清除原厂 U-Boot 进入 `bootcmd` 前对 4 颗 PHY 设置的 `BMCR_PDOWN` 掉电标志），网线插入任意 LAN 口即可连接。
   - 内置轻量 DHCP 服务（自动为电脑下发 `192.168.1.100/24`）及流式 HTTP / TCP 栈，支持浏览器直接上传大容量固件。
3. **一键「重建 UBI」释放大空间 + 运行时设备树兼容**：
   - 首次刷机前可在恢复台一键点击 **「重建 UBI」**，将原厂拆分的多段后端应用/数据分区整理为完整连续的 **201.5 MiB 大 UBI 分区**（可供 OpenWrt / PonWrt 获得 `175+ MiB` 可用用户空间）。
   - 同时内置 **运行时 FIT-FDT 动态修补**：即使刷入按旧版 48 MiB 分区表打包的固件，BootWeb 也会在加载进内存引导时自动修补设备树分区的长度与节点，并重算外层 FIT 哈希（CRC32 + SHA-1）。
4. **网页自升级与全部分区单独备份**：
   - 内置 **「更新 BootWeb」** 卡片：上传新版 `bootweb.uImage` 时自动执行 8 项安全校验（体积范围、Legacy `uImage` 魔数、头/数据 CRC32、加载/入口地址 `0x8f000000`、ARM64 Standalone 类型与镜像标识），仅刷写恢复引导块并保留状态分区，支持一键重启直接体验新版。
   - 内置 `mtd0` ~ `mtd12` 全部分区单独流式打包下载（含引导/校准分区 `mtd0`~`mtd6` 与原厂系统/插件分区 `mtd7`~`mtd12`），首次刷机及「重建 UBI」前可随时逐个下载保存本地备份。

---

## 目录结构

```text
ZTE-BootWeb/
├── Makefile                    # 顶层一键构建与打包入口
├── docs/
│   ├── bootweb-ui.jpg          # ZTE BootWeb 网页恢复台实拍截图
│   └── windows-flasher-ui.png  # Windows 一键刷机工具界面截图
├── bootweb/                    # AArch64 裸机恢复控制台与控制工具源码
│   ├── start.S                 # 入口上下文保存、栈切换、BSS 清零、Cache/Timer 汇编原语
│   ├── bootweb.ld              # 链接脚本（加载/运行基址 0x8f000000）
│   ├── main.c                  # 引导控制、3 秒物理按键检测窗、FIT 加载跳转
│   ├── hw.h / hw.c             # SPIFC SPI-NAND 驱动、GPIO/LED、UART0、CRC32/SHA-1、写保护白名单
│   ├── ubi_flash.c             # UBI 扫描/合成、重建 UBI、FIT-FDT 动态修补、BootWeb 自升级
│   ├── eth_httpd.c             # PP/Switch/MDIO 裸机网卡驱动 + ARP/ICMP/DHCP/TCP/HTTP 服务
│   ├── webui.h                 # 恢复台单页 HTML/JS 界面
│   ├── mkimage_standalone.py   # 生成带 64 字节 Legacy uImage 头的 bootweb.uImage
│   ├── install_from_telnet.py  # Linux 下通过原厂 Telnet 免拆安装与分区备份脚本
│   └── ctl/
│       ├── zx_bootweb_ctl.c    # 设备端管理与安装工具（支持 OEM 与 PonWrt）
│       └── zte-boot            # PonWrt 系统内快捷命令封装脚本
└── windows-flasher/            # Windows / Linux 免拆高速推送安装器源码
    ├── zx_recv.c               # 注入至光猫内存的零依赖 AArch64 TCP 文件接收器
    ├── flasher_core.c / .h     # 核心安装流程（出站 TCP 推包，规避 Windows 防火墙入站拦截）
    ├── win_main.c              # Windows 原生 Win32 GUI 客户端源码
    ├── linux_cli.c             # Linux 命令行安装客户端源码
    ├── gen_embed.py            # 将 bootweb.uImage / zx_bootweb_ctl / zx_recv 打包内嵌为 C 头文件
    ├── flash-zte-bootweb.ps1   # Windows 纯 PowerShell 备选安装脚本
    ├── 一键刷机.bat            # Windows 一键启动脚本批处理
    └── 使用说明.txt            # 打包随附的用户中文说明
```

---

## 使用方法

### 第一步：免拆刷入 BootWeb 引导（约 20~25 秒）

准备工作：
1. 网线连接电脑与光猫任意 LAN 口（电脑网卡设为自动获取 IP，或手动配置 `192.168.1.100/24`）。
2. 开启光猫原厂 Telnet（默认地址 `192.168.1.1:23`，默认账号 `root`，密码 `Zte521`）。

> 本工具仅将 BootWeb 写入空闲 `mtd6` 并设置保护性 U-Boot 启动项，不刷写大固件，保留底层启动保护。

#### 方式 A：Windows 一键刷机工具（推荐）

从源码编出的发布压缩包 `dist/ZTE-BootWeb-Windows刷机工具.zip` 解压后：
- **图形界面**：双击 `ZTE-BootWeb刷机工具.exe`，确认 IP/账号后点击 **「一键刷入 BootWeb 引导」**。
- **脚本备选**（若安全软件拦截未签名 `.exe`）：双击 **`一键刷机.bat`** 按提示回车执行。

安装完成后光猫会自动重启，约 **20~25 秒**后进入 BootWeb 恢复台（`http://192.168.1.1/`）。

#### 方式 B：Linux 安装脚本

先编译生成产物（见下文编译章节），再运行 Telnet 安装脚本（默认会先备份 `mtd1`~`mtd6` 至 `bootweb/backups/`，再安装并重启进入网页恢复台）：

```bash
python3 bootweb/install_from_telnet.py --host 192.168.1.1
```

常用可选参数：`--port 23`、`--user root`、`--password Zte521`、`--skip-backup`、`--ubi <factory-ubi.bin>`、`--no-reboot`。

---

### 第二步：在 BootWeb 网页刷入系统固件

1. 在浏览器打开 **`http://192.168.1.1/`**（如首次安装完工具已自动弹出，可直接使用）。
2. **【首次刷机必做】** 如需留存原厂系统各分区，请先在页面下方 **「全部分区备份下载」** 逐个下载 `mtd0` ~ `mtd12`（尤其是即将被合并覆盖的 `mtd8` ~ `mtd12`），再点击页面「刷入 OpenWrt」区域内的 **「重建 UBI」** 按钮并确认，等待约 5~10 秒至提示「重建 UBI 完成」（此后日常升级固件**无需**重复点击重建）。
3. 点击文件选择框选取 OpenWrt 固件（支持 `*-squashfs-sysupgrade.bin` 或 `*-squashfs-factory-ubi.bin`），再点击 **「上传并刷入固件」**。
4. 等待进度条走完并提示写入校验完成后，点击 **「立即重启设备」**，等待约 **55~65 秒**即可进入新系统。

> **注意**：点击「重建 UBI」合并释放大空间后，原厂后端应用分区数据将被清空，设备变为纯粹的 **PonWrt 大空间单系统**（不再支持切回原厂系统）；但底层引导与 BootWeb 仍独立保护，如后续想彻底恢复原厂系统，可通过第一步备份好的 `mtd0`~`mtd6` 及原厂分区备份写回恢复。

---

### 第三步：日常如何再次进入 BootWeb 恢复台

当系统正常运行时，随时可通过以下任意一种方式回到 `http://192.168.1.1/` 恢复页（约 **20~25 秒**就绪）：

- **物理按键方式 1（推荐，免卡针）**：
  先按住机身侧面的 **WiFi (WLAN) 键** 或 **LED 指示灯键** 再接通电源，等待约 **17 秒**看到红色故障灯（`LOS`/`FAULT`）高频快闪时松开手即可进入。
- **物理按键方式 2（Reset 复位键）**：
  原厂 U-Boot 在通电前几秒检测到 `Reset` 键会尝试 TFTP 拉取 `upgrade.bin` 而阻塞启动，因此使用 `Reset` 键时请**先通电等待 4~5 秒**（待电源绿灯亮起），再按住 `Reset` 键直至红灯快闪时松开。
- **命令行方式**：
  在 PonWrt SSH / 串口中执行：
  ```sh
  zte-boot bootweb && reboot
  ```

---

### 第四步：升级 BootWeb 自身

- **网页端升级（推荐）**：进入 `http://192.168.1.1/`，在 **「更新 BootWeb」** 区域选择新版 `bootweb.uImage`（体积在 `4 KiB ~ 256 KiB` 之间），点击 **「上传并更新 BootWeb」**，提示校验写入成功后点击「立即重启设备」即可进入新版恢复台。
- **PonWrt 命令行升级**：
  ```sh
  zx_bootweb_ctl update-bootweb /tmp/bootweb.uImage
  ```

---

### 第五步：分区备份还原与原厂系统启动 / 卸载

`mtd0 ~ mtd7`（含引导、`parameter-tags`、无线校准、`usercfg` 及原厂主系统 `kernel1`）始终保持只读保护且未被改动，回原厂无需还原这些分区。

1. **未刷入 OpenWrt 时自动引导原厂系统**：
   - 若用户尚未点击「重建 UBI」或未刷入 OpenWrt（或已还原 `mtd8 ~ 末尾`），后续断电或正常重启设备时 BootWeb 会自动检测到原厂 `kernel1` 有效并直接引导进入原厂系统（通电时按住 WiFi / LED 键仍可随时回到 BootWeb 恢复台）。
2. **还原 `mtd8` ~ 末尾原厂分区（可展开/叠合批量上传）**：
   - 若此前执行过「重建 UBI」，请在 **「分区还原与原厂系统」** 区域点击展开 **`▶ 展开原厂分区还原列表（mtd8 ~ 末尾）`**。
   - 按行逐个选齐 `mtd8` 至末尾分区（F7610M0 为 `mtd8~mtd11`；F7610U / F4610U 为 `mtd8~mtd12`）的原厂备份文件后，点击底部唯一的 **「上传并还原」** 按钮（未选齐时按钮保持禁用），BootWeb 将按顺序直接擦写覆盖原有 UBI 头并逐页校验写回原厂格式（无需预先手动还原 UBI 格式）。
3. **引导进入原厂或彻底卸载 BootWeb**：
   - **「引导进入原厂系统（保留 BootWeb）」**：写入单次原厂启动标记并立即重启进入原厂 `kernel1`，同时保留 `mtd6` 中的 BootWeb 与按键进入能力。
   - **「卸载 BootWeb 并恢复原厂引导」**：校验 `mtd7`（`kernel1`）原厂头完好后，自动恢复 `mtd1+0xA0000` 原厂 U-Boot 环境变量（移除 `.flags` 锁）并清空 `mtd6`，重启后彻底卸载 BootWeb 并回到原厂系统。

---

## 从源码编译

### 编译依赖（Ubuntu / Debian 示例）

```bash
sudo apt update
sudo apt install -y build-essential python3 gcc-aarch64-linux-gnu gcc-mingw-w64-x86-64
```

### 一键编译与打包

在仓库根目录执行：

```bash
make dist
```

构建完成后将在 `dist/` 目录下生成以下文件：
- `dist/bootweb.uImage` —— BootWeb 裸机镜像（可用于网页自升级或命令行更新）
- `dist/ZTE-BootWeb-Windows刷机工具.zip` —— Windows 一键刷机工具完整发布包
- `dist/zx_bootweb_ctl` —— 设备端管理工具（静态链接，同时兼容原厂内核与 PonWrt）
- `dist/zx_bootweb_ctl_ponwrt` —— PonWrt 系统精简版管理工具

> 如需与 OpenWrt 工具链动态链接以进一步减小 `zx_bootweb_ctl_ponwrt` 体积，可在编译时指定 `LINUX_CC`：
> ```bash
> make -C bootweb clean all LINUX_CC=/path/to/aarch64-openwrt-linux-musl-gcc
> ```

---

## 技术原理与闪存写保护范围

| 区域 / 分区 | 偏移范围 | 大小 | BootWeb 权限与用途 |
| --- | --- | --- | --- |
| `bootrom` | `0x00000000 .. 0x00020000` | 128 KiB | **严格只读**，硬件擦写函数拒绝访问（F7610U 为 `mtd0`，F7610M0 原厂为 `mtd13`） |
| `u-boot` 代码段 (`mtd1`) | `0x00020000 .. 0x000C0000` | 640 KiB | **严格只读**，保留原厂安全引导主体 |
| `u-boot` 环境变量 (`mtd1+0xA0000`) | `0x000C0000 .. 0x00100000` | 256 KiB | 配置 BootWeb 引导或一键恢复原厂 `bootcmd`（卸载 `.flags` 锁） |
| `others` / `parameter-tags`(`parameter_tags`) / `wlan` / `usercfg` | `0x00100000 .. 0x00580000` | 4.5 MiB | **严格只读**，刷机过程中从不修改，支持网页下载备份保存 |
| `middleware` / `middle` (`mtd6`) | `0x00580000 .. 0x00680000` | 1 MiB | 前 512 KiB 存 `bootweb.uImage`，后 512 KiB 存 `zxbw_state`；卸载回原厂时自动清空 |
| `kernel1` (`mtd7`) | F7610U: `0x00680000 .. 0x03680000`<br>F7610M0: `0x00680000 .. 0x02980000` | 48 MiB / 35 MiB | **严格只读**，保留原厂主系统供「引导/恢复原厂」校验和直接启动，支持下载备份 |
| 统一 OpenWrt UBI 区（`mtd8` ~ 末尾） | F7610U: `0x03680000 .. 0x10000000`<br>F7610M0: `0x02980000 .. 0x10000000` | 201.5 MiB / 214.5 MiB | 重建 UBI 前支持逐个下载备份；支持后续在可展开列表中选齐 `mtd8 ~ 末尾` 备份一键顺序写回原厂格式（自动覆盖 UBI 并跳过坏块） |

---

## 开源协议与免责声明

本项目基于 **GNU General Public License v2.0**（详见 [LICENSE](LICENSE)）开源发布。刷机存在一定风险，请在刷写任何固件或执行「重建 UBI」前务必先在网页恢复台下载保存全部分区备份；因个人操作不当造成的设备损坏需自行承担责任。
