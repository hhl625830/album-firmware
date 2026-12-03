/**
 * album.module.ts — 规则相册模块。
 * 只依赖全局 CommonModule（Db / StorageService），不引 search / label / ai-service，
 * 也不引 CommandModule，避免与命令服务形成循环依赖。
 */
import { Module } from '@nestjs/common'
import { AlbumController } from './album.controller'
import { AlbumService } from './album.service'

@Module({
  controllers: [AlbumController],
  providers: [AlbumService],
  exports: [AlbumService]
})
export class AlbumModule {}
