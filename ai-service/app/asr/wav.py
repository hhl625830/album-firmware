"""asr/wav.py — WAV 头解析与校验（**纯函数**：无 IO、无时钟、无网络）。

为什么这里还要再校验一次（后端已经校验过）：
    ai-service 是**真正付钱**的那一层。一个畸形音频走到供应商那里，即使供应商
    返回 400，也已经产生一次请求与一条告警；更糟的情况是供应商"尽力识别"出一段
    噪声文本，后端就会把它当作用户说的话去检索。所以这里的校验不是重复劳动，
    而是「计费前的最后一道闸」。

与后端 voice-audio.ts 保持同一组契约值（16k / 16bit / mono / 200..10500ms）。
两边都写是刻意的：它们分属两个可独立部署的服务，靠共享常量文件反而会制造
一个「改了一边忘了另一边」的隐藏耦合。契约值写进两侧测试即可。

**不假设 fmt 块在 data 之前、不假设偏移 44**：见过带 LIST 块的 WAV，
硬编码偏移的解析器会把列表信息当 PCM 读出去 —— 症状是「识别结果永远是空的」。
"""

from __future__ import annotations

import struct
from dataclasses import dataclass

# 契约值（与 backend/src/voice/voice-audio.ts 一致）
SAMPLE_RATE = 16_000
BITS_PER_SAMPLE = 16
CHANNELS = 1


class WavError(Exception):
    """音频不符合契约。`code` 直接进响应体（INVALID_AUDIO / TOO_LONG）。"""

    def __init__(self, code: str, message: str) -> None:
        super().__init__(message)
        self.code = code
        self.message = message


@dataclass(frozen=True)
class WavInfo:
    sample_rate: int
    bits: int
    channels: int
    pcm_bytes: int
    duration_ms: int


def _reject(code: str, message: str) -> "WavError":
    return WavError(code, message)


def parse_wav(
    data: bytes,
    *,
    max_bytes: int = 327_680,
    min_ms: int = 200,
    max_ms: int = 10_500,
) -> WavInfo:
    """解析并校验一段 WAV 字节，返回 PCM 长度与时长。

    拒绝条件与后端一致：非 RIFF/WAVE、fmt 非 PCM、非 16k/16bit/mono、
    data 声明长度与剩余字节不符（上传被截断）、pcmBytes==0、
    时长 < min_ms / > max_ms、整体 > max_bytes。

    Raises:
        WavError: code 为 ``INVALID_AUDIO``（形状/参数不对）或 ``TOO_LONG``（时长超限）。
    """
    if not data:
        raise _reject("INVALID_AUDIO", "音频为空")
    if len(data) > max_bytes:
        raise _reject("TOO_LONG", f"音频超过 {max_bytes} 字节上限")
    if len(data) < 44:
        raise _reject("INVALID_AUDIO", "音频长度不足，连 WAV 头都不完整")
    if data[0:4] != b"RIFF":
        raise _reject("INVALID_AUDIO", "不是 RIFF 容器")
    if data[8:12] != b"WAVE":
        raise _reject("INVALID_AUDIO", "RIFF 容器不是 WAVE 类型")

    sample_rate = 0
    bits = 0
    channels = 0
    block_align = 0
    pcm_bytes = -1
    saw_fmt = False

    off = 12
    while off + 8 <= len(data):
        chunk_id = data[off : off + 4]
        (size,) = struct.unpack_from("<I", data, off + 4)
        body = off + 8
        avail = len(data) - body

        if chunk_id == b"fmt ":
            if size < 16 or avail < 16:
                raise _reject("INVALID_AUDIO", "fmt 块不完整")
            audio_format, channels, sample_rate, _byte_rate, block_align, bits = struct.unpack_from(
                "<HHIIHH", data, body
            )
            saw_fmt = True
            if audio_format != 1:
                raise _reject("INVALID_AUDIO", f"不是 PCM（audioFormat={audio_format}）")
            if channels != CHANNELS:
                raise _reject("INVALID_AUDIO", f"必须是单声道（当前 {channels}）")
            if sample_rate != SAMPLE_RATE:
                raise _reject("INVALID_AUDIO", f"必须是 {SAMPLE_RATE}Hz（当前 {sample_rate}）")
            if bits != BITS_PER_SAMPLE:
                raise _reject("INVALID_AUDIO", f"必须是 {BITS_PER_SAMPLE}bit（当前 {bits}）")
            if block_align != channels * bits // 8:
                raise _reject("INVALID_AUDIO", "blockAlign 与声道×位深不自洽")
        elif chunk_id == b"data":
            if size > avail:
                # 声明长度大于实际字节 = 上传被截断。绝不能「剩多少算多少」：
                # 半句话送进 ASR 会得到语义正确但内容残缺的结果，比失败更难查。
                raise _reject("INVALID_AUDIO", f"data 声明 {size} 字节，实际只有 {avail} 字节")
            pcm_bytes = size
            break
        elif size > avail:
            raise _reject("INVALID_AUDIO", f"块 {chunk_id!r} 声明长度越界")

        # RIFF 规范：chunk 数据为奇数时补 1 字节 pad
        off = body + size + (size & 1)

    if not saw_fmt:
        raise _reject("INVALID_AUDIO", "缺少 fmt 块")
    if pcm_bytes < 0:
        raise _reject("INVALID_AUDIO", "缺少 data 块")
    if pcm_bytes == 0:
        raise _reject("INVALID_AUDIO", "data 块为空（没有可识别的语音）")

    bytes_per_second = sample_rate * channels * (bits // 8)
    duration_ms = round(pcm_bytes / bytes_per_second * 1000)
    if duration_ms < min_ms:
        raise _reject("INVALID_AUDIO", f"有效语音不足 {min_ms}ms（当前 {duration_ms}ms）")
    if duration_ms > max_ms:
        raise _reject("TOO_LONG", f"音频超过 {max_ms}ms（当前 {duration_ms}ms）")

    return WavInfo(
        sample_rate=sample_rate,
        bits=bits,
        channels=channels,
        pcm_bytes=pcm_bytes,
        duration_ms=duration_ms,
    )
