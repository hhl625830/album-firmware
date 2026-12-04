#!/usr/bin/env python3
"""
serial_repl.py — 设备串口控制台交互助手（调试用，非产品功能）

用途：ESP32-S31 相框的 UART0 控制台会在**每次开串口/触发重启后短暂出现**
`repl_ready`，窗口约 2s。本脚本封装可靠流程：
  1) 可选：拉 DTR/RTS 触发重启（open 串口常会让板子重启，等它走完）
  2) 等待 `repl_ready` 出现
  3) 依次发命令，收集每条命令的回显（到下一个提示符或超时）

用法：
  python3 firmware/test/serial_repl.py --reboot net sn url
  python3 firmware/test/serial_repl.py --no-reboot 'set_interval 30000' slideshow
  python3 firmware/test/serial_repl.py --reboot --wait 45 help

说明：
  - 所有命令走 UART0（/dev/cu.SLAB_USBtoUART），115200。
  - 只做「发命令 + 收日志」，不解析业务语义；判断交给调用方/人。
"""
import argparse
import re
import serial
import sys
import time

DEFAULT_PORT = '/dev/cu.SLAB_USBtoUART'
BAUD = 115200


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('commands', nargs='*', help='要依次发送的命令')
    ap.add_argument('--port', default=DEFAULT_PORT)
    ap.add_argument('--baud', type=int, default=BAUD)
    ap.add_argument('--reboot', action='store_true', help='发命令前触发重启（默认触发）')
    ap.add_argument('--no-reboot', dest='reboot', action='store_false')
    ap.set_defaults(reboot=True)
    ap.add_argument('--wait', type=float, default=45, help='等待 repl_ready 的秒数')
    ap.add_argument('--cmd-gap', type=float, default=1.2, help='每条命令后的收集秒数')
    args = ap.parse_args()

    try:
        s = serial.Serial(args.port, args.baud, timeout=0.3)
    except Exception as e:
        print(f'OPEN_FAIL {e}')
        return 2

    if args.reboot:
        # 触发 ESP32 复位：拉低 DTR/RTS 再放开
        s.dtr = False
        s.rts = False
        time.sleep(0.3)
        s.dtr = True
        s.rts = True
    s.reset_input_buffer()

    t0 = time.time()
    ready = False
    banner = ''
    while time.time() - t0 < args.wait:
        d = s.read(8192).decode('utf-8', 'ignore')
        if d:
            banner += d
            if len(banner) > 20000:
                banner = banner[-10000:]
            if 'repl_ready' in d:
                ready = True
                break
        time.sleep(0.05)

    if not ready:
        print('REPL_TIMEOUT 未等到 repl_ready')
        print('---最后日志---')
        print(banner[-1500:])
        s.close()
        return 3

    # 等提示符稳定
    time.sleep(0.3)
    s.reset_input_buffer()
    print('REPL_READY')

    for i, cmd in enumerate(args.commands):
        s.write((cmd + '\n').encode('utf-8'))
        s.flush()
        resp = ''
        until = time.time() + args.cmd_gap
        while time.time() < until:
            d = s.read(8192).decode('utf-8', 'ignore')
            if d:
                resp += d
                # 若看到新的提示符且已有内容，提前收
                if resp.strip().endswith('>') and len(resp) > len(cmd) + 2:
                    break
        print(f'=== CMD[{i}] {cmd} ===')
        # 过滤掉回显命令本身那一行，让输出干净
        lines = resp.splitlines()
        clean = []
        for ln in lines:
            if ln.strip() == cmd.strip():
                continue
            clean.append(ln)
        print('\n'.join(clean).strip())
        print()

    s.close()
    return 0


if __name__ == '__main__':
    sys.exit(main())
