import { Module } from '@nestjs/common'
import { StorageGcService } from './storage-gc.service'

/**
 * MaintenanceModule — 周期性的数据回收。
 *
 * 与业务模块的区别：它没有对外接口、不被任何模块依赖，只在应用启动时挂一个定时器。
 * 单独成模块是为了让「它会不会跑、跑多频」在 app.module 里一眼看得见，
 * 而不是藏在某个 service 的构造函数里。
 */
@Module({
  providers: [StorageGcService],
  exports: [StorageGcService]
})
export class MaintenanceModule {}
