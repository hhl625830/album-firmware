import { Module } from '@nestjs/common'
import { PrivacyModule } from '../privacy/privacy.module'
import { GeoController } from './geo.controller'
import { GeoService } from './geo.service'

@Module({
  imports: [PrivacyModule],
  controllers: [GeoController],
  providers: [GeoService],
  exports: [GeoService]
})
export class GeoModule {}
