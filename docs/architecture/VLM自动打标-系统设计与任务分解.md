# VLM 自动打标 —— 系统设计与任务分解

> 版本 v1.0 · 架构师：高见远（Gao） · 中文
> 上游：`docs/prd/VLM自动打标-PRD.md`（v1.0，8 条 P0）
> 本文是**实现依据**：所有路径、字段、SQL、接口签名、调用顺序均为定稿；工程师按 Part B 的 5 个任务实施。
> 配套图：`docs/architecture/class-diagram.mermaid`、`docs/architecture/sequence-diagram.mermaid`（与本文 §3/§4 同源）。

---

## 〇、先裁决：上游三个歧义点

在动手前必须先把 PRD 里会「两种说法并存」的地方钉死，否则工程师和测试各写一半。以下为**最终决定**，不再保留备选。

### 0.1 `source` 语义冲突（PRD 第 39 行 vs 第 85 行）——决定：**新增 `label_source` 列，`source` 不动**

| 维度 | 列名 | 取值 | 含义 | 谁写 |
|---|---|---|---|---|
| 写入通道 / 评测可信度 | `asset_index.source` | `seed` / `demo-vocab` / `pipeline`（**保持现状**） | 「这段文字是从哪条链路落库的」 | confirm、label_assets.mjs、VLM 回写**都写 `pipeline`** |
| 文字作者 / 覆盖判定 | `asset_index.label_source`（**新增**） | `auto` / `vlm` / `user` / `manual` | 「这段文字是谁写的」——**用户手填优先完全由这一列判定** | confirm=`user`；VLM 回写=`vlm`；存量脚本=`manual`；兜底=`auto` |

- PRD 第 85 行的 `source='vlm'` **作废**，改为 `source='pipeline', label_source='vlm'`；第 39 行的 `source='pipeline'` 保留。两处不再冲突。
- 判定规则唯一真相：`label_source IN ('user','manual')` → **锁定**，任何机器回写（VLM / label_assets.mjs / 重试）都不得覆盖；`label_source IN ('auto','vlm')` → 可写。
- 可测试断言：`SELECT label_source FROM asset_index WHERE asset_id=$1 AND household_id=$2`。测试不读 `source` 判断优先级。
- 存量回填迁移：`source IN ('pipeline','seed')` 的行 → `label_source='manual'`（保守锁定，绝不把可能是人写的文字开放给机器覆盖）；其余 → `auto`。

> 为什么不给 `source` 直接加 `vlm` 枚举值：`source` 已被 `label_assets.mjs`、seed 注入、indexer 兜底三处共用，且 PRD P0-7 明确要求用户手填写 `source='pipeline'`。改 `source` 会同时动评测口径、存量脚本和 P0-7 验收；新增一列是**唯一不产生回归的解**。

### 0.2 P0 用户手填缺 UI 入口——决定：**P0 不新增可见输入界面，走可选参数 + 接口级测试**

- `uploader.js` 的 `uploadAsset(opts)` 增加**可选** `opts.caption` / `opts.tags`，内部透传给 `confirm()`；不传时请求体仍是 `{upload_id, etags}`，**逐字段、逐键序与现网一致**。
- 用户手填在 P0 的真实入口 = `POST /v1/assets/:assetId/confirm` 的 `caption`/`tags` 字段（经 `uploader.js` 可选参数可达）。**P0 没有输入控件**；PRD P1-2 的编辑入口按期另排。
- 覆盖分支由 `backend/test/label-worker.mjs` 的接口级/e2e 测试锁定（先 confirm 带 caption，再跑 worker，断言 `search_text` 保留手填语义、`label_source='user'`、VLM 未被调用）。
- 明确不含糊：**P0 用户可见的行为只有「上传后自动出标签」；「人写的说了算」在 P0 是已实现且被测试保证的后端能力，不是可见 UI 功能。**

### 0.3 P0-8「不动 embedding/index_status」与 P0-5「复用 real 模式清 embedding + requeue」——决定：**按模式切分，默认 mock 严格不变**

- **mock（默认，P0 门禁跑这一档）**：VLM 回写**只写** `search_text / source / label_source / updated_at` 四个字段，`embedding` / `index_status` / `index_version` / `model` **逐字段不变**。P0-8 在此档严格成立。
- **real（显式配置 `INDEX_MODE=real`）**：文本变化后旧向量不可信，回写成功后在同一事务内执行与 `label_assets.mjs` **完全相同**的两句 SQL（清 `embedding` + `index_status='queued'`，均带 `household_id` 且带 `label_source='vlm'` 守卫）。这不是打标模块自创索引操作，而是复用既有重排语义交给 indexer 状态机。
- 该差异写进测试：mock 档断言「逐字段不变」，real 档断言「仅按既有口径失效并入队」。

---

# Part A · 系统设计

## 1. 实现方案

### 1.1 核心技术难点

| 难点 | 结论 |
|---|---|
| 没有 MQ，但要异步、失败可重试可查询 | **DB 任务表 `label_jobs` + 进程内定时器 worker**，完全照搬 `IndexerModule` 的 `setInterval + scanOnce()` 形态。pglite 与 postgres 共用同一套 SQL；`Db.tx()` 在 pglite 下串行、在 pg 下取独立连接。P0 单实例部署；多实例需 P1 换真 MQ 或加 `SKIP LOCKED`（本文不建议在 P0 引入） |
| 供应商能力放哪，不能污染 ASR | **ai-service 的 `model_gateway/vlm_client.py` + `caption/` 域**，与 `embedding_client.py` 平行。`model_gateway/client.py`（音频计量）**一行不动**；VLM 不接 `Metering`（音频毫秒语义不适用） |
| 不上传原图、长边 ≤1024 | 云端**根本不存在原图对象**：小程序只产 L0/L1/L2，原图留在设备。worker 只读 `layers.L0.key` 对应的对象；出网前做**防御性尺寸断言**（读 `layers.L0.width/height`，`max>1024` 直接判 `L0_TOO_LARGE`，**绝不在云端缩放/重编码**） |
| 竞态：confirm 与异步回写谁赢 | 入队与用户标签写入在**同一事务**内、且入队排在标签 upsert 之后 → worker 看不见未提交的任务；回写 SQL 再带 `label_source` CASE 守卫做第二道锁。两道保证下用户永远赢 |
| 跨户 | `household_id` 只从 `ctxOf(req)` 服务端派生；任务表存户号；claim 时 `JOIN assets ON household_id` 双条件；所有 UPDATE/INSERT 带 `household_id`；`NoHouseholdIdGuard` 在 Controller 前拦注入 |
| 日志不泄密 | 只允许 `caption_len` / `tags_count` / `code` / `asset_id` / `attempts`；**禁止** caption/tags/household/图片 hash 全文；错误只存枚举码，不存 exception message 里可能夹带的模型输出 |

### 1.2 框架与选型

- 后端：沿用 **NestJS 模块化单体 + 直写 SQL**（`common/db.ts`），**不引入** ORM / BullMQ / Redis / 新依赖。
- ai-service：沿用 **FastAPI + Pydantic v2 + httpx**，新增 `caption` 域路由；熔断复用 `model_gateway/circuit.py` 的纯逻辑 `CircuitBreaker`（它是域无关的）。
- 图片出网：后端读本地 L0 字节 → base64 → `POST {AI_SERVICE_URL}/caption`；供应商 SDK/密钥只在 ai-service。**mock 档零外部出网**（`VlmMockProvider` 用 L0 字节的 sha256 派生确定性 caption/tags）。
- 架构模式：分层（Controller → Service → Worker → Gateway → Provider）+ 事务性发件箱（transactional outbox 的轻量形态：任务表与业务写入同事务）。

### 1.3 关键不变量（任何改动不得违反）

1. `label-text.ts` 是 caption/tags → `search_text` 的**唯一装配点**；VLM 结果也必须过 `buildSearchText()`，绝不另写拼接/限长。
2. `buildSearchText()` 返回 `null` → **不写** `asset_index`，任务记 `skipped_reason='empty_label'`。
3. 用户/脚本文字（`user`/`manual`）为锁定态，机器只写 `auto`/`vlm`。
4. 不打标签内容进日志；不打 `household_id` 进标签相关日志。
5. 不改三层存储契约、`VOICE_ENABLED`、搜索内核、固件载荷、命令/轮询链路。

## 2. 文件清单

图例：**新增** / **修改** / **不改（明确列出以防误动）**。路径均相对仓库根。

### 2.1 基础设施与配置（T01）

| 文件 | 状态 | 要点 |
|---|---|---|
| `infra/migrations/202611260100_label_jobs.sql` | 新增 | `ALTER TABLE asset_index ADD COLUMN IF NOT EXISTS label_source` + 回填；建 `label_jobs` 表与 3 个索引；全 `IF NOT EXISTS` |
| `backend/src/label/label.types.ts` | 新增 | `LabelStatus`、`LabelSource`、`CaptionResult`、`resolveLabelConfig()`（启动即校验，非法值抛错） |
| `backend/src/label/label.module.ts` | 新增 | Nest Module + `OnModuleInit/Destroy` 定时器（照 `indexer.module.ts`，`unref()`） |
| `backend/src/app.module.ts` | 修改 | `imports` 增加 `LabelModule` |
| `backend/src/common/storage.ts` | 修改 | 新增**服务端内部** `readByKey(key): Buffer`（免签名，仅供 worker 读 L0；外部仍走 presign+read） |
| `backend/package.json` | 修改 | `test` 脚本追加 `node test/label-worker.mjs` |
| `backend/.env.example` | 修改 | 新增 `LABEL_ENABLED` / `LABEL_SCAN_MS` / `LABEL_MAX_ATTEMPTS` / `CAPTION_TIMEOUT_MS` / `AI_SERVICE_URL` 说明 |
| `ai-service/.env.example` | 修改 | 新增 `VLM_PROVIDER` / `VLM_FALLBACK_PROVIDER` / `VLM_BASE_URL` / `VLM_API_KEY` / `VLM_MODEL` / `VLM_TIMEOUT_MS` / `VLM_MAX_ATTEMPTS` / `VLM_CIRCUIT_*` |

### 2.2 ai-service VLM 适配层（T02）

| 文件 | 状态 | 要点 |
|---|---|---|
| `ai-service/app/caption/config.py` | 新增 | 独立 `CaptionSettings` + `load_caption_settings()`；**未知 provider 抛 RuntimeError**（模块 import 期即失败）；不接音频计量 |
| `ai-service/app/caption/schemas.py` | 新增 | `CaptionRequest` / `CaptionResponse` Pydantic 模型；`image_b64`、长边、household_id 校验 |
| `ai-service/app/caption/service.py` | 新增 | 域编排：解码/尺寸复核 → `VlmGateway.describe()` → 归一成 `{caption, tags}`；**不打图像与文字日志** |
| `ai-service/app/caption/router.py` | 新增 | `POST /caption`，错误映射 `{code, message}`（与 `/asr/*` 同形） |
| `ai-service/app/caption/__init__.py` | 新增 | 空包标记 |
| `ai-service/app/model_gateway/providers/__init__.py` | 修改 | 追加 `CaptionResult`、`VlmError`（kind 复用 timeout/server/client/network）、`VlmProvider` Protocol；**ASR/Embedding 定义一行不动** |
| `ai-service/app/model_gateway/providers/vlm_mock.py` | 新增 | 按 L0 字节 sha256 确定性产出 caption/tags，零出网 |
| `ai-service/app/model_gateway/providers/vlm_openai_compat.py` | 新增 | OpenAI-compatible chat/completions，`image_url` 用 data URI；只发 L0 字节 |
| `ai-service/app/model_gateway/vlm_client.py` | 新增 | `VlmGateway`：主备装配 + 熔断 + 超时/重试纪律；**不实例化 Metering** |
| `ai-service/app/main.py` | 修改 | import `caption_settings`（拼错启动失败）、`include_router(caption_router)`、启动日志与 `/healthz` 补 `caption_provider` |
| `ai-service/tests/test_caption_gateway.py` | 新增 | 确定性、未知 provider 启动失败、超时不重试、5xx 重试一次、无音频计量 |

### 2.3 后端异步打标（T03）

| 文件 | 状态 | 要点 |
|---|---|---|
| `backend/src/label/caption-client.ts` | 新增 | 后端唯一调 `/caption` 的出口；超时/5xx 重试 1 次、超时不重试、进程内熔断；只记计数/错误码 |
| `backend/src/label/label-job.service.ts` | 新增 | `enqueueInTx` / `claimOne` / `finish` / `fail` / `retry` / `statusOf`；**所有 SQL 带 household_id** |
| `backend/src/label/label.worker.ts` | 新增 | `scanOnce()`：claim → 跳过锁定态 → 尺寸守卫 → 读 L0 → 调 VLM → `buildSearchText` → 守卫式回写 → 收尾 |
| `backend/src/label/label.controller.ts` | 新增 | `GET /v1/assets/:assetId/label-job`、`POST /v1/assets/:assetId/label-job/retry`（`SessionGuard`） |
| `backend/src/asset/asset.service.ts` | 修改 | confirm 同事务：upsert 增加 `label_source='user'`；之后 `enqueueInTx`；响应体**不变** |
| `backend/src/asset/asset.module.ts` | 修改 | `imports: [CommandModule, LabelModule]`（无环：`LabelModule` 不依赖 `AssetModule`） |
| `backend/scripts/label_assets.mjs` | 修改 | 写 `label_source='manual'`；加 `user/manual` 守卫；`label_jobs` 命中用户标签时跳过；计数新增 `locked` 类 |

### 2.4 小程序与测试（T04 / T05）

| 文件 | 状态 | 要点 |
|---|---|---|
| `PapillonLumi/wechat_miniprogram/miniprogram/album/utils/uploader.js` | 修改 | `confirm(..., label)` 条件追加 `caption`/`tags`；`uploadAsset` 接 `opts.caption/opts.tags` 并透传；不带时请求体逐字段不变 |
| `backend/test/label-worker.mjs` | 新增 | mock 确定性、用户优先、跨户、失败重试、空标签、L0 尺寸守卫、日志脱敏 7 组断言 |
| `backend/test/labels-e2e.mjs` | 修改 | 追加 confirm 带/不带描述两条路径 + `label_source` 断言 |
| `backend/test/labels.mjs` | 修改 | 追加 `buildSearchText` 的 `label_source` 无关性回归（纯函数不感知来源） |
| `ai-service/tests/test_caption_api.py` | 新增 | `POST /caption` 契约、错误码、image_b64 不进日志、`/healthz` 暴露 caption_provider |
| `backend/test/e2e.mjs` | 修改 | 追加「confirm 不被 VLM 故障阻塞」+ 跨户注入断言（T05） |
| `backend/test/search-e2e.mjs` | 修改 | 追加按 VLM 文本命中 + `embedding/index_status` mock 档不变断言（T05） |

### 2.5 明确「不改」清单

- `firmware/**`（全部）、`VOICE_ENABLED`、任何语音链路（`backend/src/voice/**`、`ai-service/app/asr/**`、`ai-service/app/model_gateway/client.py`/`metering.py`）
- 搜索内核：`backend/src/search/search.service.ts`、`indexer.service.ts`、`lexical.ts`、`vocab.ts`、`embedding-client.ts`、`search.types.ts`
- `backend/src/search/label-text.ts`（唯一装配点，**逻辑一行不动**）
- `embedding` / `index_status` 的常规写入路径（仅 real 档按 0.3 复用既有失效语义）
- 命令轮询链路：`backend/src/command/**`、`backend/src/conversation/**`、`backend/src/device/**`
- 三层存储契约、对象键规则、`assets` / `uploads` 表结构
- `PapillonLumi/**` 下两个硬件文件（`.opj` / `.dra`）的**既有改动**——不看、不改、不提交

## 3. 数据结构与接口

```mermaid
classDiagram
    class LabelJob {
        +string id
        +string asset_id
        +string household_id
        +string status
        +int attempts
        +int max_attempts
        +Date next_run_at
        +string last_error_code
        +string skipped_reason
        +Date created_at
        +Date updated_at
    }

    class AssetIndex {
        +string asset_id
        +string household_id
        +string search_text
        +number[] embedding
        +string source
        +string label_source
        +string index_version
        +string model
    }

    class BuiltLabel {
        +string text
        +string[] tags
    }

    class CaptionResult {
        +string caption
        +string[] tags
        +string provider
        +int ms
    }

    class LabelConfig {
        +boolean enabled
        +int scan_ms
        +int max_attempts
        +int caption_timeout_ms
        +string ai_service_url
    }

    class Db {
        +DbDriver driver
        +open() Db
        +query(sql, params) Promise~Row[]~
        +one(sql, params) Promise~Row~
        +tx(fn) Promise~T~
    }

    class StorageService {
        +keyOf(h, a, layer) string
        +head(key) ObjectMeta
        +readByKey(key) Buffer
        +digest(key) Digest
    }

    class BuildSearchText {
        << pure function >>
        +buildSearchText(caption, tags) BuiltLabel
    }

    class AssetController {
        +confirm(req, assetId, body) ConfirmResult
    }

    class AssetService {
        +confirm(h, assetId, input) ConfirmResult
        -upsertUserLabel(q, h, assetId, label) void
    }

    class LabelJobService {
        +enqueueInTx(q, assetId, householdId) void
        +claimOne(limit) LabelJob
        +finish(id, householdId, skippedReason) void
        +fail(id, householdId, code, nextRunAt) void
        +retry(assetId, householdId) LabelJob
        +statusOf(assetId, householdId) LabelJob
    }

    class CaptionClient {
        -string baseUrl
        -int timeoutMs
        -CircuitState breaker
        +caption(bytes, householdId, requestId) CaptionResult
        -allow() boolean
        -recordFailure() void
    }

    class LabelWorker {
        -boolean running
        +scanOnce() int
        -processRow(job) void
        -writeBack(h, assetId, label, source) void
        -guardL0(layers) void
    }

    class LabelController {
        +status(req, assetId) LabelStatusView
        +retry(req, assetId) LabelStatusView
    }

    class CaptionRequest {
        +string image_b64
        +string household_id
        +string request_id
    }

    class CaptionResponse {
        +string caption
        +string[] tags
        +string provider
        +int ms
    }

    class CaptionRouter {
        +post_caption(req) CaptionResponse
    }

    class CaptionService {
        +describe(req) CaptionResponse
        -validateImage(b64) bytes
    }

    class CaptionSettings {
        +string provider
        +string fallback_provider
        +string base_url
        +string api_key
        +string model
        +int timeout_ms
        +int max_attempts
        +providers() string[]
    }

    class CircuitBreaker {
        +int fail_threshold
        +int window_ms
        +int open_ms
        +allow(now_ms) boolean
        +on_success() void
        +on_failure(now_ms) void
    }

    class VlmGateway {
        -VlmProvider[] providers
        -CircuitBreaker breaker
        +describe(image_bytes, timeout_s) CaptionResult
        +build_gateway(settings) VlmGateway
    }

    class VlmProvider {
        <<interface>>
        +string name
        +describe(image_bytes, timeout_s) CaptionResult
    }

    class MockVlmProvider {
        +string name
        +describe(image_bytes, timeout_s) CaptionResult
    }

    class OpenAIVlmProvider {
        +string name
        +string base_url
        +string api_key
        +string model
        +describe(image_bytes, timeout_s) CaptionResult
    }

    AssetController --> AssetService : confirm()
    AssetService --> BuildSearchText : user caption/tags
    AssetService --> LabelJobService : enqueueInTx() same tx
    LabelWorker --> LabelJobService : claimOne/finish/fail
    LabelWorker --> StorageService : readByKey(L0)
    LabelWorker --> CaptionClient : caption(bytes,h,rid)
    LabelWorker --> BuildSearchText : vlm caption/tags
    BuildSearchText ..> BuiltLabel : returns null if empty
    LabelWorker --> Db : guarded upsert search_text
    LabelController --> LabelJobService : status/retry
    CaptionClient --> CaptionRouter : HTTP POST /caption
    CaptionRouter --> CaptionService : describe()
    CaptionService --> VlmGateway : describe()
    CaptionSettings --> VlmGateway : build_gateway()
    VlmGateway --> CircuitBreaker : uses (no Metering)
    VlmGateway --> VlmProvider : dispatch
    MockVlmProvider ..|> VlmProvider
    OpenAIVlmProvider ..|> VlmProvider
    LabelConfig --> LabelWorker : enabled/scan_ms
    LabelJob "1" --> "1" AssetIndex : same asset guarded write
    CaptionRequest ..> CaptionService : inbound
    CaptionService ..> CaptionResponse : outbound
```

### 3.1 关键接口签名（定稿）

**后端**

```ts
// label/label.types.ts
export type LabelStatus = 'queued' | 'processing' | 'succeeded' | 'failed'
export type LabelSource = 'auto' | 'vlm' | 'user' | 'manual'
export interface CaptionResult { caption: string; tags: string[]; provider: string; ms: number }
export interface LabelConfig {
  enabled: boolean; scan_ms: number; max_attempts: number
  caption_timeout_ms: number; ai_service_url: string; index_mode: 'mock' | 'real'
}
export function resolveLabelConfig(env?: NodeJS.ProcessEnv): LabelConfig // 非法值 throw → 启动失败

// label/label-job.service.ts
enqueueInTx(q: QueryFn, assetId: string, householdId: string): Promise<void>
claimOne(limit: number): Promise<LabelJob | null>
finish(id: string, householdId: string, skippedReason: string | null): Promise<void>
fail(id: string, householdId: string, code: string, nextRunAt: Date): Promise<void>
retry(assetId: string, householdId: string): Promise<LabelJob | null>
statusOf(assetId: string, householdId: string): Promise<LabelStatusView | null>

// label/caption-client.ts
caption(imageBytes: Buffer, householdId: string, requestId: string): Promise<CaptionResult>
// throws ApiError: 502 CAPTION_UPSTREAM / 504 CAPTION_TIMEOUT / 429 CAPTION_RATE_LIMITED

// label/label.worker.ts
scanOnce(): Promise<number> // 单轮处理条数；running 重入直接返回 0

// label/label.controller.ts（SessionGuard，householdId 由 ctxOf(req) 派生）
GET  /v1/assets/:assetId/label-job
     → { asset_id, status, attempts, max_attempts, last_error_code, skipped_reason, next_run_at, updated_at }
       // 无任何文字字段
POST /v1/assets/:assetId/label-job/retry
     → 同上；非 failed 态返回 409 LABEL_JOB_NOT_RETRYABLE
```

**ai-service**

```python
# caption/schemas.py
class CaptionRequest(BaseModel):
    image_b64: str          # L0 JPEG 的 base64，不含 data URI 前缀
    household_id: str       # 只用于审计/计量，绝不下发模型
    request_id: str | None = None

class CaptionResponse(BaseModel):
    caption: str
    tags: list[str]
    provider: str
    ms: int

# caption/router.py
POST /caption  ->  CaptionResponse
# 400 INVALID_IMAGE / 502 CIRCUIT_OPEN|UPSTREAM_ERROR / 504 UPSTREAM_TIMEOUT

# model_gateway/providers/__init__.py
@dataclass(frozen=True)
class CaptionResult:
    caption: str; tags: list[str]; provider: str; ms: int

class VlmError(ProviderError): ...          # kind: timeout | server | client | network

class VlmProvider(Protocol):
    name: str
    async def describe(self, image_bytes: bytes, timeout_s: float) -> CaptionResult: ...

# model_gateway/vlm_client.py
def build_gateway(settings: CaptionSettings) -> VlmGateway: ...
class VlmGateway:
    async def describe(self, image_bytes: bytes, household_id: str) -> CaptionResult: ...
    # 无 Metering 实例；只有 CircuitBreaker
```

### 3.2 数据库契约

**`label_source` 列**（`asset_index`）

```sql
ALTER TABLE asset_index ADD COLUMN IF NOT EXISTS label_source text NOT NULL DEFAULT 'auto';
UPDATE asset_index SET label_source = 'manual'
 WHERE label_source = 'auto' AND source IN ('pipeline', 'seed');
-- 取值：auto | vlm | user | manual（枚举在 label.types.ts 与 SQL 注释各写一份，不改源码处请同步）
```

**`label_jobs` 表**

```sql
CREATE TABLE IF NOT EXISTS label_jobs (
  id              text PRIMARY KEY,          -- 应用层 randomUUID()，规避 pg/pglite 的 uuid() 方言差异
  asset_id        uuid NOT NULL REFERENCES assets(id) ON DELETE CASCADE,
  household_id    uuid NOT NULL REFERENCES households(id),
  status          text NOT NULL DEFAULT 'queued',  -- queued|processing|succeeded|failed
  attempts        integer NOT NULL DEFAULT 0,
  max_attempts    integer NOT NULL DEFAULT 3,
  next_run_at     timestamptz NOT NULL DEFAULT now(),
  last_error_code text,                      -- 只存枚举码，绝不存 exception message / caption / tags
  skipped_reason  text,                      -- user_label | empty_label
  created_at      timestamptz NOT NULL DEFAULT now(),
  updated_at      timestamptz NOT NULL DEFAULT now()
);
CREATE UNIQUE INDEX IF NOT EXISTS label_jobs_asset_uniq ON label_jobs (asset_id);
CREATE INDEX IF NOT EXISTS label_jobs_claim_idx ON label_jobs (status, next_run_at);
CREATE INDEX IF NOT EXISTS label_jobs_household_idx ON label_jobs (household_id);
```

**confirm 同事务 upsert（修改 `asset.service.ts:154-167`）**

```sql
INSERT INTO asset_index
  (asset_id, household_id, search_text, source, label_source, index_version, updated_at)
VALUES ($1, $2, $3, 'pipeline', 'user', 'v1', now())
ON CONFLICT (asset_id) DO UPDATE SET
  household_id  = EXCLUDED.household_id,
  search_text   = EXCLUDED.search_text,
  source        = 'pipeline',
  label_source  = 'user',
  index_version = 'v1',
  updated_at    = now()
WHERE asset_index.household_id = $2
```
紧随其后（同 `q`）：
```sql
INSERT INTO label_jobs (id, asset_id, household_id, status, next_run_at)
VALUES ($4, $1, $2, 'queued', now())
ON CONFLICT (asset_id) DO NOTHING
```

**claim（在 `db.tx` 内 SELECT + UPDATE ... RETURNING；pglite 串行，pg 单 worker）**

```sql
SELECT j.id, j.asset_id, j.household_id, j.attempts, j.max_attempts,
       a.layers->'L0'->>'key'   AS l0_key,
       a.layers->'L0'->>'width'  AS l0_w,
       a.layers->'L0'->>'height' AS l0_h,
       ai.label_source
  FROM label_jobs j
  JOIN assets a ON a.id = j.asset_id AND a.household_id = j.household_id AND a.deleted_at IS NULL
  LEFT JOIN asset_index ai ON ai.asset_id = j.asset_id AND ai.household_id = j.household_id
 WHERE j.status IN ('queued', 'failed')
   AND j.next_run_at <= now()
   AND j.attempts < j.max_attempts
 ORDER BY j.next_run_at, j.created_at
 LIMIT $1
```

**VLM 回写（守卫式 upsert；全部语句带 `household_id`）**

```sql
INSERT INTO asset_index
  (asset_id, household_id, search_text, source, label_source, index_version, updated_at)
VALUES ($1, $2, $3, 'pipeline', 'vlm', 'v1', now())
ON CONFLICT (asset_id) DO UPDATE SET
  search_text  = CASE WHEN asset_index.label_source IN ('auto','vlm') THEN EXCLUDED.search_text ELSE asset_index.search_text END,
  source       = CASE WHEN asset_index.label_source IN ('auto','vlm') THEN 'pipeline' ELSE asset_index.source END,
  label_source = CASE WHEN asset_index.label_source IN ('auto','vlm') THEN 'vlm' ELSE asset_index.label_source END,
  updated_at   = CASE WHEN asset_index.label_source IN ('auto','vlm') THEN now() ELSE asset_index.updated_at END
WHERE asset_index.household_id = $2
```
> `DO UPDATE SET` 右侧全部读取**更新前**的行值，四个 CASE 判定一致，不存在半写状态。
> 不出现 `embedding` / `index_version` / `model` / `index_status`。

**real 档附加（仅 `INDEX_MODE=real`，同事务，照 `label_assets.mjs:95-98`）**

```sql
UPDATE asset_index SET embedding = NULL, updated_at = now()
 WHERE asset_id = $1 AND household_id = $2 AND label_source = 'vlm';
UPDATE assets SET index_status = 'queued'
 WHERE id = $1 AND household_id = $2 AND deleted_at IS NULL
   AND index_status IN ('ready', 'failed');
```

**失败收尾**（`nextRunAt` 由 JS 计算后以 `$3::timestamptz` 绑定，避免 interval 方言差异）

```sql
UPDATE label_jobs
   SET status = CASE WHEN attempts + 1 >= max_attempts THEN 'failed' ELSE 'queued' END,
       attempts = attempts + 1,
       next_run_at = $3::timestamptz,
       last_error_code = $4,
       updated_at = now()
 WHERE id = $1 AND household_id = $2
```

**重试**：`UPDATE label_jobs SET status='queued', attempts=0, next_run_at=now(), last_error_code=NULL, skipped_reason=NULL WHERE asset_id=$1 AND household_id=$2 AND status='failed' RETURNING id`。

## 4. 程序调用流程

```mermaid
sequenceDiagram
    autonumber
    participant MP as 小程序 uploader.js
    participant AC as AssetController
    participant AS as AssetService
    participant DB as Db (pg / pglite)
    participant LJS as LabelJobService
    participant LW as LabelWorker (定时器)
    participant ST as StorageService
    participant CC as CaptionClient
    participant CR as CaptionRouter
    participant CS as CaptionService
    participant VG as VlmGateway
    participant VP as VlmProvider (mock|real)
    participant SR as SearchService

    Note over AS,LJS: 启动：resolveLabelConfig() 非法值抛错 → Nest DI 失败 → 进程退出；LabelModule 起 setInterval(scan_ms)
    MP->>AC: POST /v1/assets/:id/confirm {upload_id,etags,[caption,tags]}
    AC->>AS: confirm(ctx.householdId, assetId, input)
    AS->>DB: tx: UPDATE uploads / UPDATE assets (WHERE household_id)
    AS->>AS: buildSearchText(caption,tags) 唯一装配点
    alt 用户填了有效描述
        AS->>DB: upsert asset_index (source=pipeline, label_source=user)
    else 未填 / 全空
        Note over AS,DB: 不写 asset_index，保留 seed/demo-vocab 兜底
    end
    AS->>LJS: enqueueInTx(q, assetId, householdId) 同事务
    LJS->>DB: INSERT label_jobs ... ON CONFLICT(asset_id) DO NOTHING
    AS-->>MP: confirm 结果（不等打标；响应体字段不变）

    loop 每 scan_ms 一轮
        LW->>LJS: claimOne(20)
        LJS->>DB: SELECT job ⋈ assets(household_id) + UPDATE status=processing RETURNING
        alt label_source IN (user,manual) 锁定态
            LW->>LJS: finish(id,h,'user_label') 不调 VLM、不出网
        else 可打标
            LW->>ST: readByKey(layers.L0.key) 仅 L0
            LW->>LW: guardL0: max(width,height)<=1024，否则 fail(L0_TOO_LARGE)
            LW->>CC: caption(l0Bytes, householdId, requestId)
            CC->>CR: POST /caption {image_b64, household_id, request_id}
            CR->>CS: describe(req)
            CS->>VG: describe(l0Bytes, household_id)
            VG->>VG: breaker.allow()；未知 provider 已在启动期失败
            alt mock 或 real 成功
                VG->>VP: describe(l0Bytes, timeout_s)
                VP-->>VG: {caption, tags, provider, ms}
                VG-->>CS: CaptionResult（超时不重试；5xx/网络重试 1 次）
                CS-->>CR: CaptionResponse
                CR-->>CC: {caption,tags,provider,ms}
                CC-->>LW: CaptionResult
                LW->>LW: buildSearchText(caption,tags)
                alt 装配为 null
                    LW->>LJS: finish(id,h,'empty_label') 不写 asset_index
                else 有效标签
                    LW->>DB: 守卫式 upsert search_text/source=pipeline/label_source=vlm（WHERE household_id）
                    opt INDEX_MODE=real
                        LW->>DB: 清 embedding + index_status=queued（同 SQL 口径，守卫 label_source=vlm）
                    end
                    LW->>LJS: finish(id,h,null)
                end
            else 超时 / 5xx / 熔断
                VP-->>VG: VlmError(timeout|server|client|network)
                VG-->>CS: ApiError 504/502
                CS-->>CR: {code,message}
                CR-->>CC: 4xx/5xx
                CC-->>LW: ApiError（日志仅 code/attempts）
                LW->>LJS: fail(id,h,code,nextRunAt) attempts+1；达上限置 failed
            end
        end
    end

    MP->>SR: query 文本 / 相框语音（VOICE_ENABLED 不变）
    SR->>DB: 按 search_text 命中（household_id 隔离, deleted_at IS NULL）
    DB-->>SR: 本户命中
    SR-->>MP: 照片结果

    opt 运维重试
        MP->>AC: POST /v1/assets/:id/label-job/retry
        AC->>LJS: retry(assetId, ctx.householdId) failed→queued, attempts=0
    end
```

### 4.1 日志契约（P0-4，逐字约定）

| 事件 | 唯一允许格式 |
|---|---|
| 成功 | `label_ok asset=<uuid> caption_len=<N> tags_count=<M> provider=<mock\|openai_compat> ms=<K>` |
| 失败 | `label_fail asset=<uuid> code=<ENUM> attempts=<N>` |
| 跳过 | `label_skip asset=<uuid> reason=<user_label\|empty_label>` |
| 重试入队 | `label_retry asset=<uuid> attempts=<N>` |
| 启动 | `label_ready enabled=<bool> scan_ms=<N> provider=<name> index_mode=<mock\|real>` |

**禁止出现**：caption 明文、tag 明文、`image_b64`、图片 hash 全文、`household_id`、exception message（可能夹带模型输出）、`MIGRATION` 之外的任何用户文本。错误码枚举：`UPSTREAM_TIMEOUT` / `UPSTREAM_ERROR` / `CIRCUIT_OPEN` / `RATE_LIMITED` / `L0_MISSING` / `L0_TOO_LARGE` / `INVALID_VLM_OUTPUT`。

### 4.2 供应商纪律（ai-service）

- 环境变量：`VLM_PROVIDER`（默认 `mock`；仅 `mock | openai_compat`）、`VLM_FALLBACK_PROVIDER`、`VLM_BASE_URL`、`VLM_API_KEY`、`VLM_MODEL`、`VLM_TIMEOUT_MS`（默认 8000）、`VLM_MAX_ATTEMPTS`（默认 2）、`VLM_RETRY_DELAY_MS`（默认 200）、`VLM_CIRCUIT_FAIL_THRESHOLD/WINDOW_MS/OPEN_MS`（默认 5 / 30000 / 30000）。
- `load_caption_settings()` 在 **import 期**执行：未知 provider → `RuntimeError` → uvicorn 起不来（P0-1「启动即失败」）；`openai_compat` 缺 base_url/api_key 同样失败。
- 调用顺序：`breaker.allow()` → 逐 provider × `max_attempts` → 成功 `on_success()`；失败 `timeout` **不重试不换供应商**（拥塞）、`client` 不重试、`network/server` 重试 1 次后换备用。
- **不实例化 `Metering`**：VLM 是异步后台，不做按户实时音频配额；`household_id` 只透传到 ai-service 用于审计字段，不下发模型。P1-3 缓存策略上线后再议配额。
- 后端 `CAPTION_TIMEOUT_MS=10000` > ai-service `VLM_TIMEOUT_MS=8000`，外层永远晚于内层放弃。

### 4.3 去标识化约束的落地链条

1. 设备端生成 L0 时剥 GPS/EXIF、长边 ≤1024（既有能力，本设计不重复实现）。
2. 上传到云端后只有 `h/{household_id}/{asset_id}/L0.jpg`（`storage.ts:keyOf`），**云端没有原图对象**。
3. worker 的 claim SQL 只取 `layers->'L0'->>'key'`，**没有任何指向 L1/L2/原图的路径**。
4. `guardL0()` 复核 `layers.L0.width/height`，`max>1024` → `L0_TOO_LARGE`，**不缩放、不重编码、不出网**。
5. 出网 body 的二进制 = `readByKey(L0.key)` 的原字节；P0-2 测试断言「出网 body 的 sha256 == L0 对象 sha256 && != 其它层」。
6. 云端**不重新从任何图派生 L0**；相框/小程序取图仍走 L1 预签名，与打标完全隔离。

### 4.4 存量回填与新打标共存

- `label_assets.mjs` 继续负责「手工 JSON 批量补标签」，但 `source='pipeline'` 不变、**新增 `label_source='manual'`**，并加与 VLM 回写同形的 CASE 守卫：`user/manual` 锁定态跳过，`auto/vlm` 可覆盖。
- 若该资产 `label_jobs` 已存在且 `skipped_reason='user_label'` → 脚本计入 `locked` 并跳过（用户描述绝不被动）。
- real 模式的清向量 + requeue 仅在本次确实把文字改成 `manual` 时执行（守卫 `label_source='manual'`）。
- 计数闭合改为 `total = upserted + requeued占位不重复计数 + skipped + invalid + locked`；`locked` 单列日志。
- 新打标的资产若 subsequently 出现在存量脚本输入里：脚本会覆盖 `vlm`（人工优先于机器），这是**期望行为**，不算重复打标（不重复调 VLM）。

## 5. Anything UNCLEAR（含已采用的假设）

1. **P0-8 与 real 模式的张力**：已按 §0.3 决策（mock 严格不变 / real 复用既有失效语义）。若 PM 要求 real 档也逐字段不变，改 `label.worker.ts` 中一个 `if (index_mode === 'real')` 分支即可，不影响其它模块。**门禁默认跑 mock**。
2. **单实例假设**：进程内 worker 在 P0 按单后端实例设计。若生产是多副本，`label_jobs` 的 claim 需加 `FOR UPDATE SKIP LOCKED`（SQL 已是 pg/pglite 兼容，但 P0 未验证 pglite 的 SKIP LOCKED），或换真 MQ；本期登记为 P1。
3. **VLM 供应商协议**：`openai_compat` 假定 chat/completions + `image_url` data URI；具体厂商的字段名/限流头以 `.env` 的 `VLM_BASE_URL`/`VLM_MODEL` 为准，工程师不得在代码里写死厂商名。
4. **mock 产出质量**：mock 的 caption/tags 只需确定性、可用于词面检索命中，**不承担相关性评测**（P1-4 才冻结阈值）。
5. **小程序 UI**：P0 无输入控件是明确决定（§0.2），不要「顺手」加 WXML/WXSS；更不要触碰 `PapillonLumi` 的两个硬件文件既有改动。

---

# Part B · 任务分解

## 6. 依赖包

**无新增第三方包**。全部复用现有依赖：

- 后端：`@nestjs/common@^11.1.6`、`@nestjs/core@^11.1.6`、`reflect-metadata@^0.2.2`、`pg@^8.13.1`、`@electric-sql/pglite@^0.3.14`（dev/e2e）、`dotenv@^16.4.7`、`typescript@^5.7.2`。`fetch` / `AbortSignal.timeout` / `crypto.randomUUID` 用 Node 22 内置。
- ai-service：`fastapi>=0.115`、`uvicorn[standard]>=0.32`、`httpx>=0.28`、`pydantic>=2.9`、`pytest`（dev）。熔断复用 `model_gateway/circuit.py` 自己的实现，**不引入 tenacity/backoff 库**。
- 小程序：无新增依赖，不引入任何 UI 库。

> `backend/package.json` 仅改 `test` 脚本挂载新测试文件；`ai-service/requirements*.txt` 不改。

## 7. 任务列表（按依赖排序，5 个任务）

### T01 · 项目基础设施与配置契约
- **源文件**：`infra/migrations/202611260100_label_jobs.sql`（新增）、`backend/src/label/label.types.ts`（新增）、`backend/src/label/label.module.ts`（新增）、`backend/src/app.module.ts`（修改）、`backend/src/common/storage.ts`（修改，加 `readByKey`）、`backend/package.json`（修改）、`backend/.env.example`（修改）、`ai-service/.env.example`（修改）
- **依赖**：无
- **优先级**：P0
- **验收口径**：`npm run build` + `npm run typecheck` 通过；迁移在 pglite 与 postgres 两档都可重复执行不报错；`asset_index.label_source` 列存在且存量 `source='pipeline'` 行回填为 `manual`；`label_jobs` 三索引齐；`resolveLabelConfig()` 遇非法 `LABEL_SCAN_MS`/`INDEX_MODE` 组合抛错；`VLM_PROVIDER=typo` 时 ai-service **无法启动**；定时器 `unref()` 不阻止进程退出。

### T02 · ai-service VLM 适配层与 `/caption` 接口
- **源文件**：`ai-service/app/caption/{__init__,config,schemas,service,router}.py`（新增）、`ai-service/app/model_gateway/providers/__init__.py`（修改）、`ai-service/app/model_gateway/providers/vlm_mock.py`（新增）、`ai-service/app/model_gateway/providers/vlm_openai_compat.py`（新增）、`ai-service/app/model_gateway/vlm_client.py`（新增）、`ai-service/app/main.py`（修改）、`ai-service/tests/test_caption_gateway.py`（新增）
- **依赖**：T01
- **优先级**：P0
- **验收口径**：`pytest -q` 全绿且 ASR/embedding 既有测试零回归；`mock` 档同一 L0 字节两次产出逐字节相同；未知 provider 启动失败；`timeout` 不重试、`5xx` 恰好重试 1 次；`VlmGateway` **无** `metering` 属性；`image_b64` 与 caption 明文不出现在 pytest caplog；`/healthz` 返回 `caption_provider`；`POST /caption` 错误体是 `{code,message}` 而非 FastAPI `detail`。

### T03 · 后端异步任务表、worker 与守卫式回写
- **源文件**：`backend/src/label/caption-client.ts`（新增）、`backend/src/label/label-job.service.ts`（新增）、`backend/src/label/label.worker.ts`（新增）、`backend/src/label/label.controller.ts`（新增）、`backend/src/asset/asset.service.ts`（修改）、`backend/src/asset/asset.module.ts`（修改）、`backend/scripts/label_assets.mjs`（修改）
- **依赖**：T01、T02
- **优先级**：P0
- **验收口径**：confirm 在注入 VLM 超时/5xx 时仍 100% 成功；任务 `failed` 可经 `GET .../label-job` 查询（无文字字段）并 `POST .../retry` 重跑成功；回写 SQL 恒带 `household_id`，跨户注入命中 0；`label_source=user/manual` 时 VLM 结果不写入；`mock` 档 `embedding`/`index_status` 逐字段不变；日志扫描无 caption/tags 明文；`label_assets.mjs` 不覆盖用户描述且计数闭合。

### T04 · 小程序可选描述字段与功能级回归
- **源文件**：`PapillonLumi/wechat_miniprogram/miniprogram/album/utils/uploader.js`（修改）、`backend/test/label-worker.mjs`（新增）、`backend/test/labels-e2e.mjs`（修改）、`backend/test/labels.mjs`（修改）、`ai-service/tests/test_caption_api.py`（新增）
- **依赖**：T01、T02、T03
- **优先级**：P0
- **验收口径**：不带描述时 `confirm` 请求体与现网逐字段、逐键序一致（快照断言）；带 `caption/tags` 时经 `buildSearchText` 校验生效，类型错 400；`label-worker.mjs` 的 7 组断言全绿（mock 确定性、用户优先、跨户、失败重试、空标签、L0 尺寸守卫、日志脱敏）；`eval_voice` 基线不退化（本任务不碰语音链路，仅确认）。

### T05 · 安全红线与全量门禁收口
- **源文件**：`backend/test/e2e.mjs`（修改）、`backend/test/search-e2e.mjs`（修改）、`ai-service/tests/test_caption_api.py`（在 T04 基础上补安全断言）、`docs/architecture/VLM自动打标-验收记录.md`（新增，仅记录结果，不写实现）
- **依赖**：T04
- **优先级**：P0
- **验收口径**：`npm test` 全套（build / lint / typecheck / 单测 / mock 回归 / `eval_voice`）全绿；`pytest -q` 全绿；PRD §五 5 条验收逐条有证据；`git status` 确认 `PapillonLumi` 两个硬件文件（`.opj`/`.dra`）的既有改动**未被本次改动触碰**。

## 8. Shared Knowledge（工程师必读）

- **`source` 与 `label_source` 的分工**：`source` 只标写入通道，恒为 `seed|demo-vocab|pipeline`；优先级只认 `label_source`，`user/manual` 是锁定态。**不要在测试里用 `source` 判断用户手填**。
- **唯一装配点**：任何 caption/tags → `search_text` 都必须调 `buildSearchText()`；它返回 `null` 就必须不写库。类型错误抛 400（VLM 输出场景转成 `INVALID_VLM_OUTPUT` 任务失败码）。
- **API 响应格式**：后端沿用 `{code,message}` 错误体与既有 confirm 返回体（**confirm 返回字段一个都不加**）；ai-service 沿用 `{code,message}`。
- **household_id 来源**：只从 `ctxOf(req).householdId` / 任务表的 `household_id` 来；**永不信任 body、任务内容、模型输出里的户号**；所有 SQL 带 `household_id` 条件。
- **时间**：库里 `timestamptz`，对外 ISO 8601 UTC；`next_run_at` 由 JS 算好后绑定 `$3::timestamptz`，不拼 SQL interval。
- **任务状态机**：`queued → processing → succeeded | failed`；`failed` 且 `attempts<max_attempts` 时下一轮自动重试；`attempts>=max_attempts` 需人工 `POST /retry`（`attempts=0`）。退避 `5s × 2^attempts`（第 1 次失败后 5s，第 2 次 10s，第 3 次 20s 后转永久 failed）。
- **并发**：worker 单实例、`running` 重入保护；pglite 下 `Db.tx()` 串行，切勿在事务里做网络调用（**VLM 调用必须在事务外**）。
- **日志**：照 §4.1 的格式抄，不要「顺手」把 `err.message` 打出来——模型超时信息里可能带 prompt 片段。
- **不改清单**：见 §2.5。尤其 `label-text.ts`、`indexer.service.ts`、`ai-service/app/model_gateway/client.py` 与 `metering.py` 一行不动。
- **小程序**：只改 `uploader.js`；不新增 WXML/WXSS；不碰 `PapillonLumi` 硬件文件（`.opj`/`.dra`）既有改动。

## 9. 任务依赖图

```mermaid
graph TD
    T01[T01 基础设施与配置契约<br/>migration + types + module + env]
    T02[T02 ai-service VLM 适配层<br/>gateway + providers + /caption]
    T03[T03 后端异步 worker 与守卫式回写<br/>jobs + worker + client + confirm]
    T04[T04 小程序可选字段与功能回归<br/>uploader.js + label-worker.mjs]
    T05[T05 安全红线与全量门禁<br/>e2e + search-e2e + 验收记录]

    T01 --> T02
    T01 --> T03
    T02 --> T03
    T01 --> T04
    T03 --> T04
    T04 --> T05
```

> 关键路径：T01 → T02 → T03 → T04 → T05。T02 与 T03 的接口边界是 `POST /caption` 契约（§3.1），可在此契约冻结后并行开发；T04 的 `uploader.js` 改动只要 T01 完成即可先行，测试部分等 T03。
