#!/usr/bin/env python3
"""bringup_probe.py — 一次做完以太网 bring-up 的板端+主机端验证。

顺序（先做不破坏链路的项）:
  1) netinfo        —— 链路 / ANLPAR / IPv4 / MAC / PHY 关键寄存器
  2) phydump        —— PHY 全寄存器快照
  3) 主机 ping+arp  —— 端到端连通性（会触发板子的 ARP 应答）
  4) ethmmc         —— 板子发 20 个广播帧，对比 MAC 硬件发送计数
  5) 主机 ping 复查
  6) ethloop        —— PHY 内部环回自检（会短暂断链，放最后）

用法: python3 tools/bringup_probe.py /dev/cu.XXX [host_ip] [board_ip]
"""
import re
import subprocess
import sys
import time

import serial

PORT = sys.argv[1] if len(sys.argv) > 1 else "/dev/cu.usbserial-2110"
HOST_IP = sys.argv[2] if len(sys.argv) > 2 else "192.168.1.10"
BOARD_IP = sys.argv[3] if len(sys.argv) > 3 else "192.168.1.100"

REPORT = []


def log(section: str, text: str) -> None:
    REPORT.append((section, text))
    print(f"\n===== {section} =====")
    print(text.rstrip())


def host(cmd: list[str]) -> str:
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=15)
        return (p.stdout or "") + (p.stderr or "")
    except Exception as exc:  # noqa: BLE001
        return f"[host cmd failed] {exc}"


def main() -> int:
    try:
        ser = serial.Serial(PORT, 115200, timeout=0.2, write_timeout=1.0)
    except Exception as exc:  # noqa: BLE001
        log("串口", f"[ERR] 打不开 {PORT}: {exc}")
        return 1

    def drain(sec: float) -> str:
        buf = bytearray()
        end = time.monotonic() + sec
        while time.monotonic() < end:
            chunk = ser.read(8192)
            if chunk:
                buf.extend(chunk)
        return buf.decode("utf-8", errors="replace")

    def run(cmd: str, sec: float) -> str:
        ser.reset_input_buffer()
        ser.write(b"\r\n")
        ser.flush()
        drain(0.2)
        ser.write(cmd.encode() + b"\r\n")
        ser.flush()
        return drain(sec)

    try:
        log("上电/后台输出（2s）", drain(2.0))

        log("netinfo", run("netinfo", 3.0))
        log("phydump", run("phydump", 4.0))

        log("主机侧：ARP 表 + ping", host(["arp", "-an"]) +
            "\n" + host(["ping", "-c", "3", "-W", "2000", BOARD_IP]))

        log("ethmmc（板子发 20 个广播帧）", run("ethmmc", 6.0))

        log("主机侧：ping 复查", host(["ping", "-c", "3", "-W", "2000", BOARD_IP]) +
            "\n--- arp ---\n" + host(["arp", "-an"]))

        log("ethloop（PHY 内部环回；会短暂断链）", run("ethloop", 10.0))
        log("环回后 6s 后台输出", drain(6.0))

        log("接口状态", host(["ifconfig", "en8"]))
    finally:
        ser.close()

    with open("docs/bringup_probe_report.txt", "w", encoding="utf-8") as fh:
        for section, text in REPORT:
            fh.write(f"===== {section} =====\n{text}\n\n")
    print("\n[报告已保存] docs/bringup_probe_report.txt")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
