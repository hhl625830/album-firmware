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
set -u

LOG="${LOG:-/tmp/frame_serial.log}"
BAUD="${BAUD:-115200}"

: > "$LOG"
echo "=== 等待串口 $(date +%T)  baud=$BAUD  log=$LOG ===" >> "$LOG"

find_port() {
  if [ -n "${PORT:-}" ]; then
    echo "$PORT"
    return
  fi
  ls /dev/cu.usbmodem* /dev/cu.wchusbserial* /dev/cu.SLAB_USBtoUART* /dev/cu.usbserial* 2>/dev/null | head -1
}

while true; do
  DEV="$(find_port)"
  if [ -n "$DEV" ]; then
    echo "=== 已连接 $DEV 开始采集 $(date +%T) ===" >> "$LOG"
    # 8N1、关硬件流控：ESP32 的 UART 桥不接 RTS/CTS，开着会把输出吞掉
    stty -f "$DEV" "$BAUD" cs8 -cstopb -parenb -crtscts -ixon -ixoff raw 2>/dev/null
    cat "$DEV" >> "$LOG" 2>/dev/null
    echo "=== 断开 $(date +%T) ===" >> "$LOG"
    sleep 1
  else
    sleep 2
  fi
done
