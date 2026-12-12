import { Module } from '@nestjs/common'
import { PrivacyController } from './privacy.controller'
import { PrivacyService } from './privacy.service'

/**
 * PrivacyModule — 地点索引的服务端唯一真源。
 *
 * 依赖只有全局 CommonModule 的 Db。GeoModule 通过 exports 复用 PrivacyService，
 * 让 `DELETE /v1/geo/places` 成为**转调别名**而不是第二份清空 SQL。
 */
@Module({
  controllers: [PrivacyController],
  providers: [PrivacyService],
  exports: [PrivacyService]
})
export class PrivacyModule {}
