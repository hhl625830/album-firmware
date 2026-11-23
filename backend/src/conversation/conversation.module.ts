import { Module } from '@nestjs/common'
import { ConversationController } from './conversation.controller'
import { ConversationService } from './conversation.service'
import { DeviceConversationController } from './device-conversation.controller'
import { SearchModule } from '../search/search.module'

@Module({
  imports: [SearchModule],
  controllers: [ConversationController, DeviceConversationController],
  providers: [ConversationService],
  /* 语音入口（voice.module）复用同一个 ConversationService 实例 ——
   * 检索实现只有一份（PRD P0-5 / A11「语音与文字同一内核」）。
   * 没有这条 exports，voice 模块只能自己再 provide 一个，于是出现两个实例：
   * 行为上等价，但「同一个类有两个单例」这件事会在将来加缓存/限流时变成两个真相。 */
  exports: [ConversationService]
})
export class ConversationModule {}
