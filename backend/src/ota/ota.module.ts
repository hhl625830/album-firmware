import { Module } from '@nestjs/common'
import { OtaAdminController } from './ota.admin.controller'
import { OtaController } from './ota.controller'
import { OtaService } from './ota.service'

@Module({
  controllers: [OtaController, OtaAdminController],
  providers: [OtaService]
})
export class OtaModule {}
