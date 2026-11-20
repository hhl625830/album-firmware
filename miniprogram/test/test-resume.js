/**
 * resume 模块断言（续传记录）
 *
 * 这一层的错误全部发生在「用户看不见的地方」，后果却是最刺眼的：
 *   - 记录了 household_id → 违反归属派生约束（串户事故的种子）；
 *   - 票过期还拿着旧 ETag 去 confirm → 服务端拒绝，用户以为「又白传一遍」；
 *   - 文件已被系统回收却不实探 → 列表里出现一条永远传不动的照片；
 *   - 写入失败抛出去 → 上传主链路被一个增强能力搞挂。
 *
 * 跑法：node test/test-resume.js
 */
const path = require('path')
const { makeAsserter } = require('/Users/huhonglin/.workbuddy/skills/wx-page-behavior-test/scripts/harness')

const ROOT = path.join(__dirname, '..')
const { chk, exit } = makeAsserter()

/* ------------------------------------------------------------------ 存储与文件系统 */

let store = {}
let fsMode = { stat: true, readFile: true }
let writes = 0
let throwOnWrite = false

globalThis.wx = {
  getStorageSync: (k) => (k in store ? store[k] : ''),
  setStorageSync: (k, v) => {
    if (throwOnWrite) throw new Error('exceed storage max size')
    writes++
    store[k] = JSON.parse(JSON.stringify(v))
  },
  removeStorageSync: (k) => {
    delete store[k]
  },
  getFileSystemManager: () => ({
    stat: (o) => (fsMode.stat ? o.success({}) : o.fail({ errMsg: 'stat:fail no such file' })),
    readFile: (o) => (fsMode.readFile ? o.success({ data: 'x' }) : o.fail({ errMsg: 'readFile:fail' }))
  })
}

const resume = require(ROOT + '/utils/resume')

/* ------------------------------------------------------------------ 夹具 */

function resetStore() {
  store = {}
  fsMode = { stat: true, readFile: true }
  throwOnWrite = false
}

function makeRecord(over = {}) {
  return Object.assign(
    {
      v: 1,
      key: 'rk_1',
      uploadId: 'up_1',
      assetId: 'asset_1',
      sha: 'sha_1',
      name: 'a.jpg',
      capturedAt: '2026-11-01T08:00:00Z',
      originSize: 900000,
      createdAt: Date.now(),
      expiresAt: Date.now() + 600000,
      puts: [
        { layer: 'L0', url: 'https://cos/L0', headers: {}, expires_in: 600 },
        { layer: 'L1', url: 'https://cos/L1', headers: {}, expires_in: 600 },
        { layer: 'L2', url: 'https://cos/L2', headers: {}, expires_in: 600 }
      ],
      etags: { L0: '"e0"' },
      paths: { L0: '/tmp/L0.jpg', L1: '/tmp/L1.jpg', L2: '/tmp/L2.jpg' },
      bytes: { L0: 1000, L1: 2000, L2: 300 },
      dims: {
        L0: { width: 1024, height: 683 },
        L1: { width: 800, height: 480 },
        L2: { width: 320, height: 192 }
      }
    },
    over
  )
}

function makeItem() {
  return {
    name: 'a.jpg',
    contentSha256: 'sha_1',
    capturedAt: '2026-11-01T08:00:00Z',
    size: 900000,
    layers: {
      L0: { path: '/tmp/L0.jpg', bytes: 1000, width: 1024, height: 683 },
      L1: { path: '/tmp/L1.jpg', bytes: 2000, width: 800, height: 480 },
      L2: { path: '/tmp/L2.jpg', bytes: 300, width: 320, height: 192 }
    }
  }
}

function makeTicket(over = {}) {
  return Object.assign(
    {
      asset_id: 'asset_1',
      upload_id: 'up_1',
      puts: [
        { layer: 'L0', url: 'https://cos/L0', headers: { 'Content-Type': 'image/jpeg' }, expires_in: 600 },
        { layer: 'L1', url: 'https://cos/L1', headers: {}, expires_in: 300 },
        { layer: 'L2', url: 'https://cos/L2', headers: {}, expires_in: 600 }
      ],
      __fetchedAt: 1000
    },
    over
  )
}

;(async () => {
  /* ============ 1. 记录键 ============ */
  resetStore()
  const k1 = resume.makeKey()
  const k2 = resume.makeKey()
  chk('1.1 键带可识别前缀', k1.indexOf('rk_'), 0)
  chk('1.2 两次生成不撞（自增序号在重启后会重来）', k1 !== k2, true)

  /* ============ 2. save / 上限 / 排序 ============ */
  resetStore()
  chk('2.1 没有 key 的记录不写', resume.save({}), false)
  chk('2.2 正常写入', resume.save(makeRecord()), true)
  chk('2.3 落在一个固定键下（不散落成一堆键）', Object.keys(store).join(','), resume.STORAGE_KEY)

  resume.save(makeRecord({ key: 'rk_1', createdAt: 100, name: 'old' }))
  chk('2.4 同 key 覆盖而不是追加', store[resume.STORAGE_KEY].length, 1)
  chk('2.5 覆盖后是新值', store[resume.STORAGE_KEY][0].name, 'old')

  resetStore()
  for (let i = 0; i < 25; i++) resume.save(makeRecord({ key: 'rk_' + i, createdAt: 1000 + i }))
  chk('2.6 最多留 20 条', store[resume.STORAGE_KEY].length, resume.MAX_RECORDS)
  chk('2.7 新的排前面（老的先被丢）', store[resume.STORAGE_KEY][0].key, 'rk_24')
  chk('2.8 最老的被淘汰', store[resume.STORAGE_KEY].some((r) => r.key === 'rk_0'), false)

  resetStore()
  throwOnWrite = true
  chk('2.9 存储写失败只返回 false，不抛（续传是增强能力）', resume.save(makeRecord()), false)

  /* ============ 3. patch ============ */
  resetStore()
  resume.save(makeRecord({ key: 'rk_1' }))
  resume.save(makeRecord({ key: 'rk_2', createdAt: 1 }))
  chk('3.1 命中更新', resume.patch('rk_1', { etags: { L0: '"a"', L1: '"b"' } }), true)
  chk('3.2 改到位', Object.keys(store[resume.STORAGE_KEY].find((r) => r.key === 'rk_1').etags).length, 2)
  chk('3.3 不存在的 key 返回 false', resume.patch('rk_none', { etags: {} }), false)
  chk(
    '3.4 不存在的 key 不能凭空造出一条（已确认删除的不能复活）',
    store[resume.STORAGE_KEY].length,
    2
  )

  /* ============ 4. remove / find / clear ============ */
  resetStore()
  resume.save(makeRecord({ key: 'rk_1' }))
  chk('4.1 find 能取回', resume.find('rk_1').assetId, 'asset_1')
  chk('4.2 find 取不到返回 null', resume.find('rk_x'), null)
  chk('4.3 remove 成功', resume.remove('rk_1'), true)
  chk('4.4 删完就没了', resume.find('rk_1'), null)
  chk('4.5 再删返回 false', resume.remove('rk_1'), false)
  resume.save(makeRecord({ key: 'rk_9' }))
  resume.clear()
  chk('4.6 clear 清空整个键', resume.find('rk_9'), null)

  /* ============ 5. fromTicket 的记录内容 ============ */
  resetStore()
  const rec = resume.fromTicket(makeItem(), 'rk_1', makeTicket(), { L0: '"e0"' }, null)
  chk('5.1 带 upload_id', rec.uploadId, 'up_1')
  chk('5.2 带 asset_id', rec.assetId, 'asset_1')
  chk('5.3 带内容指纹', rec.sha, 'sha_1')
  chk('5.4 三层文件路径都在', Object.keys(rec.paths).sort().join(','), 'L0,L1,L2')
  chk('5.5 三层字节都在', rec.bytes.L1, 2000)
  chk('5.6 三层尺寸都在（续传后 confirm 要用）', rec.dims.L1.width + 'x' + rec.dims.L1.height, '800x480')
  chk('5.7 不含 household_id（归属一律由会话派生）', JSON.stringify(rec).indexOf('household'), -1)
  chk('5.8 不含原图路径（少留一份可关联信息）', JSON.stringify(rec).indexOf('originPath'), -1)

  // expiresAt 取最短有效期：L1 只给 300s
  chk('5.9 票有效期取三层最短', rec.expiresAt, 1000 + 300 * 1000)
  chk('5.10 带版本号（结构变了能识别）', rec.v, 1)

  const rec2 = resume.fromTicket(makeItem(), 'rk_1', makeTicket(), {}, { createdAt: 555 })
  chk('5.11 续写时保留原 createdAt（年龄不被续传刷回 0）', rec2.createdAt, 555)

  const noExpire = resume.fromTicket(
    makeItem(),
    'rk_2',
    makeTicket({ puts: [{ layer: 'L0', url: 'u', headers: {}, expires_in: 0 }] }),
    {},
    null
  )
  chk('5.12 票面没给有效期就记 0（不许当永久有效）', noExpire.expiresAt, 0)

  /* ============ 6. ticketOf 的反推 ============ */
  resetStore()
  const t = resume.ticketOf(makeRecord())
  chk('6.1 有效记录能还原成票', !!t, true)
  chk('6.2 upload_id 一致', t.upload_id, 'up_1')
  chk('6.3 __fetchedAt 用 expiresAt 反推（剩余有效期与记录一致）',
    makeRecord().expiresAt - 600 * 1000, t.__fetchedAt)
  chk('6.4 已过期返回 null（不能拿废票去 PUT）', resume.ticketOf(makeRecord({ expiresAt: Date.now() - 1 })), null)
  chk('6.5 没有 upload_id 返回 null', resume.ticketOf(makeRecord({ uploadId: '' })), null)
  chk('6.6 没有 puts 返回 null', resume.ticketOf(makeRecord({ puts: [] })), null)
  chk('6.7 没有 expiresAt 返回 null', resume.ticketOf(makeRecord({ expiresAt: 0 })), null)

  /* ============ 7. toItem ============ */
  resetStore()
  const item = resume.toItem(makeRecord())
  chk('7.1 id 带 r_ 前缀（与选图项区分，避免 abort 撞令牌）', item.id, 'r_rk_1')
  chk('7.2 留住本地记录键', item.resumeKey, 'rk_1')
  chk('7.3 票有效时可续传', !!item.ticket, true)
  chk('7.4 进度按已完成层字节算（L0/3300 ≈ 30%）', item.progress, 30)
  chk('7.5 列表缩略图用 L2 不用 L0', item.path, '/tmp/L2.jpg')
  chk('7.6 状态是待上传，不是失败', item.status, 'pending')

  const expiredItem = resume.toItem(makeRecord({ expiresAt: Date.now() - 1 }))
  chk('7.7 票过期时 ticket 为 null（降级普通上传）', expiredItem.ticket, null)
  chk('7.8 过期时 ETag 全部清掉（新 upload_id 配旧 ETag 必被拒）', Object.keys(expiredItem.etags).length, 0)
  chk('7.9 过期仍可重传（retryable）', expiredItem.retryable, true)

  const noThumb = resume.toItem(makeRecord({ paths: { L0: '/tmp/L0.jpg' }, bytes: { L0: 1000 } }))
  chk('7.10 没有 L2 时退回 L0（有东西看总比灰块强）', noThumb.path, '/tmp/L0.jpg')

  /* ============ 8. 字节统计 ============ */
  resetStore()
  chk('8.1 已完成层字节', resume.layerBytesOf(makeRecord(), { L0: 'x', L2: 'y' }), 1300)
  chk('8.2 没有 ETag 时算 0', resume.layerBytesOf(makeRecord(), {}), 0)
  chk('8.3 总字节', resume.totalBytesOf(makeRecord()), 3300)

  /* ============ 9. 文件实探 ============ */
  resetStore()
  chk('9.1 stat 成功即存在', await resume.probe('/tmp/L0.jpg'), true)
  chk('9.2 空路径直接 false', await resume.probe(''), false)

  fsMode = { stat: false, readFile: true }
  chk('9.3 stat 不支持时退回读 1 字节', await resume.probe('/tmp/L0.jpg'), true)

  fsMode = { stat: false, readFile: false }
  chk('9.4 两种都失败才算文件没了', await resume.probe('/tmp/L0.jpg'), false)

  /* ============ 10. load 的三种落点 ============ */
  resetStore()
  resume.save(makeRecord({ key: 'rk_ok' }))
  let out = await resume.load()
  chk('10.1 文件齐全 → 可恢复', out.restorable.length, 1)
  chk('10.2 不误报丢失', out.lost.length, 0)

  resetStore()
  resume.save(makeRecord({ key: 'rk_lost' }))
  fsMode = { stat: false, readFile: false }
  out = await resume.load()
  chk('10.3 文件没了 → 归到 lost（界面要给「原图已失效」）', out.lost.length, 1)
  chk('10.4 lost 不进待传列表', out.restorable.length, 0)
  chk('10.5 lost 记录被清掉（下次进页面不重复报错）', resume.find('rk_lost'), null)

  resetStore()
  resume.save(makeRecord({ key: 'rk_old', createdAt: Date.now() - resume.MAX_AGE_MS - 1000 }))
  writes = 0
  out = await resume.load()
  chk('10.6 超过 24h 的直接丢弃（临时文件必然已被回收）', out.restorable.length + out.lost.length, 0)
  chk('10.7 超龄记录不实探文件（省一次 IO）', writes >= 1, true)

  resetStore()
  resume.save(makeRecord({ key: 'rk_v0', v: 0 }))
  out = await resume.load()
  chk('10.8 版本不符的记录跳过', out.restorable.length, 0)

  resetStore()
  resume.save(makeRecord({ key: 'rk_a' }))
  resume.save(makeRecord({ key: 'rk_b', createdAt: Date.now() - 1 }))
  out = await resume.load()
  chk('10.9 多条同时恢复', out.restorable.length, 2)
  chk('10.10 恢复后写回存储（保留全部有效记录）', store[resume.STORAGE_KEY].length, 2)

  /* ============ 11. 坏数据不炸 ============ */
  resetStore()
  store[resume.STORAGE_KEY] = 'not-an-array'
  chk('11.1 存储里是脏数据时当作空（不抛）', (await resume.load()).restorable.length, 0)

  resetStore()
  store[resume.STORAGE_KEY] = [null, makeRecord({ key: 'rk_good' })]
  out = await resume.load()
  chk('11.2 数组里混着 null 也能跳过', out.restorable.length, 1)

  exit()
})()
