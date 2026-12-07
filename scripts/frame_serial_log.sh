#!/usr/bin/env bash
# frame_serial_log.sh — 相框串口日志常驻采集。
#
# 为什么需要它：固件只在**收到命令**时打日志（cmd_exec stage=accepted/acked 等），
# 平时静默。出问题时如果没人一直在采，现场就没了 —— 反复踩过「事后想复现但
# 日志没留」的坑。
#
# 行为：等串口出现即开始采，断开后回到等待；只读设备，不写板子、不发命令。
# 注意：打开串口可能让板子复位一次（DTR 抖动），这是正常的。
#
# 用法：
#   bash scripts/frame_serial_log.sh                      # 自动发现串口
#   PORT=/dev/cu.usbserial-140 bash scripts/frame_serial_log.sh
#   LOG=/tmp/frame.log bash scripts/frame_serial_log.sh
#
# 常见串口名：CP210x → /dev/cu.SLAB_USBtoUART；CH34x → /dev/cu.wchusbserial*；
# ESP32-S3 原生 USB → /dev/cu.usbmodem*；CP2102N → /dev/cu.usbserial-*
#
# 2026-12-07 改：原来用 `stty ... raw` + `cat` 采集，在 macOS 上读出来是乱码
# （同一端口用 pyserial 读是干净的中文/ASCII）。乱码的日志等于没采，所以换成
# pyserial 读。不再手工动 DTR/RTS —— 那会额外制造一次复位。
set -u

LOG="${LOG:-/tmp/frame_serial.log}"
BAUD="${BAUD:-115200}"
PORT="${PORT:-}"

: > "$LOG"

# pyserial 优先用 IDF 自带的环境（一定装了）；装不到就退到系统 python3
PY=""
for cand in \
  "${IDF_PYTHON_ENV_PATH:-}/bin/python" \
  "$HOME/.espressif/python_env/idf6.1_py3.14_env/bin/python" \
  python3
do
  [ -x "$cand" ] || [ "$cand" = "python3" ] || continue
  if "$cand" -c 'import serial' >/dev/null 2>&1; then PY="$cand"; break; fi
done

if [ -z "$PY" ]; then
  echo "!! 找不到带 pyserial 的 python。请先 source ~/.espressif/v6.1/esp-idf/export.sh，或 pip install pyserial" | tee -a "$LOG"
  exit 1
fi

exec "$PY" - "$LOG" "$BAUD" "$PORT" <<'PY'
import glob
import sys
import time

log_path, baud, forced = sys.argv[1], int(sys.argv[2]), sys.argv[3]

PATTERNS = (
    '/dev/cu.usbmodem*',
    '/dev/cu.wchusbserial*',
    '/dev/cu.SLAB_USBtoUART*',
    '/dev/cu.usbserial*',
)


def stamp():
    return time.strftime('%H:%M:%S')


def find_port():
    if forced:
        return forced
    for pat in PATTERNS:
        hits = sorted(glob.glob(pat))
        if hits:
            return hits[0]
    return None


def note(msg):
    with open(log_path, 'a', encoding='utf-8') as f:
        f.write(msg + '\n')


note('=== 等待串口 %s  baud=%d  log=%s ===' % (stamp(), baud, log_path))

import serial  # noqa: E402  （上层已确认可用）

while True:
    dev = find_port()
    if not dev:
        time.sleep(2)
        continue

    try:
        port = serial.Serial(dev, baud, timeout=0.5)
    except Exception as exc:  # 端口被别的进程占着、或刚拔掉
        note('!! 打不开 %s：%s（2s 后重试）' % (dev, exc))
        time.sleep(2)
        continue

    note('=== 已连接 %s 开始采集 %s ===' % (dev, stamp()))
    try:
        while True:
            chunk = port.read(4096)
            if chunk:
                # 追加写 + 立即 flush：拔线/断电时已采到的不会丢
                with open(log_path, 'ab') as f:
                    f.write(chunk)
                    f.flush()
    except Exception as exc:
        note('=== 读中断 %s：%s ===' % (stamp(), exc))
    finally:
        try:
            port.close()
        except Exception:
            pass

    time.sleep(1)
PY
