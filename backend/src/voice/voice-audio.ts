/**
 * voice-audio.ts — WAV 头解析与契约校验（**纯函数**：无 IO、无 DB、无时间依赖）
 *
 * 为什么单独一个文件且必须是纯函数：这段代码吃的是**设备发来的不可信字节**。
 * 越界读、整数溢出、把 24bit 当 16bit 算时长，任何一条错了都只会在真机上表现为
 * 「说了话没反应」或「时长算错被拒」。做成纯函数后可以在 host 上逐字节穷举，
 * 不必起服务、不必上板。
 *
 * 契约（设计文档 §2.10a）：
 *   RIFF / WAVE、fmt = 1 (PCM)、单声道、16000Hz、16bit、body ≤ 327680B、
 *   200ms ≤ 有效时长 ≤ 10500ms。
 *
 * 为什么拒绝「时长 < 200ms」而不是照单全收：短于 200ms 基本是咳嗽、关门、
 * 电视噪声。送上去只会换来一次「没听清」和一次供应商计费。
 *
 * 为什么拒绝「时长 > 10500ms」而不是截断：设备侧 10s 上限是硬约束（320KiB 装得下
 * 10.0s）；超过说明设备状态机或缓冲记账有 bug，静默截断会让这个 bug 永远藏在
 * 「识别结果不准」后面。
 */

/** body 上限 327680B（320KiB）。与固件 `app_buf.h` 的 `APP_BUF_VOICE_REC_BYTES` 同一个值，两处注释互相引用 */
export const VOICE_MAX_BODY_BYTES = 327680

/** 契约要求的采样参数（任何一项不符即拒） */
export const VOICE_SAMPLE_RATE = 16000
export const VOICE_BITS_PER_SAMPLE = 16
export const VOICE_CHANNELS = 1

/** 有效时长窗口（毫秒） */
export const VOICE_MIN_DURATION_MS = 200
export const VOICE_MAX_DURATION_MS = 10500

/** 被拒原因。机器可读：进 `details.reason`，不进用户可见文案 */
export type WavRejectReason =
  | 'too_large'
  | 'truncated_header'
  | 'not_riff'
  | 'not_wave'
  | 'no_fmt'
  | 'bad_fmt'
  | 'not_pcm'
  | 'bad_channels'
  | 'bad_sample_rate'
  | 'bad_bits'
  | 'bad_block_align'
  | 'no_data'
  | 'empty_pcm'
  | 'duration_too_short'
  | 'duration_too_long'

export interface WavInfo {
  ok: boolean
  /** ok 时为 null，便于 `if (!info.reason)` 之外也能直接序列化进日志 */
  reason: WavRejectReason | null
  sampleRate: number
  bits: number
  channels: number
  pcmBytes: number
  durationMs: number
}

const EMPTY: WavInfo = {
  ok: false,
  reason: null,
  sampleRate: 0,
  bits: 0,
  channels: 0,
  pcmBytes: 0,
  durationMs: 0
}

function reject(reason: WavRejectReason, partial: Partial<WavInfo> = {}): WavInfo {
  return { ...EMPTY, ...partial, ok: false, reason }
}

/** RIFF 块头固定 8 字节；fmt 块最少 16 字节；data 块头 8 字节 —— 44 字节是标准位置，但不假设它 */
const RIFF_HEADER_BYTES = 12
const CHUNK_HEADER_BYTES = 8
const PCM_FMT_BYTES = 16

/**
 * 解析并校验一段 WAV 字节。
 *
 * 遍历策略：从 offset 12 起按 chunk 走（id 4B + size 4B + payload，payload 为奇数时
 * 补 1 字节对齐）。**不假设 fmt 一定在 data 之前、也不假设只有这两个块** ——
 * 有些编码器会插入 LIST/fact 块，硬编码偏移 44 的解析器在那些文件上会把整段静音
 * 当成 PCM 读出去，症状是「识别结果永远是空的」。
 */
export function parseWav(buf: Buffer | Uint8Array): WavInfo {
  const len = buf.length

  // 体积先判：超限的包连 RIFF 头都不必看（也避免为 5MB 垃圾拼 reason 细节）
  if (len > VOICE_MAX_BODY_BYTES) {
    return reject('too_large')
  }
  if (len < RIFF_HEADER_BYTES + CHUNK_HEADER_BYTES + PCM_FMT_BYTES) {
    return reject('truncated_header')
  }
  const b = Buffer.isBuffer(buf) ? buf : Buffer.from(buf)

  if (b.toString('latin1', 0, 4) !== 'RIFF') {
    return reject('not_riff')
  }
  if (b.toString('latin1', 8, 12) !== 'WAVE') {
    return reject('not_wave')
  }

  let sampleRate = 0
  let bits = 0
  let channels = 0
  let blockAlign = 0
  let pcmBytes = -1
  let sawFmt = false

  let off = RIFF_HEADER_BYTES
  while (off + CHUNK_HEADER_BYTES <= len) {
    const id = b.toString('latin1', off, off + 4)
    const size = b.readUInt32LE(off + 4)
    const body = off + CHUNK_HEADER_BYTES
    const avail = len - body

    if (id === 'fmt ') {
      if (size < PCM_FMT_BYTES || avail < PCM_FMT_BYTES) {
        return reject('bad_fmt')
      }
      const audioFormat = b.readUInt16LE(body)
      channels = b.readUInt16LE(body + 2)
      sampleRate = b.readUInt32LE(body + 4)
      blockAlign = b.readUInt16LE(body + 12)
      bits = b.readUInt16LE(body + 14)
      sawFmt = true

      if (audioFormat !== 1) {
        return reject('not_pcm', { sampleRate, bits, channels })
      }
      if (channels !== VOICE_CHANNELS) {
        return reject('bad_channels', { sampleRate, bits, channels })
      }
      if (sampleRate !== VOICE_SAMPLE_RATE) {
        return reject('bad_sample_rate', { sampleRate, bits, channels })
      }
      if (bits !== VOICE_BITS_PER_SAMPLE) {
        return reject('bad_bits', { sampleRate, bits, channels })
      }
      const expectAlign = (channels * bits) / 8
      if (blockAlign !== expectAlign) {
        return reject('bad_block_align', { sampleRate, bits, channels })
      }
    } else if (id === 'data') {
      /*
       * data 长度必须自洽：声明 size 大于剩余字节 = 上传被截断（家用 Wi-Fi 抖动、
       * 设备端 320KiB 环写越界都长这样）。这种情况绝不能按「剩多少算多少」放行 ——
       * 那会把半句话送进 ASR，用户得到的是一个语义正确但内容残缺的识别结果，
       * 比直接失败更难查。
       */
      if (size === 0) {
        pcmBytes = 0
      } else if (size > avail) {
        return reject('empty_pcm', { sampleRate, bits, channels, pcmBytes: avail })
      } else {
        pcmBytes = size
      }
      /* data 之后不必再走：WAV 里 data 是最后一块，且我们只要它的长度 */
      break
    } else if (size > avail) {
      /* 未知块的声明长度都不自洽，说明整个文件结构已经被破坏 */
      return reject('bad_fmt', { sampleRate, bits, channels })
    }

    /* 块总长按偶数对齐向上取整（RIFF 规范：chunk 数据为奇数时补 1 字节 pad） */
    off = body + size + (size & 1)
  }

  if (!sawFmt) {
    return reject('no_fmt')
  }
  if (pcmBytes < 0) {
    return reject('no_data', { sampleRate, bits, channels })
  }
  if (pcmBytes === 0) {
    return reject('empty_pcm', { sampleRate, bits, channels })
  }

  const bytesPerSecond = sampleRate * channels * (bits / 8)
  const durationMs = Math.round((pcmBytes / bytesPerSecond) * 1000)
  const info: WavInfo = { ok: true, reason: null, sampleRate, bits, channels, pcmBytes, durationMs }

  if (durationMs < VOICE_MIN_DURATION_MS) {
    return reject('duration_too_short', info)
  }
  if (durationMs > VOICE_MAX_DURATION_MS) {
    return reject('duration_too_long', info)
  }
  return info
}
