#!/usr/bin/env python3
"""
ble_chain_watch.py — 后台监听相框 UART0 日志，抓配网全链事件（调试用）。

放项目目录而非 /tmp：/tmp 会被系统清理，之前监听脚本消失导致"以为在监听其实没有"。

与 serial_repl.py 的区别：
  - 只被动读，不拉 DTR/RTS、不重启设备（监听期间反复重启会打断配网）
  - 追加写日志，不覆盖——多次启动不会丢之前的事件
  - 启动即打印横幅到日志，便于确认"这次确实在听"

用法：
  python3 firmware/test/ble_chain_watch.py                    # 默认监听 30 分钟
  python3 firmware/test/ble_chain_watch.py --duration 1800 --out /tmp/ble_chain.log
"""
import argparse
import datetime
import os
import sys
import time

import serial

DEFAULT_PORT = '/dev/cu.SLAB_USBtoUART'
DEFAULT_OUT = '/tmp/ble_chain.log'
BAUD = 115200
# 只关心这些关键词，其余丢弃，避免日志被 telemetry/轮播刷爆
INTEREST = (
    'connected', 'disconnected', 'mtu', 'notify_subscribed',
    'info_notify', 'info_read', 'cred_write', 'pair_write',
    'net_up', 'claim', 'GOT_IP', 'prov_', 'EV_NET', 'app_ble',
    'app_pair', 'app_net', 'ssid', 'repl_ready',
)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--port', default=DEFAULT_PORT)
    ap.add_argument('--baud', type=int, default=BAUD)
    ap.add_argument('--duration', type=float, default=1800, help='监听秒数')
    ap.add_argument('--out', default=DEFAULT_OUT)
    args = ap.parse_args()

    try:
        # 不拉 DTR/RTS：仅打开读取。dsrdtr/rtscts 关闭，避免 open 触发重启
        s = serial.Serial(args.port, args.baud, timeout=0.3, dsrdtr=False, rtscts=False)
    except Exception as e:
        print('OPEN_FAIL', e, flush=True)
        return 2

    banner = '\n=== WATCH START %s port=%s duration=%.0fs ===\n' % (
        datetime.datetime.now().strftime('%Y-%m-%d %H:%M:%S'), args.port, args.duration)
    with open(args.out, 'a') as f:
        f.write(banner)
        f.flush()

    t0 = time.time()
    buf = b''
    try:
        while time.time() - t0 < args.duration:
            try:
                chunk = s.read(4096)
            except Exception:
                chunk = b''
            if not chunk:
                continue
            buf += chunk
            while b'\n' in buf:
                line, buf = buf.split(b'\n', 1)
                text = line.decode('utf-8', 'replace').rstrip('\r')
                if not text:
                    continue
                if any(k in text for k in INTEREST):
                    ts = datetime.datetime.now().strftime('%H:%M:%S')
                    with open(args.out, 'a') as f:
                        f.write('[%s] %s\n' % (ts, text))
                        f.flush()
    finally:
        s.close()
        with open(args.out, 'a') as f:
            f.write('=== WATCH END %s ===\n' % datetime.datetime.now().strftime('%H:%M:%S'))
            f.flush()
    return 0


if __name__ == '__main__':
    sys.exit(main())
