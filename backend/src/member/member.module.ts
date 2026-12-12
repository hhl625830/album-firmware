import { Module } from '@nestjs/common'
import {
  ClaimResolveController,
  HouseholdInviteController,
  MemberController
} from './member.controller'
import { MemberService } from './member.service'

/**
 * MemberModule — 家庭成员体系（邀请 / 加入 / 移除 / 退出 / 转移 / 解散）
 *
 * 不需要 imports：`Db` 由 @Global 的 CommonModule 提供。
 * 也**不要**去 import HouseholdModule —— 成员管理不读家庭摘要，
 * 一旦互相 import，两边都会为了"顺手拿个方法"而长成一张网。
 */
@Module({
  // V1.7 治理路由 + V1.8 T12 三个最小加入端点，并存不互相替代
  controllers: [MemberController, HouseholdInviteController, ClaimResolveController],
  providers: [MemberService],
  exports: [MemberService]
})
export class MemberModule {}
