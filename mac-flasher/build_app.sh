#!/usr/bin/env bash
# 打包 macOS 一键刷机工具：dist/ZTE-BootWeb 刷机工具.app + 发布 zip。
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
DIST="$HERE/dist"
APP_NAME="ZTE-BootWeb 刷机工具"
APP="$DIST/$APP_NAME.app"
ZIP="$DIST/ZTE-BootWeb-macOS刷机工具.zip"

if [ ! -f "$HERE/assets/bootweb.uImage" ] || [ ! -f "$HERE/assets/zx_bootweb_ctl" ] || [ ! -f "$HERE/assets/zx_recv" ]; then
  echo "==> 资源文件缺失，先构建"
  "$HERE/build_assets.sh"
fi

rm -rf "$DIST"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources/assets"

cp "$HERE/flasher.py" "$APP/Contents/Resources/flasher.py"
cp "$HERE/assets/bootweb.uImage" "$HERE/assets/zx_bootweb_ctl" "$HERE/assets/zx_recv" \
  "$APP/Contents/Resources/assets/"

cat > "$APP/Contents/MacOS/ZTE-BootWeb" <<'LAUNCHER'
#!/bin/sh
# 选择一个 Tk >= 8.6 的 Python：macOS 26 自带 Python 3.9 的 Tk 8.5 会白屏。
DIR=$(cd "$(dirname "$0")" && pwd)
RES="$DIR/../Resources"
for PY in /opt/homebrew/bin/python3 /usr/local/bin/python3 /usr/bin/python3; do
  [ -x "$PY" ] || continue
  if "$PY" -c 'import tkinter, sys; sys.exit(0 if tkinter.TkVersion >= 8.6 else 1)' >/dev/null 2>&1; then
    exec "$PY" "$RES/flasher.py" --gui "$@"
  fi
done
osascript -e 'display alert "无法启动 ZTE-BootWeb 刷机工具" message "需要 Python 3 且 Tk 版本 ≥ 8.6。macOS 26 自带 Python 的 Tk 8.5 无法显示窗口，请先执行：brew install python-tk@3.13"'
exit 1
LAUNCHER
chmod +x "$APP/Contents/MacOS/ZTE-BootWeb"

cat > "$APP/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleName</key>
    <string>ZTE-BootWeb 刷机工具</string>
    <key>CFBundleDisplayName</key>
    <string>ZTE-BootWeb 刷机工具</string>
    <key>CFBundleIdentifier</key>
    <string>io.github.czghzh.zte-bootweb.flasher</string>
    <key>CFBundleVersion</key>
    <string>1.0</string>
    <key>CFBundleShortVersionString</key>
    <string>1.0</string>
    <key>CFBundleExecutable</key>
    <string>ZTE-BootWeb</string>
    <key>CFBundlePackageType</key>
    <string>APPL</string>
    <key>LSMinimumSystemVersion</key>
    <string>11.0</string>
    <key>NSHighResolutionCapable</key>
    <true/>
    <key>LSUIElement</key>
    <false/>
    <key>NSHumanReadableCopyright</key>
    <string>ZTE-BootWeb contributors</string>
</dict>
</plist>
PLIST

# 本地 ad-hoc 签名，避免部分 Gatekeeper 场景直接拒绝
if command -v codesign >/dev/null 2>&1; then
  codesign --force --deep --sign - "$APP" >/dev/null 2>&1 || true
fi

cp "$HERE/使用说明-macOS.txt" "$DIST/使用说明-macOS.txt"

# 用 ditto 保留可执行权限与资源分支，生成可双击解压的 zip
STAGE="$DIST/.stage"
mkdir -p "$STAGE"
cp -R "$APP" "$STAGE/"
cp "$HERE/使用说明-macOS.txt" "$STAGE/"
COPYFILE_DISABLE=1 ditto -c -k --norsrc "$STAGE" "$ZIP"
rm -rf "$STAGE"

echo
echo "打包完成："
echo "  应用：$APP"
echo "  发布包：$ZIP"
ls -lh "$ZIP"
