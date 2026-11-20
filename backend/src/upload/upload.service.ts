/**
 * upload.service.ts — 申请三层预签名 PUT
 *
 * 去重口径（开发文档 §4.3 + 小程序档案缺口 2）：
 *   已验证过同样 content_sha256 → deduped:true，不建资产、不下发 puts、不走 confirm
 *   只有一张没 confirm 的旧票   → **复用同一个 asset_id** 重新发票，
 *                                否则每次换票都生一个新 asset，留下一堆孤儿
 */
import { Injectable } from '@nestjs/common'
import { randomUUID } from 'node:crypto'
import { Db } from '../common/db'
import { badRequest } from '../common/http'
import { LAYERS, Layer, StorageService, isLayer } from '../common/storage'

const PUT_TTL_S = Number(process.env.PUT_TTL_S || 900)
const LAYER_SPEC: Record<Layer, { width: number; height: number }> = {
  L0: { width: 0, height: 0 }, // L0 保原始比例，尺寸由客户端按实际填
  L1: { width: 800, height: 480 },
  L2: { width: 320, height: 192 }
}

export interface TicketInput {
  filename: string | null
  content_sha256: string
  bytes: number
  captured_at: string | null
  layers: { layer: Layer; width: number; height: number }[]
}

@Injectable()
export class UploadService {
  constructor(private readonly db: Db, private readonly storage: StorageService) {}

  async createTickets(householdId: string, input: TicketInput) {
    if (!/^[0-9a-f]{64}$/i.test(input.content_sha256)) {
      throw badRequest('INVALID_ARGUMENT', 'content_sha256 必须是 64 位十六进制')
    }
    const got = new Set(input.layers.map((l) => l.layer))
    for (const layer of LAYERS) {
      if (!got.has(layer)) throw badRequest('INVALID_ARGUMENT', `缺少 ${layer} 层`)
    }
    for (const l of input.layers) {
      if (!isLayer(l.layer)) throw badRequest('INVALID_ARGUMENT', `未知层 ${(l as any).layer}`)
      const spec = LAYER_SPEC[l.layer]
      if (spec.width && (l.width !== spec.width || l.height !== spec.height)) {
        throw badRequest('INVALID_ARGUMENT', `${l.layer} 必须是 ${spec.width}×${spec.height}`)
      }
    }

    const sha = input.content_sha256.toLowerCase()

    const verified = await this.db.one<{ id: string }>(
      `SELECT id FROM assets
        WHERE household_id = $1 AND content_sha256 = $2 AND upload_status = 'verified' AND deleted_at IS NULL`,
      [householdId, sha]
    )
    if (verified) {
      return { upload_id: null, asset_id: verified.id, deduped: true, puts: [] }
    }

    const pending = await this.db.one<{ id: string }>(
      `SELECT id FROM assets
        WHERE household_id = $1 AND content_sha256 = $2 AND upload_status = 'pending' AND deleted_at IS NULL`,
      [householdId, sha]
    )

    const assetId = pending?.id ?? randomUUID()
    if (!pending) {
      await this.db.query(
        `INSERT INTO assets (id, household_id, content_sha256, bytes, captured_at)
         VALUES ($1, $2, $3, $4, $5)`,
        [assetId, householdId, sha, input.bytes, input.captured_at]
      )
    }

    const uploadId = randomUUID()
    await this.db.query(
      `INSERT INTO uploads (id, household_id, asset_id, content_sha256, layers, expires_at)
       VALUES ($1, $2, $3, $4, $5, now() + ($6 || ' seconds')::interval)`,
      [uploadId, householdId, assetId, sha, JSON.stringify(input.layers), String(PUT_TTL_S)]
    )

    const puts = input.layers.map((l) => {
      const key = this.storage.keyOf(householdId, assetId, l.layer)
      const contentType = 'image/jpeg'
      return {
        layer: l.layer,
        url: this.storage.presignPut(key, contentType, PUT_TTL_S),
        expires_in: PUT_TTL_S,
        headers: { 'Content-Type': contentType }
      }
    })

    return { upload_id: uploadId, asset_id: assetId, deduped: false, puts }
  }
}
