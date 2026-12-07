/**
 * cloudrun-contract.mjs — 云托管迁移的传输层接缝单测
 *
 * 锁死四件事，任何一件破了 callContainer 通道都会静默失效：
 *   1. sign() 的逐字节输出（host 不参与签名）；
 *   2. presignPut() 的绝对 URL 与 presignPutPath() 的相对路径 exp/sig 完全一致；
 *   3. 错 Content-Type 仍然 403（防止有人顺手把「防 JSON 序列化二进制」的校验删掉）；
 *   4. container_path 里 key 的 `/` 与 `+` 被正确编码且能被后端还原。
 *
 * 沿用现有 e2e 风格：node:test + createRequire 读 dist，不引入新框架。
 */
import { test } from 'node:test'
import assert from 'node:assert/strict'
import { createRequire } from 'node:module'
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'

const require = createRequire(import.meta.url)
const { StorageService, sign } = require('../dist/common/storage.js')

const SECRET = 'integration-test-storage-secret-0123456789'
const KEY = 'h/test/asset/L0.jpg'
const EXP = 1800000000000

/** 每次用例都自己管 env，避免污染同进程里的其它 e2e */
function withEnv(patch, fn) {
  const saved = {}
  const keys = Object.keys(patch)
  keys.forEach((k) => {
    saved[k] = process.env[k]
    process.env[k] = patch[k]
  })
  try {
    return fn()
  } finally {
    keys.forEach((k) => {
      if (saved[k] === undefined) delete process.env[k]
      else process.env[k] = saved[k]
    })
  }
}

const BASE_ENV = {
  NODE_ENV: 'test',
  STORAGE_DRIVER: 'local',
  STORAGE_SECRET: SECRET,
  PUBLIC_BASE: 'https://demo.ap-shanghai.run.tcloudbase.com',
  PUT_TTL_S: '900'
}

test('1. sign() 与改造前逐字节一致（公式 op\\nkey\\nexp\\ncontentType，host 不参与）', () => {
  withEnv(BASE_ENV, () => {
    const got = sign('put', KEY, EXP, 'image/jpeg')
    assert.equal(
      got,
      'e52569605e37d1d3a8d8919f39596498afd150c85ab858ed75b76152857da00b',
      '签名公式被改动：callContainer 换 host 后会全量 403'
    )
    // host 不参与签名：换 PUBLIC_BASE 结果必须相同
    const other = withEnv({ ...BASE_ENV, PUBLIC_BASE: 'http://127.0.0.1:8000' }, () =>
      sign('put', KEY, EXP, 'image/jpeg')
    )
    assert.equal(other, got)
    // 任一分量变化都必须改变签名（防止有人把 contentType 从公式里摘掉）
    assert.notEqual(sign('put', KEY, EXP, 'application/json'), got)
    assert.notEqual(sign('get', KEY, EXP, 'image/jpeg'), got)
  })
})

test('2. presignPut() 与 presignPutPath() 的 exp/sig 完全一致', () => {
  withEnv(BASE_ENV, () => {
    const storage = new StorageService()
    const url = storage.presignPut(KEY, 'image/jpeg', 900)
    const containerPath = storage.presignPutPath(KEY, 'image/jpeg', 900)
    assert.equal(url, 'https://demo.ap-shanghai.run.tcloudbase.com' + containerPath)
    assert.ok(containerPath.startsWith('/dev/storage?op=put&key='))

    const a = new URL(url)
    const b = new URL('http://placeholder' + containerPath)
    assert.equal(a.searchParams.get('exp'), b.searchParams.get('exp'), 'exp 必须同源')
    assert.equal(a.searchParams.get('sig'), b.searchParams.get('sig'), 'sig 必须同源')
    assert.equal(a.searchParams.get('key'), KEY)
    assert.ok(Number(a.searchParams.get('exp')) > Date.now())
  })
})

test('3. 错 Content-Type 仍 403（二进制不能被 application/json 序列化后蒙混过关）', () => {
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'album-cloudrun-test-'))
  try {
    withEnv({ ...BASE_ENV, STORAGE_DIR: tmp }, () => {
      const storage = new StorageService()
      const exp = String(Date.now() + 600000)
      const goodSig = sign('put', KEY, Number(exp), 'image/jpeg')
      assert.throws(
        () => storage.write(KEY, exp, 'application/json', goodSig, Buffer.from('not-a-jpeg')),
        (err) => err.status === 403 && err.code === 'SIGNATURE_MISMATCH'
      )
      // 带 charset 的正确类型应归一后通过：与改造前口径一致
      const out = storage.write(KEY, exp, 'image/jpeg; charset=binary', goodSig, Buffer.from('jpeg-bytes'))
      assert.equal(out.etag, '"' + require('node:crypto').createHash('md5').update('jpeg-bytes').digest('hex') + '"')
    })
  } finally {
    fs.rmSync(tmp, { recursive: true, force: true })
  }
})

test('4. container_path 中 key 含 / 与 + 时编码正确且能还原', () => {
  withEnv(BASE_ENV, () => {
    const tricky = 'h/hh/a+b/L0.jpg'
    const storage = new StorageService()
    const path = storage.presignPutPath(tricky, 'image/jpeg', 900)
    assert.ok(path.indexOf('key=h%2Fhh%2Fa%2Bb%2FL0.jpg') > 0, '斜杠与加号都必须被编码：' + path)

    // 后端从 query 取回的是解码后的原始 key，签名必须用这个原始值校验
    const q = new URL('http://placeholder' + path).searchParams
    const recovered = q.get('key')
    assert.equal(recovered, tricky)
    assert.equal(
      q.get('sig'),
      sign('put', recovered, Number(q.get('exp')), 'image/jpeg'),
      '服务端按还原后的 key 验签必须通过'
    )
  })
})
