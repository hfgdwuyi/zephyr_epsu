#!/usr/bin/env python3
"""exp_refclk.py — 验证 REF_CLK_SEL=1（PHY 内部生成 RMII 参考）是否能修好发送。

步骤:
  1) 读当前 CTRL2 并设为 REF_CLK_SEL=1
  2) 等 2s 让 PHY 稳定
  3) ethloop（PHY 内部环回）：能收到自己的帧 => PHY 已能采样 TX
  4) ethmmc + 主机 ping：帧是否真的上了线
  5) 若成功，提示保留；失败则自动 refclk 0 回滚

用法: python3 tools/exp_refclk.py /dev/cu.XXX [host_ip] [board_ip]
"""
import subprocess
import sys
import time

import serial

PORT = sys.argv[1] if len(sys.argv) > 1 else "/dev/cu.usbserial-2110"
BOARD_IP = sys.argv[3] if len(sys.argv) > 3 else "192.168.1.100"


def host(cmd):
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=20)
        return (p.stdout or "") + (p.stderr or "")
    except Exception as exc:  # noqa: BLE001
        return f"[host failed] {exc}"


def main() -> int:
    ser = serial.Serial(PORT, 115200, timeout=0.2, write_timeout=1.0)

    def drain(sec):
        buf = bytearray()
        end = time.monotonic() + sec
        while time.monotonic() < end:
            chunk = ser.read(8192)
            if chunk:
                buf.extend(chunk)
        return buf.decode("utf-8", errors="replace")

    def run(cmd, sec):
        ser.reset_input_buffer()
        ser.write(b"\r\n")
        ser.flush()
        drain(0.2)
        ser.write(cmd.encode() + b"\r\n")
        ser.flush()
        return drain(sec)

    ok = False
    try:
        print("===== 1) 设为 REF_CLK_SEL=1 =====")
        out = run("refclk 1", 2.0)
        print(out)

        time.sleep(2.0)
        print("===== 2) ethloop（关键判据）=====")
        out = run("ethloop", 10.0)
        print(out)
        ok = "ETH-LOOP-RESULT: OK" in out

        print("===== 3) ethmmc + 主机 ping =====")
        print(run("ethmmc", 6.0))
        print(host(["ping", "-c", "3", "-W", "2000", BOARD_IP]))
        print("--- arp ---")
        print(host(["arp", "-an"]))

        print("===== 4) 恢复现场 6s =====")
        print(drain(6.0))

        if ok:
            print("\n*** 结论: 环回通过 —— REF_CLK_SEL=1 修好了 PHY 的发送采样 ***")
        else:
            print("\n*** 环回仍失败 —— 回滚为 REF_CLK_SEL=0 ***")
            print(run("refclk 0", 2.0))
    finally:
        ser.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
