/**
 * config.ts — 启动期配置体检（生产环境硬门槛）
 *
 * 为什么要在 listen 之前失败：
 * `JWT_SECRET` 是所有权隔离的**唯一**边界。它一旦是示例值，局域网/公网里任何人都能
 * 自签一个 `{typ:'session', hh:'<受害户>'}` 的令牌，绕过微信登录直接读写别人家的照片，
 * 而且日志里看不出任何异常 —— 这种错误只有被利用时才暴露。所以宁可让进程起不来。
 *
 * `STORAGE_SECRET` 单独一条是因为它签的是对象 URL：与会话共用一把密钥，意味着
 * 一次会话密钥泄露就把「读/覆盖全量照片 + 替换固件包」一起送出去。两把必须不同。
 *
 * 判定只在 `NODE_ENV=production` 下生效：e2e、单测、本地起服都靠默认值跑，
 * 在这里对它们发难只会让人把守卫注释掉 —— 那比没有守卫更糟。
 */

/** 出现即视为「没换」的值，不做模糊匹配：这些是仓库里真实出现过的写法 */
const WEAK_SECRETS = new Set([
  '',
  'dev-secret-change-me',
  'change-me',
  'changeme',
  'secret',
  'jwt-secret',
  'storage-secret'
])

/** 32 字节是 jwt/HMAC 的合理下限；示例值都是 20 字符以内，长度这道能兜住改写不彻底的情况 */
const MIN_SECRET_LEN = 32

export interface ConfigIssue {
  key: string
  message: string
}

/**
 * AI 档位（唯一真相）。三个消费点必须共用本函数，不许各自读 process.env：
 *   - `common/config.ts` 的启动体检；
 *   - `voice/voice.controller.ts` 的 `X-Mock-Transcript` 门；
 *   - `search/search.service.ts` 与 `asset/asset.service.ts` 的行为分派。
 *
 * 为什么 `index: 'mock'` 不要求「声明」而 `asr: 'mock'` 要求：
 * 词面检索（INDEX_MODE=mock）读的是**真实标签文本**（用户手填 / VLM 打标 / 种子集），
 * 它是一种降级但诚实的能力 —— 搜不到就是没标注过。而 ASR 的桩无论你说什么，
 * 都返回同一句「找一下去年在海边拍的照片」：检索看着在工作，其实与你的语音无关。
 * 后者才是必须显式声明的「演示档」，不声明就不许在 production 里跑。
 */
export interface ProviderModes {
  asr: 'mock' | 'http'
  index: 'mock' | 'real'
  /** `ALLOW_MOCK_PROVIDERS=true`：本部署明确是演示档，唯一允许生产跑 ASR 桩的开关 */
  declared_mock: boolean
}

export function isProduction(env: NodeJS.ProcessEnv = process.env): boolean {
  return String(env.NODE_ENV || '') === 'production'
}

export function providerModes(env: NodeJS.ProcessEnv = process.env): ProviderModes {
  return {
    asr: String(env.ASR_MODE || 'mock').trim().toLowerCase() === 'http' ? 'http' : 'mock',
    index: String(env.INDEX_MODE || 'mock').trim().toLowerCase() === 'real' ? 'real' : 'mock',
    declared_mock: /^(1|true|yes)$/i.test(String(env.ALLOW_MOCK_PROVIDERS || '').trim())
  }
}

function looksWeak(value: string | undefined): boolean {
  const v = String(value || '')
  return WEAK_SECRETS.has(v) || v.length < MIN_SECRET_LEN
}

/**
 * 只检查、不抛错：给测试与 `npm run doctor` 之类的一次性检查留一个纯函数入口。
 * `production` 由调用方传入，不从 process.env 直接读，方便单测覆盖两种形态。
 */
export function checkConfig(env: NodeJS.ProcessEnv = process.env): ConfigIssue[] {
  const issues: ConfigIssue[] = []
  if (String(env.NODE_ENV || '') !== 'production') return issues

  if (looksWeak(env.JWT_SECRET)) {
    issues.push({
      key: 'JWT_SECRET',
      message: `生产环境必须换成随机串（≥${MIN_SECRET_LEN} 字符，例如 openssl rand -hex 32），当前是空值或示例值`
    })
  }

  if (!env.STORAGE_SECRET) {
    issues.push({
      key: 'STORAGE_SECRET',
      message: '生产环境必须显式配置：不允许回退到 JWT_SECRET，否则会话密钥泄露即等于全部照片可读可覆盖'
    })
  } else if (looksWeak(env.STORAGE_SECRET)) {
    issues.push({
      key: 'STORAGE_SECRET',
      message: `必须是随机串（≥${MIN_SECRET_LEN} 字符），当前是空值或示例值`
    })
  } else if (env.STORAGE_SECRET === env.JWT_SECRET) {
    issues.push({
      key: 'STORAGE_SECRET',
      message: '不能与 JWT_SECRET 相同：两种签名共用一把密钥，等于两个边界一起失守'
    })
  }

  /*
   * 「以为在跑真供应商，其实还在跑桩」是本项目最贵的一类故障：
   * 业务指标上完全看不出来（ASR 永远返回那句默认文本，检索永远命中同一批演示资产），
   * 只有真用户说「我说找猫，它给我海边」时才暴露。所以生产环境要么接真供应商，
   * 要么**显式声明**这是演示档 —— 让「mock」成为一个有人签过字的决定，而不是默认值。
   */
  const modes = providerModes(env)
  if (modes.asr === 'mock' && !modes.declared_mock) {
    issues.push({
      key: 'ASR_MODE',
      message:
        '生产环境不允许静默跑语音桩（无论说什么都返回同一句，检索结果与语音无关）。' +
        '接真供应商：ASR_MODE=http + ai-service 的 ASR_PROVIDER=openai_compat；' +
        '或明确声明这是演示部署：ALLOW_MOCK_PROVIDERS=true'
    })
  }

  return issues
}

/**
 * 生产环境配置不达标时抛错，由 main.ts 的 catch 打日志并 `exit(1)`。
 * 非生产环境只把「被忽略的问题」交回调用方记 warn，不阻断启动。
 */
export function assertSecureConfig(env: NodeJS.ProcessEnv = process.env): ConfigIssue[] {
  const issues = checkConfig(env)
  if (issues.length > 0) {
    const detail = issues.map((i) => `  · ${i.key}: ${i.message}`).join('\n')
    throw new Error(`生产环境配置不安全，拒绝启动：\n${detail}`)
  }
  return issues
}
