/**
 * dedup.module.ts — A06 感知哈希候选组模块。
 * 只依赖全局 CommonModule（Db），不引 search / label / ai-service，不新增依赖。
 */
import { Module } from '@nestjs/common'
import { DedupController } from './dedup.controller'
import { DedupService } from './dedup.service'

@Module({
  controllers: [DedupController],
  providers: [DedupService],
  exports: [DedupService]
})
export class DedupModule {}
