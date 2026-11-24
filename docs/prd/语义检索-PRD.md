# 语义检索 —— 增量 PRD

> 版本 v1.0 · 2026-11-23 · 作者：许清楚（产品经理）
> 本文**只描述本次新增部分**，不重复既有产品 PRD。
> 上游口径：`docs/电子相册技术方案.md` §5.2/§5.3（索引与检索链路）、`docs/prd/语音唤醒与云端ASR-PRD.md`（对话入口与降级口径）。

---

## 一、项目信息

| 项 | 内容 |
|---|---|
| Language | 中文 |
| Programming Language | 沿用现栈：后端 TypeScript（NestJS 11）、ai-service Python（FastAPI）、固件 C（**本次不改**） |
| Project Name | `album_semantic_search` |
| 代码仓库 | `/Users/huhonglin/Documents/album_firmware`（monorepo） |

**原始需求复述**

`backend/src/conversation/conversation.service.ts` 是 M1 桩：`run()` 完全忽略 `text`，只按 `created_at DESC` 返回最近 topK 张 `ready` 资产，`score` 是等距递减的假分数。用户说「找海边」和「找猫」结果一模一样 —— P0 核心场景「对话找照片」是空心的。本次把这个内核补成**真的按文字找**，两个入口（小程序文字、相框语音/文字）继续共用同一实现。

### 增量目标（一句话）

**把检索内核从「返回最近照片」补成「按 text 命中有标签的资产」，并接上 ai-service 可切换的真模式；不改固件/小程序契约，不做人脸识别。**

**非目标（本次明确不做）**：固件 `app_search_parse()` 载荷、两个 HTTP 入口的字段、`turns` 落库形状、人脸识别/人脸聚类、端侧语义推理、多轮对话改写、TTS。

---

## 二、用户故事

| # | 故事 |
|---|---|
| US1 | 作为小程序用户，我输入「找海边的照片」，希望看到的是标了海边/沙滩的照片，而不是最近随便几张。 |
| US2 | 作为相框前的长辈，我喊一句「找猫」，或按键发一段文字「找猫」，希望屏上出的照片和小程序上输入「找猫」是同一批、同一顺序。 |
| US3 | 作为用户，我搜「火箭发射」而家里从没拍过，希望明确告诉我「没有找到」，而不是硬塞几张最近的照片冒充结果。 |
| US4 | 作为用户，在 ai-service 故障或供应商超时的时候，我希望检索仍能给我一个可用结果（可能不够准），而不是转圈或报错 —— 但结果要能被标注成「可能不准」。 |
| US5 | 作为刚传完照片的用户，我希望新照片在索引建好前不会被搜到、建好后自然能搜到；相框与小程序看到的「可搜」状态一致。 |

---

## 三、需求池

### P0（本次交付，必须全绿）

| ID | 需求 | 验收口径 |
|---|---|---|
| P0-1 | `run()` 必须消费 `text`：不同 query 返回不同且相关的结果 | 固定评测集上「找海边」与「找猫」的 `items[].asset_id` 集合不相同；每个 query 的前 N 张至少 N-1 张带对应标签；同一 query 重复 3 次结果逐字段一致 |
| P0-2 | household 隔离 | 伪造归属、caption 注入、跨户 `asset_id`、跨户预签名、向量 post-filter 五类红队：跨户召回 = 0；返回前按 household 白名单二次校验 |
| P0-3 | mock 默认模式确定性 | `INDEX_MODE=mock` 下同一 query 的 `turn_id` 之外的所有字段完全一致；无随机、无时间衰减；`not_found` 可稳定复现 |
| P0-4 | 真模式可切换，不改代码 | 后端 `SEARCH_ENGINE` / `INDEX_MODE` 与 ai-service `SEARCH_PROVIDER` 三个环境变量切到真模式即可生效；供应商拼错时启动自检失败，不静默跑桩 |
| P0-5 | 降级不破坏契约 | ai-service 超时/5xx/熔断时仍返回完整契约；`status` 只取 `matched`／`not_found`，`items` 字段齐全，`degraded_from` 标识降级来源；固件解析零改动 |
| P0-6 | `index_status` 生命周期 | mock：confirm → `ready`；真：confirm → `queued` → `processing` → `ready`，失败 → `failed` 且可重试；检索只认 `ready`；删除后即时不命中 |
| P0-7 | 两个入口共用同一实现 | 小程序 `POST /v1/dialog/query`（SessionGuard）与相框 `POST /v1/devices/dialog/query`（DeviceGuard）、语音 `POST /v1/devices/voice/query` 都汇入 `run()`；同句同户的结果逐字段一致（A11） |
| P0-8 | 契约与 turns 落库不变 | 返回 `{turn_id, engine, parsed, result:{status,items}, latency_ms, degraded_from}`；`turns` 仍落 `user_id`/`device_id` 二选一 + `text`/`modality`/`status`/`result`/`latency_ms` |
| P0-9 | ai-service 新增检索模块 | `app/search/` 经 `model_gateway` 收口（超时/重试/熔断/计量）；后端不直连供应商 SDK；沿用 `mock` / `openai_compat` 双 provider 范式 |

### P1（紧随其后，本次不做）

| ID | 需求 | 说明 |
|---|---|---|
| P1-1 | rerank 真融合（向量 + BM25 → RRF） | 需先有评测集冻结阈值；本期 mock 用词匹配、真模式用单路 embedding 召回即可 |
| P1-2 | 显式文字标签输入（后端能力已落地） | `confirm` 可选 `caption`/`tags` → `asset_index.search_text`、`source='pipeline'`；存量走 `label_assets.mjs`。小程序侧接入属 PapillonLumi 仓库，另行排期；不改三层存储契约 |
| P1-3 | `low_confidence` 的候选角标展示 | 固件侧需新 UI，属跨端改动，另行排期 |
| P1-4 | 多轮改写与槽位解析（时间/地点） | 依赖 LLM 意图节点；本期 query 原样进匹配 |
| P1-5 | 换模型走 `index_version` 双写灰度 | 架构需预留字段，本期不实现灰度切换 |

### P2（本期不做，仅登记）

| ID | 需求 | 触发条件 |
|---|---|---|
| P2-1 | OCR 文本精确召回 | 评测显示「照片里的字」是高频 query 时再开 |
| P2-2 | 端侧语义推理 | 六项约束（算力/包体积/分发/离线/体验/质量）当前均不成立 |
| P2-3 | 人脸识别 / 按人找照片 | 合规与产品定位均未授权，明确不做 |

**本次交付边界（一句话）**：只做 P0，交付物是「输入一句话 → 按标签命中 → 出对照片；没命中就说没命中；服务挂了也能体面降级」。P1/P2 不实现、不预留 UI、不写死接口版本。

---

## 四、关键行为规则（专家拍板，不留待确认）

### 4.1 mock 模式匹配规则

1. **定位**：mock = 进程内确定性的**词面匹配器**，不是「返回最近照片」。存在的理由是链路验收不被供应商阻塞；它必须能让不同 query 出不同结果，否则 P0 场景无法验收。
2. **文本来源**：新增 `asset_index.search_text`（caption + tags 拼接文本）。mock 模式下由**种子/管理脚本**按资产写入（验收评测集逐张标注），未经注入的资产用**仓库内固定演示词表**按 `content_sha256` 前 8 位确定性分配。词表是版本化常量，household 无关；**不上传原图、不改上传契约**。
3. **匹配算法**（确定性、无第三方分词依赖）：
   - 查询归一化：转小写、去标点、去停用词（`找/一下/帮我/的/照片/一张/给我`）。
   - 中文按 2-gram 滑窗切词，英文按空白切词；同义词走固定小词典（`海边|沙滩|海滩`、`猫|猫咪`）。
   - 命中计分：每个 token 在 `search_text` 中出现记 1 分，`score = 命中 token 数 / 总 token 数`（0~1）。
   - 排序：`score DESC → created_at DESC → id DESC`；`score = 0` 判 `not_found`。
4. **engine 值**：`mock-lexical`。`low_confidence = score < 0.5`。

### 4.2 真模式

1. **开关**：后端 `SEARCH_ENGINE=hybrid`、`INDEX_MODE=real`（默认分别是 `mock-lexical` / `mock`；`stub-recent` 只是 `mock-lexical` 的旧别名，归一后打 WARN，不进响应）；ai-service `SEARCH_PROVIDER=mock|openai_compat`（默认 `mock`）。
2. **通道**：后端通过内部 `POST /search/query`（携带 `household_id` 仅用于计量/白名单）调 ai-service；ai-service 内 `app/search/` 经 `model_gateway` 出网，沿用 `build_providers()` + 超时 2500ms / 连接错误重试 1 次 / 超时不重试 / 熔断 / 按 household 计量的既有纪律。
3. **供应商**：未定时用 `openai_compat`（embedding 兼容接口），不写死厂商与维度；代码零改动切换，配置错误启动即失败。
4. **索引**：异步管线从 **L0 去标识化高清副本**生成 caption/tags/embedding（技术方案 §5.2）；只喂 L1 会放大细粒度缺陷；embedding 维度默认 512（与技术方案 `asset_index` 一致）。

### 4.3 降级

| 场景 | `status` | `engine` | `degraded_from` | `items` |
|---|---|---|---|---|
| 正常命中 | `matched` | 实际引擎名 | `null` | 命中项 |
| 真无匹配 | `not_found` | 实际引擎名 | `null` | `[]` |
| ai-service 超时 / 5xx / 熔断 / 配额超限 | 有候选 → `matched`；无候选 → `not_found` | `recent_fallback` | `hybrid` | 本户最近 `ready` 资产，`low_confidence=true`，`score=0.3` |
| 真模式只完成部分召回 | `matched` | `keyword_fallback` | `hybrid` | 词面命中项 |

**裁定**：`status` 枚举不变（无 `degraded` 值），降级只体现在 `engine` + `degraded_from` + `low_confidence`；固件按既有 `EV_SEARCH_DEGRADED` 逻辑显示「结果可能不准」角标，不切空场景（沿用 ASR PRD §五 L4）。`not_found` 不是降级，`degraded_from` 保持 `null`。

### 4.4 `index_status` 生命周期

| 模式 | confirm 后 | 索引中 | 成功 | 失败 |
|---|---|---|---|---|
| mock（`INDEX_MODE=mock`） | `ready`（保持现状） | — | — | — |
| 真（ `INDEX_MODE=real`） | `queued` | `processing` | `ready` | `failed`，可重跑；不阻塞其他资产 |

删除走 tombstone：`deleted_at` 一写，检索立即不命中，异步流水线再清物理数据。检索 SQL 恒定带 `upload_status='verified' AND index_status='ready' AND deleted_at IS NULL AND household_id=$1`。

---

## 五、约束与不变量

1. **契约形状不变**：返回体字段、字段名、`result.status` 两值枚举、固件 `app_search_parse()` 定长载荷（`count ≤ 9`）全部不动。
2. **topK ≤ 9**：入口仍可校验 1..10（向后兼容），但内核内 `effectiveTopK = min(topK, 9)`；固件最多 9 张。
3. **turns 落库不变**：两入口仍落同一张表、同一形状；语音只补 ASR 三列，不重插。
4. **跨户零泄漏**：`household_id` 由鉴权注入、客户端不可传、模型不可见；向量 post-filter + 返回前白名单校验；阻断式验收跨户召回 = 0。
5. **不上传原图**：真模式索引输入仍是 L0 **去除敏感元数据的派生副本**（≥1024px，按敏感个人信息对待，不称「匿名化数据」）；mock 只写文本字段，不碰图像字节。
6. **两入口一份实现**：任何在 `voice.service.ts` 或设备控制器里另写 SELECT 的做法都判为缺陷。

---

## 六、待明确事项（仅 2 条，其余已由本文拍板）

**Q1｜embedding 供应商与维度（默认值已给，需确认厂商资质）**
默认：`SEARCH_PROVIDER=openai_compat`、`EMBED_DIM=512`、兼容 `/embeddings` 接口，配置走 ai-service 环境变量（base_url/api_key/model）。
→ 本期不必定厂商即可完成 mock 验收；**上线前**需用户确认具体境内供应商并填入配置。请确认接受「代码按兼容接口写死、厂商由 .env 决定」这个边界。

**Q2｜mock 标签的验收数据来源**
默认：评测集 20 张照片逐张人工标注 `search_text`（海边/猫/孩子等），由种子脚本注入；未注入的资产走固定词表兜底（仅供 demo，不用于准确率判定）。
→ 请确认由谁提供这 20 张的标注（建议产品经理出词表、架构写种子）。不确认不影响 P0-1 的「不同 query 不同结果」验收，只影响「相关性」判据的可信度。

---

## 附：本文档做出的关键决定（便于架构快速对齐）

1. **mock = 确定性词面匹配器**，不再返回最近照片；标签来自 `asset_index.search_text`（种子注入 + 固定词表兜底）。
2. **不同 query 必不同结果**：`not_found` 是合法且必须可复现的分支，禁止用最近照片兜底充当命中。
3. **真模式沿用 ASR 的 provider 范式**：`mock` / `openai_compat` 双 provider，配置错误启动即失败，业务代码不直连 SDK。
4. **降级不新增 status 值**：只动 `engine` / `degraded_from` / `low_confidence`；有候选就出图 + 角标，不切空场景。
5. **topK 内核 clamp 到 9**，入口校验保持 1..10 不变。
6. **index_status 两态语义**：mock 恒 `ready`；真模式 `queued → processing → ready`，失败 `failed` 可重跑。
7. **L0 去标识化副本仍是唯一索引输入**，不上传原图，称谓不用「匿名化」。
8. **两入口一份实现**是不可退让的不变量；语音只做 ASR 前置。
