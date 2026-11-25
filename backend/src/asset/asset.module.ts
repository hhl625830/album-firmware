import { Module } from '@nestjs/common'
import { CommandModule } from '../command/command.module'
import { LabelModule } from '../label/label.module'
import { AssetController } from './asset.controller'
import { AssetService } from './asset.service'

@Module({
  // AssetService → CommandService / LabelJobService 都是单向依赖，LabelModule 不依赖 AssetModule，无环
  imports: [CommandModule, LabelModule],
  controllers: [AssetController],
  providers: [AssetService]
})
export class AssetModule {}
