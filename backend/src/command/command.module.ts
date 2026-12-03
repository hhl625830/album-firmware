import { Module } from '@nestjs/common'
import { AlbumModule } from '../album/album.module'
import { CommandController } from './command.controller'
import { CommandService } from './command.service'

@Module({
  imports: [AlbumModule],
  controllers: [CommandController],
  providers: [CommandService],
  exports: [CommandService]
})
export class CommandModule {}
