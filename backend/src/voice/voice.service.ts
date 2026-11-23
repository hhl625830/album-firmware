/**
 * voice.service.ts — 语音检索编排：WAV 校验 → ASR → **复用既有检索** → 补 ASR 元数据
 *
 * 这个文件里最重要的一句话：**检索不在这里实现**。
 * `ConversationService.queryFromDevice()` 已经是「设备发起的一次检索」的唯一实现
 * （含 turns 落库、household 派生、device_id 落列）。语音要做的只是把音频变成文本，
 * 之后的流程与文字检索一字不差 —— 这是 PRD A11「语音与文字命中同一批资产、且顺序一致」
 * 能被验证的唯一原因。任何在这里另写一遍 SELECT 的写法，都会在两周后与文字侧漂移。
 *
 * 落库分工：
 *   - 识别出文本 → 交给 queryFromDevice()，它插 turns（text / modality='voice' /
 *     status / result / latency_ms），本文件只在**同一次请求里**补三个 ASR 元数据列；
 *   - 识别为空   → 没有检索可调，本文件自己插一条 status='empty' 的 turn。
 *     为什么也要落库：P0-11 的 asr_empty 遥测要能回答「这台设备一天被白唤醒多少次」，
 *     不落库就只能看日志行数。
 *
 * 音频不落盘、不进对象存储、不留副本：`wav` 这个 Buffer 在函数返回后即被 GC。
 * PRD A8（拔 SD 卡仍可工作）与 G3（隐私可被外部验证）都依赖这一点。
 */
import { Injectable, Logger } from '@nestjs/common'
import { randomUUID } from 'node:crypto'
import { Db } from '../common/db'
import { ApiError, badRequest } from '../common/http'
import { ConversationService } from '../conversation/conversation.service'
import { resolveSearchConfig } from '../search/search.types'
import { AsrClient } from './asr-client'
import {
  VOICE_MAX_BODY_BYTES,
  VOICE_MAX_DURATION_MS,
  VOICE_MIN_DURATION_MS,
  parseWav
} from './voice-audio'

/**
 * 候选上限。必须与固件 `app_search.h` 的 `APP_SEARCH_MAX` 取同一个值（9）：
 * 设备侧只有 9 个候选槽，云端多给等于白算（还多占 36B/条的载荷）。
 */
const VOICE_TOP_K = 9

/** transcript 的产品口径上限（PRD P0-10：≤64 字），超出截断并打一条日志 */
const TRANSCRIPT_MAX_CHARS = 64

/** 路由整体守护（设计 §2.10b：后端 6000ms，超时 504） */
const DEFAULT_ROUTE_DEADLINE_MS = 6000

export interface VoiceQueryInput {
  householdId: string
  deviceId: string
  /** 原始 WAV 字节（PRD §9.1：整包上传，≤327680B） */
  wav: Buffer
  /** X-Audio-Ms 头的解析结果；未带该头时为 null */
  audioMs: number | null
  /** 仅 ASR_MODE=mock 生效；`undefined` = 不覆盖，`''` = 用户没说话 */
  mockText?: string
  /** 幂等键（设备重试复用同一个）；用作 ai-service 的 request_id 便于跨服务对账 */
  requestId: string
}

export interface VoiceQueryResponse {
  turn_id: string
  transcript: string
  asr: { status: 'ok' | 'empty' | 'low_confidence'; ms: number; provider: string }
  result: {
    status: 'matched' | 'not_found' | 'degraded'
    engine: string
    items: Array<{ asset_id: string; score: number; low_confidence: boolean }>
  }
  latency_ms: { asr: number; search: number; total: number }
}

@Injectable()
export class VoiceService {
  private readonly logger = new Logger('voice')

  constructor(
    private readonly db: Db,
    private readonly asr: AsrClient,
    private readonly conversation: ConversationService
  ) {}

  async query(input: VoiceQueryInput): Promise<VoiceQueryResponse> {
    const started = Date.now()

    /* ---------------- 1. 请求形状：先判体积，再判内容 ---------------- */
    if (input.wav.length > VOICE_MAX_BODY_BYTES) {
      /* 413 必须先于 400：超限的包连 RIFF 头都不该看，且这是**我方 bug**
       * （设备缓冲记账错了），固件侧会打 ERROR 日志。 */
      this.logger.error(`audio_too_large bytes=${input.wav.length} limit=${VOICE_MAX_BODY_BYTES} trace=${input.requestId}`)
      throw new ApiError(413, 'AUDIO_TOO_LARGE', `音频超过 ${VOICE_MAX_BODY_BYTES} 字节上限`)
    }

    const wav = parseWav(input.wav)
    if (!wav.ok) {
      /* 400 而不是 200：这不是「用户没说话」，是设备发了一包不符合契约的字节。
       * 固件把它按 ERR_NET 处理（日志 asr_bad_req），因为用户能做的事只有再说一次。 */
      this.logger.warn(
        `audio_reject reason=${wav.reason} bytes=${input.wav.length} rate=${wav.sampleRate} ` +
          `bits=${wav.bits} ch=${wav.channels} ms=${wav.durationMs} trace=${input.requestId}`
      )
      throw badRequest('INVALID_ARGUMENT', `音频不符合契约：${wav.reason}`)
    }

    /* X-Audio-Ms 只是「快速拒绝」的探针（PRD §9.1），不作为时长真值：
     * 真值以 data 块长度算出的 durationMs 为准，两者不一致时只记日志。 */
    const audioMs = this.checkAudioMs(input.audioMs, wav.durationMs, input.requestId)

    /* ---------------- 2. ASR（失败直接抛，不落 turn） ---------------- */
    const asr = await this.asr.transcribe(input.wav, input.householdId, input.requestId, input.mockText)
    const transcript = clampTranscript(asr.text.trim())

    /* ---------------- 3a. 空文本：200 + status=empty，不检索 ---------------- */
    if (countChars(transcript) < 2) {
      const turnId = randomUUID()
      const latency = Date.now() - started
      await this.db.query(
        `INSERT INTO turns (id, household_id, user_id, device_id, text, modality, status, result, latency_ms,
                            asr_ms, asr_provider, audio_ms)
         VALUES ($1, $2, NULL, $3, $4, 'voice', 'empty', $5, $6, $7, $8, $9)`,
        [turnId, input.householdId, input.deviceId, '', JSON.stringify({ items: [] }), latency, asr.ms, asr.provider, audioMs]
      )
      this.logger.log(`asr_empty turn=${turnId} provider=${asr.provider} asr_ms=${asr.ms} audio_ms=${audioMs}`)
      return {
        turn_id: turnId,
        transcript: '',
        asr: { status: 'empty', ms: asr.ms, provider: asr.provider },
        /* result.status 在 asr.status=empty 时没有语义（固件先看 asr.status）。
         * 给 not_found + 空 items 是为了让契约里的联合类型始终成立，不多造一个枚举值。 */
        result: { status: 'not_found', engine: engineName(), items: [] },
        latency_ms: { asr: asr.ms, search: 0, total: latency }
      }
    }

    /* ---------------- 3b. 有文本：复用既有检索内核 ---------------- */
    const conv = await this.conversation.queryFromDevice(
      input.householdId,
      input.deviceId,
      transcript,
      VOICE_TOP_K,
      'voice'
    )

    /* ASR 元数据补齐。queryFromDevice 已经落了一条完整 turn（含 modality='voice'），
     * 这里只 UPDATE 三列 —— 不重插、不改它的任何既有字段，因此它与文字检索
     * 仍然是同一个方法、同一张表、同一套语义。
     *
     * 失败**不向上抛**：turn 已经建成、检索结果已经在手上，三列遥测只是事后归因用的账。
     * 为了丢账让用户看到 500（屏上「网络不太好」）是拿主链路替记账失败买单。
     * 但必须 ERROR 打全 turn_id —— 否则这行日志永远没人知道少了一条，p95 报表会
     * 悄悄少样本，而少样本的 p95 看起来永远更好。 */
    try {
      await this.db.query(
        `UPDATE turns SET asr_ms = $3, asr_provider = $4, audio_ms = $5
          WHERE id = $1 AND household_id = $2`,
        [conv.turn_id, input.householdId, asr.ms, asr.provider, audioMs]
      )
    } catch (e) {
      this.logger.error(
        `asr_meta_update_failed turn=${conv.turn_id} household=${input.householdId} ` +
          `asr_ms=${asr.ms} audio_ms=${audioMs} err=${(e as Error)?.message ?? String(e)}`,
        (e as Error)?.stack
      )
    }

    const items = (conv.result?.items ?? []).map((i: any) => ({
      asset_id: String(i.asset_id),
      score: typeof i.score === 'number' ? i.score : 0,
      low_confidence: Boolean(i.low_confidence)
    }))

    /*
     * degraded 的判据：引擎降级但**仍有候选**。
     * PRD §5 L4 的裁定是「进 RESULT 正常出图 + 右上角标」，所以这里把 degraded
     * 说清楚，让固件不必自己从别处推断；没有候选时一律 not_found（降级不该
     * 把「一张都没搜到」包装成「可能不准」）。
     */
    const degraded = Boolean(conv.degraded_from) && items.length > 0
    const status: VoiceQueryResponse['result']['status'] =
      items.length === 0 ? 'not_found' : degraded ? 'degraded' : 'matched'

    this.logger.log(
      `voice_query turn=${conv.turn_id} asr="${transcript}" provider=${asr.provider} ` +
        `asr_ms=${asr.ms} search_ms=${conv.latency_ms} status=${status} items=${items.length}`
    )

    return {
      turn_id: conv.turn_id,
      transcript,
      asr: { status: 'ok', ms: asr.ms, provider: asr.provider },
      result: { status, engine: String(conv.engine ?? engineName()), items },
      latency_ms: { asr: asr.ms, search: conv.latency_ms ?? 0, total: Date.now() - started }
    }
  }

  /**
   * 路由整体守护（设计 §2.10b：6000ms）。
   *
   * 为什么需要它：设备只等 6500ms（`VOICE_UPLINK_DEADLINE_MS`）。如果后端在 6s 之后
   * 才慢慢返回，设备已经断开，后端却还在算 —— 用户看到「网络不太好」，服务器白付一次
   * ASR 钱。所以在后端自己先掐断，并把这次失败记成 504（固件映射「没听清」）。
   *
   * ⚠️ 限制：Promise 本身无法取消，被放弃的那条链会继续跑完（ASR 费用照付一次）。
   * 这是 Node 的既有限制；真正的解法是让 ai-service 侧超时更短（2500ms），
   * 使它在后端守护之前先失败 —— 两层的超时值就是这么定出来的。
   */
  async withRouteDeadline<T>(p: Promise<T>): Promise<T> {
    const ms = Number(process.env.VOICE_ROUTE_DEADLINE_MS || DEFAULT_ROUTE_DEADLINE_MS)
    const limit = Number.isFinite(ms) && ms > 0 ? ms : DEFAULT_ROUTE_DEADLINE_MS
    let timer: ReturnType<typeof setTimeout> | undefined
    const guard = new Promise<never>((_, reject) => {
      timer = setTimeout(
        () => reject(new ApiError(504, 'ASR_TIMEOUT', `语音链路超过 ${limit}ms 未返回`)),
        limit
      )
    })
    try {
      return await Promise.race([p, guard])
    } finally {
      if (timer) clearTimeout(timer)
    }
  }

  /**
   * 校验 X-Audio-Ms。
   *
   * 越界（< 200 或 > 10500）直接 400：设备状态机若报了一个不可能的时长，
   * 说明我们收到的字节与它以为发出去的不是同一段，此时继续识别只会得到
   * 一段语义可疑的文本。
   *
   * 与 data 块算出的时长偏差 > 2000ms 时**只记日志不拒绝**：这个头是设备侧的
   * 「有效语音时长」（可能已扣除首尾静音），与整段 WAV 时长天然不同，
   * 拿它当硬判据会在正常路径上误杀。
   */
  private checkAudioMs(audioMs: number | null, durationMs: number, trace: string): number {
    if (audioMs === null) {
      return durationMs
    }
    if (!Number.isInteger(audioMs) || audioMs < VOICE_MIN_DURATION_MS || audioMs > VOICE_MAX_DURATION_MS) {
      this.logger.warn(`audio_ms_invalid value=${audioMs} trace=${trace}`)
      throw badRequest(
        'INVALID_ARGUMENT',
        `X-Audio-Ms 必须是 ${VOICE_MIN_DURATION_MS}..${VOICE_MAX_DURATION_MS} 的整数`
      )
    }
    if (Math.abs(audioMs - durationMs) > 2000) {
      this.logger.warn(`audio_ms_skew header=${audioMs} wav=${durationMs} trace=${trace}`)
    }
    return audioMs
  }
}

/**
 * 引擎名兜底：读唯一真相 resolveSearchConfig()，不再硬编码基线遗留的 'stub-recent'。
 * 旧别名 stub-recent 由 search.types.ts 统一归一为 mock-lexical 并打 WARN，
 * 因此 voice 响应里的 engine 也只可能是四值枚举（架构 §七.1 硬不变量）。
 * 配置矛盾在 SearchService 构造阶段（进程启动）已校验过，这里不会抛。
 */
function engineName(): string {
  return resolveSearchConfig().search_engine
}

/**
 * 按**字符**（不是字节）截断。
 *
 * `Array.from(str)` 按码点切，中文与 emoji 都不会被切半个；用 `str.slice(0, 64)`
 * 会把一个 4 字节 emoji 切成两半，写进 jsonb 后回读变成替换字符。
 * 截断而不是拒绝：识别对了但超长，用户要的是结果，不是一次报错。
 */
function clampTranscript(text: string): string {
  const chars = Array.from(text)
  if (chars.length <= TRANSCRIPT_MAX_CHARS) {
    return text
  }
  return chars.slice(0, TRANSCRIPT_MAX_CHARS).join('')
}

function countChars(text: string): number {
  return Array.from(text).length
}
