# 语义标签补齐与 ASR 评测 —— 设计与验收

> 主理人裁定 · 2026-11-23 · 对应 `docs/prd/语义检索-PRD.md` P1-2 的落地
> 边界一句话：**存储架构不动、语音链路不动；只补 `search_text` 的真实来源与可复现评测。**

---

## 一、不变量（违反即缺陷）

1. 不改 `infra/migrations/**`：`asset_index` 表结构与 `source` 枚举沿用既有迁移，不新增列。
2. 不改对象键 `h/{household_id}/{asset_id}/{L0|L1|L2}.jpg`、三层派生尺寸、设备缓存路径。
3. 不改 `backend/src/voice/**`、`backend/src/conversation/**`、`ai-service/app/asr/**`、`ai-service/app/model_gateway/**`。
4. 不改 `search.service.ts` / `search.types.ts` / `lexical.ts` / `vocab.ts` / `indexer.service.ts`。
5. `confirm` 不带 `caption`/`tags` 时，响应体与检索行为与改动前一致。

---

## 二、语义标签补齐

### 2.1 入口

`POST /v1/assets/{assetId}/confirm` 增加**可选**字段（向后兼容）：

```jsonc
{
  "upload_id": "uuid",
  "etags": { "L0": "\"...\"", "L1": "\"...\"", "L2": "\"...\"" },
  "caption": "去年 海边 沙滩 度假",   // 可选，≤200 码点
  "tags": ["海边", "度假"]            // 可选，≤12 条、单条 ≤32 码点
}
```

响应体不变：`{ asset_id, upload_status, index_status, bytes }`。

### 2.2 落点

`asset.service.ts` 在既有 `db.tx` 内、`UPDATE assets` 成功之后：

```sql
INSERT INTO asset_index (asset_id, household_id, search_text, source, index_version, updated_at)
VALUES ($1, $2, $3, 'pipeline', 'v1', now())
ON CONFLICT (asset_id) DO UPDATE SET
  household_id  = EXCLUDED.household_id,
  search_text   = EXCLUDED.search_text,
  source        = 'pipeline',
  index_version = 'v1',
  updated_at    = now();
```

- `household_id` 只用会话派生参数；FK 只保证 asset 存在，不保证同户，所以先由 `UPDATE assets ... AND household_id=$5` 证明归属。
- **不碰 `embedding`**：real 模式的向量由 `indexer` 按新 `search_text` 重算；`confirm` 已把 `index_status` 置 `queued`，重算自然发生。批量脚本路径没有 `UPDATE assets` 这句话，所以它在 `INDEX_MODE=real` 时会显式清 `embedding` 并置 `queued`（见 §2.4）。
- **不碰 `index_status`**：仍由既有 `INDEX_MODE` 分支决定（mock=`ready` / real=`queued`）。
- 标签非法（类型错）→ `400 INVALID_ARGUMENT`，整个事务回滚，不会留下“确认了一半”的资产。
### 2.3 三种 `source` 的语义

| source | 写入者 | 用途 |
|---|---|---|
| `seed` | `scripts/seed_search_text.mjs` | 20 张冻结评测集，口径基准 |
| `demo-vocab` | 检索时按 `content_sha256` 兜底 | 无标签资产的演示/链路验收，不代表真实相关性 |
| `pipeline` | `confirm` 可选标签、`scripts/label_assets.mjs` | 真实语义标签，检索优先使用 |

`asset_index` 无行时，`lexicalSearch` 仍按 `r.search_text || demoTextFor(sha)` 兜底；带标签后真文本自然取代兜底。

### 2.4 存量与去重

- `deduped` 分支（同 sha 已 verified）不发 `upload_id`、不走 `confirm`，因此**无法靠接口补标签**。
- 存量补标签走 `backend/scripts/label_assets.mjs`：按 `(household_id, asset_id)` 校验归属后 upsert，复用同一份 `buildSearchText`，支持 `--dry-run`，计数不闭合即 `exit(1)`。
- **real 模式批量补标签必须重新入队**：脚本在该模式下清 `asset_index.embedding` 并把 `assets.index_status` 从 `ready/failed` 置 `queued`；否则文本换了、向量还是旧的。mock 模式不置 `queued`（检索只认 `ready`，置了会让照片从结果里消失）。

### 2.5 安全边界

- `caption`/`tags` 是用户可控文本，但不拼 SQL（全参数化）。
- 控制字符（C0 + DEL）替换为空格；空白折叠；长度按**码点**计（`Array.from`），避免 emoji 被当两字。
- 类型错误硬 `400`；数量超限静默截断（12 条 / 32 码点 / 512 码点），不让一次上传因标签过多失败。
- `household_id` 出现于 body → 全局 `NoHouseholdIdGuard` 直接 `400 HOUSEHOLD_ID_FORBIDDEN`。
- 日志只记 `chars` / `tags` 数量，不记标签内容（家庭照片描述属隐私）。

---

## 三、ASR / 语音检索评测

### 3.1 评测资产

| 文件 | 内容 |
|---|---|
| `backend/test/fixtures/voice-eval-set.json` | 33 条口语 query，6 类：口语虚词 5 / 同义词 6 / 家庭词 6 / 长句 5 / 空与极短 5 / 无匹配 6 |
| `backend/test/fixtures/voice-hotwords.json` | 30 条家庭高频词，**仅评测/未来热词候选，不接入运行时** |
| `backend/scripts/eval_voice.mjs` | 纯函数评测：`tokenize/rank` + `EVAL_SEARCH_TEXT`，无 DB / 无网络 / 无墙钟 |
| `ai-service/tests/fixtures/asr_eval_set.json` | 18 条 ASR 用例，6 类 |
| `ai-service/tests/test_asr_eval.py` | 23 个契约测试（空/单字/标点/中英混合/长句） |

### 3.2 指标与门禁

- `recall@1 / @5 / @9`：正例 top-k 与 `expected` 交集非空；`expected` 允许多主题（e01/e12/e17 都算“海边”）。
- `false_positive_rate`：真负例返回非空的比例。
- 门禁：`recall@9 ≥ 0.90`、`FPR ≤ 0.34`；不达标 `exit 1`，环境缺失 `exit 2`。
- 可复现：`created_at` 固定、无随机、无墙钟参与判定；`elapsed_ms` 只展示。

### 3.3 明确的“不评”

- **不评 WER/CER**：没有真实录音与标注，mock provider 是直通文本，算字错率没有意义。
- **不接热词到运行时**：接热词要改 ASR 请求/供应商参数，属语音链路变更，留作后续独立需求。
- **不掩盖已知缺口**：纯标点目前不被 ai-service 判空（`"。。。"` 长度 3 > 2），端到端检索会正确 `not_found`，但遥测会记 `status='ok'`；测试里显式命名为 `known_gap`，不粉饰。
- 评测集里另有一条负例「外婆」：当前词表没有长辈/老人主题，只能如实记为 `not_found`；它是**能力缺口**，不是“系统本应无结果”，补词表后应提升为正例。

---

## 四、验收结果（2026-11-23 实测）

| 门禁 | 结果 |
|---|---|
| `backend npm test` | exit 0；既有 260 项全绿 + `labels` 20 tests + `labels-e2e` 18 tests + 离线评测 |
| `backend npm run typecheck` | exit 0 |
| `ai-service pytest` | 87 passed（64 基线 + 23 新增） |
| 固件 host | 1839 pass / 0 fail |
| `check_fw_host.sh` | PASS，无 WARN |
| `check_fw_layering.sh` | PASS（13 组件） |
| `check_fw_rt.sh` | PASS rows=13 |

离线评测实测：

```
recall@1=0.765  recall@5=1.000  recall@9=1.000  FPR=0.000
正例 22/22 命中；真负例 11/11 无误报
```

`recall@1` 偏低是**排序精度**问题（长句被虚词 2-gram 稀释后同分，按 id 决胜），不是漏检；语义标签与后续 rerank 才是解。

---

## 五、后续（不在本次范围）

1. **VLM 自动 caption/tags**：从 L0 生成并写入同一 `search_text`、`source='pipeline'`，接口与存储不变；需单独评审隐私与成本。
2. **小程序上传带标签**：`confirm` 增加可选字段即可，小程序侧属 PapillonLumi 仓库，按“只保留一处”纪律单独改。
3. **热词接入运行时**：需改 ASR 请求契约，属语音链路变更。
4. **向量 ANN**：资产到十万级再引 pgvector/Qdrant，当前 `float8[] + JS 余弦` 足够。
