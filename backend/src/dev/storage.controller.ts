/**
 * dev-storage.controller.ts — 本地对象存储的读写入口（仅开发/CI）
 *
 * 只在 STORAGE_DRIVER=local 时可用。生产换成 COS/S3 后这个控制器整个不生效，
 * 届时把 DISABLE_DEV_STORAGE=true 打开即可立刻关掉入口。
 */
import { Controller, Get, Put, Query, Req, Res } from '@nestjs/common'
import type { Request, Response } from 'express'
import { forbidden, notFound } from '../common/http'
import { StorageService } from '../common/storage'

@Controller('dev/storage')
export class DevStorageController {
  constructor(private readonly storage: StorageService) {}

  @Put()
  put(@Query() q: any, @Req() req: Request, @Res({ passthrough: true }) res: Response) {
    this.assertEnabled()
    const body = Buffer.isBuffer(req.body) ? req.body : Buffer.alloc(0)
    const out = this.storage.write(
      String(q.key || ''),
      String(q.exp || ''),
      req.header('content-type') || '',
      String(q.sig || ''),
      body
    )
    // 与对象存储一致：ETag 回写响应头，客户端原样拿去 confirm
    res.setHeader('ETag', out.etag)
    return { ok: true, bytes: out.bytes, etag: out.etag }
  }

  @Get()
  get(@Query() q: any, @Res() res: Response) {
    this.assertEnabled()
    const key = String(q.key || '')
    const buf = this.storage.read(key, String(q.exp || ''), String(q.sig || ''))
    // 层对象是图，固件包不是。写死 image/jpeg 会让 OTA 下载看起来像一张 1MB 的图片，
    // 现场排查「下载器有没有拿对东西」时这条头信息是第一个证据。
    res.setHeader('Content-Type', key.endsWith('.bin') ? 'application/octet-stream' : 'image/jpeg')
    res.setHeader('Cache-Control', 'private, max-age=60')
    res.end(buf)
  }

  private assertEnabled() {
    if (String(process.env.DISABLE_DEV_STORAGE) === 'true') {
      throw notFound('DEV_STORAGE_DISABLED', '本地存储入口已关闭')
    }
    if ((process.env.STORAGE_DRIVER || 'local') !== 'local') {
      throw forbidden('DEV_STORAGE_UNAVAILABLE', '当前存储驱动不是 local')
    }
  }
}
