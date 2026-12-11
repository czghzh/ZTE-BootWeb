#!/usr/bin/env python3
"""协议级回归测试：不需要真机，用本机伪设备跑 check / 干跑 / 安装 / 进 BootWeb。

用法：
    cd mac-flasher
    python3 tests/test_protocol.py
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, ROOT)
sys.path.insert(0, HERE)

import flasher  # noqa: E402
import fake_device  # noqa: E402

PORT = 2323


def new_flasher():
    return flasher.Flasher(
        "127.0.0.1", PORT, "root", "admin",
        lambda s: None, lambda p, t: None,
    )


def test_detect_layout():
    f7610u = """dev:    size   erasesize  name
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
    assert flasher.detect_oem_layout(f7610u) == "F7610U"
    assert flasher.detect_oem_layout("mtd0: 00020000 00020000 \"x\"\n") is None


def main():
    fake_device.start(PORT)

    fake_device.reset()
    info = new_flasher().check()
    assert info["state"] == "oem", info
    assert info["model"] == "F7610U", info
    print("[1/4] check OK")

    fake_device.reset()
    new_flasher().install(verify_only=True)
    assert len(fake_device.state["files"]) == 2, fake_device.state["files"].keys()
    print("[2/4] verify-only OK")

    fake_device.reset()
    flasher.Flasher.wait_bootweb_up = lambda self, timeout_s=60.0: 1.0
    new_flasher().install(verify_only=False)
    print("[3/4] install OK")

    fake_device.reset()
    flasher.http_has_bootweb = lambda host, timeout=1.0: False
    new_flasher().enter_bootweb()
    print("[4/4] enter_bootweb OK")

    print("PROTOCOL TESTS OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
