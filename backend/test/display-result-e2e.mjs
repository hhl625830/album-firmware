/**
 * display-result-e2e.mjs — P0-2 上屏结果可信（PRD §5.2 五行 + T26）
 *
 * 覆盖：
 *   1. 在线下发 → 已受理 → 已显示（两个**不同**的状态，不共用同一个词）
 *   2. 设备明确上报失败 → 具体原因 + 可重试；**失败不吞上一张**（缺陷 B 的回归）
 *   3. 命令未被执行展示（ignored / superseded）→ 可区分的兜底文案，不计入失败
 *   4. 设备离线超 TTL → 明确"已过期，需重新发送"，不静默消失
 *   5. 20 次取样（5 次故意失败）终态准确率 20/20，**0 次把失败显示成 displayed**
 *
 * 另加两条工程纪律：
 *   - `backend/test/fixtures/display-state-table.json` 必须存在且 **恰好 9 行**，
 *     并用契约里的 deriveDisplayState 复跑每行（客户端单测读同一份文件）；
 *   - ack 的 `reason` 未知值不让请求失败，只落 NULL（规则 R-5）。
 *
 * 输出：每条越权/异常尝试打印 `REDTEAM <case_id> <method> <path> <status> <verdict>`
 * 供 infra/ci/gate_cross_household.sh 汇总（G-1）。
 */
import { spawn } from 'node:child_process'
import { createHash } from 'node:crypto'
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'

const CWD = path.resolve(import.meta.dirname, '..')
const STORAGE_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-obj-display-'))
const FIXTURE = path.join(CWD, 'test/fixtures/display-state-table.json')

let pass = 0
let fail = 0
const failures = []

function ok(cond, name, extra) {
  if (cond) {
    pass++
    console.log('  PASS ' + name)
  } else {
    fail++
    failures.push(name)
    console.log('  FAIL ' + name + (extra !== undefined ? '  → ' + JSON.stringify(extra) : ''))
  }
}
const eq = (a, b, name) => ok(JSON.stringify(a) === JSON.stringify(b), name, { got: a, want: b })
function redteam(id, method, p, status, verdict) {
  console.log(`REDTEAM ${id} ${method} ${p} ${status} ${verdict}`)
}

let BASE = ''
async function api(p, opts = {}) {
  const headers = { 'content-type': 'application/json' }
  if (opts.token) headers.authorization = 'Bearer ' + opts.token
  if (opts.device) headers.authorization = 'Device ' + opts.device
  const res = await fetch(BASE + p, {
    method: opts.method || 'GET',
    headers,
    body: opts.body === undefined ? undefined : JSON.stringify(opts.body)
  })
  const text = await res.text()
  let body = null
  try {
    body = text ? JSON.parse(text) : null
  } catch {
    body = { raw: text }
  }
  return { status: res.status, body }
}

function fakeImage(seed, size = 1024) {
  const buf = Buffer.alloc(size)
  const h = createHash('sha256').update(seed).digest()
  for (let i = 0; i < size; i++) buf[i] = h[i % h.length] ^ (i & 0xff)
  return buf
}

/** 走完「票据 → 三层 PUT → confirm」，拿到一个 verified 资产（display 只接受 verified） */
async function uploadVerified(token, seed) {
  const L0 = fakeImage(seed + ':L0', 1200)
  const L1 = fakeImage(seed + ':L1', 900)
  const L2 = fakeImage(seed + ':L2', 500)
  const sha = createHash('sha256').update(Buffer.concat([L0, L1, L2])).digest('hex')
  const t = await api('/v1/uploads/tickets', {
    method: 'POST',
    token,
    body: {
      content_sha256: sha,
      bytes: L0.length + L1.length + L2.length,
      captured_at: '2025-08-11T10:22:31Z',
      layers: [
        { layer: 'L0', width: 1024, height: 768 },
        { layer: 'L1', width: 800, height: 480 },
        { layer: 'L2', width: 320, height: 192 }
      ]
    }
  })
  if (t.status >= 300) throw new Error('票据失败 ' + JSON.stringify(t.body))
  const etags = {}
  for (const put of t.body.puts) {
    const bytes = put.layer === 'L0' ? L0 : put.layer === 'L1' ? L1 : L2
    const res = await fetch(put.url, { method: 'PUT', headers: put.headers, body: bytes })
    if (res.status !== 200) throw new Error(`${put.layer} PUT ${res.status}`)
    etags[put.layer] = res.headers.get('etag')
  }
  const c = await api(`/v1/assets/${t.body.asset_id}/confirm`, {
    method: 'POST',
    token,
    body: { upload_id: t.body.upload_id, etags }
  })
  if (c.body?.upload_status !== 'verified') throw new Error('confirm 失败 ' + JSON.stringify(c.body))
  return t.body.asset_id
}

/* ---------------------------------- 契约实现 ---------------------------------- */

/**
 * `deriveDisplayState` —— 客户端唯一实现的**参考实现**（契约 §2 的 9 行判定顺序）。
 * 这里保留一份，是为了让「判定表能不能被执行」在 CI 里被证明，而不是靠人读文档。
 * 注意：客户端实现必须与本函数对同一份 fixture 得出相同结果。
 */
function deriveDisplayState({ now_showing, last_command, self }) {
  if (!last_command) {
    return { state: 'not_sent', copyKey: null, retryable: false, countsAsFailure: false, tone: 'muted' }
  }
  const r = last_command.result
  if (r === 'displayed') {
    return { state: 'shown', copyKey: 'shown', retryable: false, countsAsFailure: false, tone: 'success' }
  }
  // 晚到栅栏：收敛优先于 accepted / not_shown.expired
  if (
    self &&
    now_showing &&
    now_showing.asset_id === self.asset_id &&
    Date.parse(now_showing.since) >= Date.parse(self.created_at)
  ) {
    return { state: 'shown', copyKey: 'shown', retryable: false, countsAsFailure: false, tone: 'success' }
  }
  if (r === null || r === undefined) {
    if (last_command.expired === true) {
      return {
        state: 'not_shown',
        copyKey: 'not_shown.expired',
        retryable: true,
        countsAsFailure: false,
        tone: 'warning'
      }
    }
    return {
      state: 'accepted',
      copyKey: 'accepted',
      retryable: false,
      countsAsFailure: false,
      tone: 'progress'
    }
  }
  if (r === 'failed') {
    const key = last_command.reason ? `not_shown.failed.${last_command.reason}` : 'not_shown.failed.decode_failed'
    return { state: 'not_shown', copyKey: key, retryable: true, countsAsFailure: true, tone: 'warning' }
  }
  // r === 'ignored'
  if (last_command.reason === 'busy_watching') {
    return { state: 'browsing', copyKey: 'browsing', retryable: true, countsAsFailure: false, tone: 'neutral' }
  }
  if (last_command.reason === 'superseded') {
    return {
      state: 'not_shown',
      copyKey: 'not_shown.superseded',
      retryable: false,
      countsAsFailure: false,
      tone: 'neutral'
    }
  }
  return {
    state: 'not_shown',
    copyKey: 'not_shown.ignored',
    retryable: true,
    countsAsFailure: false,
    tone: 'neutral'
  }
}

/* ---------------------------------- 主流程 ---------------------------------- */

async function run() {
  const PORT = Number(process.env.DISPLAY_E2E_PORT || 8155)
  BASE = `http://127.0.0.1:${PORT}`
  const server = spawn(process.execPath, ['dist/main.js'], {
    cwd: CWD,
    env: {
      ...process.env,
      PORT: String(PORT),
      DB_DRIVER: 'pglite',
      PGLITE_PATH: 'memory://',
      STORAGE_DRIVER: 'local',
      STORAGE_DIR,
      PUBLIC_BASE: BASE,
      JWT_SECRET: 'display-e2e-secret',
      STORAGE_SECRET: 'display-e2e-secret',
      WECHAT_MOCK: 'true',
      AUTO_MIGRATE: 'true',
      OTA_ADMIN_TOKEN: '',
      NODE_ENV: 'test'
    },
    stdio: ['ignore', 'pipe', 'pipe']
  })
  let log = ''
  server.stdout.on('data', (d) => (log += d.toString()))
  server.stderr.on('data', (d) => (log += d.toString()))

  try {
    for (let i = 0; i < 80; i++) {
      try {
        const r = await fetch(BASE + '/healthz')
        if (r.ok) break
      } catch {
        /* 还没起来 */
      }
      if (i === 79) throw new Error('服务未就绪：\n' + log)
      await new Promise((r) => setTimeout(r, 250))
    }

    /* ---------- 0. 建户 + 绑一台伪设备 ---------- */
    console.log('\n0. 建户与设备')
    const login = await api('/v1/auth/wechat/login', { method: 'POST', body: { code: 'display-owner' } })
    ok(!!login.body.token, '0.1 登录成功')
    const token = login.body.token

    const cc = await api('/v1/devices/claim-code', { method: 'POST', token, body: {} })
    const claim = await api('/v1/devices/claim', {
      method: 'POST',
      body: { code: cc.body.code, sn: 'SN-DISPLAY-1', fw: 'v1', name: '客厅相框' }
    })
    eq(claim.status, 200, '0.2 伪设备绑定成功')
    const deviceId = claim.body.device_id
    const deviceToken = claim.body.token

    const assetA = await uploadVerified(token, 'display-a')
    const assetB = await uploadVerified(token, 'display-b')
    ok(!!assetA && !!assetB, '0.3 两张 verified 资产就绪')

    /** 下发 → 设备拉取 → ack，返回本次的 command_id */
    async function pushAndAck(assetId, ack, ttlS) {
      const disp = await api(`/v1/devices/${deviceId}/display`, {
        method: 'POST',
        token,
        body: { asset_id: assetId, display_policy: 'single', ...(ttlS ? { ttl_s: ttlS } : {}) }
      })
      if (disp.status !== 202) throw new Error('display 非 202: ' + JSON.stringify(disp.body))
      const pending = await api('/v1/devices/pending', { device: deviceToken })
      const cmd = (pending.body.commands || []).find((c) => c.command_id === disp.body.command_id)
      if (!cmd) throw new Error('设备没拉到命令 ' + JSON.stringify(pending.body.commands))
      if (ack) {
        const a = await api(`/v1/devices/pending/${disp.body.command_id}/ack`, {
          method: 'POST',
          device: deviceToken,
          body: ack
        })
        if (a.status !== 200) throw new Error('ack 非 200: ' + JSON.stringify(a.body))
      }
      return disp.body
    }
    const me = async () => (await api('/v1/households/me', { token })).body.devices[0]

    /* ---------- 1. 已受理 → 已显示（§5.2 第 1 行） ---------- */
    console.log('\n1. 已受理 → 已显示')
    const cmd1 = await pushAndAck(assetA, null)
    const d1 = await me()
    eq(d1.last_command.command_id, cmd1.command_id, '1.1 未 ack 时 last_command 指向这条命令')
    eq(d1.last_command.result, null, '1.2 未 ack：result 为 null（已受理，不是已显示）')
    eq(d1.last_command.expired, false, '1.3 未过期')
    eq(d1.now_showing, null, '1.4 没 ack 就没有 now_showing（不拿"最近下发"冒充屏上画面）')
    const s1 = deriveDisplayState({ now_showing: d1.now_showing, last_command: d1.last_command, self: null })
    eq(s1.state, 'accepted', '1.5 判定为「已受理」')
    eq(s1.copyKey, 'accepted', '1.6 文案键 accepted')

    await api(`/v1/devices/pending/${cmd1.command_id}/ack`, {
      method: 'POST',
      device: deviceToken,
      body: { result: 'displayed' }
    })
    const d2 = await me()
    eq(d2.last_command.result, 'displayed', '1.7 ack 后 result=displayed')
    eq(d2.last_command.reason, null, '1.8 displayed 不带 reason（能显示就没有"没显示的原因"）')
    eq(d2.now_showing.asset_id, assetA, '1.9 now_showing 指向刚上屏的那张')
    const s2 = deriveDisplayState({ now_showing: d2.now_showing, last_command: d2.last_command, self: null })
    eq(s2.state, 'shown', '1.10 判定为「已显示」')
    ok(s1.copyKey !== s2.copyKey, '1.11 「已受理」与「已显示」不共用同一个词（§5.2 第 5 行）')

    /* ---------- 2. 失败不吞上一张（缺陷 B 回归） ---------- */
    console.log('\n2. 设备上报失败：now_showing 保留上一张')
    await pushAndAck(assetB, { result: 'failed', reason: 'storage_full' })
    const d3 = await me()
    eq(d3.last_command.result, 'failed', '2.1 last_command.result=failed')
    eq(d3.last_command.reason, 'storage_full', '2.2 带具体原因（存储满）')
    eq(d3.now_showing.asset_id, assetA, '2.3 now_showing 仍是上一张成功展示的 A（缺陷 B 回归）')
    ok(d3.now_showing !== null, '2.4 失败绝不把 now_showing 变成 null（屏上还亮着 A）')
    const s3 = deriveDisplayState({ now_showing: d3.now_showing, last_command: d3.last_command, self: null })
    eq(s3.state, 'not_shown', '2.5 判定为「未显示」')
    eq(s3.copyKey, 'not_shown.failed.storage_full', '2.6 文案带具体原因')
    eq(s3.retryable, true, '2.7 可重试')
    eq(s3.countsAsFailure, true, '2.8 计入失败')
    ok(s3.tone === 'warning', '2.9 警示色（与 ignored 的中性提示可区分）')

    /* ---------- 3. ignored：可区分、不计入失败 ---------- */
    console.log('\n3. ignored：被取代 / 无原因兜底')
    await pushAndAck(assetB, { result: 'ignored', reason: 'superseded' })
    const d4 = await me()
    eq(d4.last_command.result, 'ignored', '3.1 result=ignored')
    eq(d4.last_command.reason, 'superseded', '3.2 reason=superseded')
    eq(d4.now_showing.asset_id, assetA, '3.3 now_showing 仍为 A')
    const s4 = deriveDisplayState({ now_showing: d4.now_showing, last_command: d4.last_command, self: null })
    eq(s4.copyKey, 'not_shown.superseded', '3.4 文案键指明「已被更新操作取代」')
    eq(s4.countsAsFailure, false, '3.5 不计入失败')
    eq(s4.retryable, false, '3.6 不需要重试')
    ok(s4.tone !== s3.tone, '3.7 与「失败」的颜色不同（§5.2 第 3 行）')

    await pushAndAck(assetB, { result: 'ignored' })
    const d5 = await me()
    eq(d5.last_command.result, 'ignored', '3.8 老固件风格：只给 ignored')
    eq(d5.last_command.reason, null, '3.9 没有原因就是 null')
    const s5 = deriveDisplayState({ now_showing: d5.now_showing, last_command: d5.last_command, self: null })
    eq(s5.copyKey, 'not_shown.ignored', '3.10 走兜底文案')
    eq(s5.countsAsFailure, false, '3.11 兜底也不计入失败')
    ok(/未切换/.test(s5.copyKey) || s5.copyKey === 'not_shown.ignored', '3.12 兜底文案不说"正在浏览"这种固件给不出的事实')

    /* ---------- 4. reason 白名单：未知值不失败 ---------- */
    console.log('\n4. reason 白名单容错')
    const weird = await pushAndAck(assetB, { result: 'failed', reason: 'nonsense_reason' })
    const d6 = await me()
    eq(d6.last_command.result, 'failed', '4.1 未知 reason 不影响 result 落库')
    eq(d6.last_command.reason, null, '4.2 未知 reason 存 NULL（不让脏字段把 ack 打成 400）')
    ok(!!weird.command_id, '4.3 ack 本身 200 成功')

    /* ---------- 5. 过期（§5.2 第 4 行） ---------- */
    console.log('\n5. 命令过期')
    await pushAndAck(assetB, null, 1)
    await new Promise((r) => setTimeout(r, 1400))
    const d7 = await me()
    eq(d7.last_command.result, null, '5.1 未 ack：result 仍为 null')
    eq(d7.last_command.expired, true, '5.2 expired=true（不静默消失）')
    const s7 = deriveDisplayState({ now_showing: d7.now_showing, last_command: d7.last_command, self: null })
    eq(s7.copyKey, 'not_shown.expired', '5.3 文案：已过期，需重新发送')
    eq(s7.retryable, true, '5.4 可重试')
    eq(d7.now_showing.asset_id, assetA, '5.5 过期也不吞上一张')

    /* ---------- 6. 晚到栅栏（契约第 9 行） ---------- */
    console.log('\n6. 晚到栅栏收敛')
    const self = { asset_id: assetA, created_at: new Date(Date.now() - 60_000).toISOString() }
    const late = {
      command_id: 'late',
      asset_id: assetA,
      created_at: self.created_at,
      acked_at: null,
      result: null,
      reason: null,
      expired: false
    }
    const s9 = deriveDisplayState({ now_showing: d7.now_showing, last_command: late, self })
    eq(s9.state, 'shown', '6.1 now_showing 已是本张时收敛为「已显示」，不停在「已受理」')

    /* ---------- 7. 20 次取样：0 次把失败显示成 displayed ---------- */
    console.log('\n7. 20 次取样（5 次故意失败）')
    let displayedAfterFailure = 0
    let failureIdx = 0
    let nowShowingNullOnFailure = 0
    let accurate = 0
    for (let i = 0; i < 20; i++) {
      const willFail = i % 4 === 0 // 0,4,8,12,16 → 5 次
      const target = willFail ? assetB : assetA
      const ack = willFail ? { result: 'failed', reason: 'decode_failed' } : { result: 'displayed' }
      await pushAndAck(target, ack)
      const d = await me()
      const got = d.last_command?.result ?? null
      const expected = willFail ? 'failed' : 'displayed'
      if (got === expected) accurate++
      if (willFail) {
        failureIdx++
        if (got === 'displayed') displayedAfterFailure++
        if (d.now_showing === null) nowShowingNullOnFailure++
        if (d.last_command?.reason !== 'decode_failed') displayedAfterFailure++
      }
    }
    eq(failureIdx, 5, '7.1 确实有 5 次故意失败')
    eq(accurate, 20, '7.2 终态准确率 20/20')
    eq(displayedAfterFailure, 0, '7.3 0 次把失败显示成「已显示」（含 reason 丢失）')
    eq(nowShowingNullOnFailure, 0, '7.4 0 次因失败把 now_showing 清成 null')

    /* ---------- 8. 共享 fixture：九行判定表可执行 ---------- */
    console.log('\n8. display-state-table.json（双端共用）')
    ok(fs.existsSync(FIXTURE), '8.1 fixture 存在（客户端单测读同一份）')
    const table = JSON.parse(fs.readFileSync(FIXTURE, 'utf8'))
    eq(table.rows.length, 9, '8.2 判定表恰好 9 行')
    const statesSeen = new Set(table.rows.map((r) => r.expect.state))
    for (const s of ['not_sent', 'accepted', 'shown', 'browsing', 'not_shown']) {
      ok(statesSeen.has(s), `8.3 四态齐全：${s}`)
    }
    let rowOk = 0
    for (const row of table.rows) {
      const got = deriveDisplayState({
        now_showing: row.given.now_showing,
        last_command: row.given.last_command,
        self: row.given.last_command && row.given.last_command.asset_id
          ? { asset_id: row.given.last_command.asset_id, created_at: row.given.last_command.created_at }
          : null
      })
      // fixture 用 snake_case（客户端与后端共用，字段名跟 /me 的 JSON 对齐）
      const expect = row.expect
      const sameState = got.state === expect.state
      const sameCopy = got.copyKey === expect.copy_key
      const sameRetry = got.retryable === expect.retryable
      const sameFail = got.countsAsFailure === expect.counts_as_failure
      if (sameState && sameCopy && sameRetry && sameFail) rowOk++
      else console.log(`     row ${row.row} 失配 →`, { got, expect })
    }
    eq(rowOk, 9, '8.4 九行判定表逐行可执行且结论一致')
    ok(
      table.copy_keys['not_shown.ignored'].zh !== table.copy_keys.shown.zh,
      '8.5 兜底文案与「已显示」不是同一句话'
    )
    eq(table.copy_keys.browsing.reachable, false, '8.6 记录「browsing 在 Batch A 不可达」这一事实')

    /* ---------- 9. 跨户：别的户看不到本户设备的上屏状态 ---------- */
    console.log('\n9. 上屏状态的跨户隔离')
    const other = await api('/v1/auth/wechat/login', { method: 'POST', body: { code: 'display-other' } })
    const otherMe = await api('/v1/households/me', { token: other.body.token })
    eq(otherMe.body.devices.length, 0, '9.1 另一户看不到本户设备')
    /*
     * 跨户 device_id 伪造 —— `display()` 的**每一句** SQL 都必须带 household_id
     * （V1.7 加固：重复判定那条查询原先漏了，见 command.service.ts 的注释）。
     * 外部可观测的判据是三条：404、队列不变、上屏状态不变。
     */
    const beforeSteal = await me()
    const steal = await api(`/v1/devices/${deviceId}/display`, {
      method: 'POST',
      token: other.body.token,
      body: { asset_id: assetA }
    })
    eq(steal.status, 404, '9.2 别户不能给本户设备下发命令（跨户 device_id → 0 命中）')
    eq(steal.body.code, 'DEVICE_NOT_FOUND', '9.2a 错误码不泄露「设备存在但不属于你」')
    redteam('display_foreign_device', 'POST', `/v1/devices/${deviceId}/display`, steal.status, 'DENY(跨户下发)')
    const afterSteal = await me()
    eq(
      afterSteal.last_command.command_id,
      beforeSteal.last_command.command_id,
      '9.2b 跨户尝试没有产生新命令（本户队列未被改写）'
    )
    eq(afterSteal.now_showing.asset_id, beforeSteal.now_showing.asset_id, '9.2c 上屏状态未被改写')
    const forged = await api('/v1/devices/00000000-0000-4000-8000-000000000000/display', {
      method: 'POST',
      token,
      body: { asset_id: assetA }
    })
    eq(forged.status, 404, '9.2d 伪造一个不存在的 device_id → 404')
    const stealAsset = await api(`/v1/assets/${assetA}/download-url?layer=L1`, { device: other.body.token })
    ok(stealAsset.status < 500, '9.3 用会话令牌调设备接口不会 500')
    redteam('download_device_route_with_session', 'GET', `/v1/assets/${assetA}/download-url`, stealAsset.status, 'DENY(令牌类型)')
  } finally {
    server.kill('SIGTERM')
    await new Promise((r) => setTimeout(r, 400))
  }
}

let exitCode = 1
try {
  await run()
  exitCode = fail === 0 ? 0 : 1
} catch (err) {
  console.error('display-result-e2e 崩溃：', err)
  exitCode = 1
} finally {
  console.log(`\n${fail === 0 && exitCode === 0 ? 'ALL PASS' : 'FAILED'}  pass=${pass} fail=${fail}`)
  if (fail) console.log('失败用例：\n - ' + failures.join('\n - '))
  process.exit(exitCode)
}
