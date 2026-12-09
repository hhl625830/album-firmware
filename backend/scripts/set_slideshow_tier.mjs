/**
 * set_slideshow_tier.mjs — G07 轮播分档实测的**运维开关**（只写 devices.prefs）
 *
 * 为什么要有它：轮播间隔要在同一台真机上逐档观测（15s / 30s / 60s）。若只能改
 * 固件常量 SLSH_INTERVAL_MS，每换一档都要重编译 + 重烧录，几分钟起步，而且
 * 换档过程本身会干扰「手动翻页后是否被自动覆盖」的判断。云端覆盖固件默认值
 * 本来就是设计内的路径（display_config.slideshow.interval_ms，0 = 走固件常量），
 * 这里只给它一个可写入口 —— **不加产品接口、不加用户可见设置**。
 *
 * 用法（后端必须停机：pglite 单写者，服务在跑时打不开同一个库）：
 *   node scripts/set_slideshow_tier.mjs 15000
 *   node scripts/set_slideshow_tier.mjs 60000 <device_id>
 *   node scripts/set_slideshow_tier.mjs off          # 删除该键，回到固件常量
 *   node scripts/set_slideshow_tier.mjs list         # 看当前分档与设备
 *
 * 写的是 `devices.prefs.slideshow_interval_ms`，与 command.service.ts 的
 * slideshowIntervalOf() 同一口径（0/缺省 = 走固件常量，非零夹紧 1000..600000）。
 */
import { PGlite } from '@electric-sql/pglite'
import path from 'node:path'

const MIN_MS = 1000
const MAX_MS = 600000
const dbPath = process.env.PGLITE_PATH || path.resolve(import.meta.dirname, '..', 'var', 'pglite')

const arg = process.argv[2]
if (!arg) {
  console.error('用法: node scripts/set_slideshow_tier.mjs <ms|off|list> [device_id]')
  process.exit(2)
}

const db = new PGlite(dbPath)
try {
  const devices = await db.query(
    `SELECT id, household_id, prefs->>'slideshow_interval_ms' AS interval_ms, unbound_at
       FROM devices ORDER BY bound_at DESC`
  )
  const paired = devices.rows.filter((r) => r.unbound_at === null)

  if (arg === 'list') {
    for (const d of paired) {
      console.log(`${d.id}  prefs.interval=${d.interval_ms ?? '(缺省:固件常量)'}  hh=${d.household_id}`)
    }
    console.log(`共 ${paired.length} 台在绑设备`)
    process.exit(0)
  }

  const target = process.argv[3]
  const ids = target ? paired.filter((d) => d.id === target) : paired
  if (ids.length === 0) {
    console.error(target ? `设备 ${target} 不存在或已解绑` : '没有在绑设备')
    process.exit(1)
  }

  if (arg === 'off') {
    for (const d of ids) {
      await db.query(`UPDATE devices SET prefs = COALESCE(prefs, '{}'::jsonb) - 'slideshow_interval_ms' WHERE id = $1`, [d.id])
      console.log(`已清除 ${d.id} 的分档覆盖 → 回到固件常量`)
    }
    process.exit(0)
  }

  const ms = Number(arg)
  if (!Number.isFinite(ms) || ms <= 0) {
    console.error('分档必须是正整数毫秒（或 off / list）')
    process.exit(2)
  }
  const clamped = Math.min(Math.max(Math.floor(ms), MIN_MS), MAX_MS)
  if (clamped !== Math.floor(ms)) {
    console.error(`警告: ${ms} 超出 ${MIN_MS}..${MAX_MS}，按 ${clamped} 下发（与固件夹紧口径一致）`)
  }
  for (const d of ids) {
    await db.query(
      `UPDATE devices
          SET prefs = COALESCE(prefs, '{}'::jsonb) || jsonb_build_object('slideshow_interval_ms', $2::int)
        WHERE id = $1`,
      [d.id, clamped]
    )
    console.log(`已设 ${d.id} → ${clamped}ms（设备下次轮询生效，≤3s）`)
  }
} finally {
  await db.close()
}
