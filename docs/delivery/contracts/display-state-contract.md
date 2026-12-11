# 上屏四态判定契约（display-state-contract）

> **给小程序仓库的契约**：本文件是 `docs/architecture/V1.7-世界级交付-增量设计与任务分解.md` §2.3 的可交接版本。
> **唯一可执行副本**：`backend/test/fixtures/display-state-table.json`（9 行）。
> 小程序单测与后端 e2e **加载同一个文件**；改规则必须改这个 JSON，改完两端同时红——这是仓库分裂下唯一能防双实现漂移的机制。
> 后端提供方：`GET /v1/households/me`（2/6/14/30s 轮询链路）。本契约不含任何客户端代码。

---

## 1. 后端返回的事实（字段语义，不可合并）

```jsonc
{
  "devices": [{
    "device_id": "…",
    // ① 屏上亮着哪张：只认「已成功展示」的命令；失败不吞上一张
    "now_showing": { "asset_id": "…", "thumb_url": "…", "since": "…", "command_id": "…" } | null,
    // ② 我最近那条 show_assets 命令结束了没有：ack 与否都算
    "last_command": {
      "command_id": "…",
      "asset_id": "…" | null,
      "created_at": "…",   // 服务端受理时刻，晚到栅栏用
      "acked_at": "…" | null,
      "result": "displayed" | "failed" | "ignored" | null,
      "reason": "busy_watching" | "superseded" | "unsupported"
              | "asset_gone" | "storage_full" | "decode_failed" | null,
      "expired": true | false
    } | null
  }]
}
```

**纪律一：`now_showing` 与 `last_command` 绝不合并成一个字段。**
一个字段无法同时表达"屏上是什么"和"我的命令结束了没有"；合并后必然有一半语义在说谎。

**纪律二：`now_showing` 在失败时不归 `null`。**
上一次成功展示 A、这一次 B 失败 → `now_showing` 仍是 A（屏上确实还亮着 A），`last_command.result='failed'`。这两条同时成立才是事实。

**纪律三：`reason` 可能为 `null`（老固件不传），永远要有兜底文案。**

---

## 2. 判定函数（客户端唯一实现）

```ts
type DisplayState = 'not_sent' | 'accepted' | 'shown' | 'browsing' | 'not_shown'

interface DisplayStateView {
  state: DisplayState
  copyKey: string | null        // 见 §3 文案键；not_sent 时为 null
  retryable: boolean            // 是否显示「重试」按钮
  countsAsFailure: boolean      // 是否计入「未上屏」失败统计（browsing / superseded / ignored 都不计）
  tone: 'muted' | 'progress' | 'success' | 'neutral' | 'warning'
}

/** 纯函数，无副作用；输入是本轮 /me 的 now_showing + last_command + 本张的受理回执 */
function deriveDisplayState(input: {
  now_showing: { asset_id: string; since: string } | null
  last_command: LastCommand | null
  self: { asset_id: string; created_at: string } | null   // POST display 的 202 回执
  now: string
}): DisplayStateView
```

**判定顺序（优先级即顺序，不得重排）**

| 序 | 条件 | 状态 |
|---|---|---|
| 1 | `last_command == null` | `not_sent`（不猜） |
| 2 | `last_command.result === 'displayed'` | `shown` |
| 3 | `now_showing.asset_id === self.asset_id` 且 `now_showing.since >= self.created_at` | **`shown`**（晚到栅栏，收敛优先） |
| 4 | `result == null && expired == true` | `not_shown` / `not_shown.expired` |
| 5 | `result == null && expired == false` | `accepted` |
| 6 | `result === 'failed'` | `not_shown` / `not_shown.failed.{reason}`，`reason` 为 null 时 `not_shown.failed.decode_failed` 兜底 |
| 7 | `result === 'ignored' && reason === 'busy_watching'` | `browsing` |
| 8 | `result === 'ignored' && reason === 'superseded'` | `not_shown` / `not_shown.superseded` |
| 9 | `result === 'ignored' && reason == null` | `not_shown` / `not_shown.ignored` |

> 第 3 行是**收敛优先于第 4/5 行**：命令 ack 晚到时（MQTT 抖动、轮询窗口错位），界面必须收敛成「已显示」，不能停在「已受理」让用户看着转圈。

---

## 3. 九行判定表（`display-state-table.json` 的同构摘要）

| # | 后端返回的事实 | 四态 | 文案键 | 中文 | tone | 可重试 | 计入失败 |
|---|---|---|---|---|---|---|---|
| 1 | `last_command = null` | 未下发 | — | —（不显示状态行） | muted | ✗ | ✗ |
| 2 | `result='displayed'` | **已显示** | `shown` | 已显示 | success | ✗ | ✗ |
| 3 | `result=null && expired=false` | **已受理** | `accepted` | 已受理，正在发送 | progress | ✗ | ✗ |
| 4 | `result=null && expired=true` | 未显示 | `not_shown.expired` | 已过期，未显示。请重新发送 | warning | ✅ | ✗ |
| 5 | `result='failed'`（`asset_gone` / `storage_full` / `decode_failed` / `unsupported`） | 未显示 | `not_shown.failed.{reason}` | 见 §4 | warning | ✅ | ✅ |
| 6 | `result='ignored' && reason='busy_watching'` | **相框正在浏览** | `browsing` | 相框正在浏览，未切换 | neutral | ✅ | ✗ |
| 7 | `result='ignored' && reason='superseded'` | 未显示 | `not_shown.superseded` | 已被更新的操作取代，未显示 | neutral | ✗ | ✗ |
| 8 | `result='ignored' && reason=null`（老固件 / Batch A 常态） | 未显示 | `not_shown.ignored` | 相框未切换（可能正在浏览，也可能已被更新的操作取代） | neutral | ✅ | ✗ |
| 9 | `now_showing.asset_id = 本张 && since >= created_at` | **已显示** | `shown` | 已显示 | success | ✗ | ✗ |

**第 5 行与第 6 行的措辞与颜色必须不同**：一个是警示（要用户动手），一个是中性提示（等一会儿再发）。
**第 6 / 7 / 8 行不计入失败统计**，只计入"未切换"计数。

---

## 4. 文案（逐字，两端共用）

| 文案键 | 中文 | 备注 |
|---|---|---|
| `shown` | 已显示 | 终态，不再轮询文案 |
| `accepted` | 已受理，正在发送 | **不得出现「已显示」字样**（PRD §5.2 第 5 行：两者不共用同一个词） |
| `not_shown.expired` | 已过期，未显示。请重新发送 | 不静默消失（PRD §5.2 第 4 行） |
| `not_shown.failed.asset_gone` | 照片已被删除，相框无法显示。请重新选一张 | |
| `not_shown.failed.storage_full` | 相框存储已满，无法显示。请清理后重试 | |
| `not_shown.failed.decode_failed` | 相框无法解码这张照片。请换一张再试 | |
| `not_shown.failed.unsupported` | 相框不支持这张照片的格式。请换一张再试 | |
| `browsing` | 相框正在浏览，未切换 | **Batch A 不可达**（见 §5），键位保留 |
| `not_shown.superseded` | 已被更新的操作取代，未显示 | |
| `not_shown.ignored` | 相框未切换（可能正在浏览，也可能已被更新的操作取代） | Batch A 实际命中的兜底文案 |

---

## 5. 两件必须知道的事实（否则会实现出一个"更诚实但做不到"的界面）

1. **固件今天没有「用户正在浏览」这个事件。**
   `cmd_exec.c` 产生 `ignored` 的四处（`:43` job_clear、`:102` poll 重置、`:144` DUP 无历史、`:150` CMD_GATE_STALE）**没有一处源于用户滑动**。
   所以 Batch A **不得**出现「相框正在浏览」这句话（PRD §5.2 口径修正 2026-12-13）；第 6 行文案只在 P1 固件补 `reason=busy_watching` 后才可达。
   **判定表保留第 6 行**，是因为客户端与后端必须一次对齐 9 行——固件到位时不需要改客户端。

2. **`ignored` 与 `failed` 是两种东西。**
   `failed` = 设备尝试了但没成功（解码失败 / 存储满 / 照片没了）→ 警示 + 可重试 + 计入失败。
   `ignored` = 设备压根没执行展示（旧命令 / 被新命令取代）→ 中性 + 大多不该重试 + 不计入失败。

---

## 6. 轮询与超时（客户端侧）

| 事项 | 口径 |
|---|---|
| 轮询间隔 | 2s / 6s / 14s / 30s 退避（沿用现有链路），文案必须在 ≤8s 内到达终态 |
| 终止条件 | 进入 `shown` / `not_shown`(带 reason) / `not_shown.expired` 即停 |
| 无限转圈的兜底 | `accepted` 连续 30 次轮询仍未变化 → 客户端本地渲染「相框暂无响应，请重试」，**不改 `state`**（后端事实就是"还没回执"） |
| 重试 | `retryable=true` 时显示按钮；重试 = 重新 `POST /v1/devices/{id}/display`，用返回的 `created_at` 替换 `self.created_at`（晚到栅栏必须换新，否则旧栅栏会把新的 failed 误判成 shown） |

---

## 7. 契约变更纪律

- 新增字段一律**可选**（老客户端忽略即行为不变）；
- 新增 `reason` 值必须先改迁移 `202612131300_command_result_reason.sql` 的 CHECK、再改 `household.types.ts` 的白名单、最后改 `display-state-table.json`——**三处同一提交**；
- 9 行判定表的行数变化必须两个仓库同时改，CI 里 `display-result-e2e.mjs` 断言 `rows.length === 9`。
