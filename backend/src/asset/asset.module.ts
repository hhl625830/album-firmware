import { Module } from '@nestjs/common'
import { CommandModule } from '../command/command.module'
import { AssetController } from './asset.controller'
import { AssetService } from './asset.service'

@Module({
  // 删除资产要顺手作废指向它的未执行命令：AssetService → CommandService 单向依赖，无环
  imports: [CommandModule],
  controllers: [AssetController],
  providers: [AssetService]
})
export class AssetModule {}
