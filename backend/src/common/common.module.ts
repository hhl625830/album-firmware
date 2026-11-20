import { Global, Module } from '@nestjs/common'
import { Db } from './db'
import { StorageService } from './storage'

/**
 * CommonModule — 全局基础设施：数据库连接与对象存储
 * 只放「所有模块都要用、且无业务语义」的东西；业务查询留在各模块自己写。
 */
@Global()
@Module({
  providers: [{ provide: Db, useFactory: () => Db.open() }, StorageService],
  exports: [Db, StorageService]
})
export class CommonModule {}
