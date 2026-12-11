# ZTE-BootWeb macOS 刷机工具

把原仓库 `bootweb/flasher/` 下的 Windows 一键刷机工具移植到 macOS。协议、分区校验、
CRC32 校验、U-Boot 环境写入逻辑与 Windows 版保持一致；界面和命令行用 Python 3
（标准库 + Tkinter）实现，不需要安装第三方包。

## 目录

```
mac-flasher/
├── flasher.py              # 全部逻辑：Telnet、zx_recv 注入、推送、GUI、CLI
├── build_assets.sh         # 用 aarch64-elf-gcc + musl 交叉编译三件套
├── build_app.sh            # 打包 .app 和发布 zip
├── 使用说明-macOS.txt       # 给最终用户看的操作说明
├── assets/
│   ├── bootweb.uImage      # 55,280 B（BootWeb v3.2）
│   ├── zx_bootweb_ctl      # 144,728 B（aarch64 静态 ELF，已 strip）
│   └── zx_recv             # 66,928 B（aarch64 静态 ELF，已 strip）
├── tests/
│   ├── fake_device.py      # 本机伪设备：模拟 OEM Telnet + zx_recv 接收端
│   └── test_protocol.py    # check / 干跑 / 安装 / 进 BootWeb 四条路径
└── dist/                   # 构建产物
```

## 构建

```bash
cd mac-flasher
./build_assets.sh    # 需要 aarch64-elf-gcc；已有 assets 时可跳过
./build_app.sh       # 生成 dist/ZTE-BootWeb 刷机工具.app 和 zip
```

`build_assets.sh` 的 ctl 链接优先使用 `.toolchains/musl-aarch64`（自建 musl），
否则回退到 `aarch64-linux-gnu-gcc`。

## 运行

- 双击 `dist/ZTE-BootWeb 刷机工具.app`；
- 或 `python3 mac-flasher/flasher.py --gui`；
- 命令行：

```bash
python3 flasher.py --cli --action check
python3 flasher.py --cli --action verify-only   # 干跑
python3 flasher.py --cli --action install
python3 flasher.py --cli --action bootweb
```

## 测试

不需要真机：

```bash
python3 tests/test_protocol.py
```

伪设备会在 `127.0.0.1:2323` 模拟登录、`/proc/mtd`、`printf` 注入、18089 接收、
`zx_bootweb_ctl` 输出；测试会覆盖 `check`、`verify-only`、完整 `install`（跳过
等待上线）和 `enter_bootweb`。

## 已知兼容性问题

macOS 26 自带的 `/usr/bin/python3` 使用 Tk 8.5，窗口内容无法绘制（一片空白）。
App 启动器会自动寻找 Tk ≥ 8.6 的 Python（优先 Homebrew `/opt/homebrew/bin/python3`），
找不到时弹窗提示：

```bash
brew install python python-tk@3.13
```

另外 Tk 8.5 的 `Text` 控件在 macOS 26 上空闲时会持续重排、占满一个 CPU 核，
所以日志区使用 `Listbox` 并手工折行。

## 变更记录

- **v3.2**（2026-12-11）：修复 2-plane NAND（MT29F2G01ABAGDWB，1024 块/plane）
  的 **plane 选择位**问题——片内 4352 B cache 的第二平面位于列地址 bit12（0x1000），
  原驱动对奇数块（plane 1）的 page read / program load / OOB 读取都没加这个偏移，
  导致奇数块"写入不落地、读出上一页陈旧数据"。修复后 1612 个 UBI 块全部可用
  （实测整片 UBI 重建 + factory 镜像刷写校验 + 启动 OpenWrt 6.18.64 成功，
  `Count of bad physical eraseblocks: 0`）。同时 `ctl mode bootweb` 单次引导也恢复正常。
- v3.1 / v3.0：FIT 三段式重读 + CRC 校验、UBI 卷表按 seq 排序修正等。
