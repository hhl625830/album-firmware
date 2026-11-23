/**
 * search.module.ts — 检索内核装配
 *
 * Db / StorageService 由 CommonModule（@Global）提供，这里不再重复声明。
 * EmbeddingClient 同时导出给 IndexerModule 复用 —— 全进程只有一个熔断状态。
 */
import { Module } from '@nestjs/common'
import { EmbeddingClient } from './embedding-client'
import { SearchService } from './search.service'

@Module({
  providers: [SearchService, EmbeddingClient],
  exports: [SearchService, EmbeddingClient]
})
export class SearchModule {}
