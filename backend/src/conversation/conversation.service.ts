/**
 * conversation.service.ts — 检索入口（M1 桩实现）
 *
 * 真检索要 ai-service（caption/ocr/embedding/rerank），那部分不在本次切片里。
 * 这里保证**契约形状完全正确**：同一 text 每次返回同一批 asset（按 created_at 稳定排序，
 * 不含随机扰动），小程序与设备端可以照契约联调，之后只换实现不换接口。
 */
import { Injectable } from '@nestjs/common'
import { randomUUID } from 'node:crypto'
import { Db } from '../common/db'
import { badRequest } from '../common/http'
import { StorageService } from '../common/storage'

const GET_TTL_S = Number(process.env.GET_TTL_S || 900)
const ENGINE = process.env.SEARCH_ENGINE || 'stub-recent'

/**
 * 「谁问的」。两种入口共用同一条检索实现：
 *   - 小程序：{ userId }（有登录会话，没有设备）；
 *   - 相框：  { deviceId }（有设备令牌，没有登录用户）。
 * 两者互斥但都必须落进 turns，否则同一句「找海边照片」在两端会得到不同的可追溯性。
 */
export interface SearchOrigin {
  userId?: string | null
  deviceId?: string | null
}

@Injectable()
export class ConversationService {
  constructor(private readonly db: Db, private readonly storage: StorageService) {}

  /** 会话入口（小程序） */
  async query(householdId: string, userId: string, text: string, topK: number, modality = 'text') {
    return this.run(householdId, { userId }, text, topK, modality)
  }

  /** 设备入口（相框语音/按键）：household 由设备令牌派生，userId 为空 */
  async queryFromDevice(
    householdId: string,
    deviceId: string,
    text: string,
    topK: number,
    modality = 'voice'
  ) {
    return this.run(householdId, { deviceId }, text, topK, modality)
  }

  private async run(
    householdId: string,
    origin: SearchOrigin,
    text: string,
    topK: number,
    modality: string
  ) {
    const started = Date.now()

    const rows = await this.db.query<any>(
      `SELECT id, layers FROM assets
        WHERE household_id = $1 AND deleted_at IS NULL
          AND upload_status = 'verified' AND index_status = 'ready'
        ORDER BY created_at DESC, id DESC
        LIMIT $2`,
      [householdId, topK]
    )

    const items = rows.map((r, i) => ({
      asset_id: r.id,
      // 分数只用于排序展示，桩实现给等距递减；真引擎接进来后由 rerank 给真实分
      score: Math.max(0.3, 0.9 - i * 0.1),
      low_confidence: false,
      thumb_url: r.layers?.L2?.key ? this.storage.presignGet(r.layers.L2.key, GET_TTL_S) : ''
    }))

    const status = items.length ? 'matched' : 'not_found'
    const latency = Date.now() - started
    const turnId = randomUUID()

    await this.db.query(
      `INSERT INTO turns (id, household_id, user_id, device_id, text, modality, status, result, latency_ms)
       VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9)`,
      [
        turnId,
        householdId,
        origin.userId ?? null,
        origin.deviceId ?? null,
        text,
        modality,
        status,
        JSON.stringify({ items }),
        latency
      ]
    )

    return {
      turn_id: turnId,
      engine: ENGINE,
      parsed: { top_k: topK },
      result: { status, items },
      latency_ms: latency,
      degraded_from: null
    }
  }

  async turn(householdId: string, turnId: string) {
    const row = await this.db.one<any>(
      // v1.1 追加 4 列（只读、向后兼容）：语音轮次必须能回答「这次是语音还是文字、
      // 识别花了多久、录音多长」—— PRD P0-11 的 asr_ms 遥测与 A11 的双模态对账都靠它。
      // 文字轮次这三列为 NULL（不填 0：0ms 的 ASR 是假的，NULL 会被聚合正确跳过）。
      `SELECT id, text, modality, status, result, latency_ms, asr_ms, asr_provider, audio_ms, created_at
         FROM turns WHERE id = $1 AND household_id = $2`,
      [turnId, householdId]
    )
    if (!row) throw badRequest('TURN_NOT_FOUND', '轮次不存在')
    return {
      turn_id: row.id,
      text: row.text,
      modality: row.modality,
      status: row.status,
      result: row.result,
      latency_ms: row.latency_ms,
      asr_ms: row.asr_ms,
      asr_provider: row.asr_provider,
      audio_ms: row.audio_ms,
      created_at: new Date(row.created_at).toISOString()
    }
  }
}
