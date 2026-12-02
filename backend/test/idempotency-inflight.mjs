/**
 * idempotency-inflight.mjs — 幂等表在途超时的单元测试（node --test）
 *
 * 为什么不用 e2e：要复现的是「进程崩在占坑与落盘之间」，服务端自己没法造出这种
 * 半途状态。这里用桩 Db 精确控制 INSERT/SELECT/UPDATE 的返回，测拦截器的分支决策。
 */
import 'reflect-metadata'
import test from 'node:test'
import assert from 'node:assert/strict'
import { of, firstValueFrom } from 'rxjs'
import { IdempotencyInterceptor } from '../dist/common/idempotency.js'

const HOUSEHOLD = 'aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa'
const KEY = 'idem-key-1'

function makeInterceptor({ insert = [], prev = null, update = [] } = {}) {
  const calls = []
  const db = {
    query: async (sql, params) => {
      calls.push({ kind: 'query', sql, params })
      if (sql.startsWith('INSERT INTO idempotency_keys')) return insert
      if (sql.startsWith('UPDATE idempotency_keys')) return update
      return []
    },
    one: async (sql, params) => {
      calls.push({ kind: 'one', sql, params })
      return prev
    }
  }
  const req = {
    method: 'POST',
    path: '/v1/devices/x',
    ctx: { householdId: HOUSEHOLD },
    header: (name) => (name === 'idempotency-key' ? KEY : undefined)
  }
  const res = { statusCode: 201 }
  const context = {
    switchToHttp: () => ({ getRequest: () => req, getResponse: () => res })
  }
  return { interceptor: new IdempotencyInterceptor(db), context, calls }
}

const nextOk = () => {
  let handled = 0
  return {
    handle: () => {
      handled++
      return of('FRESH')
    },
    get handled() {
      return handled
    }
  }
}

test('已完成的 key 直接重放，不重新执行副作用', async () => {
  const body = { ok: true, device_id: 'd1' }
  const { interceptor, context, calls } = makeInterceptor({
    prev: { status: 200, body, created_at: new Date(Date.now() - 3600_000) }
  })
  const next = nextOk()
  const got = await firstValueFrom(await interceptor.intercept(context, next))
  assert.deepEqual(got, body)
  assert.equal(next.handled, 0)
  assert.equal(calls.some((c) => c.sql.startsWith('UPDATE idempotency_keys')), false)
})

test('未超时的在途 key 仍然 409，不接管', async () => {
  const { interceptor, context, calls } = makeInterceptor({
    prev: { status: null, body: null, created_at: new Date() }
  })
  const next = nextOk()
  await assert.rejects(interceptor.intercept(context, next), (err) => {
    assert.equal(err.status, 409)
    assert.equal(err.code, 'IDEMPOTENT_IN_FLIGHT')
    return true
  })
  assert.equal(next.handled, 0)
  // 接管判定放在 SQL 的 WHERE 里（以数据库时钟为准），所以这里仍会发 UPDATE，
  // 但 created_at 未超时 → 0 行命中 → 维持 409。桩 Db 按这个语义返回空。
  assert.equal(calls.some((c) => c.sql.startsWith('UPDATE idempotency_keys')), true)
})

test('超时的在途 key 被原子接管，并刷新 created_at', async () => {
  const { interceptor, context, calls } = makeInterceptor({
    prev: { status: null, body: null, created_at: new Date(Date.now() - 3600_000) },
    update: [{ key: KEY }]
  })
  const next = nextOk()
  const got = await firstValueFrom(await interceptor.intercept(context, next))
  assert.equal(got, 'FRESH')
  assert.equal(next.handled, 1)

  const takeover = calls.find((c) => c.sql.startsWith('UPDATE idempotency_keys'))
  assert.ok(takeover, '应发出接管 UPDATE')
  assert.match(takeover.sql, /created_at = now\(\)/, '接管必须刷新时间戳，防第二个重试者再抢')
  assert.match(takeover.sql, /status IS NULL/, '不能覆盖已完成的结果')
  assert.equal(takeover.params[4], '60', '默认在途超时 60s')
})

test('并发接管时只有一个 UPDATE 命中，落空者仍 409', async () => {
  const { interceptor, context } = makeInterceptor({
    prev: { status: null, body: null, created_at: new Date(Date.now() - 3600_000) },
    update: []
  })
  const next = nextOk()
  await assert.rejects(interceptor.intercept(context, next), (err) => err.status === 409)
  assert.equal(next.handled, 0)
})
