import { Body, Controller, Post } from '@nestjs/common'
import { asObject, reqString } from '../common/http'
import { AuthService } from './auth.service'

@Controller('v1/auth')
export class AuthController {
  constructor(private readonly auth: AuthService) {}

  /** code 换会话；首次登录自动建家庭 */
  @Post('wechat/login')
  login(@Body() body: unknown) {
    const b = asObject(body)
    return this.auth.loginWithCode(reqString(b, 'code', 128))
  }

  @Post('refresh')
  refresh(@Body() body: unknown) {
    const b = asObject(body)
    return this.auth.refresh(reqString(b, 'refresh_token', 2048))
  }
}
