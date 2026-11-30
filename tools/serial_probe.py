#!/usr/bin/env python3
"""Poke the PION/1 USB console and print whatever comes back.

Usage: serial_probe.py [--port /dev/ttyACM0] [--keys m+bmq] [--wait 0.6]
"""
import argparse
import time

import serial


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="/dev/ttyACM0")
    ap.add_argument("--keys", default="m+mbp")
    ap.add_argument("--wait", type=float, default=0.6)
    args = ap.parse_args()

    with serial.Serial(args.port, 115200, timeout=0.2) as port:
        time.sleep(0.4)
        port.reset_input_buffer()
        for key in args.keys:
            port.write(key.encode())
            port.flush()
            time.sleep(args.wait)
            data = port.read(4096)
            text = data.decode("utf-8", "replace")
            print(f"--- key {key!r} -> {len(data)} bytes ---")
            if text:
                print(text.rstrip())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
