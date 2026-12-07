/**
 * dev-storage.controller.ts — 带自有 HMAC 签名的对象读写入口
 *
 * local 驱动下字节落在 STORAGE_DIR；cos 驱动下同一路由把字节读写到 COS bucket。
 * 路由、签名公式、ETag 口径都不变 —— 这是 callContainer 换 host 后仍然成立的前提。
 */
import { Controller, Get, Put, Query, Req, Res } from '@nestjs/common'
import type { Request, Response } from 'express'
import { forbidden, notFound } from '../common/http'
import { StorageService } from '../common/storage'

@Controller('dev/storage')
export class DevStorageController {
  constructor(private readonly storage: StorageService) {}

  @Put()
  async put(@Query() q: any, @Req() req: Request, @Res({ passthrough: true }) res: Response) {
    this.assertEnabled()
    const body = Buffer.isBuffer(req.body) ? req.body : Buffer.alloc(0)
    const out = await this.storage.write(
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
  async get(@Query() q: any, @Res() res: Response) {
    this.assertEnabled()
    const key = String(q.key || '')
    const buf = await this.storage.read(key, String(q.exp || ''), String(q.sig || ''))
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
    const driver = process.env.STORAGE_DRIVER || 'local'
    /* cos 驱动下这个路由是「签名代理」，仍必须开着：小程序与设备都拿它取字节。
     * 关掉它不会让存储更安全，只会让所有票面失效。 */
    if (driver !== 'local' && driver !== 'cos') {
      throw forbidden('DEV_STORAGE_UNAVAILABLE', '当前存储驱动不支持 /dev/storage')
    }
  }
}
