# 语义检索 · JS 全量扫描方案（P1）

> 定位：把向量召回从「最近 200 条截断」改为「keyset 流式全库扫描 + 有界 topK + 双预算」。
> 约束：pglite 无 pgvector、零新增依赖、零新增进程、对外契约逐字节不变。
> 状态：**P1-a、P1-b 已实施**（2026-12-11：P1-a keyset 全库扫描 + 双预算；P1-b BM25/RRF 融合与回归测试 + R1 降级误报修正）。P1-c（ANN）未做。

## 一、先纠正一个事实：当前不是「全量拉」

| 说法 | 实际代码 |
|---|---|
| 「JS 全量拉 embedding 手算余弦」 | `MAX_CANDIDATES = 200`（`search.service.ts:36`），SQL `ORDER BY a.created_at DESC ... LIMIT 200`（`:188`） |

所以现状是**最近上传的 200 条**，不是全库。这带来一个真实缺陷，比「慢」严重得多：

- **老照片不可检索**：`created_at DESC` 截断意味着上传早于最近 200 条的资产，永远进不了候选集。用户搜「去年夏天在海边」——去年那批照片恰好是最早传的——会返回 0 结果，且没有任何报错。这直接违背 V1.6 R17「时间进入检索」的验收。
- **性能不是瓶颈**：200 条 × 512 维 ≈ 10 万次乘加，Node 毫秒级。真正的代价是**覆盖不全**。

本方案要修的是覆盖，不是速度。速度靠预算兜底，不靠砍条数。

## 二、为什么 JS 全量扫描在 pglite 下是唯一可行路径

- 设计文档 §5 预留「P1 换 HNSW」，但 HNSW 属 pgvector 扩展，**pglite e2e 跑不了**（`202611231200_asset_index.sql:2` 已注明）。换成 pgvector 会让 e2e 与服务端行为分叉，违背「同一套 SQL 双模」纪律。
- embedding 存 `double precision[]`、余弦在 JS 算——这条路径已经存在，只是被 `LIMIT 200` 限死了。放开限流即得全库覆盖，不需要任何新依赖。
- 单户规模可控：家庭相册典型 2000–20000 张。全量精确扫描在 Node 里是几十毫秒量级（见 §四），远没到必须 ANN 的地步。

## 三、方案

### 3.1 三个不变

1. **契约不变**：`{status, items, engine, degraded_from}` 四字段原样，不新增错误码。
2. **白名单不变**：`toHits()` 仍是 asset_id 二次校验唯一落点。
3. **降级链不变**：上游故障 → `recent_fallback`；**向量一路全空** → `keyword_fallback`（两路都有命中一律正常 `hybrid`，见 §6.1 R1 修正）。

### 3.2 四个改动

**① keyset 分页，不再 OFFSET**
按 `(a.created_at, a.id)` 降序游标逐批取，走已有 `assets_household_created_idx (household_id, created_at DESC)`：

```sql
SELECT a.id, a.created_at, a.content_sha256, ai.search_text, ai.embedding
  FROM assets a
  LEFT JOIN asset_index ai
    ON ai.asset_id = a.id AND ai.household_id = a.household_id
 WHERE a.household_id = $1 AND a.deleted_at IS NULL
   AND a.upload_status = 'verified' AND a.index_status = 'ready'
   AND (a.created_at, a.id) < ($2, $3)      -- 首批省略此行
 ORDER BY a.created_at DESC, a.id DESC
 LIMIT $4                                    -- SCAN_BATCH
```

- **保留 `LEFT JOIN`（实施时修正了初稿的 `JOIN`）**：`JOIN` 会把「有标签但无向量」的行整个滤掉，`mock→real` 切换期的存量资产会从词面兜底里一起消失。正确做法是 LEFT JOIN 全带上：向量循环对 `embedding` 为空的行直接跳过（不算向量命中），但它们仍参与批内 `rank()` 词面兜底（原 `:171` 注释的约束）。
- keyset 而非 `OFFSET`：深翻页不退化；pglite / postgres 同一条 SQL。
- **已验证**（2026-12-10 实测 `@electric-sql/pglite`）：行构造器 `(created_at, id) < ($2,$3)` 可用，显式展开写法同样可用。实施时优先行构造器，pglite 与服务端行为一致。

**② 有界 topK，不存全量**
`k ≤ 9`（`effective_top_k` 夹紧）。维护长度 ≤ k 的有序数组，每次插入后截断。**不写堆**——k 只有个位数，`O(N·k)` 实际是 `O(N)`。

**③ 双预算，先到先停**

| 常量 | 建议值 | 作用 |
|---|---|---|
| `SCAN_BATCH` | 500 | 单批行数，决定峰值内存 |
| `SCAN_MAX_ROWS` | 20000 | 单次查询扫描上限，防十万级库拖死请求 |
| `SCAN_BUDGET_MS` | 800 | 时间上限；超时即停，返回已算结果 |

超过任一预算：停止扫描，返回已算 topK，条目标 `low_confidence=true`（**复用已有字段**），不新增状态码。宁可给「可能不全但相关」的结果，也不给 0 结果。

**④ 前置缩小继续用**
时间/地点条件已在 `assetFilter()` 里拼成 SQL（`:296–306`），扫描前就缩了候选；无内容词时仍走 `recentFallback()` 原路，不受本方案影响。

### 3.3 批内词面兜底的位置

原实现是「先向量 topK，不足再对**同批 rows** 跑词面」。改成流式后，`rows` 不再是一次性全量，所以：

- 每批算完余弦后，**同时**对该批 `search_text` 跑词面打分（P1-b 起为 `rankBm25`），把向量命中与词面命中都喂进同一个 topK 结构（各带来源标记）。
- 扫描结束再经 `reciprocalRankFusion()` 融合两路（见 §6.1），不再有旧的「向量优先、词面补足」二选一判定。

`keyword_fallback` 的触发条件以 §6.1 当前口径为准（仅向量一路全空）；旧文档里的 `useKeyword = keywordHits.length >= vectorHits.length` 已废弃——它会在两路都有命中、只是词面更强时误标降级。

## 四、数字估算（为什么不需要 ANN）

| 项 | 值 |
|---|---|
| 单条 embedding | 512 维 × 8B = 2KB 原始；JSON 文本约 6KB |
| 单批 500 条 | 峰值内存 ≈ 3MB（一批 + k 条） |
| 2000 张（典型家庭） | 2000×512 ≈ 100 万次乘加，Node < 20ms |
| 20000 张（上限） | 20000×512 ≈ 1000 万次乘加，约 30–60ms；主要开销在按批反序列化 |
| 100000 张 | 5000 万次乘加 + 600MB 传输 → **超预算，降级返回已算结果** |

结论：单户 2 万张以内，全量精确扫描比 ANN 更简单、更准（无近似损失），且不引依赖。

## 五、改动点（文件级）

| 文件 | 改动 |
|---|---|
| `backend/src/search/search.service.ts` | `hybridSearch` 取数段改为分页循环；新增私有 `scanAll()`；`MAX_CANDIDATES` 语义拆成 `SCAN_BATCH` / `SCAN_MAX_ROWS` |
| `backend/src/search/search.types.ts` | `SearchConfig` 增 `scan_batch` / `scan_max_rows` / `scan_budget_ms`，env 可覆盖并夹紧（防手滑配 0） |
| `backend/test/search-service.mjs` | 新增「200 条之外的老照片可检索」用例（纯逻辑，构造 300 条假行） |
| `backend/test/place-e2e.mjs` / `search-e2e.mjs` | 增 300+ 条样本，验证时间/地点条件与全量扫描叠加 |
| 迁移 | **无**。走已有 `assets_household_created_idx`；`asset_index` 已有 `household_idx` |

## 六、与 ANN 目标形态的关系

- 本方案是 **O(N) 精确扫描**：全库覆盖、无近似损失、零依赖；代价是线性延迟。
- 升级阈值（写进文档，满足任一再切）：单户资产 > 5 万，或单次检索 P95 > 300ms，或扫描预算命中率 > 10%。
- 切法：`search_engine` 配置切 `pgvector_hnsw`（仅 postgres 生产）；pglite e2e 永远走本方案，保证测试与服务端语义同构。
- rerank 是后续排序质量工作，与本方案的「召回覆盖」正交，不互相阻塞。

### 6.1 P1-b：BM25 与 RRF 融合（已实施）

- BM25 使用本次检索扫描到的全部文本计算 IDF、词频与文档长度归一化，取前 `topK`；`k1=1.2`、`b=0.75`，RRF 排名常数为 `60`，均为固定内部参数，不增加配置项或依赖。
- 向量与 BM25 各自提供有序 topK，按 `1 / (60 + rank)` 累加互惠名次分，再取融合 topK；同分依次按名次和、asset_id 倒序，保证结果可复现。
- 输出 `score`、`low_confidence` 保持来源内语义：同一资产命中两路时优先保留向量余弦，只有词面命中的资产使用 token 命中率；RRF 只改变候选排序，响应字段及固件/小程序契约不变。扫描截断标记仍保留。
- **R1 降级口径（2026-12-11 修正）**：`keyword_fallback` 只在**向量一路全空**（`topVector.length === 0` 且词面有命中）时才标记——这是真正「语义完全没召回、纯靠词面兜底」的降级。两路都有命中、只是词面排名更强时一律保持 `engine=hybrid` / `degraded_from=null`，正常吸收两路候选，不再误标降级。理由：前端 `chat.js` 用 `degraded_from` 显示「只检查了部分照片，结果可能不完整」，健康融合结果被误标会让用户收到错误提示。

## 七、验收标准

1. 构造 300 条资产、最近 200 条之外放 100 条「去年夏天」样本 → 搜「去年夏天」命中全部 100 条（修复覆盖 bug）。
2. 单户 2000 张全量扫描 P95 < 100ms；2 万张 < 300ms。
3. 扫描超预算时返回部分结果 + `low_confidence`，不返回 0、不 5xx。
4. 契约逐字节不变：`status` / `items` / `engine` / `degraded_from` 与改前同形。
5. 跨户召回 = 0（`household_id` 过滤在 SQL 最外层，扫描不放宽）。
6. 无向量但有标签的资产仍能被词面兜底命中（`mock→real` 切换期不丢图）。

## 八、分阶段

- **P1-a（已完成 2026-12-10）**：修覆盖——keyset 全量 + 双预算 + 批内词面兜底。改动 `search.service.ts`（新增 `scanCandidates`）、`search.types.ts`（`scan_batch`/`scan_max_rows`/`scan_budget_ms`）；`search-service.mjs` 增覆盖用例。后端 `npm test` 全绿。
- **P1-b（已完成 2026-12-11）**：排序质量——BM25 词面打分 + RRF 融合向量/词面两路；既有分数字段口径不变；含 R1 降级误报修正（仅向量全空才标 keyword_fallback）。验收指标见 `docs/prd/BM25混合排序-验收指标.md`。
- **P1-c（未做）**：大库——postgres 切 HNSW，pglite 保持全量；接口不变。
