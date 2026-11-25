/**
 * provider-mode.mjs — P0-5 的验收：AI 档位不可静默、不可被客户端操纵
 *
 * 三组断言，对应三条独立的失守路径：
 *   1. 配置体检：生产环境跑 ASR 桩必须显式声明，否则启动即失败（配置层）；
 *   2. 跨服务自检：后端配 real、ai-service 仍 mock → 能被识别出来（服务层）；
 *   3. 请求门：production 下 `X-Mock-Transcript` 一律忽略（协议层）。
 *
 * 为什么第 3 条要单独测：它是唯一一条「配错了也照样能跑」的漏洞 ——
 * 配置体检只看 .env，而伪造转录只要一个 HTTP 头。
 */
import { test } from 'node:test'
import assert from 'node:assert/strict'
import http from 'node:http'
import { createRequire } from 'node:module'

// dist 是 CommonJS（tsconfig module=commonjs），ESM 侧用 createRequire 才拿得到
const require = createRequire(import.meta.url)
const { providerModes, checkConfig } = require('../dist/common/config.js')
const { attestAiService } = require('../dist/common/ai-attest.js')
const { VoiceController } = require('../dist/voice/voice.controller.js')

const STRONG = 'a'.repeat(64)
const STRONG2 = 'b'.repeat(64)
/** 一份「密钥达标」的生产环境基线，各用例只改自己关心的那几项 */
const PROD = {
  NODE_ENV: 'production',
  JWT_SECRET: STRONG,
  STORAGE_SECRET: STRONG2,
  ASR_MODE: 'mock',
  INDEX_MODE: 'mock'
}

const issuesOf = (env) => checkConfig(env).map((i) => i.key)

test('1. 档位解析：缺省与非法值都收敛到 mock，不静默当作 real', () => {
  assert.deepEqual(providerModes({}), { asr: 'mock', index: 'mock', declared_mock: false })
  assert.equal(providerModes({ ASR_MODE: 'HTTP', INDEX_MODE: 'REAL' }).asr, 'http')
  assert.equal(providerModes({ INDEX_MODE: ' REAL ' }).index, 'real')
  // 拼错不能当 real：宁可降级成 mock（并在生产被下面的体检拦住）
  assert.equal(providerModes({ INDEX_MODE: 'tru' }).index, 'mock')
  assert.equal(providerModes({ ALLOW_MOCK_PROVIDERS: 'TRUE' }).declared_mock, true)
})

test('2. 生产体检：跑 ASR 桩不声明 → 拒绝启动；声明或接真供应商 → 通过', () => {
  assert.deepEqual(issuesOf(PROD), ['ASR_MODE'], '未声明时应恰好报 ASR_MODE 一条')
  assert.deepEqual(issuesOf({ ...PROD, ALLOW_MOCK_PROVIDERS: 'true' }), [], '显式声明后放行')
  assert.deepEqual(issuesOf({ ...PROD, ASR_MODE: 'http' }), [], '接真供应商后放行')
  // 非生产环境一律不管：e2e / 本地联调靠默认值跑，在这里发难只会让人把守卫注释掉
  assert.deepEqual(issuesOf({ NODE_ENV: 'test', ASR_MODE: 'mock' }), [])
  // INDEX_MODE=mock 不触发拦截：词面检索读的是真实标签，是诚实的降级能力
  assert.deepEqual(issuesOf({ ...PROD, ASR_MODE: 'http', INDEX_MODE: 'mock' }), [])
})

/** 起一个假的 ai-service /healthz */
function fakeAi(body) {
  return new Promise((resolve) => {
    const server = http.createServer((req, res) => {
      if (req.url !== '/healthz') {
        res.writeHead(404).end()
        return
      }
      res.writeHead(200, { 'content-type': 'application/json' }).end(JSON.stringify(body))
    })
    server.listen(0, '127.0.0.1', () => resolve({ server, url: `http://127.0.0.1:${server.address().port}` }))
  })
}

test('3. 跨服务自检：后端 real + ai-service mock → 报 PROVIDER_MISMATCH', async () => {
  const { server, url } = await fakeAi({
    ok: true,
    provider: 'mock',
    search_provider: 'mock',
    caption_provider: 'mock'
  })
  try {
    const att = await attestAiService(
      { ASR_MODE: 'http', INDEX_MODE: 'real', AI_SERVICE_URL: url },
      2000
    )
    assert.equal(att.reachable, true)
    assert.deepEqual(att.problems.sort(), ['PROVIDER_MISMATCH:asr=mock (期望 openai_compat)', 'PROVIDER_MISMATCH:index=mock (期望 openai_compat)'])
  } finally {
    server.close()
  }
})

test('4. 跨服务自检：供应商对得上 → 无问题；不可达 → 只报 UNREACHABLE，不抛错', async () => {
  const { server, url } = await fakeAi({
    ok: true,
    provider: 'openai_compat',
    search_provider: 'openai_compat',
    caption_provider: 'openai_compat'
  })
  try {
    const okAtt = await attestAiService({ ASR_MODE: 'http', INDEX_MODE: 'real', AI_SERVICE_URL: url }, 2000)
    assert.deepEqual(okAtt.problems, [])
  } finally {
    server.close()
  }

  // 关掉的端口：必须返回结构化结果而不是抛异常（启动期不允许被下游拽崩）
  const down = await attestAiService({ ASR_MODE: 'http', AI_SERVICE_URL: 'http://127.0.0.1:1' }, 500)
  assert.equal(down.reachable, false)
  assert.equal(down.problems.length, 1)
  assert.match(down.problems[0], /^UNREACHABLE:/)
})

/** 直接实例化控制器：不走 HTTP，就能精确断言「这个头到底有没有被采纳」 */
function makeController() {
  const seen = []
  const voice = {
    withRouteDeadline: (p) => p,
    query: (input) => {
      seen.push(input)
      return { ok: true }
    }
  }
  const asr = { isMock: () => true }
  const controller = new VoiceController(voice, asr)
  const req = (headers) => ({
    ctx: { householdId: 'hh-1', deviceId: 'dev-1' },
    header: (name) => headers[String(name).toLowerCase()],
    body: Buffer.from([1, 2, 3, 4])
  })
  return { controller, req, seen }
}

test('5. 请求门：production 下 X-Mock-Transcript 一律忽略（不能用头指定检索词）', async () => {
  const { controller, req, seen } = makeController()
  const headers = {
    'content-type': 'audio/wav',
    'x-mock-transcript': encodeURIComponent('找海边的照片')
  }

  const prev = process.env.NODE_ENV
  try {
    process.env.NODE_ENV = 'production'
    await controller.query(req(headers))
    assert.equal(seen[0].mockText, undefined, 'production 下必须忽略该头，哪怕 ASR_MODE=mock')

    process.env.NODE_ENV = 'test'
    await controller.query(req(headers))
    assert.equal(seen[1].mockText, '找海边的照片', 'dev/test 下仍可用于 e2e')
  } finally {
    if (prev === undefined) delete process.env.NODE_ENV
    else process.env.NODE_ENV = prev
  }
})
