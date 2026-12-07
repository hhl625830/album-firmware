/**
 * mqtt.module.ts — 全局暴露 nudge publisher
 *
 * 设为 @Global() 后只在 AppModule imports 一次，CommandModule 无需重复 imports；
 * 避免"两头都引"造成两个 MqttNudgeService 实例与两条连接。
 */
import { Global, Module } from '@nestjs/common'
import { MqttNudgeService } from './mqtt-nudge.service'

@Global()
@Module({
  providers: [MqttNudgeService],
  exports: [MqttNudgeService]
})
export class MqttModule {}
