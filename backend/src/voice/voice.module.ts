/**
 * voice.module.ts — 语音检索模块装配
 *
 * 依赖注入图：VoiceController → VoiceService → { Db, AsrClient, ConversationService }。
 * 其中 `ConversationService` 由 ConversationModule export 出来，**全局只有一份实例**。
 */
import { Module } from '@nestjs/common'
import { ConversationModule } from '../conversation/conversation.module'
import { AsrClient } from './asr-client'
import { VoiceController } from './voice.controller'
import { VoiceService } from './voice.service'

@Module({
  imports: [ConversationModule],
  controllers: [VoiceController],
  providers: [VoiceService, AsrClient],
  exports: [VoiceService]
})
export class VoiceModule {}
