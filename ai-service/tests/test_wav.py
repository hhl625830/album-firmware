"""test_wav.py — WAV 解析与校验（纯函数，无 IO）

这些断言对应的是**产品口径**，不是实现细节：
    - 立体声/8kHz/8bit 必须拒：供应商吃下去会返回一段乱码文本，而我们无从分辨；
    - 时长 <200ms 必须拒：咳嗽与关门不值得一次计费；
    - data 声明长度越界必须拒：那是上传被截断，半句话比失败更难查。
"""

from __future__ import annotations

import struct

import pytest

from app.asr.wav import WavError, parse_wav
from tests.conftest import make_wav


def test_accepts_contract_wav():
    info = parse_wav(make_wav(800))
    assert info.sample_rate == 16_000
    assert info.bits == 16
    assert info.channels == 1
    assert info.duration_ms == 800
    assert info.pcm_bytes == 16_000 * 2 * 800 // 1000


def test_skips_unknown_chunk_before_fmt():
    """fmt 不在 12 字节处（前置 LIST 块）也要能解析 —— 硬编码偏移 44 的解析器会在这里错。"""
    payload = b"INFO" + b"\x00" * 4  # LIST 块内容 8 字节
    list_chunk = b"LIST" + struct.pack("<I", len(payload)) + payload
    base = make_wav(400)
    # 插在 WAVE 之后、fmt 之前
    tangled = base[:12] + list_chunk + base[12:]
    info = parse_wav(tangled)
    assert info.duration_ms == 400


@pytest.mark.parametrize(
    "kwargs,needle",
    [
        ({"channels": 2}, "单声道"),
        ({"sample_rate": 8_000}, "16000Hz"),
        ({"bits": 8}, "16bit"),
    ],
)
def test_rejects_wrong_format(kwargs, needle):
    with pytest.raises(WavError) as err:
        parse_wav(make_wav(800, **kwargs))
    assert err.value.code == "INVALID_AUDIO"
    assert needle in err.value.message


def test_rejects_not_riff():
    with pytest.raises(WavError) as err:
        parse_wav(b"JUNKJUNK" + b"\x00" * 100)
    assert err.value.code == "INVALID_AUDIO"


def test_rejects_truncated_header():
    with pytest.raises(WavError) as err:
        parse_wav(make_wav(800)[:30])
    assert err.value.code == "INVALID_AUDIO"


def test_rejects_empty_pcm():
    wav = make_wav(800)
    # 把 data 长度改成 0
    broken = wav[:40] + struct.pack("<I", 0)
    with pytest.raises(WavError) as err:
        parse_wav(broken)
    assert err.value.code == "INVALID_AUDIO"


def test_rejects_truncated_data():
    """声明 800ms，实际只剩一半字节 = 上传被截断。"""
    wav = make_wav(800)
    with pytest.raises(WavError) as err:
        parse_wav(wav[: len(wav) // 2])
    assert err.value.code == "INVALID_AUDIO"
    assert "data" in err.value.message


def test_rejects_too_short():
    with pytest.raises(WavError) as err:
        parse_wav(make_wav(150))
    assert err.value.code == "INVALID_AUDIO"
    assert "200ms" in err.value.message


def test_rejects_too_long():
    """超过 10500ms 用**单独的** code TOO_LONG：这是设备状态机的 bug，不是用户的错。"""
    with pytest.raises(WavError) as err:
        parse_wav(make_wav(11_000))
    assert err.value.code == "TOO_LONG"


def test_rejects_oversize_body():
    with pytest.raises(WavError) as err:
        parse_wav(make_wav(11_000), max_bytes=327_680)
    assert err.value.code == "TOO_LONG"


def test_rejects_float_format():
    wav = bytearray(make_wav(400))
    struct.pack_into("<H", wav, 20, 3)  # audioFormat = IEEE float
    with pytest.raises(WavError) as err:
        parse_wav(bytes(wav))
    assert "PCM" in err.value.message
