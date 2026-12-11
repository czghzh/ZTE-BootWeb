#!/usr/bin/env bash
# 构建 macOS 刷机工具所需的三个 AArch64 资源文件。
#
#   bootweb.uImage   —— BootWeb 裸机镜像（aarch64-elf-gcc，裸机）
#   zx_recv          —— 设备端 TCP 接收器（aarch64-elf-gcc，无 libc）
#   zx_bootweb_ctl   —— 设备端控制程序（musl 静态链接）
#
# 需要：aarch64-elf-gcc / aarch64-elf-binutils；
#      ctl 还需要 .toolchains/musl-aarch64（见 README）或 aarch64-linux-gnu-gcc。
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
OUT="$HERE/assets"
CROSS="${CROSS_COMPILE:-aarch64-elf-}"
CC="${CROSS}gcc"
STRIP="${CROSS}strip"

mkdir -p "$OUT"

command -v "$CC" >/dev/null 2>&1 || {
  echo "ERROR: 找不到 $CC。请先安装 aarch64-elf-gcc（brew install aarch64-elf-gcc）。" >&2
  exit 1
}

echo "==> [1/3] 构建 bootweb.uImage"
make -C "$ROOT/bootweb" bootweb.uImage CROSS_COMPILE="$CROSS"
cp "$ROOT/bootweb/bootweb.uImage" "$OUT/bootweb.uImage"

echo "==> [2/3] 构建 zx_recv"
"$CC" -Os -Wall -Wextra -Werror -nostdlib -static -ffreestanding \
  -fno-pic -fno-pie -no-pie \
  -fno-stack-protector -fno-asynchronous-unwind-tables -fno-unwind-tables \
  -Wl,--build-id=none -o "$OUT/zx_recv" "$ROOT/windows-flasher/zx_recv.c"
"$STRIP" -s -R .comment -R .note* "$OUT/zx_recv"

echo "==> [3/3] 构建 zx_bootweb_ctl"
MUSL="$ROOT/.toolchains/musl-aarch64"
if [ -d "$MUSL/include" ] && [ -f "$MUSL/lib/libc.a" ]; then
  "$CC" -Os -Wall -Wextra -Werror -nostdinc -isystem "$MUSL/include" \
    -ffunction-sections -fdata-sections \
    -c "$ROOT/bootweb/ctl/zx_bootweb_ctl.c" -o "$OUT/.zx_bootweb_ctl.o"
  # -Ttext-segment=0x4000e8：0xE8 = ELF64 头 64B + 3 个程序头 3*56B。
  # 让第一个 PT_LOAD 从文件偏移 0 开始，内核才能把 ELF 头/程序头映射进内存；
  # 否则 aarch64 默认 64K 页对齐会把首个 LOAD 推到 0x10000，AT_PHDR 指向未映射页，
  # musl 的 __init_libc 一读程序头就 SIGSEGV（真机 rc=139 的根因）。
  "$CC" -static -nostdlib -Wl,--gc-sections -Wl,-Ttext-segment=0x4000e8 \
    -o "$OUT/zx_bootweb_ctl" \
    "$MUSL/lib/crt1.o" "$MUSL/lib/crti.o" "$OUT/.zx_bootweb_ctl.o" \
    -L"$MUSL/lib" -lc -lgcc "$MUSL/lib/crtn.o"
  rm -f "$OUT/.zx_bootweb_ctl.o"
elif command -v aarch64-linux-gnu-gcc >/dev/null 2>&1; then
  aarch64-linux-gnu-gcc -Os -s -static \
    -o "$OUT/zx_bootweb_ctl" "$ROOT/bootweb/ctl/zx_bootweb_ctl.c"
else
  echo "ERROR: 缺少 musl 交叉 libc 或 aarch64-linux-gnu-gcc，无法构建 zx_bootweb_ctl。" >&2
  echo "       参见 README「macOS 一键刷机工具」中的 musl 构建步骤。" >&2
  exit 1
fi
"$STRIP" -s "$OUT/zx_bootweb_ctl"

echo
echo "构建完成："
ls -lh "$OUT/bootweb.uImage" "$OUT/zx_recv" "$OUT/zx_bootweb_ctl"
