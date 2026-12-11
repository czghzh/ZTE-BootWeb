#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ZTE-BootWeb macOS 一键刷机工具
================================

适配 ZTE F7610U / F4610U / F7610M0（OEM 固件，Telnet 默认 192.168.1.1:23）。

功能与 Windows 版一一对应：
  * 检测设备状态（BootWeb / PonWrt / OEM 固件）
  * 一键把 BootWeb 引导写入 mtd6，并写入 mtd1+0xA0000 的 U-Boot 环境
  * 原厂固件下一键重启进入 BootWeb
  * 干跑（只上传、校验 CRC，不写 flash、不重启）

仅依赖 Python 3 标准库（socket / tkinter），不需要安装任何第三方包。
"""

from __future__ import annotations

import argparse
import os
import re
import socket
import sys
import textwrap
import threading
import time
import traceback
import webbrowser
import zlib
from typing import Callable, List, Optional, Tuple

APP_NAME = "ZTE-BootWeb 网页版 U-Boot 刷机工具"
APP_VERSION = "1.0-mac"
DEFAULT_HOST = "192.168.1.1"
DEFAULT_PORT = 23
DEFAULT_USER = "root"
DEFAULT_PASSWORD = "Zte521"
RECV_PORT = 18089
ZX_RECV_CHUNK = 96
TCP_CHUNK = 65536

IAC, DONT, DO, WONT, WILL, SB, SE = 255, 254, 253, 252, 251, 250, 240

# /proc/mtd 严格布局：(偏移, 大小, 名称)
LAYOUT_F7610U = {
    1: (0x000E0000, 0x20000, "u-boot"),
    6: (0x00100000, 0x20000, "middleware"),
    8: (0x03000000, 0x20000, "kernel2"),
}
LAYOUT_F7610M0 = {
    1: (0x000E0000, 0x20000, "u-boot"),
    6: (0x00100000, 0x20000, "middle"),
    7: (0x02300000, 0x20000, "kernel1"),
    8: (0x02300000, 0x20000, "kernel2"),
    13: (0x00020000, 0x20000, "bootrom"),
}

# 进度阶段（百分比）
P_CONNECT = 5
P_MTD = 10
P_INJECT_DONE = 25
P_UIMAGE_DONE = 40
P_CTL_DONE = 55
P_INSTALL_DONE = 80
P_REBOOT = 90
P_DONE = 100


class FlasherError(RuntimeError):
    pass


# ---------------------------------------------------------------------------
# 资源路径
# ---------------------------------------------------------------------------

def resource_dir() -> str:
    """返回 assets 目录。源码运行与 .app 运行都适用。"""
    here = os.path.dirname(os.path.abspath(__file__))
    candidates = [
        os.path.join(here, "assets"),                          # 源码：mac-flasher/assets
        os.path.join(os.path.dirname(here), "Resources", "assets"),  # .app：Contents/Resources/assets
        os.path.join(here, "Resources", "assets"),
    ]
    for cand in candidates:
        if os.path.isdir(cand):
            return cand
    return candidates[0]


def load_assets() -> Tuple[bytes, bytes, bytes, str]:
    """读取 bootweb.uImage / zx_bootweb_ctl / zx_recv，返回 (uimage, ctl, zx_recv, dir)。"""
    d = resource_dir()
    files = {
        "bootweb.uImage": os.path.join(d, "bootweb.uImage"),
        "zx_bootweb_ctl": os.path.join(d, "zx_bootweb_ctl"),
        "zx_recv": os.path.join(d, "zx_recv"),
    }
    missing = [p for p in files.values() if not os.path.isfile(p)]
    if missing:
        raise FlasherError(
            "缺少刷机资源文件：\n  " + "\n  ".join(missing)
            + "\n请先运行 build_assets.sh，或使用已打包好的 .app。"
        )
    with open(files["bootweb.uImage"], "rb") as f:
        uimage = f.read()
    with open(files["zx_bootweb_ctl"], "rb") as f:
        ctl = f.read()
    with open(files["zx_recv"], "rb") as f:
        zx_recv = f.read()
    return uimage, ctl, zx_recv, d


# ---------------------------------------------------------------------------
# Telnet 协议（BusyBox ash / ZTE OEM）
# ---------------------------------------------------------------------------

class TelnetShell:
    def __init__(self, host: str, port: int, timeout: float = 8.0):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        # 单次 recv 最多阻塞 50ms：命令往返延迟压到毫秒级，
        # 699 块注入才不会因为“每块固定等 100ms”拖到两分钟。
        self.sock.settimeout(0.05)
        self.buf = ""
        self._cmd_seq = 0

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass

    def _pump(self, wait_s: float = 0.2) -> None:
        """收一次数据就返回；只有完全没数据时才等到 wait_s。"""
        deadline = time.monotonic() + wait_s
        while time.monotonic() < deadline:
            try:
                raw = self.sock.recv(4096)
            except socket.timeout:
                continue
            except OSError:
                break
            if not raw:
                break
            out = bytearray()
            i = 0
            n = len(raw)
            while i < n:
                b = raw[i]
                if b == IAC and i + 1 < n:
                    cmd = raw[i + 1]
                    if cmd in (DO, DONT, WILL, WONT) and i + 2 < n:
                        opt = raw[i + 2]
                        reply = WONT if cmd in (DO, DONT) else DONT
                        try:
                            self.sock.sendall(bytes([IAC, reply, opt]))
                        except OSError:
                            pass
                        i += 3
                        continue
                    if cmd == SB:
                        j = i + 2
                        while j + 1 < n and not (raw[j] == IAC and raw[j + 1] == SE):
                            j += 1
                        i = j + 2 if j + 1 < n else n
                        continue
                    i += 2
                    continue
                if b != 0:
                    out.append(b)
                i += 1
            if out:
                self.buf += out.decode("utf-8", "replace").replace("\r\n", "\n")
                return

    def read_until(self, patterns: List[str], timeout: float = 8.0) -> str:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            for pat in patterns:
                if pat in self.buf:
                    pos = self.buf.find(pat) + len(pat)
                    self.buf = self.buf[pos:]
                    return pat
            self._pump(0.15)
        raise TimeoutError(
            "等待 %r 超时；当前缓冲末尾=%r" % (patterns, self.buf[-200:])
        )

    def login(self, user: str, password: str) -> None:
        matched = self.read_until(["Login:", "login:", "# ", "$ "], timeout=10.0)
        if "ogin:" in matched:
            self.sock.sendall((user + "\n").encode())
            m2 = self.read_until(["Password:", "password:", "# ", "$ "], timeout=8.0)
            if "assword:" in m2:
                self.sock.sendall((password + "\n").encode())
                self.read_until(["# ", "$ "], timeout=8.0)
        self.sock.sendall(b"\n")
        time.sleep(0.2)
        self._pump(0.2)
        self.buf = ""

    def exec_cmd(self, cmd: str, timeout: float = 30.0) -> Tuple[int, str]:
        self._cmd_seq += 1
        tag = "__ZXBW_%d_%d__" % (self._cmd_seq, os.getpid())
        beg = "B" + tag
        end = "E" + tag + ":"
        # 用空引号拆开标记，避免 PTY 回显 / 80 列折行误匹配
        line = 'echo B""%s; %s; echo E""%s:$?\n' % (tag, cmd, tag)
        self.buf = ""
        self.sock.sendall(line.encode())

        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if end in self.buf:
                b_idx = self.buf.find(beg)
                e_idx = self.buf.find(end, b_idx if b_idx >= 0 else 0)
                if b_idx >= 0 and e_idx > b_idx:
                    after = self.buf[e_idx + len(end):]
                    m = re.match(r"(\d+)", after)
                    if m:
                        body = self.buf[b_idx + len(beg):e_idx].lstrip("\n")
                        self.buf = after[m.end():]
                        return int(m.group(1)), body
            self._pump(0.1)
        raise TimeoutError(
            "命令超时（%ss）：%s\n输出末尾=%r" % (timeout, cmd, self.buf[-300:])
        )

    def write_raw(self, text: str) -> None:
        self.sock.sendall(text.encode())


# ---------------------------------------------------------------------------
# 网络探测
# ---------------------------------------------------------------------------

def http_get(host: str, timeout: float = 1.0) -> str:
    s = None
    try:
        s = socket.create_connection((host, 80), timeout=timeout)
        s.settimeout(timeout)
        req = ("GET / HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n" % host).encode()
        s.sendall(req)
        chunks = []
        total = 0
        while total < 65536:
            try:
                b = s.recv(4096)
            except socket.timeout:
                break
            if not b:
                break
            chunks.append(b)
            total += len(b)
        return b"".join(chunks).decode("utf-8", "replace")
    finally:
        if s is not None:
            try:
                s.close()
            except OSError:
                pass


def http_has_bootweb(host: str) -> bool:
    try:
        return "BootWeb" in http_get(host, timeout=1.0)
    except OSError:
        return False


def port_open(host: str, port: int, timeout: float = 1.2) -> bool:
    try:
        s = socket.create_connection((host, port), timeout=timeout)
    except OSError:
        return False
    try:
        s.close()
    except OSError:
        pass
    return True


def parse_mtd_table(text: str) -> dict:
    parts = {}
    for line in text.splitlines():
        m = re.match(
            r'^mtd(\d+):\s+([0-9a-fA-F]+)\s+([0-9a-fA-F]+)\s+"([^"]+)"',
            line.strip(),
        )
        if m:
            parts[int(m.group(1))] = (
                int(m.group(2), 16),
                int(m.group(3), 16),
                m.group(4),
            )
    return parts


def detect_oem_layout(mtd_txt: str) -> str:
    parts = parse_mtd_table(mtd_txt)
    if all(parts.get(k) == v for k, v in LAYOUT_F7610U.items()):
        return "F7610U"
    if all(parts.get(k) == v for k, v in LAYOUT_F7610M0.items()):
        return "F7610M0"
    raise FlasherError("无法识别的 /proc/mtd 分区布局：\n" + mtd_txt)


# ---------------------------------------------------------------------------
# 刷机核心
# ---------------------------------------------------------------------------

class Flasher:
    def __init__(
        self,
        host: str = DEFAULT_HOST,
        port: int = DEFAULT_PORT,
        user: str = DEFAULT_USER,
        password: str = DEFAULT_PASSWORD,
        log: Optional[Callable[[str], None]] = None,
        progress: Optional[Callable[[int, str], None]] = None,
    ):
        self.host = host
        self.port = port
        self.user = user
        self.password = password
        self._log = log or (lambda s: None)
        self._progress = progress or (lambda p, s: None)
        self.uimage, self.ctl, self.zx_recv, self.assets_dir = load_assets()

    # -- 回调封装 ---------------------------------------------------------
    def log(self, text: str) -> None:
        self._log(text)

    def progress(self, pct: int, text: str = "") -> None:
        self._progress(max(0, min(100, pct)), text)

    # -- 检测 -------------------------------------------------------------
    def check(self) -> dict:
        self.log("检测 %s ..." % self.host)
        if http_has_bootweb(self.host):
            self.log("[OK] 当前已是 BootWeb 网页恢复控制台。")
            return {"state": "bootweb", "model": ""}
        if port_open(self.host, 22, 1.2):
            self.log("[OK] 检测到 PonWrt / OpenWrt（22 端口开放）。")
            return {"state": "ponwrt", "model": ""}
        if not port_open(self.host, self.port, 1.2):
            raise FlasherError(
                "无法连接 %s:%d（Telnet）。\n"
                "请确认：电脑已接光猫 LAN 口、IP 为 192.168.1.x、光猫已开启 Telnet。"
                % (self.host, self.port)
            )
        tn = TelnetShell(self.host, self.port)
        try:
            tn.login(self.user, self.password)
            rc, mtd_txt = tn.exec_cmd("cat /proc/mtd", timeout=8.0)
            if rc != 0:
                raise FlasherError("读取 /proc/mtd 失败：\n" + mtd_txt)
            model = detect_oem_layout(mtd_txt)
            self.log("[OK] 原厂固件，机型 %s，/proc/mtd 校验通过。" % model)
            return {"state": "oem", "model": model}
        finally:
            tn.close()

    # -- 底层：注入 / 推送 -------------------------------------------------
    def _inject_zx_recv(self, tn: TelnetShell) -> None:
        n = len(self.zx_recv)
        self.log("注入 zx_recv（%d 字节，分 %d 块）..." % (n, (n + ZX_RECV_CHUNK - 1) // ZX_RECV_CHUNK))
        rc, _ = tn.exec_cmd(
            "rm -f /tmp/zx_recv /upgtempfile/zx_recv && : > /tmp/zx_recv",
            timeout=8.0,
        )
        if rc != 0:
            raise FlasherError("创建 /tmp/zx_recv 失败。")

        chunks = (n + ZX_RECV_CHUNK - 1) // ZX_RECV_CHUNK
        for idx, off in enumerate(range(0, n, ZX_RECV_CHUNK)):
            chunk = self.zx_recv[off:off + ZX_RECV_CHUNK]
            parts = ["printf '"]
            for b in chunk:
                if b == 37:  # '%'
                    parts.append("%%")
                elif 32 <= b <= 126 and b not in (39, 92):  # 排除 ' 和 \
                    parts.append(chr(b))
                else:
                    parts.append("\\x%02x" % b)
            parts.append("' >> /tmp/zx_recv")
            rc, out = tn.exec_cmd("".join(parts), timeout=8.0)
            if rc != 0:
                raise FlasherError("zx_recv 第 %d/%d 块写入失败：%s" % (idx + 1, chunks, out))
            if chunks >= 10 and idx % max(1, chunks // 10) == 0:
                pct = P_MTD + int((P_INJECT_DONE - P_MTD) * idx / chunks)
                self.progress(pct, "注入 zx_recv %d/%d" % (idx + 1, chunks))

        rc, out = tn.exec_cmd(
            "chmod 755 /tmp/zx_recv && ls -l /tmp/zx_recv && "
            "iptables -D INPUT -p tcp --dport %d -j ACCEPT 2>/dev/null || true; "
            "iptables -I INPUT -p tcp --dport %d -j ACCEPT 2>/dev/null || true"
            % (RECV_PORT, RECV_PORT),
            timeout=8.0,
        )
        if rc != 0 or str(n) not in out:
            raise FlasherError("zx_recv 大小校验失败：%s" % out)
        self.progress(P_INJECT_DONE, "zx_recv 已就绪")

    def _push_file(self, tn: TelnetShell, remote_name: str, data: bytes, remote_dir: str = "/tmp") -> None:
        crc_hex = "%08x" % (zlib.crc32(data) & 0xFFFFFFFF)
        remote_path = "%s/%s" % (remote_dir, remote_name)
        self.log("推送 %s（%d 字节，CRC32=%s）..." % (remote_name, len(data), crc_hex))
        rc, out = tn.exec_cmd(
            "killall zx_recv 2>/dev/null || true; "
            "( /tmp/zx_recv %d %s </dev/null >/dev/null 2>&1 & )" % (RECV_PORT, remote_path),
            timeout=8.0,
        )
        if rc != 0:
            raise FlasherError("启动 zx_recv（%s）失败：%s" % (remote_name, out))

        sock = None
        for _ in range(25):
            try:
                sock = socket.create_connection((self.host, RECV_PORT), timeout=0.5)
                break
            except OSError:
                time.sleep(0.3)
        if sock is None:
            raise FlasherError(
                "无法连接 %s:%d（zx_recv 未监听）。可能被防火墙拦截。" % (self.host, RECV_PORT)
            )

        try:
            sock.settimeout(30.0)
            sent = 0
            while sent < len(data):
                chunk = data[sent:sent + TCP_CHUNK]
                sock.sendall(chunk)
                sent += len(chunk)
            sock.shutdown(socket.SHUT_WR)

            reply = b""
            while True:
                buf = sock.recv(256)
                if not buf:
                    break
                reply += buf
        finally:
            try:
                sock.close()
            except OSError:
                pass

        reply_s = reply.decode("ascii", "replace").strip()
        expect = "%d %s" % (len(data), crc_hex)
        if reply_s != expect:
            raise FlasherError(
                "文件 %s CRC32 校验失败！\n期望=%s\n实收=%s" % (remote_name, expect, reply_s or "(空)")
            )
        self.log("[OK] %s CRC32 校验通过。" % remote_name)

    # -- 公共准备 ----------------------------------------------------------
    def _connect_oem(self) -> Tuple[TelnetShell, str]:
        self.progress(P_CONNECT, "连接 Telnet")
        tn = TelnetShell(self.host, self.port)
        tn.login(self.user, self.password)
        rc, mtd_txt = tn.exec_cmd("cat /proc/mtd", timeout=8.0)
        if rc != 0:
            raise FlasherError("读取 /proc/mtd 失败：\n" + mtd_txt)
        model = detect_oem_layout(mtd_txt)
        self.progress(P_MTD, "分区校验通过（%s）" % model)
        self.log("[OK] 机型 %s，/proc/mtd 校验通过。" % model)
        self._inject_zx_recv(tn)
        return tn, model

    def _cleanup(self, tn: TelnetShell) -> None:
        try:
            tn.exec_cmd(
                "rm -f /tmp/zx_recv /tmp/zx_bootweb_ctl /tmp/bootweb.uImage "
                "/tmp/send.out /upgtempfile/zx_recv",
                timeout=8.0,
            )
        except Exception:
            pass

    # -- 一键刷入 ----------------------------------------------------------
    def install(self, verify_only: bool = False) -> None:
        tn, model = self._connect_oem()
        try:
            self._push_file(tn, "bootweb.uImage", self.uimage)
            self.progress(P_UIMAGE_DONE, "BootWeb 镜像已上传")
            self._push_file(tn, "zx_bootweb_ctl", self.ctl)
            self.progress(P_CTL_DONE, "控制程序已上传")

            rc, out = tn.exec_cmd("chmod 755 /tmp/zx_bootweb_ctl", timeout=5.0)
            if rc != 0:
                raise FlasherError("chmod zx_bootweb_ctl 失败：%s" % out)

            if verify_only:
                self._cleanup(tn)
                self.progress(P_DONE, "干跑完成")
                self.log("[OK] 干跑完成：上传与 CRC32 全部通过，未写 flash、未重启。")
                return

            self.log("写入 mtd6 并配置 U-Boot 环境 ...")
            rc, out = tn.exec_cmd("/tmp/zx_bootweb_ctl install /tmp/bootweb.uImage", timeout=30.0)
            if out.strip():
                for line in out.strip().splitlines():
                    self.log("  " + line)
            if rc != 0:
                raise FlasherError("zx_bootweb_ctl install 失败（rc=%d）。" % rc)
            self.progress(P_INSTALL_DONE, "BootWeb 写入完成")

            rc, st_out = tn.exec_cmd("/tmp/zx_bootweb_ctl status", timeout=8.0)
            if rc != 0 or "boot_mode: bootweb" not in st_out or "bootweb: installed" not in st_out:
                raise FlasherError("安装后状态校验失败：\n" + st_out)
            self.log("[OK] 状态校验通过：")
            for line in st_out.strip().splitlines():
                self.log("  " + line)

            self._cleanup(tn)
            self.progress(P_REBOOT, "重启进入 BootWeb")
            self.log("重启光猫，等待 BootWeb 上线（约 20~25 秒）...")
            tn.write_raw("sync; reboot\n")
            time.sleep(1.5)
        finally:
            tn.close()

        elapsed = self.wait_bootweb_up()
        self.progress(P_DONE, "BootWeb 已上线")
        self.log("[DONE] BootWeb 已上线：http://%s/ （耗时 %.1f 秒）" % (self.host, elapsed))

    # -- 原厂重启进 BootWeb ------------------------------------------------
    def enter_bootweb(self) -> None:
        if http_has_bootweb(self.host):
            self.log("[OK] 当前已经是 BootWeb，无需操作。")
            self.progress(P_DONE, "已是 BootWeb")
            return
        tn = TelnetShell(self.host, self.port)
        try:
            tn.login(self.user, self.password)
            self._inject_zx_recv(tn)
            self._push_file(tn, "zx_bootweb_ctl", self.ctl)
            rc, out = tn.exec_cmd("chmod 755 /tmp/zx_bootweb_ctl", timeout=5.0)
            if rc != 0:
                raise FlasherError("chmod zx_bootweb_ctl 失败：%s" % out)
            rc, st_out = tn.exec_cmd("/tmp/zx_bootweb_ctl status", timeout=8.0)
            if rc != 0 or "bootweb: installed" not in st_out:
                raise FlasherError(
                    "设备上还没有安装 BootWeb，请先执行「一键刷入」。\n" + st_out
                )
            rc, out = tn.exec_cmd("/tmp/zx_bootweb_ctl bootweb", timeout=8.0)
            if rc != 0:
                raise FlasherError("设置 bootweb 模式失败：%s" % out)
            self._cleanup(tn)
            self.progress(P_REBOOT, "重启进入 BootWeb")
            self.log("重启光猫，等待 BootWeb 上线（约 20~25 秒）...")
            tn.write_raw("sync; reboot\n")
            time.sleep(1.5)
        finally:
            tn.close()

        elapsed = self.wait_bootweb_up()
        self.progress(P_DONE, "BootWeb 已上线")
        self.log("[DONE] BootWeb 已上线：http://%s/ （耗时 %.1f 秒）" % (self.host, elapsed))

    # -- 等待上线 ----------------------------------------------------------
    def wait_bootweb_up(self, timeout_s: float = 60.0) -> float:
        t0 = time.monotonic()
        time.sleep(8.0)
        deadline = t0 + timeout_s
        while time.monotonic() < deadline:
            if http_has_bootweb(self.host):
                return time.monotonic() - t0
            time.sleep(1.2)
        raise FlasherError("BootWeb 未在 %d 秒内上线。请检查网线/指示灯，或手动打开 http://%s/ 。"
                           % (int(timeout_s), self.host))


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def cli_main(args: argparse.Namespace) -> int:
    def log(s: str) -> None:
        print(s, flush=True)

    def progress(pct: int, text: str) -> None:
        if text:
            print("[%3d%%] %s" % (pct, text), flush=True)

    try:
        fl = Flasher(args.host, args.port, args.user, args.password, log, progress)
        if args.action == "check":
            info = fl.check()
            print("STATE=%s MODEL=%s" % (info["state"], info["model"] or "-"))
        elif args.action == "install":
            fl.install(verify_only=args.verify_only)
        elif args.action == "bootweb":
            fl.enter_bootweb()
        elif args.action == "verify-only":
            fl.install(verify_only=True)
        else:
            raise FlasherError("未知操作：%s" % args.action)
        return 0
    except FlasherError as e:
        print("ERROR: %s" % e, file=sys.stderr)
        return 1
    except (OSError, TimeoutError) as e:
        print("ERROR: %s" % e, file=sys.stderr)
        return 1
    except Exception:
        traceback.print_exc()
        return 1


# ---------------------------------------------------------------------------
# GUI
# ---------------------------------------------------------------------------

def gui_main(host: Optional[str] = None, port: Optional[int] = None) -> int:
    import tkinter as tk
    from tkinter import messagebox, ttk

    class App:
        def __init__(self, root: "tk.Tk", host: Optional[str] = None,
                     port: Optional[int] = None):
            self.root = root
            self.busy = False
            self.queue: List[Tuple[str, object]] = []
            self.q_lock = threading.Lock()

            root.title("%s v%s" % (APP_NAME, APP_VERSION))
            root.geometry("780x540")
            root.minsize(720, 480)

            try:
                ttk.Style().theme_use("aqua")
            except Exception:
                pass

            frm = ttk.Frame(root, padding=12)
            frm.pack(fill="both", expand=True)

            # 连接参数
            conn = ttk.LabelFrame(frm, text="连接参数", padding=8)
            conn.pack(fill="x")

            self.var_host = tk.StringVar(value=host or DEFAULT_HOST)
            self.var_port = tk.StringVar(value=str(port or DEFAULT_PORT))
            self.var_user = tk.StringVar(value=DEFAULT_USER)
            self.var_pass = tk.StringVar(value=DEFAULT_PASSWORD)

            ttk.Label(conn, text="光猫 IP：").grid(row=0, column=0, sticky="e", padx=4, pady=3)
            ttk.Entry(conn, textvariable=self.var_host, width=16).grid(row=0, column=1, sticky="w")
            ttk.Label(conn, text="Telnet 端口：").grid(row=0, column=2, sticky="e", padx=(16, 4))
            ttk.Entry(conn, textvariable=self.var_port, width=7).grid(row=0, column=3, sticky="w")
            ttk.Label(conn, text="用户名：").grid(row=1, column=0, sticky="e", padx=4, pady=3)
            ttk.Entry(conn, textvariable=self.var_user, width=16).grid(row=1, column=1, sticky="w")
            ttk.Label(conn, text="密码：").grid(row=1, column=2, sticky="e", padx=(16, 4))
            ttk.Entry(conn, textvariable=self.var_pass, width=12, show="*").grid(row=1, column=3, sticky="w")

            # 操作按钮
            btns = ttk.Frame(frm)
            btns.pack(fill="x", pady=(10, 6))
            self.btn_check = ttk.Button(btns, text="检测设备状态", command=lambda: self.run("check"))
            self.btn_check.pack(side="left", padx=(0, 8))
            self.btn_install = ttk.Button(btns, text="一键刷入 BootWeb 引导", command=self.confirm_install)
            self.btn_install.pack(side="left", padx=(0, 8))
            self.btn_bootweb = ttk.Button(btns, text="原厂重启进 BootWeb", command=lambda: self.run("bootweb"))
            self.btn_bootweb.pack(side="left", padx=(0, 8))
            self.var_dry = tk.BooleanVar(value=False)
            ttk.Checkbutton(btns, text="干跑（只校验不写入）", variable=self.var_dry).pack(side="left", padx=8)
            self.btn_quit = ttk.Button(btns, text="退出", command=root.destroy)
            self.btn_quit.pack(side="right")

            # 进度
            self.var_stage = tk.StringVar(value="就绪")
            ttk.Label(frm, textvariable=self.var_stage, anchor="w").pack(fill="x", pady=(2, 2))
            self.pb = ttk.Progressbar(frm, mode="determinate", maximum=100)
            self.pb.pack(fill="x", pady=(0, 8))

            # 日志
            logf = ttk.LabelFrame(frm, text="日志", padding=6)
            logf.pack(fill="both", expand=True)
            # 注意：系统自带 Tk 8.5 的 Text 控件在 macOS 26 上会持续重排
            # （空闲循环占满一个 CPU 核），这里改用 Listbox，并手工折行。
            self.txt = tk.Listbox(logf, height=16, font=("Menlo", 11),
                                  activestyle="none", highlightthickness=0,
                                  bg="#1c1c1e", fg="#e8e8e8",
                                  selectbackground="#2d5a8a",
                                  selectforeground="#ffffff")
            sb = ttk.Scrollbar(logf, orient="vertical", command=self.txt.yview)
            self.txt.configure(yscrollcommand=sb.set)
            self.txt.pack(side="left", fill="both", expand=True)
            sb.pack(side="right", fill="y")
            self.append_log("就绪。请先点击「检测设备状态」。")

            self.buttons = [self.btn_check, self.btn_install, self.btn_bootweb, self.btn_quit]
            self.root.after(100, self.poll)

        # -- 线程安全队列 --------------------------------------------------
        def post(self, kind: str, payload: object = None) -> None:
            with self.q_lock:
                self.queue.append((kind, payload))

        def poll(self) -> None:
            with self.q_lock:
                items = self.queue[:]
                self.queue.clear()
            for kind, payload in items:
                if kind == "log":
                    self.append_log(str(payload))
                elif kind == "progress":
                    pct, text = payload  # type: ignore[misc]
                    self.pb["value"] = pct
                    if text:
                        self.var_stage.set("%d%%  %s" % (pct, text))
                elif kind == "error":
                    self.var_stage.set("失败")
                    self.append_log("ERROR: " + str(payload))
                    messagebox.showerror("刷机失败", str(payload))
                elif kind == "done":
                    self.set_busy(False)
                elif kind == "success":
                    action, elapsed = payload  # type: ignore[misc]
                    self.var_stage.set("完成")
                    self.append_log("[DONE] 耗时 %.1f 秒。" % elapsed)
                    if action in ("install", "bootweb"):
                        if messagebox.askyesno("完成", "BootWeb 已上线。\n现在用浏览器打开 http://%s/ 吗？" % self.var_host.get()):
                            webbrowser.open("http://%s/" % self.var_host.get())
            self.root.after(100, self.poll)

        def append_log(self, text: str) -> None:
            for raw in text.splitlines() or [""]:
                wrapped = textwrap.wrap(raw, width=110, break_long_words=False,
                                        break_on_hyphens=False) or [""]
                for line in wrapped:
                    self.txt.insert("end", line)
            self.txt.see("end")

        # -- 状态切换 ------------------------------------------------------
        def set_busy(self, busy: bool) -> None:
            self.busy = busy
            for b in self.buttons:
                try:
                    b.configure(state="disabled" if busy else "normal")
                except Exception:
                    pass

        def reset(self) -> None:
            self.txt.delete(0, "end")
            self.pb["value"] = 0
            self.var_stage.set("就绪")

        def params(self) -> Tuple[str, int, str, str]:
            host = self.var_host.get().strip() or DEFAULT_HOST
            try:
                port = int(self.var_port.get().strip() or DEFAULT_PORT)
            except ValueError:
                raise FlasherError("Telnet 端口必须是数字。")
            return host, port, self.var_user.get().strip() or DEFAULT_USER, self.var_pass.get()

        # -- 触发 ----------------------------------------------------------
        def confirm_install(self) -> None:
            if self.busy:
                return
            if self.var_dry.get():
                self.run("install")
                return
            ok = messagebox.askyesno(
                "确认刷入",
                "将执行以下操作：\n"
                "  1. 写入 BootWeb 到 mtd6\n"
                "  2. 修改 mtd1+0xA0000 的 U-Boot 环境变量\n"
                "  3. 自动重启光猫\n\n"
                "刷入后原厂 Web 管理界面将不可用，恢复需重刷原厂固件。\n"
                "确认继续？",
            )
            if ok:
                self.run("install")

        def run(self, action: str) -> None:
            if self.busy:
                return
            try:
                host, port, user, password = self.params()
            except FlasherError as e:
                messagebox.showerror("参数错误", str(e))
                return
            self.reset()
            self.set_busy(True)
            self.var_stage.set("运行中 ...")
            dry = bool(self.var_dry.get())

            def worker() -> None:
                t0 = time.monotonic()
                try:
                    fl = Flasher(
                        host, port, user, password,
                        log=lambda s: self.post("log", s),
                        progress=lambda p, s: self.post("progress", (p, s)),
                    )
                    if action == "check":
                        info = fl.check()
                        self.post("log", "结论：%s" % {
                            "bootweb": "BootWeb 已在线",
                            "ponwrt": "PonWrt / OpenWrt 已在线（22 端口开放）",
                            "oem": "原厂固件（%s）" % info["model"],
                        }.get(info["state"], info["state"]))
                    elif action == "install":
                        fl.install(verify_only=dry)
                    elif action == "bootweb":
                        fl.enter_bootweb()
                    self.post("success", (action, time.monotonic() - t0))
                except Exception as e:
                    msg = str(e) if isinstance(e, (FlasherError, OSError, TimeoutError)) else traceback.format_exc()
                    self.post("error", msg)
                finally:
                    self.post("done", None)

            threading.Thread(target=worker, daemon=True).start()

    if tk.TkVersion < 8.6:
        print(
            "错误：当前 Python 的 Tk 版本为 %s。macOS 26 上 Tk 8.5 无法显示窗口，"
            "请先执行：brew install python-tk@3.13" % tk.TkVersion,
            file=sys.stderr,
        )
        return 2
    root = tk.Tk()
    App(root, host, port)
    root.mainloop()
    return 0


# ---------------------------------------------------------------------------
# 入口
# ---------------------------------------------------------------------------

def build_arg_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        description="ZTE-BootWeb macOS 一键刷机工具（F7610U / F4610U / F7610M0）",
    )
    ap.add_argument("--gui", action="store_true", help="启动图形界面（默认）")
    ap.add_argument("--cli", action="store_true", help="命令行模式")
    ap.add_argument("--action", choices=["check", "install", "bootweb", "verify-only"],
                    default="check", help="CLI 操作（默认 check）")
    ap.add_argument("--host", default=DEFAULT_HOST)
    ap.add_argument("--port", type=int, default=DEFAULT_PORT)
    ap.add_argument("--user", default=DEFAULT_USER)
    ap.add_argument("--password", default=DEFAULT_PASSWORD)
    ap.add_argument("--verify-only", action="store_true", help="install 的干跑别名")
    ap.add_argument("--list-assets", action="store_true", help="打印资源文件路径与大小后退出")
    ap.add_argument("--version", action="version", version=APP_VERSION)
    return ap


def main(argv: Optional[List[str]] = None) -> int:
    ap = build_arg_parser()
    args = ap.parse_args(argv)

    if args.list_assets:
        d = resource_dir()
        print("assets:", d)
        for name in ("bootweb.uImage", "zx_bootweb_ctl", "zx_recv"):
            p = os.path.join(d, name)
            if os.path.isfile(p):
                print("  %-18s %8d B" % (name, os.path.getsize(p)))
            else:
                print("  %-18s MISSING" % name)
        return 0

    if args.cli:
        return cli_main(args)

    # 默认 GUI；无图形环境时退化为 CLI，方便 ssh 使用
    try:
        return gui_main(args.host, args.port)
    except Exception as e:
        print("无法启动图形界面（%s），改用命令行模式。" % e, file=sys.stderr)
        return cli_main(args)


if __name__ == "__main__":
    raise SystemExit(main())
