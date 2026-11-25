/**
 * voice.controller.ts — `POST /v1/devices/voice/query`（设备语音检索，一次往返）
 *
 * 为什么是 DeviceGuard 而不是 SessionGuard：相框手里只有 Device 令牌。
 * 换一种令牌去调同一个入口，等于把两种鉴权混成一个守卫（这条路由与
 * `/v1/devices/dialog/query` 完全同源，差别只在 body 是音频还是文本）。
 *
 * 与文字入口的分工：**语音入口不做别的，只是「音频 → 文本」的前置**。
 * 一旦有了文本，后面走的是同一个 `ConversationService.queryFromDevice()`，
 * 因此 PRD A11（同一句话，语音与文字命中同一批资产且顺序一致）恒成立。
 *
 * body 是裸二进制（express.raw 产出），不是 JSON：
 *   - `Content-Type: audio/wav`（允许 application/octet-stream，有些 HTTP 客户端
 *     不会发自定义类型，设备端也允许降级到这档；两者都由 voice-audio.ts 按字节校验）；
 *   - `X-Audio-Ms`：设备侧有效语音时长（毫秒），用于快速拒绝；
 *   - `Idempotency-Key`：每轮一个，重试复用同一个（重放由全局
 *     IdempotencyInterceptor 处理，返回首次响应，不会重复计费 ASR）。
 */
import { Controller, HttpCode, Logger, Post, Req, UseGuards } from '@nestjs/common'
import { randomUUID } from 'node:crypto'
import { CtxRequest, DeviceGuard, ctxOf } from '../common/auth'
import { isProduction } from '../common/config'
import { badRequest } from '../common/http'
import { AsrClient } from './asr-client'
import { VoiceService, VoiceQueryResponse } from './voice.service'

/** 允许的 body 类型：WAV 是契约，octet-stream 是「客户端不知道该怎么标」时的等价物 */
const WAV_CONTENT_TYPES = ['audio/wav', 'audio/x-wav', 'audio/wave', 'application/octet-stream']

@Controller('v1/devices/voice')
@UseGuards(DeviceGuard)
export class VoiceController {
  private readonly logger = new Logger('voice')

  constructor(private readonly voice: VoiceService, private readonly asr: AsrClient) {}

  /**
   * 收音频 → 识别 → 检索 → 一次返回。
   *
   * 状态码全是 200 的情况：matched / not_found / degraded / **asr.status=empty**。
   * 最后一条是设计里最容易被写成 4xx 的地方：用户清了清嗓子没说话，是**请求成功、
   * 结果为空**；用 4xx 会让失败率告警把「用户没说话」算成服务故障。
   */
  @Post('query')
  @HttpCode(200)
  async query(@Req() req: CtxRequest): Promise<VoiceQueryResponse> {
    const ctx = ctxOf(req)

    const contentType = String(req.header('content-type') || '')
      .split(';')[0]
      .trim()
      .toLowerCase()
    if (!WAV_CONTENT_TYPES.includes(contentType)) {
      throw badRequest('INVALID_ARGUMENT', `Content-Type 必须是 ${WAV_CONTENT_TYPES.join(' 或 ')}`)
    }

    /* express.raw 只在 Content-Type 命中时才把 body 变成 Buffer；
     * 类型没命中就到不了这里（上面的检查会先拒），但仍要防「解析器没接上」的装配错误 */
    const body = req.body as unknown
    if (!Buffer.isBuffer(body)) {
      throw badRequest('INVALID_ARGUMENT', 'body 必须是 WAV 字节流（不是 JSON）')
    }
    if (body.length === 0) {
      throw badRequest('INVALID_ARGUMENT', 'body 为空')
    }

    const audioMs = parseAudioMs(req.header('x-audio-ms'))

    /*
     * X-Mock-Transcript 只在 mock 模式接受，且**必须**如此：
     * 若生产环境也认这个头，任何拿到设备令牌的人都能伪造识别结果，
     * 把「检索」变成「按我说的字搜」—— 那就不是 ASR 了。
     *
     * 两道条件缺一不可：`ASR_MODE=mock` **且** 非 production。
     * 只判前者不够 —— 演示档（ALLOW_MOCK_PROVIDERS=true）本身就是「生产上跑桩」，
     * 恰恰是最容易被外部调到的地方；只有 dev/test 这种跑在自己电脑上的进程才需要
     * 这个头（e2e 靠它把「喊一声 → 出图」跑成确定性用例）。
     *
     * 值按**百分号编码的 UTF-8** 解读：HTTP 头的值域是 ByteString（0-255），
     * 中文直接塞进去会在客户端就抛 `Cannot convert argument to a ByteString`。
     * 所以 `%E6%89%BE…` → '找…'。空串（`''`）是合法输入，表示「用户没说话」。
     */
    const mockHeader = req.header('x-mock-transcript')
    let mockText: string | undefined
    if (this.asr.isMock() && !isProduction() && mockHeader !== undefined) {
      mockText = decodeMockTranscript(mockHeader)
      /* 留痕：这条路径等于「客户端指定检索词」，事后追查「为什么搜出这张」必须看得到 */
      this.logger.warn(`mock_transcript_applied device=${ctx.deviceId} chars=${mockText.length}`)
    }

    const key = req.header('idempotency-key')
    const requestId = key && key.length > 0 && key.length <= 128 ? key : randomUUID()

    return this.voice.withRouteDeadline(
      this.voice.query({
        householdId: ctx.householdId,
        deviceId: ctx.deviceId!,
        wav: body,
        audioMs,
        mockText,
        requestId
      })
    )
  }
}

/**
 * 解析 X-Audio-Ms。
 *
 * 返回 null 表示「设备没带这个头」——这是合法情况（头只是探针），
 * 由 service 用 data 块算出的时长兜底。带了但格式不对（非数字）则直接 400：
 * 一个连「我先说多少个毫秒」都发错的设备，其音频字节同样不可信。
 */
function parseAudioMs(raw: string | undefined): number | null {
  if (raw === undefined || raw === '') {
    return null
  }
  const v = Number(raw)
  if (!Number.isFinite(v) || !Number.isInteger(v)) {
    throw badRequest('INVALID_ARGUMENT', 'X-Audio-Ms 必须是整数毫秒')
  }
  return v
}

/**
 * 百分号解码，但**永不抛**。
 *
 * 这个头只在 mock 模式下存在（e2e / 联调用），一个畸形的 `%` 不该让整条请求 500；
 * 解不开就按原样当文本用 —— 反正 mock 模式下的文本只影响检索关键词，不影响协议。
 */
function decodeMockTranscript(raw: string): string {
  try {
    return decodeURIComponent(raw)
  } catch {
    return raw
  }
}
