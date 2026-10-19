#!/usr/bin/env python3
"""board_cli.py — 通过串口向板子发一条命令并收集输出（bring-up 用）。

用法:
    python3 tools/board_cli.py /dev/cu.usbserial-2110 netinfo
    python3 tools/board_cli.py /dev/cu.usbserial-2110 phydump 4
    python3 tools/board_cli.py /dev/cu.usbserial-2110 --raw "ethloop" 8

参数: <port> <command> [collect_seconds]
      不给 command 时只读取当前输出（用于观察开机/后台日志）。
"""
import sys
import time

import serial


def main() -> int:
    if len(sys.argv) < 2:
        print(__doc__)
        return 2

    port = sys.argv[1]
    args = [a for a in sys.argv[2:]]
    raw = False
    if args and args[0] == "--raw":
        raw = True
        args = args[1:]

    cmd = args[0] if args else None
    seconds = float(args[1]) if len(args) > 1 else 3.0

    try:
        ser = serial.Serial(port, baudrate=115200, bytesize=8,
                            parity=serial.PARITY_NONE, stopbits=1,
                            timeout=0.2, write_timeout=1.0)
    except Exception as exc:  # noqa: BLE001
        print(f"[ERR] 打不开串口 {port}: {exc}")
        print("      可能被串口终端占用（请先关掉串口监视器/终端）")
        return 1

    out = bytearray()

    def drain(duration: float) -> None:
        end = time.monotonic() + duration
        while time.monotonic() < end:
            chunk = ser.read(4096)
            if chunk:
                out.extend(chunk)

    try:
        ser.reset_input_buffer()
        drain(0.4)                     # 先看当前有没有输出
        if cmd is not None:
            ser.write(b"\r\n")
            ser.flush()
            drain(0.2)
            payload = cmd.encode() + (b"\r\n" if not raw else b"\r\n")
            ser.write(payload)
            ser.flush()
        drain(seconds)
    finally:
        ser.close()

    text = out.decode("utf-8", errors="replace")
    print(text)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
