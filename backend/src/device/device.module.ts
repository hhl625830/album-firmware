import { Module } from '@nestjs/common'
import { CommandModule } from '../command/command.module'
import { DeviceController } from './device.controller'
import { DeviceService } from './device.service'

@Module({
  /*
   * DeviceService → CommandService 是**单向**依赖（解绑作废 pending、转赠后补 purge_all），
   * CommandModule 不引 DeviceModule，无环。
   * 为什么不把两条 UPDATE 直接写在 device.service 里：`pending_commands` 只该有一个写者，
   * 否则"作废 / 补发"的 SQL 会散成两处，改一处忘一处就是沉默的跨户漏洞。
   */
  imports: [CommandModule],
  controllers: [DeviceController],
  providers: [DeviceService]
})
export class DeviceModule {}
