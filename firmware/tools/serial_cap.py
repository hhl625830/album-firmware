#!/usr/bin/env python3
"""串口日志抓取 + 控制台命令注入（电子相册真机证据工具）。

为什么需要它：打开串口会复位板子，而 `app_console` 的 repl 要等启动完成后才就绪
（手册 §7.4：**必须等 `repl_ready` 再发命令**，早发的字节会被 bootloader 吃掉）。
本脚本打开串口 → 从头抓完整 boot 日志 → 见到 `repl_ready` 才按序注入命令，
日志原样落盘，作为 `elf=` 分组的真机证据。

用法：
  # 只抓日志（开串口即复位，从 boot 第一行开始）
  python3 tools/serial_cap.py -p /dev/cu.usbserial-140 -o /tmp/run.log --seconds 90

  # 抓日志 + 在 repl_ready 后依次注入命令（命令间留 0.4s 让输出打完）
  python3 tools/serial_cap.py -p /dev/cu.usbserial-140 -o /tmp/a.log --seconds 120 \
      --cmd "net" --cmd "unbind" --cmd "reboot"

  # 板子已在跑、不想再复位（会丢掉当前这次启动的 boot 日志）
  python3 tools/serial_cap.py -p ... -o ... --seconds 30 --no-reset
"""

import argparse
import sys
import time

try:
    import serial
except ImportError:
    sys.exit("需要 pyserial：用 ESP-IDF 的 python（~/.espressif/python_env/*/bin/python）")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("-p", "--port", required=True, help="串口设备，如 /dev/cu.usbserial-140")
    ap.add_argument("-b", "--baud", type=int, default=115200)
    ap.add_argument("-o", "--out", required=True, help="日志落盘路径")
    ap.add_argument("--seconds", type=float, default=60.0, help="抓取时长（默认 60s）")
    ap.add_argument("--cmd", action="append", default=[],
                    help="repl_ready 后依次发送的控制台命令，可多次指定")
    ap.add_argument("--no-reset", action="store_true",
                    help="不复位（保留 DTR/RTS），会丢掉当前启动的 boot 日志")
    args = ap.parse_args()

    ser = serial.Serial(args.port, args.baud, timeout=0.2)
    if args.no_reset:
        # ESP32 自动下载电路：DTR/RTS 不动，维持现状
        ser.setDTR(False)
        ser.setRTS(False)
        time.sleep(0.1)
    else:
        # classic reset（与 esptool 同一时序）：EN 拉低再放高，从 boot 第一行抓。
        # 实测仅靠 open() 不复位——板子会继续跑旧日志，抓不到 boot。
        ser.setDTR(False)   # IO0 = HIGH（不进下载模式）
        ser.setRTS(True)    # EN = LOW，芯片复位
        time.sleep(0.12)
        ser.setRTS(False)   # EN = HIGH，退出复位
        time.sleep(0.08)
        ser.reset_input_buffer()

    tail = b""
    pending = list(args.cmd)
    sent_at = 0.0
    started = time.time()
    deadline = started + args.seconds
    line_buf = b""
    # repl_ready 只出现一次，**必须用标志记住**：早先的写法在发完一条命令后清空
    # tail，条件就永远为假，后续命令一条都发不出去（实测踩过：只发了 `net`，
    # `wifi clear`/`unbind`/`reboot` 全被吞，设备看起来「没反应」）。
    repl_seen = False

    print(f"# port={args.port} baud={args.baud} out={args.out} "
          f"seconds={args.seconds} cmds={len(args.cmd)}", flush=True)

    with open(args.out, "wb", buffering=0) as f:
        while time.time() < deadline:
            chunk = ser.read(4096)
            if not chunk:
                continue
            f.write(chunk)
            tail = (tail + chunk)[-8192:]
            line_buf += chunk

            while b"\n" in line_buf:
                raw, line_buf = line_buf.split(b"\n", 1)
                sys.stdout.write(raw.decode("utf-8", "replace") + "\n")
            sys.stdout.flush()

            # repl 就绪后才发命令；一次只发一条，留时间让输出打完
            if not repl_seen and b"repl_ready" in tail:
                repl_seen = True
            if pending and repl_seen and (time.time() - sent_at) >= 0.4:
                cmd = pending.pop(0)
                ser.write((cmd + "\n").encode())
                ser.flush()
                sent_at = time.time()
                print(f"# >>> {cmd}", flush=True)

    ser.close()
    print(f"# done elapsed={time.time() - started:.1f}s "
          f"unsent={len(pending)}", flush=True)
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except KeyboardInterrupt:
        raise SystemExit(130)
