import { Module } from '@nestjs/common'
import { APP_GUARD, APP_INTERCEPTOR } from '@nestjs/core'
import { AlbumModule } from './album/album.module'
import { AssetModule } from './asset/asset.module'
import { AuthModule } from './auth/auth.module'
import { CommandModule } from './command/command.module'
import { CommonModule } from './common/common.module'
import { ConversationModule } from './conversation/conversation.module'
import { DedupModule } from './dedup/dedup.module'
import { DeviceModule } from './device/device.module'
import { GeoModule } from './geo/geo.module'
import { HouseholdModule } from './household/household.module'
import { MaintenanceModule } from './maintenance/maintenance.module'
import { OtaModule } from './ota/ota.module'
import { LabelModule } from './label/label.module'
import { MemberModule } from './member/member.module'
import { MqttModule } from './mqtt/mqtt.module'
import { PrivacyModule } from './privacy/privacy.module'
import { IndexerModule } from './search/indexer.module'
import { UploadModule } from './upload/upload.module'
import { VoiceModule } from './voice/voice.module'
import { NoHouseholdIdGuard } from './common/body-guard'
import { IdempotencyInterceptor } from './common/idempotency'
import { DevStorageController } from './dev/storage.controller'
import { HealthController } from './dev/health.controller'

@Module({
  imports: [
    CommonModule,
    AuthModule,
    MemberModule,
    PrivacyModule,
    HouseholdModule,
    DeviceModule,
    CommandModule,
    UploadModule,
    AssetModule,
    ConversationModule,
    OtaModule,
    VoiceModule,
    MaintenanceModule,
    IndexerModule,
    LabelModule,
    AlbumModule,
    DedupModule,
    GeoModule,
    MqttModule
  ],
  controllers: [HealthController, DevStorageController],
  providers: [
    // 归属字段的拦截放在最外层，任何写接口都绕不过去
    { provide: APP_GUARD, useClass: NoHouseholdIdGuard },
    { provide: APP_INTERCEPTOR, useClass: IdempotencyInterceptor }
  ]
})
export class AppModule {}
