/**
 * run-if-exists.mjs — 测试链登记点的条件执行器
 *
 * 背景：架构 §8.3 要求 T01 在 package.json 的 `test` 链里一次性登记
 * albums-e2e / label-e2e / dedup / dedup-e2e 四个由 T03/T05 交付的文件。
 * 直接 `node test/xxx.mjs` 会让 V1.3 中间的每一次 npm test 都因文件不存在而红。
 * 这里按参数顺序执行**已存在**的文件，缺失的打印 SKIP；文件一到即自动纳入门禁，
 * 不需要再改 package.json（T03/T05 只管写测试文件）。
 */
import { spawnSync } from 'node:child_process'
import fs from 'node:fs'
import path from 'node:path'

let failed = 0
for (const name of process.argv.slice(2)) {
  /*
   * package.json 传的是后端根目录相对路径（test/xxx.mjs），不是相对本文件目录；
   * 少一层 '..' 会拼成 backend/test/test/xxx.mjs，导致交付后的测试被永久 SKIP。
   */
  const file = path.resolve(import.meta.dirname, '..', name)
  if (!fs.existsSync(file)) {
    console.log(`  SKIP ${name}（尚未交付，登记保留）`)
    continue
  }
  console.log(`  RUN  ${name}`)
  const result = spawnSync(process.execPath, [file], { stdio: 'inherit', cwd: path.resolve(import.meta.dirname, '..') })
  if (result.error) throw result.error
  if (result.status !== 0) failed = result.status || 1
}
if (failed) process.exit(failed)
