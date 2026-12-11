#!/usr/bin/env python3
"""Minimal fake ZTE OEM Telnet device for testing mac-flasher protocol."""
import re, socket, threading, zlib, sys, time

MTD = """dev:    size   erasesize  name
mtd0: 00020000 00020000 "bootrom"
mtd1: 000e0000 00020000 "u-boot"
mtd2: 00020000 00020000 "others"
mtd3: 00020000 00020000 "parameter-tags"
mtd4: 00040000 00020000 "wlan"
mtd5: 00080000 00020000 "usercfg"
mtd6: 00100000 00020000 "middleware"
mtd7: 02300000 00020000 "kernel1"
mtd8: 03000000 00020000 "kernel2"
"""

state = {"zx_recv": bytearray(), "files": {}, "installed": True, "mode": "bootweb"}
lock = threading.Lock()

def recv_listener(port, path, files):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", port)); srv.listen(1)
    conn, _ = srv.accept()
    data = bytearray()
    while True:
        b = conn.recv(65536)
        if not b: break
        data += b
    crc = zlib.crc32(data) & 0xFFFFFFFF
    files[path] = bytes(data)
    conn.sendall(("%d %08x\n" % (len(data), crc)).encode())
    conn.close(); srv.close()

def decode_printf(s):
    out = bytearray(); i = 0
    while i < len(s):
        if s[i] == "%" and i+1 < len(s) and s[i+1] == "%":
            out.append(37); i += 2
        elif s[i] == "\\" and i+3 < len(s) and s[i+1] == "x":
            out.append(int(s[i+2:i+4], 16)); i += 4
        else:
            out.append(ord(s[i])); i += 1
    return bytes(out)

def handle(conn):
    try:
        _handle(conn)
    except (ConnectionResetError, OSError):
        pass


def _handle(conn):
    def send(b):
        conn.sendall(b if isinstance(b, bytes) else b.encode())
    send("login: ")
    f = conn.makefile("rb")
    f.readline()
    send("Password: "); f.readline(); send("\r\n# ")
    while True:
        line = f.readline()
        if not line: break
        line = line.decode("utf-8", "replace").rstrip("\n")
        m = re.search(r'echo B""(__ZXBW_\d+_\d+__); (.*); echo E""\1:\$\?$', line)
        if not m:
            continue
        tag, cmd = m.group(1), m.group(2)
        rc, out = 0, ""
        if cmd.startswith("cat /proc/mtd"):
            out = MTD
        elif cmd.startswith("printf '"):
            payload = cmd[8:cmd.rfind("' >> /tmp/zx_recv")]
            with lock:
                state["zx_recv"] += decode_printf(payload)
        elif cmd.startswith("chmod 755 /tmp/zx_recv && ls -l"):
            out = "-rwxr-xr-x    1 root     root         %d /tmp/zx_recv\n" % len(state["zx_recv"])
        elif cmd.startswith("killall zx_recv"):
            m2 = re.search(r'zx_recv\s+\d+\s+(/tmp/\S+)', cmd)
            path = m2.group(1) if m2 else "/tmp/file"
            threading.Thread(target=recv_listener, args=(18089, path, state["files"]), daemon=True).start()
        elif cmd.startswith("/tmp/zx_bootweb_ctl install"):
            out = "install: ok\n"
        elif cmd.startswith("/tmp/zx_bootweb_ctl status"):
            out = "boot_mode: %s\nbootweb: installed (mtd6)\n" % state["mode"]
        elif cmd.startswith("/tmp/zx_bootweb_ctl bootweb"):
            state["mode"] = "bootweb"; out = "boot_mode set: bootweb\n"
        elif cmd.startswith("sync; reboot"):
            pass
        send("B%s%s\nE%s:%d\n# " % (tag, out, tag, rc))
    conn.close()

def reset():
    with lock:
        state["zx_recv"] = bytearray()
        state["files"].clear()
        state["mode"] = "bootweb"


def _serve(srv):
    while True:
        conn, _ = srv.accept()
        threading.Thread(target=handle, args=(conn,), daemon=True).start()


def start(port=2323):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", port)); srv.listen(5)
    threading.Thread(target=_serve, args=(srv,), daemon=True).start()
    return srv


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 2323
    start(port)
    print("fake device on %d" % port, flush=True)
    while True:
        time.sleep(3600)

if __name__ == "__main__":
    main()
