/**
 * conversation.service.ts — 检索入口（两入口共用同一实现）
 *
 * run() 只做三件事：委托 SearchService 检索、落 turns、组装 6 字段契约。
 * **检索实现不在这里**：mock 词面 / hybrid 余弦 / 两种降级全在 SearchService，
 * 因此小程序文字、设备文字、设备语音三条路必然同句同户同结果（A11）。
 */
import { Injectable } from '@nestjs/common'
import { randomUUID } from 'node:crypto'
import { Db } from '../common/db'
import { badRequest } from '../common/http'
import { SearchService } from '../search/search.service'
import type { SearchOrigin } from '../search/search.types'

export type { SearchOrigin }

@Injectable()
export class ConversationService {
  constructor(private readonly db: Db, private readonly search: SearchService) {}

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

    // 唯一检索内核：mock/hybrid + 两种降级 + 白名单二次校验都在 SearchService 里。
    // 契约字段 sr.engine / sr.status / sr.items / sr.degraded_from 原样透传，不新增枚举。
    const sr = await this.search.search(householdId, text, topK)
    const { status, items } = sr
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
      engine: sr.engine,
      parsed: Object.assign({ top_k: this.search.effectiveTopKFor(topK) }, sr.parsed || {}),
      result: { status, items },
      latency_ms: latency,
      degraded_from: sr.degraded_from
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
