#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Toolless BootWeb + PonWrt Telnet installer for ZTE F7610U / F4610U.
Connects to OEM Telnet (default 192.168.1.1:23), backs up mtd0..mtd6,
flashes factory-ubi.bin to mtd8, installs BootWeb into mtd6, and sets
the protected U-Boot env in mtd1+0xA0000.
"""

import argparse
import os
import re
import socket
import sys
import time
import urllib.request
import zlib

RECV_PORT = 39527
IAC, DONT, DO, WONT, WILL, SB, SE = 255, 254, 253, 252, 251, 250, 240
MTD_NAMES = [
    "bootrom",
    "u-boot",
    "others",
    "parameter-tags",
    "wlan",
    "usercfg",
    "middleware",
]


class TelnetShell:
    def __init__(self, host: str, port: int, timeout: float = 8.0):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.settimeout(0.25)
        self.buf = ""
        self._cmd_seq = 0

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass

    def _pump(self, wait_s: float = 0.2) -> None:
        deadline = time.monotonic() + wait_s
        while time.monotonic() < deadline:
            try:
                raw = self.sock.recv(4096)
            except socket.timeout:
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

    def read_until(self, patterns, timeout: float = 8.0) -> str:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            for idx, pat in enumerate(patterns):
                if pat in self.buf:
                    pos = self.buf.find(pat) + len(pat)
                    self.buf = self.buf[pos:]
                    return pat
            self._pump(0.15)
        raise TimeoutError(f"Timed out waiting for {patterns!r}; buffer={self.buf[-200:]!r}")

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

    def exec_cmd(self, cmd: str, timeout: float = 30.0) -> tuple[int, str]:
        self._cmd_seq += 1
        tag = f"__ZXBW_{self._cmd_seq}_{os.getpid()}__"
        beg = f"B{tag}"
        end = f"E{tag}:"
        # Split with empty quotes on shell side so terminal echo never matches beg/end
        line = f'echo B""{tag}; {cmd}; echo E""{tag}:$?\n'
        self.buf = ""
        self.sock.sendall(line.encode())

        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if end in self.buf:
                b_idx = self.buf.find(beg)
                e_idx = self.buf.find(end, b_idx if b_idx >= 0 else 0)
                if b_idx >= 0 and e_idx > b_idx:
                    # Wait briefly for digits after ':'
                    after = self.buf[e_idx + len(end) :]
                    m = re.match(r"(\d+)", after)
                    if m:
                        body = self.buf[b_idx + len(beg) : e_idx].lstrip("\n")
                        self.buf = after[m.end() :]
                        self._pump(0.05)
                        return int(m.group(1)), body
            self._pump(0.1)
        raise TimeoutError(f"Command timeout ({timeout}s): {cmd}\nTail={self.buf[-300:]!r}")

    def write_raw(self, text: str) -> None:
        self.sock.sendall(text.encode())


def inject_zx_recv(tn: TelnetShell, zx_recv_bytes: bytes) -> None:
    rc, _ = tn.exec_cmd("rm -f /upgtempfile/zx_recv && : > /upgtempfile/zx_recv", timeout=8.0)
    if rc != 0:
        raise RuntimeError("Failed creating /upgtempfile/zx_recv")

    for off in range(0, len(zx_recv_bytes), 96):
        chunk = zx_recv_bytes[off : off + 96]
        parts = ["printf '"]
        for b in chunk:
            if b == 37:
                parts.append("%%")
            elif 32 <= b <= 126 and b not in (39, 92):
                parts.append(chr(b))
            else:
                parts.append(f"\\x{b:02x}")
        parts.append("' >> /upgtempfile/zx_recv")
        rc, out = tn.exec_cmd("".join(parts), timeout=8.0)
        if rc != 0:
            raise RuntimeError(f"zx_recv chunk failed at off={off}: {out}")

    rc, out = tn.exec_cmd(
        f"chmod 755 /upgtempfile/zx_recv && ls -l /upgtempfile/zx_recv && "
        f"iptables -D INPUT -p tcp --dport {RECV_PORT} -j ACCEPT 2>/dev/null || true; "
        f"iptables -I INPUT -p tcp --dport {RECV_PORT} -j ACCEPT 2>/dev/null || true",
        timeout=8.0,
    )
    if rc != 0 or str(len(zx_recv_bytes)) not in out:
        raise RuntimeError(f"zx_recv size check failed: {out}")


def push_file(tn: TelnetShell, host: str, remote_name: str, data: bytes) -> None:
    crc_hex = f"{zlib.crc32(data) & 0xFFFFFFFF:08x}"
    rc, out = tn.exec_cmd(
        f"killall zx_recv 2>/dev/null || true; "
        f"( /upgtempfile/zx_recv {RECV_PORT} /upgtempfile/{remote_name} </dev/null >/dev/null 2>&1 & )",
        timeout=8.0,
    )
    if rc != 0:
        raise RuntimeError(f"Failed starting zx_recv for {remote_name}: {out}")

    sock = None
    for _ in range(30):
        try:
            sock = socket.create_connection((host, RECV_PORT), timeout=0.5)
            break
        except OSError:
            time.sleep(0.1)
    if sock is None:
        raise RuntimeError(f"Cannot connect to {host}:{RECV_PORT} for {remote_name}")

    sock.settimeout(30.0)
    sent = 0
    while sent < len(data):
        chunk = data[sent : sent + 65536]
        sock.sendall(chunk)
        sent += len(chunk)
    sock.shutdown(socket.SHUT_WR)

    reply = b""
    while True:
        buf = sock.recv(256)
        if not buf:
            break
        reply += buf
    sock.close()

    reply_s = reply.decode("ascii", "replace").strip()
    expect = f"{len(data)} {crc_hex}"
    if reply_s != expect:
        raise RuntimeError(f"CRC mismatch on {remote_name}: expected {expect!r}, got {reply_s!r}")


def pull_mtd_partition(tn: TelnetShell, host: str, mtd_idx: int, out_path: str) -> bytes:
    rc, out = tn.exec_cmd(
        f"rm -f /upgtempfile/send.out; killall zx_bootweb_ctl 2>/dev/null || true; "
        f"( /upgtempfile/zx_bootweb_ctl tcp-send {RECV_PORT} /dev/mtd{mtd_idx} >/upgtempfile/send.out 2>&1 & )",
        timeout=8.0,
    )
    if rc != 0:
        raise RuntimeError(f"Failed starting tcp-send for /dev/mtd{mtd_idx}: {out}")

    sock = None
    for _ in range(30):
        try:
            sock = socket.create_connection((host, RECV_PORT), timeout=0.5)
            break
        except OSError:
            time.sleep(0.1)
    if sock is None:
        raise RuntimeError(f"Cannot connect to {host}:{RECV_PORT} to pull mtd{mtd_idx}")

    sock.settimeout(30.0)
    chunks = []
    while True:
        buf = sock.recv(65536)
        if not buf:
            break
        chunks.append(buf)
    sock.close()
    data = b"".join(chunks)

    # Wait briefly for device side to flush /upgtempfile/send.out
    time.sleep(0.1)
    rc, s_out = tn.exec_cmd("cat /upgtempfile/send.out", timeout=8.0)
    if rc != 0:
        raise RuntimeError(f"Failed reading send.out for mtd{mtd_idx}")
    crc_hex = f"{zlib.crc32(data) & 0xFFFFFFFF:08x}"
    expect = f"{len(data)} {crc_hex}"
    if s_out.strip() != expect:
        raise RuntimeError(f"Backup CRC mismatch on mtd{mtd_idx}: device={s_out.strip()!r}, host={expect!r}")

    with open(out_path, "wb") as f:
        f.write(data)
    return data


def wait_bootweb_up(host: str, timeout_s: float = 60.0) -> float:
    t0 = time.monotonic()
    time.sleep(8.0)
    deadline = t0 + timeout_s
    while time.monotonic() < deadline:
        try:
            with urllib.request.urlopen(f"http://{host}/", timeout=2.0) as resp:
                html = resp.read(8192).decode("utf-8", "replace")
                if "BootWeb" in html:
                    return time.monotonic() - t0
        except Exception:
            pass
        time.sleep(1.2)
    raise TimeoutError(f"BootWeb HTTP did not come up within {timeout_s}s")


def wait_ponwrt_up(host: str, timeout_s: float = 120.0) -> float:
    t0 = time.monotonic()
    time.sleep(10.0)
    deadline = t0 + timeout_s
    while time.monotonic() < deadline:
        try:
            with urllib.request.urlopen(f"http://{host}/", timeout=2.0) as resp:
                html = resp.read(8192).decode("utf-8", "replace")
                if ("luci" in html or "PonWrt" in html) and "BootWeb" not in html:
                    return time.monotonic() - t0
        except Exception:
            pass
        time.sleep(1.5)
    raise TimeoutError(f"PonWrt HTTP did not come up within {timeout_s}s")


def main() -> int:
    here = os.path.dirname(os.path.abspath(__file__))
    repo_root = os.path.dirname(here)
    ap = argparse.ArgumentParser(description="Install BootWeb (and optional PonWrt UBI) on F7610U via OEM Telnet")
    ap.add_argument("--host", default="192.168.1.1")
    ap.add_argument("--port", type=int, default=23)
    ap.add_argument("--user", default="root")
    ap.add_argument("--password", default="Zte521")
    ap.add_argument("--ubi", default="", help="Optional path to factory-ubi.bin (default: install BootWeb only)")
    ap.add_argument("--backup-dir", default=os.path.join(here, "backups"))
    ap.add_argument("--skip-backup", action="store_true")
    ap.add_argument("--no-reboot", action="store_true")
    args = ap.parse_args()

    bootweb_uimage = os.path.join(here, "bootweb.uImage")
    ctl_bin = os.path.join(here, "ctl", "zx_bootweb_ctl")
    zx_recv_bin = os.path.join(repo_root, "windows-flasher", "zx_recv")

    for p in (bootweb_uimage, ctl_bin, zx_recv_bin):
        if not os.path.isfile(p):
            print(f"ERROR: missing required file: {p}", file=sys.stderr)
            return 1

    bw_data = open(bootweb_uimage, "rb").read()
    ctl_data = open(ctl_bin, "rb").read()
    recv_data = open(zx_recv_bin, "rb").read()

    ubi_data = None
    if args.ubi:
        if not os.path.isfile(args.ubi):
            print(f"ERROR: missing UBI file: {args.ubi}", file=sys.stderr)
            return 1
        ubi_data = open(args.ubi, "rb").read()
        if ubi_data[:4] != b"UBI#":
            print("ERROR: UBI image missing UBI# magic", file=sys.stderr)
            return 1
        for off in range(0, len(ubi_data) - 131071, 131072):
            if ubi_data[off + 5 : off + 8] == b"EOF":
                print("ERROR: UBI image contains deprecated EOF marker!", file=sys.stderr)
                return 1

    print(f"[1/6] Connecting OEM Telnet {args.host}:{args.port} ...")
    tn = TelnetShell(args.host, args.port)
    try:
        tn.login(args.user, args.password)
        rc, mtd_txt = tn.exec_cmd("cat /proc/mtd", timeout=8.0)
        if rc != 0 or 'mtd1: 000e0000' not in mtd_txt or '"u-boot"' not in mtd_txt \
                or 'mtd6: 00100000' not in mtd_txt or '"middleware"' not in mtd_txt \
                or 'mtd8: 03000000' not in mtd_txt or '"kernel2"' not in mtd_txt:
            raise RuntimeError(f"Unexpected /proc/mtd layout:\n{mtd_txt}")
        print("[OK] Verified F7610U /proc/mtd (mtd1, mtd6, mtd8).")

        print(f"[2/6] Injecting zx_recv ({len(recv_data)} B) & pushing BootWeb tools ...")
        inject_zx_recv(tn, recv_data)
        push_file(tn, args.host, "zx_bootweb_ctl", ctl_data)
        push_file(tn, args.host, "bootweb.uImage", bw_data)
        rc, out = tn.exec_cmd("chmod 755 /upgtempfile/zx_bootweb_ctl", timeout=5.0)
        if rc != 0:
            raise RuntimeError(f"chmod zx_bootweb_ctl failed: {out}")

        if not args.skip_backup:
            os.makedirs(args.backup_dir, exist_ok=True)
            print(f"[3/6] Backing up mtd1..mtd6 to {args.backup_dir} ...")
            for idx, name in enumerate(MTD_NAMES):
                if idx == 0:
                    # OEM kernel blocks userspace read on /dev/mtd0 (bootrom)
                    rc_chk, _ = tn.exec_cmd("md5sum /dev/mtd0 >/dev/null 2>&1", timeout=5.0)
                    if rc_chk != 0:
                        print("  [SKIP] mtd0 (bootrom): read-protected by OEM kernel (untouched)")
                        continue
                dst = os.path.join(args.backup_dir, f"mtd{idx}_{name}.bin")
                blob = pull_mtd_partition(tn, args.host, idx, dst)
                print(f"  [OK] mtd{idx} ({name}): {len(blob)} B, CRC32={zlib.crc32(blob)&0xFFFFFFFF:08x}")
                if idx == 1:
                    code_part = blob[:0xA0000]
                    if len(blob) != 0xE0000 or code_part.count(0xFF) == len(code_part):
                        raise RuntimeError("mtd1 backup looks invalid/erased!")
        else:
            print("[3/6] Skipping mtd0..mtd6 backup (--skip-backup).")

        if ubi_data is not None:
            print(f"[4/6] Pushing & flashing PonWrt UBI to mtd8 ({len(ubi_data)} B) ...")
            push_file(tn, args.host, "ponwrt-factory-ubi.bin", ubi_data)
            rc, out = tn.exec_cmd(
                "ubiformat /dev/mtd8 -y -f /upgtempfile/ponwrt-factory-ubi.bin",
                timeout=120.0,
            )
            if rc != 0:
                raise RuntimeError(f"ubiformat mtd8 failed (rc={rc}):\n{out}")
            print("[OK] ubiformat mtd8 completed cleanly.")
        else:
            print("[4/6] Skipping mtd8 flash.")

        print("[5/6] Installing BootWeb to mtd6 and configuring mtd1+0xA0000 env ...")
        rc, out = tn.exec_cmd("/upgtempfile/zx_bootweb_ctl install /upgtempfile/bootweb.uImage", timeout=30.0)
        if rc != 0:
            raise RuntimeError(f"zx_bootweb_ctl install failed (rc={rc}):\n{out}")
        print(out.strip())

        if ubi_data is not None:
            rc, m_out = tn.exec_cmd("/upgtempfile/zx_bootweb_ctl owrt", timeout=8.0)
            if rc != 0:
                raise RuntimeError(f"zx_bootweb_ctl owrt failed (rc={rc}):\n{m_out}")
            expect_mode = "boot_mode: owrt"
        else:
            expect_mode = "boot_mode: bootweb"

        rc, st_out = tn.exec_cmd("/upgtempfile/zx_bootweb_ctl status", timeout=8.0)
        if rc != 0 or expect_mode not in st_out or "bootweb: installed (mtd6)" not in st_out:
            raise RuntimeError(f"Post-install status check failed:\n{st_out}")
        print("[OK] zx_bootweb_ctl status:\n" + st_out.strip())

        tn.exec_cmd(
            "rm -f /upgtempfile/zx_recv /upgtempfile/zx_bootweb_ctl "
            "/upgtempfile/bootweb.uImage /upgtempfile/ponwrt-factory-ubi.bin "
            "/upgtempfile/send.out",
            timeout=8.0,
        )

        if args.no_reboot:
            print("[6/6] Installation complete (--no-reboot set).")
            return 0

        if ubi_data is not None:
            print("[6/6] Rebooting directly into PonWrt (expected ~55-65s) ...")
        else:
            print("[6/6] Rebooting into BootWeb recovery console (expected ~20-25s) ...")
        tn.write_raw("sync; reboot\n")
        time.sleep(1.5)
    finally:
        tn.close()

    if ubi_data is not None:
        elapsed = wait_ponwrt_up(args.host, timeout_s=120.0)
        print(f"[DONE] PonWrt is online at http://{args.host}/ in {elapsed:.1f}s!")
    else:
        elapsed = wait_bootweb_up(args.host, timeout_s=60.0)
        print(f"[DONE] BootWeb Web Recovery is online at http://{args.host}/ in {elapsed:.1f}s! Open it in your browser to flash firmware.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
