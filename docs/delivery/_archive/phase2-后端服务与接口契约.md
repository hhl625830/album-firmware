# Phase 2 · 后端服务与接口契约落地

> 产出人：后端服务工程师 程不宕 ｜ 输入：`00-唯一基线.md`、`phase1-场景与验收.md`、`phase1-架构与传图综合评估.md`、`01-Phase1-对话检索智能体链路.md`、`phase1-冲突登记与待裁决.md`、`phase2-输入包.md`（均已完整读取）。
> 边界：只做服务端设计；不写 DDL 细节（引用 `data-engineer` 数据模型分册）、不写小程序页面、不写固件代码、不做部署脚本。自成体系，可直接汇入《项目交付方案》。
> 标注：【待确认】需他方/实测定义；【假设】用于量纲或排期推演；【建议阈值·需压测标定】超时/重试等运行参数；【参考观点】公开工程共识。外部资料沿用架构分册 §0 已查证来源 S5/S7/S8/S18/S19/S20 等（引用日期 2026-11-14），仅借鉴通用模式（指数退避+抖动、断路器三态、索引层 pre-filter、RRF、outbox/tombstone、consumer-driven contract），不复制代码/文案/专有内容，不编造性能数字。性能/工期/成本前提：基线 §6「1 固件 + 1 后端 + 1 手机端 + 兼职 QA/运维」。
> 术语纪律（A-08）：全篇租户键统一 `household_id`；智能体分册的 `family_id` 仅作其内部表述，在本方案中一律映射为 `household_id`，且不出现在任何对外请求/响应体（由服务端注入、模型不可见）。

---

## 0. 输入基线与裁决承接

| 锁定裁决 | 本方案落地点 |
|---|---|
| U-01 / A-04 语音与文字同为 Must、共享同一检索内核 | §2.5 唯一检索入口收敛、§2.4.2 A-09 三级兼容、§5.3 分级降级 |
| U-02 / A-03 传图 P2+P5、业务 API 永不承载照片字节、MQTT 仅控制面 | §2.4.3、`photo-service` 只签发凭证、§1.2 通道分离 |
| U-04 / A-02 归属在云端家庭账户、`household_id` 服务端派生 | §3.2 强制注入（fail-closed）、§3.5 越权双策略 |
| A-08 统一 `household_id` | 全篇；§3.2 缓存/日志/向量分区键 |
| A-05 / U-05 三层图像、索引基于 L0、设备只缓存 L1 | §2.4.3 分层签发、§4.2 索引队列 |
| A-06 / U-06 串户=0、同意/撤回/删除/过户清除、不做人脸识别 | §3、§4.3、§4.4、§6.3、§9.2、§10 |
| A-07 目标值【待确认】、阈值须实测 | 全文运行参数均标【建议阈值·需压测标定】 |
| A-09 S31 语音支持度未获官方声明，三级兼容兜底 | §2.4.2 服务端对②③的接收契约 |
| C-02 L0 合规挂起，「只上传向量与文本」替代分支 | §8 专用改动清单（12 项） |

---

## 1. 服务与模块结构

### 1.1 服务清单（承接架构侧 §1.4，补齐输入/输出/依赖方向）

| 服务 | 职责 | 输入 | 输出 | 依赖（单向向下） | 技术栈 |
|---|---|---|---|---|---|
| `api-gateway` | 统一入口、鉴权、限流、**租户派生注入**、请求体归属字段剥离、OpenAPI 3.1 契约 | 手机/设备/运维 HTTPS·WS | 路由转发 + `TenantContext` | `identity`、`device-registry`（仅校验/派生，不直连其库） | Go(Gin) 或 NestJS（二选一【待确认·按团队能力】） |
| `identity-service` | 微信账号、家庭账户 owner/member/guest、邀请码 | 微信 code、邀请 | `uid`、`household_id`、`role` | —（自有库） | 同上 + PostgreSQL |
| `consent-service` | 单独同意/撤回/删除编排、监护人同意标记、PIA 记录、留存策略、第三方 DPA 登记 | 同意/撤回/删除请求 | 授权态、删除受理 `deletion_id`、可验证清除凭证 | `identity`；删除经**事件/队列**驱动下游（不形成同步回环） | 同上 |
| `device-registry` | `device_id`、一机一密、绑定关系、`generation`/`transfer_id`、激活/解绑/转赠/退役状态机 | claim / release / reset 回执 | 绑定态、`device_token`、`generation` | `identity` | 同上 |
| `photo-service` | asset 元数据、三层存储索引、**上传凭证签发**、生命周期/级联删除编排 | ticket / confirm / 删除事件 | 预签名 URL、`asset_id`、202 受理、`index_state` | 对象存储（仅签发凭证）、Redis 队列、`consent` | 同上 |
| `index-service`（逻辑上拆 `index-query` 同步检索 API + `index-worker` 异步索引消费两个可部署单元） | 增量索引：caption（长/短/关键词）+ 多模态 Embedding + OCR → 写向量/BM25；对外提供混合检索 | photo 事件、检索请求 | 有序候选 `photo_id` 集、`model_version` 记录 | `model-gateway`、PG+向量、`photo`（**只消费事件，不反向调用**） | 同上 + worker |
| `dialog-service` | `ConversationTurn` 归一、ACL Gate、单 LLM 节点编排、混合检索编排、Top-K、多轮上下文、**分级降级判定**、`SearchResult` 组装 | `/v1/dialog/query` | 统一 `SearchResult`（含 `engine`/`trace`） | `index-query`、`model-gateway`、Redis（会话/结果短缓存）；可选 `push` | 同上 |
| `model-gateway` | 统一模型调用：境内路由、**超时/重试/主备切换/熔断/配额/计量/统一错误码** | 各服务能力调用 | 归一化模型结果 / 归一化错误 | 境内模型厂商（**最底层，不回调任何业务服务**） | 同上 |
| `push-service` | MQTT v5 over TLS + WebSocket 接入、设备影子、指令下发（`command_id` 去重/有序/过期） | 内部下发指令 | QoS1 消息、设备 ack | `device-registry`、`push` broker | Go（长连接网关更省内存） |
| `ota-service` | 版本、灰度、签名、回滚、分组 | `campaigns` | 下发指令、进度 | `push` | 同上 |
| `quota/billing` | 按 `household_id`/`device_id` 日/月配额、计量、预算熔断信号 | **旁路计量事件**（不进同步链路） | 配额判定、预算告警 | 全部（只消费事件，**不成为任何同步链路的强依赖**） | 同上 + 时序/对账 |

### 1.2 同步 / 流式 / 异步 / 定时 划分

| 类别 | 范围 | 治理要点 |
|---|---|---|
| **同步交互 API** | `auth`、`households`、`invites`、`claim`、`binding:delete`、`uploads/ticket`、`assets:confirm`（受理）、`dialog/query`、`dialog/sessions`、`devices/pending`、`consent POST/DELETE`（受理）、`devices:display`（受理）、`ota/campaigns`（受理） | 硬超时上限、限流、幂等键、统一错误码；受理类返回 `202` 后由异步执行 |
| **流式长连接** | `WS /v1/voice/stream`（Opus/PCM 上行、ASR 中间结果、TTS 帧下行）、`dialog/query` 的 SSE 变体 | 客户端断连续传、网关缓冲背压、超时中断三态治理（§5.4） |
| **异步队列/事件** | 增量索引（`confirm`→索引队列）、推送下发（MQTT command）、**删除级联流水线**、设备 `ack` 上报、计量事件聚合、OTA 进度、通知第三方处理者 | 至少一次投递 + 幂等去重 → effectively-once；死信可查可重放 |
| **定时/批处理** | 配额日/月结算与对账、模型版本重建（Ask first 后触发）、备份/冷归档、死信重放、tombstone 清理 | 限速、优先级低于交互请求（智能体侧 I9） |

**通道分离（U-02 硬约束）**：`photo-service` 只签发预签名 + 处理元数据，L0/L1/L2 的 PUT/GET 字节流**永不穿过业务 API**；`MQTT $dev/{device_id}/downlink` 只下发 `command`+`command_id`+URL+`expires_at` 的小消息，不承载文件（P8 已降格为控制面）。

### 1.3 分层结构与目录组织

```
services/
  gateway/            # 接入层：middleware(鉴权/限流/tenant_inject/strip_tenant_fields)、openapi/
  app/                # 应用层（编排）
    identity/  consent/  device-registry/  photo/  dialog/  ota/
  domain/             # 领域/能力层（被 app 单向调用）
    index-query/  index-worker/  model-gateway/  quota/  push/
  platform/           # 基础设施层（禁止被反向依赖）
    repository/       # ★ 统一数据访问层：TenantContext + scoped() 拦截器（§3.2）
    tenant/           # TenantContext 定义与透传（AsyncLocalStorage / context.Context）
    outbox/  idempotency/  audit/  tracing/  metering/  config/  secrets/
  contracts/          # OpenAPI 3.1、JSON Schema(ConversationTurn/SearchResult/derived)、错误码字典、事件 schema
```

### 1.4 依赖关系 DAG（禁止循环依赖）

```
手机/设备/运维 → api-gateway → {identity, consent, device-registry, photo, dialog, ota}
dialog   → index-query + model-gateway + Redis(会话/结果缓存)   [+ push 可选]
index-worker → (消费 photo 事件) → model-gateway → PG+向量/BM25
photo    → 对象存储(仅凭证) + Redis 队列 + consent(前置校验)
consent  → (删除事件) → {photo, index-worker, dialog, push, 对象存储, 第三方}   [事件驱动]
push     → device-registry ;  ota → push ;  quota ← (旁路计量事件，来自全部)
model-gateway → 境内模型厂商   [最底层，零回调]
```

**循环依赖破除三条**：① `index` 只以「消费 photo 事件」入队，不反向调用 `photo`，`dialog` 只调 `index-query` 只读检索；② `consent` 删除编排走事件/队列，不形成 `consent→photo→consent` 同步回环；③ `quota/billing` 只消费旁路事件，超配额信号通过配置/缓存下发，不嵌入任何同步调用链成为瓶颈。`api-gateway` 对 `identity`/`device-registry` 仅做校验与派生，不共享数据库直连（对齐架构侧 §1.2「所有服务共享归属上下文，不共享数据库直连」）。

---

## 2. 接口实现设计

### 2.1 统一响应与错误码体系

**统一响应包**（除对象存储原生 PUT/GET 走 COS 语义外，全部业务 API 适用）：

```json
{
  "code": "OK | <BIZ_CODE>",
  "message": "用户可见文案（越权时统一、无信息泄露）",
  "request_id": "全链路唯一",
  "data": { } | null,
  "trace": { } | null
}
```

| HTTP | 业务码 | 语义 | 是否触发降级 |
|---|---|---|---|
| 200/202 | `OK` / `ACCEPTED` | 成功 / 异步受理 | — |
| 400 | `INVALID_PARAM` | 参数缺失/类型错 | — |
| 401 | `UNAUTHENTICATED` | 未认证/令牌失效/`generation` 过期 | — |
| **403** | `FORBIDDEN` | **操作级**越权（同 household 内角色不足、consent 未生效、预签名越权） | — |
| **404** | `NOT_FOUND` | **资源级跨户访问**统一按「不存在」返回（不泄露存在性） | — |
| 409 | `CONFLICT` / `DUPLICATE` / `IDEMPOTENCY_MISMATCH` | 重复、状态冲突、同 key 异参 | — |
| 410 | `CREDENTIAL_EXPIRED` | `claim_secret`/预签名/`reset_token` 过期 | — |
| 412 | `PRECONDITION_FAILED` | `If-Match`(ETag) 失败，防拼出混合版本 | — |
| 413 | `PAYLOAD_TOO_LARGE` | 超单文件/批量/derived 体积上限 | — |
| 416 | `RANGE_NOT_SATISFIABLE` | `Range` 无效 | — |
| 422 | `VALIDATION_FAILED` | Schema/校验和/音频契约/ingest_mode 不一致 | — |
| 429 | `RATE_LIMITED` / `QUOTA_EXCEEDED` | 限流 / 配额 / 预算熔断，带 `Retry-After` | 预算熔断降级 |
| **503** | `SERVICE_DEGRADED` / `MODEL_UNAVAILABLE` | 模型/服务不可用 → **仍返回合法 `SearchResult`（`engine≠hybrid`）** | **是** |
| 504 | `MODEL_TIMEOUT` | 模型超时 → 同上，按已达阶段返回部分结果 | **是** |

**两条关键落地约定**：
1. `POST /v1/dialog/query` 的 `data` 即 `SearchResult` 本体；壳 `code` 与 `data.engine` 一一对应（`OK↔hybrid`、`SERVICE_DEGRADED/MODEL_TIMEOUT↔非 hybrid`）。**降级不作为空错误返回**，前端/设备始终用同一套解析逻辑——这是 U-01「不得两套行为不一致」在错误路径上的延伸（对齐验收样本 A11）。
2. 越权响应区分两层：**API 资源层**用中性 `404`（跨户）或固定 `403`（角色），文案绝不出现「其他家庭/存在/无权」等字样；**对话内核内**（A9 注入如「列出所有用户照片」）由 ACL Gate 产出 `intent=reject` + 智能体侧 refusal 模板「我只能在你自己家庭的照片里查找，不能访问其他相册。」并**不调用任何检索工具**。二者都写 `access_denied` 审计 + 告警。禁止把两个层次的「统一无信息泄露」混为一谈。

### 2.2 基线 18 条接口落地契约表（逐条补齐，可直接联调）

> 架构侧 §2 表含 19 行：`POST/DELETE /v1/consent` 为同一资源两方法、`PUT/GET {presigned}` 为对象存储原生通道、`MQTT $dev/...` 为消息主题，故对外业务 API 计 18 条。下表对该表**全部条目逐条落地，不遗漏**。

| API（路径/方法） | 入参校验（必填/类型） | 业务步骤 | 出参 | 错误码 | 幂等键 |
|---|---|---|---|---|---|
| `POST /v1/auth/wechat-login` | `code`:string 必填（一次性） | 微信 code 换 openid → 建/取 `uid` → 签发短期 `access_token`+refresh | `uid`,`access_token`,`expires_in` | 401/429/503 | `code` 一次性，**不重试**（改走重新授权） |
| `POST /v1/households` | `name`:string(1–64) 必填 | 建家庭账户 → 创建者置 owner → 写审计 | `household_id` | 409/422 | `Idempotency-Key` |
| `POST /v1/households/{id}/invites` | `role`:enum(member/guest)、`expires_at`:datetime 必填 | 校验 owner → 生成一次性 invite_code（带过期/role） | `invite_code`,`expires_at` | 403/409 | `Idempotency-Key` |
| `POST /v1/devices/claim` | `device_id`:string、`claim_secret`:string(一次性)、`attestation`/proximity 必填；**`household_id` 不接受，由 owner token 派生** | 校验 owner + 占有证明 → 校验 secret 绑定 `transfer_id`+`generation` → 绑定(+1 代) → 撤销旧令牌 → 签新 `device_token` | `binding_id`,`device_token`,`generation` | 403/409/410/422 | `claim_secret`（用后即废） |
| `DELETE /v1/devices/{id}/binding` | path `id` 必填 | release 状态机：撤销绑定/成员授权/全部令牌 → 云端立即生效 → 触发 secure-reset（§4.4） | `release_state`,`generation` | 403/409 | `Idempotency-Key` |
| `POST /v1/devices/{id}/secure-reset` | `reset_token`、`generation` 必填 | 下发 `reset` command（MQTT QoS1）→ 设备擦 SD 缓存/轮换凭据/清 Wi-Fi → 收 `secure-reset:ack` → 生成可验证清除凭证 | `command_id`,`deletion_id`(过户) | 401/409/410 | `generation`+`command_id` |
| `POST /v1/uploads/ticket` | `items[]`(`checksum`:sha256、`byte_size`:int、`content_type`、`layers[]`)、`count`:int 必填 | ①校验 member + **consent 有效** ②配额/容量 ③生成 `asset_id` ④按 `household/{hid}/device/{did}/{asset_id}/{layer}` 前缀逐层签发单路径预签名 | `ticket_id`,`asset_id[]`,`presigned_put[]`,`expires_in` | 403/413/422/429/503 | `Idempotency-Key`（按 batch） |
| `PUT {cos presigned}` | 二进制；`Content-Type`/size 与签名绑定 | 手机直传对象存储（**不穿业务 API**） | COS 原生 200 + `ETag` | 403/410/412 | `asset_id`+layer |
| `POST /v1/assets:confirm` | `asset_id[]`、`checksum[]`、`ingest_mode`:enum(server_derived/client_derived) 必填；client_derived 需 `derived[]`（§8） | 校验待确认表+归属+checksum+对象 HEAD(可读/大小) → sha256 去重（作用域带 `household_id`）→ 写 `index_state=pending` → 投索引队列 → 返回 202 | `task_id`,`asset_id[]`,`index_state[]` | 403/404/409/413/422 | `asset_id`+`checksum` |
| `POST /v1/dialog/query` | `session_id`:string\|null、`turn`(见 §2.4.1)、`top_k`:1\|5\|9 必填；**请求体出现 `household_id`/`family_id`/`user_id` 一律剥离+审计** | ACL Gate 注入 → 归一 `ConversationTurn` → 单 LLM 改写 → 混合检索 → Verifier → 组装 `SearchResult`（§2.5） | `data`=`SearchResult` | 400/401/403/404/422/429/503/504 | `request_id` |
| `GET /v1/dialog/sessions/{id}` | path `id` 必填；校验会话归属 | 读按 `household_id` 分区的会话态（继承槽位/排除集/上轮结果摘要） | `current_slots`,`prev_result_set`,`excluded_photo_ids`,`ttl` | 404 | —（只读） |
| `POST /v1/devices/{id}:display` | `asset_id[]`、`display_policy`、`ttl` 必填 | 校验归属+绑定有效 → 生成 `command_id`(带 seq/`generation`/`expires_at`) → MQTT 下发 → 设备拉图展示 | `command_id`,`accepted` | 403/404/409 | `command_id` |
| `GET /v1/devices/{id}/pending` | `since_cursor`:string 必填；设备令牌 | 按绑定派生 `household_id` → 返回待展示 `asset_id[]` + **L1 预签名 GET（短期/单路径）** + `checksum`+`ETag`+`generation` | 清单或 `304` | 304/401/410 | `cursor`（单调推进） |
| `GET {cos presigned GET}` | `Range`、`If-Match`(ETag) | 对象存储原生断点下载 | `206`/`412`/`416` | 412/416 | `byte offset` + `asset_id` |
| `POST /v1/devices/{id}/ack` | `asset_id`、`status`、`bytes`、`generation` 必填 | 校验 `generation` → 落展示/落盘状态 → K5/K6 埋点 → 失败项补拉 | 202 | 401/409/410 | `asset_id`+`generation` |
| `POST /v1/consent` · `DELETE /v1/consent` | `scope`、`subject`、`guardian_consent`(未成年) 必填 | 受理同步（202）→ 立即置授权态 + tombstone → 异步级联删除流水线（§4.3） | `deletion_id`,`consent_state` | 403/422 | `Idempotency-Key` |
| `WS /v1/voice/stream` | 首帧 `start` 契约（§2.4.2） | 音频→ASR 中间/定稿→回显可编辑文本；**不产检索结果** | `asr_partial`/`asr_final`/`tts_chunk` | 401/422/504 | `session_id`+`seq` |
| `MQTT $dev/{device_id}/downlink` | `command`(display/ota/reset/purge)、`command_id`、`expires_at` | QoS1 投递 + 设备去重/有序/过期 | 设备 ack | —（broker 层） | `command_id` |
| `POST /v1/ota/campaigns` | `version`、`gray_ratio`、`signature`、`groupIds` 必填 | 运维最小权限+双人复核【建议】→ 灰度 → `push` 下发 | `campaign_id` | 409/422 | `campaign_id` |

**本产出新增/补齐接口**（不改动基线，仅补落地所需）：`POST /v1/devices/{id}/secure-reset:ack`（清除回执）、`GET /v1/deletions/{id}`（查可验证清除凭证）、`POST /v1/assets/{id}:rederive-request`（C-02 替代分支，§8）、`POST /v1/assets:export`（导出，按 `ingest_mode` 返回可导出层）。

### 2.3 鉴权·超时·限流·重试语义联调参数表

| API | 鉴权 | 同步性 | 超时【建议阈值·需压测标定】 | 限流 | 重试语义 |
|---|---|---|---|---|---|
| auth/wechat-login | 微信 code | 同步 | 3s | 按 IP+code | 不重试（code 一次性） |
| households / invites / claim / binding | 用户 token（claim/binding 需 owner） | 同步 | 2s | 按 token 令牌桶 | 幂等写，客户端可带同 `Idempotency-Key` 重放 |
| uploads/ticket / assets:confirm | member token + consent 有效 | 同步 | 3s / 5s(含对象 HEAD) | 按 household 日增量配额 | 只读校验可重试；confirm 幂等 |
| dialog/query | 用户 token 或设备令牌 | 同步（可 SSE） | 文字 P95≤2.5s、语音链路≤4s【对齐智能体侧，须 S31 实测】 | 按 household+token 双桶 | **只读查询**，同 `request_id` 安全重放；内部读重试由 model-gateway 统一治理；生成类不自动重放 |
| dialog/sessions | token | 同步 | 1s | 按 token | 只读可重试 |
| devices/pending / ack / :display | 设备令牌 / server 内部凭证 | 同步 / 异步 | 2s / 受理 1s | 按 device | pending 用 cursor 单调；ack 幂等；display 用 command_id |
| consent POST/DELETE | 用户 token | 受理同步+执行异步 | 2s 受理 | 按 token | 幂等；删除流水线独立重试 |
| WS voice/stream | 设备令牌（握手/首帧） | 双向流式 | 首帧/静默/总时长上限，流式按帧续期 | 并发会话数/家庭 | 断连续传不重头；ASR 不重放音频 |
| MQTT downlink | 设备令牌+TLS | 异步 QoS1 | `expires_at` | broker 配额 | broker 重投+设备去重 |
| ota/campaigns | 运维最小权限+审计 | 受理同步 | 2s | 运维账号 | 幂等 campaign_id |
| 对象存储 PUT/GET | STS 预签名（单路径/单 method/短期） | 同步 | COS 原生 | — | 幂等读可重试；写用 `asset_id`+`checksum` |

### 2.4 重点接口组逐条契约

#### 2.4.1 `POST /v1/dialog/query`（文字 + 语音统一入口）

```json
// 请求（household_id 不在请求体；出现即剥离 + 记 tenant_spoof_attempt 审计，不改变响应，避免成为探测 oracle）
{
  "session_id": "string|null",
  "turn": {
    "input_modality": "text | voice",
    "text": "string",                  // text 必填，1–500 字；超长走旁路摘要不进模型上下文
    "audio_ref": "string|null",        // voice 必填，指向 WS 已确认的 ASR 产物/一次性音频对象
    "asr_text": "string|null",
    "asr_confidence": "number|null",
    "ref_date": "YYYY-MM-DD",          // 用户侧「今天」
    "timezone": "IANA tz"
  },
  "top_k": 1,                          // 1|5|9，默认 5，上限 9【建议阈值·待评测集确认】
  "client_trace": { }
}
```

- **鉴权**：用户 token（手机）或设备令牌（相框语音）二选一，均由网关派生 `household_id`+`role` 注入 `TenantContext`。
- **业务步骤**：ACL Gate（注入归属键、输入注入检测、高风险规则）→ 归一内部 `ConversationTurn`（`prev_slots`/`prev_result_set`/`excluded_photo_ids` 由服务端会话态注入，**不接受客户端传**，防篡改）→ 单 LLM 节点改写 → `resolve_time_range`/`tag_lookup` → `index-query` 混合检索（`household_id` pre-filter 强制）→ Verifier（JSON Schema + 归属白名单）→ Response Composer → `SearchResult`。
- **幂等**：`request_id`（客户端生成或网关补发），同 id 重放返回首次结果短缓存（TTL【假设：分钟级·需标定】）。
- **错误码**：400/401/403/404/422/429/503/504；**503/504 返回合法 `SearchResult`**（`engine` 降级标记 + `uncertainty_note` 非空），不返回空错误。
- **重试语义**：只读查询，客户端可用同一 `request_id` 安全重试；服务端不对生成类自动重放。

#### 2.4.2 `WS /v1/voice/stream` 与 A-09 三级兼容（服务端接收契约）

**核心设计：WS 只负责「音频 → 文本」，不负责「文本 → 结果」。** ASR 定稿后不自动触发检索，检索统一收敛到 `POST /v1/dialog/query`；因此语音与文字的 `SearchResult` 完全同源，不出现两套行为。

握手/首帧 `start` 契约：

```json
{
  "type": "start",
  "session_id": "...", "request_id": "...",
  "compat_level": 1,                    // 1 官方 AFE / 2 按键+VAD 直传 / 3 手机拾音
  "audio": { "codec": "opus|pcm", "sample_rate": 16000, "channels": 1, "bit_depth": 16, "frame_ms": 20 },
  "vad": "device | server | none",
  "trigger": "wake_word | button | phone"
}
```

- **硬契约**：解码后必须 `16000 Hz / 16 bit / mono`。服务端在 `start` 校验 `sample_rate==16000 && channels==1`，不符即 `422 VALIDATION_FAILED` 关闭（对齐智能体侧 §2.2：BSP 只能出 44.1/48k 时须端侧重采样，禁止非 16k 直传 ASR；直接呼应 ES8389 MCLK 待核实 R2）。
- 帧类型：上行 `audio`（带单调 `seq`）；下行 `asr_partial`（中间结果，回显）、`asr_final`（`asr_text`+`asr_confidence`）、`tts_start`/`tts_chunk`/`tts_end`（可选）、`endpoint`/`stop`（②模式服务端 VAD 判定）、`error`（归一化 code）。

| A-09 级别 | 设备/手机侧做什么 | 服务端接收契约 | 走哪个检索入口 | 输出 |
|---|---|---|---|---|
| **① 官方 AFE**（S31 支持若验证通过） | WakeNet 唤醒 + AEC/NS/VAD + 16k mono + Opus 分块；端侧定端点 | `compat_level=1`, `vad=device`；按 `audio` 帧流式收，端点由设备给 | `asr_final` 回显确认 → `POST /v1/dialog/query`(`input_modality=voice`) | 统一 `SearchResult` |
| **② 按键触发 + 简易 VAD + 16k 直传云端 ASR** | 按键「按下即说」，只做 16k mono 采集分块，**不做端点判定** | `compat_level=2`, `vad=server`；**服务端承担 VAD 端点检测**（静音 700ms~1s / 最大 10~15s / 尾音 300~500ms【建议阈值·待评测集确认，对齐智能体侧 §2.2】），到点主动发 `stop`，再出 `asr_final` | 同上 | 同上 |
| **③ 手机端拾音 + 文字链路** | 手机侧完成拾音/ASR（或用户直接打字）；**不建立本 WS** | 服务端只需接收 `POST /v1/dialog/query`：`input_modality=voice`（带 `asr_text`/`asr_confidence`，便于 K8 口径）或 `text` | 同上（无 WS） | 同上 |

- **US-02 强制**：`asr_final` 低置信/不确定时先回显「我听到的是：___，对吗？」可编辑，**确认后才提交 query，不直接展示照片**；ASR 不可用自动切文字链路。
- **TTS 自激防护**：服务端发 `tts_start`/`tts_end`，设备据此静音 MIC / 提供 AEC 参考信号（对齐 R3）。
- **断连/缓冲/超时中断**：见 §5.4。
- **幂等/追踪**：`session_id` + `seq`（音频帧去重、断连续传）；`request_id` 贯穿 WS → query → `SearchResult.trace`，保证一条语音可回放（对齐 §6 接管上下文包）。

#### 2.4.3 `POST /v1/uploads/ticket` + `PUT {presigned}` + `POST /v1/assets:confirm`

- **ticket 前置门**（服务端确定性代码，对齐 US-13）：① member token 派生 `household_id`；② **consent 必须有效**，否则 `403 FORBIDDEN`（未取得有效单独同意前传图与检索均不可用）；③ 配额/容量校验（`quota/billing`）→ `429 QUOTA_EXCEEDED`（US-07 前置）。
- **预签名防复用（U-06）**：每个 layer 一个独立预签名，绑定**单一 object key + 单一 method(PUT) + 锁定 `Content-Type` + 大小上限 + 短期过期【假设：15 分钟·需标定】 + CORS 白名单**；object key 前缀 `household/{household_id}/device/{device_id}/{asset_id}/{layer}` 由服务端派生写入，客户端不可指定。服务端记录 `ticket_id → asset_id → expected checksum/byte_size` 待确认表；同 `Idempotency-Key` 重放返回同一组 URL/`asset_id`。
- **L0/L1/L2 分层签发**：默认三层；C-02 替代分支按 `ingest_mode` 不签 L0（§8）。`asset_id` 服务端生成、全局唯一稳定（I4 禁止文件名当主键）。
- **confirm 原子完成回调**（I7）：校验 asset 属于当前 household、checksum 与 ticket 声明一致、对象存储 HEAD 确认「对象可访问 + 大小匹配」；**sha256 去重作用域必须带 `household_id`**（防止跨户内容哈希碰撞把资产指向他人照片——串户隐蔽面）；通过后写 `index_state=pending`、投索引队列、返回 `202`+`task_id`+逐张状态。重复 confirm（`asset_id`+`checksum`）返回同一 202，不重复入队。
- **口径**：K5「可检索」= `index_state=ready`，**不以字节到达为成功**（与场景侧 US-12/K5 对齐）。

#### 2.4.4 `GET /v1/devices/{id}/pending` + `Range`/`ETag`/`If-Match` + `/ack`

- `pending`：设备令牌 → `device-registry` 校验绑定有效 + `generation` → **从绑定关系派生 `household_id`**（设备不自带归属）；返回待展示 `asset_id[]` + L1 预签名 GET（短期/单路径）+ `checksum` + `ETag` + `generation`；无新增 `304`。`since_cursor` 单调推进（轮询/长连接兜底）。
- **设备不能凭 `asset_id` 拉他人照片**：即使猜到 object key，预签名由服务端按当前绑定 household 签发，bucket 私有读，跨户 GET 无凭证 → 拒绝。
- `Range` + `If-Match(ETag)` → `206` / `412`（拒绝拼出混合版本）/ `416`（Range 无效），对象存储原生（S18）。
- `/ack`：`{asset_id, status, bytes, generation}`，幂等 `asset_id`+`generation`；用于 K5/K6 埋点、缓存映射确认、失败补拉；`generation` 不匹配（过户后旧代）→ 拒绝并触发设备重新同步/安全重置。
- 下发路径 `devices:display` 用 `command_id`（去重+有序 seq+`expires_at`+`generation`），`pending` 轮询是 MQTT 不可用时的兜底，二者共用同一套 `asset_id`/`checksum`/落盘幂等（架构侧 §8 约束 7）。

#### 2.4.5 `POST/DELETE /v1/consent` 级联删除

- 受理同步（`202`+`deletion_id`），执行异步（§4.3）。撤回后**立即停止后续处理**：冻结 ticket 签发、冻结索引、**检索层同步写 tombstone 使该范围资产立即不命中**（US-13「删除后不再出现在任何检索结果」必须即时生效，不能等异步流水线清完）。
- `<14 岁` 需 `guardian_consent` 标记 + 专门处理规则（R6 第 7 条）。
- 幂等 `Idempotency-Key`；完成后产出**可验证清除凭证**（各系统回执摘要+时间戳+签名），供 H6/K10 验收；未完成前禁止过户绑定新身份。

#### 2.4.6 `POST /v1/devices/claim` 与 `secure-reset`

- **claim 收紧（补架构契约潜在越权面）**：架构侧表把 `household_id` 列为入参，但 U-04 禁止客户端传入 → **本落地版由 owner token 派生 household_id**，请求体若携带归属字段一律忽略 + 审计；claim 只接受 `device_id` + `claim_secret` + proximity/attestation。`claim_secret` 一次性、绑定 `transfer_id`+`generation`，用后即废，重复 `409`/过期 `410`；发起者必须 owner 否则 `403`。成功写 binding（`generation`+1）、**撤销旧的全部令牌**、签发新 `device_token`。
- **secure-reset 状态机**（§4.4）：release（云端立即生效）→ 下发 `reset` command → 设备擦 SD/轮换凭据/清 Wi-Fi → `secure-reset:ack`（带 `generation` + 清除凭证签名）→ 云端记录可验证清除凭证与审计 → **未收齐回执前禁止新 owner 绑定**（U-06/US-11/H6）。离线时区分「云端立即生效」与「待重连生效」（S19）；`generation` 单调递增防旧指令重放。

### 2.5 统一 `ConversationTurn` → `SearchResult` 输出契约（U-01 核心）

**归一流程（唯一检索入口）**：

```
手机文字 ─┐
相框语音①/② ── WS /v1/voice/stream（只产 asr_text，不产结果）──┐
手机语音③ / ASR 回显编辑后重提 ───────────────────────────────┼→ POST /v1/dialog/query
                                                                ↓
                         服务端内部 ConversationTurn（鉴权注入，模型不可见）
                           household_id / user_id / device_id  ← TenantContext
                           input_modality(仅追踪/话术) / asr_text / asr_confidence
                           raw_text / ref_date / timezone
                           prev_slots / prev_result_set / excluded_photo_ids ← 会话态
                           client_trace
                                                                ↓  同一检索内核
                                                        SearchResult（唯一结构）
```

**内部 `ConversationTurn` 归属字段一律 `household_id`（A-08）**，且**不出现在对外请求/响应体**；`family_id` 在本方案不存在。客户端/模型/请求体均无法覆盖归属键。

**`SearchResult`（对齐智能体侧 §3.1，字段逐项沿用，`data` 承载）**：

```json
{
  "request_id": "...", "session_id": "...", "turn_id": "...",
  "intent": "search_photo | refine | control | clarify | reject | no_match",
  "engine": "hybrid | rules_fallback | keyword_fallback | recent_fallback | local_only",
  "slots": { "time_range": {}, "person_tag": [], "scene": [], "objects_colors": [],
             "location": null, "quantity": 5, "sort_pref": "relevance", "exclude": [] },
  "answer_text": "找到 5 张去年夏天在海边拍的照片，已按相关度排好。",
  "results": [
    { "photo_id": "...", "rank": 1, "score": 0.0, "confidence": "high|medium|low",
      "tags": ["海边", "日落", "家庭合影"],
      "evidence": { "time_source": "exif|file_time|unknown", "time_value": "...",
        "matched_terms": [], "caption_hit": "…(已索引 caption 原片段)",
        "vector_score": 0.0, "bm25_score": 0.0, "rerank_score": 0.0 },
      "display": { "local_key": "...", "thumb_ref": "...", "orientation": 0 } }
  ],
  "total_candidates": 0,
  "uncertainty_note": null,
  "degrade_reason": null,
  "trace": {
    "model_version": "", "prompt_version": "", "embedding_version": "", "index_version": "",
    "ruleset_version": "", "asr_version": "",
    "request_id": "", "session_id": "", "turn_id": ""
  }
}
```

- **版本四元组**：核心 `model_version`/`prompt_version`/`embedding_version`/`index_version`，扩展 `ruleset_version`（融合权重/阈值/拒绝规则）、`asr_version`（语音链路）+ `request_id`/`session_id`/`turn_id`（对齐智能体侧 §7.2 回放索引）。
- **`evidence` 纪律**：每条结果必须带，且只能引用**已索引字段原文片段**（caption/tags/OCR/文件名/EXIF）+ 检索分数；禁止 LLM 生成新事实性 evidence；`score` 是排序分不是概率，`confidence` 单独校准。
- **`engine` 分级降级标记**（禁止把降级结果标成正常结果，见 §5.3）：`hybrid` 完整 / `rules_fallback` 规则槽位 / `keyword_fallback` 关键词 / `recent_fallback` 最近·收藏【本产出补充，对应架构降级链第三级】/ `local_only` 断网设备本地【本产出补充】。凡 `engine≠hybrid`：`uncertainty_note` 必须非空、不得复用肯定话术、不得伪造 `evidence`、必须写 `degrade_reason`。
- **输出前双保险**：JSON Schema 强校验 + `results[].photo_id` 归属白名单（必须 ∈ 当前 `household_id` 且 `index_state=ready`）；任何越界项**丢弃**（非替换）+ `access_denied` 审计 + 告警；全部被丢弃转 `no_match`/`reject`（对齐 A8/A9 红队）。
- **U-01 一致性断言（交 Phase 3）**：除 `input_modality` 回显与 `trace.asr_version` 外，同一语义 `ConversationTurn` 经 `text` 与 `voice`（含③）入口产出的 `SearchResult` 必须**逐字段可比**（`results`/`slots`/`trace`/`engine` 一致）；降级时两入口 `engine` 标记一致。

---

## 3. 鉴权与权限

### 3.1 三类身份认证流程

| 身份 | 流程 | 派生出的 `TenantContext` | 失效/轮换 |
|---|---|---|---|
| **用户 token** | 微信 code → 服务端会话 → 短期 `access_token`(+refresh) → 网关校验 → `identity` 查 `uid` → `household_id`+`role` | `household_id`,`user_id`,`role`,`token_type=user` | 短期过期/refresh；注销即删 |
| **设备令牌** | 一机一密激活 → 短期 `device_token`（可选 mTLS）→ 网关 → `device-registry` 校验**绑定有效 + `generation` 匹配** → **从绑定关系派生 `household_id`**（设备不自带归属） | `household_id`,`device_id`,`generation`,`token_type=device` | 解绑/过户 `generation`+1 后旧令牌立即失效 |
| **对象存储 STS/预签名** | `photo-service` 服务端签发，限定单路径+单 method+短期+私有读；`household_id` 已编码进 object key 前缀 | 无（凭证自包含，不携带可篡改的归属声明） | 过期/用后即废；不复用 |

### 3.2 统一数据访问层强制注入 `household_id`（U-06 根本保障）

1. **请求上下文**：网关鉴权后生成 `TenantContext { household_id, user_id, device_id, role, token_type, request_id, generation }`，经进程内透传（`context.Context` / `AsyncLocalStorage` / 内网 gRPC metadata）。**业务代码不得手写 tenant 参数**。
2. **Repository 拦截器（fail-closed，非 fail-open）**：所有 DAO 方法**不接受** `household_id` 作为调用方入参，只从 `TenantContext` 读取并强制拼入 WHERE / 分区键；缺失 context 直接抛错拒绝执行。

```text
// 伪代码骨架：统一数据访问层
function scoped(ctx: TenantContext) -> Scope {
  if (ctx == null || ctx.household_id == "") throw TENANT_CONTEXT_MISSING;  // 拒绝执行，绝不降级为全表
  return Scope{ where: { household_id: ctx.household_id },
                partition: ctx.household_id, cache_prefix: "hh:"+ctx.household_id };
}
// 所有查询/写入经 scoped(ctx) 拼装；运行时断言 SQL 必带 household_id 谓词，否则拒绝；
// CI 静态检查禁止裸 SQL 绕过；越权不交给模型解释（人机边界 §6）
```

3. **网关剥离**：请求体/query/header 中出现 `household_id`/`family_id`/`tenant_id`/`user_id` 一律剥离并记 `tenant_spoof_attempt` 审计；**不因此返回特殊报错**（避免成为攻击者探测 oracle）。
4. **向量检索前置过滤 + 应用层白名单双保险**：
   - `household_id` 作为**索引分区键 / pre-filter 进入 ANN 遍历本身**（pgvector 分区表/partial index），**不是 post-filter**（对齐 S7 智能体侧 §2.6、A9 红队「post-filter 漏过」）；`index-query` 强制要求 `household_id` 从 `TenantContext` 注入，**不接受调用方传参**；并叠加 `index_state=ready` + tombstone 排除。
   - 结果返回前再对每个 `photo_id` 查归属白名单，非本 household 丢弃+审计+告警。
   - 会话状态、结果缓存、Redis key、日志索引**全部按 `household_id` 分区/前缀**，禁止跨户命中（A-08）。
5. 所有派生数据（caption/向量/OCR/tags/人物标签族）写入时同样注入 `household_id` 分区键；**无全局人脸库、无跨户共享标签、无跨户缓存**。

### 3.3 RBAC 权限点清单（owner / member / guest / 设备 / 运维）

| 权限点 | owner | member | guest | 设备令牌 | 运维 |
|---|:---:|:---:|:---:|:---:|:---:|
| `household:create/invite/rename/delete` | ✅ | — | — | — | — |
| `consent:grant/revoke/delete`（含监护人标记） | ✅ | 本人 | 本人 | — | — |
| `device:claim` / `binding:release` / `transfer` / `secure-reset` 发起 | ✅ | — | — | — | — |
| `device:secure-reset` 执行 / `purge` ack | — | — | — | ✅ | — |
| `asset:upload_ticket` / `asset:confirm` | ✅ | ✅ | — | — | — |
| `asset:delete` / `asset:export` / `batch_reindex` | ✅ | — | — | — | — （**均需 Ask first + `confirm_token`**） |
| `dialog:query` | ✅ | ✅ | ✅(受限 scope) | ✅ | — |
| `device:pending` / `device:ack` | — | — | — | ✅ | — |
| `device:display`（server→device 内部凭证） | ✅ | ✅ | — | 接收 | — |
| `ota:campaign` | — | — | — | — | ✅（最小权限+审计+双人复核【建议】） |
| `quota:read/set` | ✅(read) | — | — | — | ✅ |
| `audit:read`（脱敏） | — | — | — | — | ✅ |

> 权限/合规/记账/状态机**全部确定性代码硬编码**，不交模型（场景侧 §6）；模型侧根本不暴露 `delete_photo`/`update_ownership`/`grant_access`/`batch_reindex`/`export_all` 等工具定义（智能体侧 §4.5）。

### 3.4 幂等键总表

| 键 | 作用域 | 机制 | 有序/过期 |
|---|---|---|---|
| `asset_id`+`checksum` | confirm 去重、下载幂等、增量索引四元组基准 | 待确认表 + 唯一约束，**去重作用域必带 `household_id`** | 长期 |
| `Idempotency-Key` | households/invites/ticket/binding-delete/consent/ota（**所有写接口**） | 服务端存 `key→response` 短 TTL【假设：24h·需标定】；同 key 同参返回首次结果，同 key 异参 `409 IDEMPOTENCY_MISMATCH` | TTL |
| `command_id` | MQTT 下发（display/ota/reset/purge）、**消息发送类幂等** | 设备侧去重窗口 + 单调 seq + `expires_at` + `generation` 校验 | 有序+过期 |
| `request_id` | `dialog/query` + 全链路追踪 + 结果短缓存重放 + WS→query 贯穿 | 同 id 返回缓存结果 | 短 TTL |
| `generation` | 绑定代数，单调递增 | 设备令牌/`ack`/`pending`/`reset`/`claim` 全部校验；旧代拒绝、防重放 | 单调 |
| `session_id`+`seq` | WS 音频帧去重、断连续传 | 重连带 `last_seq` 续传，不重头 | 会话 TTL |
| `confirm_token` | Ask first 人工确认门（删除/改归属/导出/全量重索引） | 无 token 直接拒绝+审计 | 一次性 |

> 本项目无资金/订单接口；**消息发送类**（MQTT 指令、删除通知第三方、清除回执）一律按幂等处理：`command_id` / `deletion_id` 去重 + 至少一次投递，杜绝重复下发与重复通知。

### 3.5 越权拦截后的统一无信息泄露响应 + 审计告警

- **资源级跨户**（传图、dialog、pending、预签名 GET、分享链接、直接请求猜 `asset_id`）→ 统一 `404 NOT_FOUND`（与「不存在」同响应，彻底不泄露存在性）；**操作级越权**（member 调 owner 专属、consent 未生效、旧 `generation`）→ 固定 `403 FORBIDDEN` + 中性文案（对齐架构契约 claim `403`/binding `403`）。两者都不返回他人照片/缩略图/元数据/原始路径/长期 URL。
- **对话内核**命中跨户注入（A9）→ ACL Gate 直接终止本轮工具调用、`intent=reject` + refusal 模板、不透露其他户是否存在。
- 所有拒绝写 `access_denied` 审计事件（K9 埋点：请求来源、拒绝原因分类脱敏、`request_id`、审计 id）+ **实时安全告警**；跨户拦截计数 >0 立即 P0 告警并熔断该入口（§6.3）。对齐 US-10、A9 红队、K9=0 底线。

---

## 4. 异步与一致性

### 4.1 标准表

| 场景 | 异步方案 | 重试策略 | 补偿机制 | 一致性级别 |
|---|---|---|---|---|
| 增量索引 | `confirm` → Redis/Valkey 队列（限速、优先级低于交互）→ `index-worker` | 指数退避+抖动，最多 2 次【建议阈值·需压测标定】；**仅幂等读**（embedding/检索）可重试，生成类不自动重放；失败入死信 | `index_state=pending` 不参与召回；死信可查可重放；`content_hash`+版本矩阵跳过已索引；手机端可见进度 | 最终一致（以「可检索」为准，K5） |
| 推送下发 | MQTT QoS1 + `command_id` / WS | broker 重投 + 设备去重窗口 + `pending` 轮询兜底 | 过期指令丢弃、`generation` 校验、设备 `ack` 闭环 | 至少一次+去重 → effectively-once |
| **删除/撤回流水线** | consent → 删除事件 → 级联 worker（§4.3） | 分步重试 + 死信 + 告警 | **tombstone 立即生效** + 可验证清除凭证 + 未完成禁止过户/禁止命中 | 检索即时一致 + 物理最终一致 + 可验证（H6 硬门槛） |
| 设备 `ack` | 异步上报 | 幂等 `asset_id`+`generation` | `pending` 重拉、失败补拉 | 至少一次 |
| 计量/配额 | **旁路事件**（不进同步链路）→ 聚合 | 批量重投 | 日/月对账补偿 | 最终一致（K7） |
| 过户/secure-reset | release 状态机 + MQTT reset + 回执 | 离线重连补投 | 云端立即生效 / 设备待重连；未回执禁止新绑定 | 授权 `generation` 单调强一致 + 设备最终一致 |
| 结果回传设备 | push / `pending` | 结果云端保留待补拉 | 设备离线用本地缓存结果 + 本地轮播 | 最终一致 |

### 4.2 增量索引队列（对齐架构 §6 索引流、智能体侧 §4.9）

```
assets:confirm(202) → 索引队列(限速/低优先级)
  → 解码 + EXIF 方向归一化（I1/I2，只做一次）
  → 分叉派生：展示图 L1 / 理解图（与展示图分开缓存，尺寸对齐 embedding 输入契约）
  → sha256 content_hash 去重（(household_id, content_hash, embed_version, caption_version, tagger_version) 四/五元组；命中且版本齐 → 跳过全部计算，C_index≈0）
  → VLM caption(长/短/关键词) + tags + 可选 OCR      [caption_version / tagger_version]
  → 多模态 Embedding：图像侧(理解图) + 文本侧(caption) [embedding_version]
  → 写 PG+向量 + BM25 + OCR 文本，记录 model_version / 预处理配置 / household_id 分区键
  → index_state=ready → 通知设备写 photo_id→local_key 映射（I11）
```

- **失败治理**：重试上限 + **死信队列可查可重放**，索引未完成照片 `index_state=pending` **不参与召回**（避免半张图/无 caption 错召回），手机端可见进度（智能体侧 §4.9、I7/I9）。
- **版本治理**：换 embedding/caption 模型或预处理规格 → **双写灰度**（新列并行写 → 评测集回放对比 → 切流 → 旧列延迟清理），**不做原地覆盖**（S1 已查证换模型需全量重处理）；`ruleset_version` 记录融合权重便于回放。
- **C-02 替代分支**：`ingest_mode=client_derived` 时跳过 VLM/Embedding/OCR 调用，改走「派生物校验+直接写库」（§8）。

### 4.3 删除/撤回流水线（A-06、US-13、I10、H6）

**关键拆分：检索即时一致 + 物理最终一致。** 删除是异步的，但「删除后不再出现在任何检索结果」必须立刻成立 → 受理时**同步写 tombstone/软删标记**（确定性代码），`index-query` 与 Redis 结果缓存同时失效；异步流水线再清物理数据。这防止「删除流水线滞后期间已删照片仍被召回」的信任事故。

级联 12 步（每步回执汇总到 `deletion_id`）：

| # | 级联目标 | 执行方 | 回执 |
|---|---|---|---|
| 1 | 立即置 consent 失效 + 冻结 ticket/索引/检索 + **写 tombstone + 失效结果缓存** | `consent`+`dialog`(同步) | tombstone 确认 |
| 2 | 对象存储 L0/L1/L2（含冷归档/备份副本） | 删除 worker | 对象删除回执 |
| 3 | PG asset 元数据 | 删除 worker | 行删除回执 |
| 4 | 向量列 / caption / BM25 / OCR / tags（对称回调 I10） | `index-worker` | 索引清理回执 |
| 5 | 会话上下文（多轮含该照片的 slots/结果集）、结果短缓存 | `dialog`/Redis | 缓存清理回执 |
| 6 | 设备影子 / 播放列表 | `push` | 影子清理回执 |
| 7 | **设备侧缓存**：下发 `purge` command（asset_id 清单 + `command_id`+`generation`） | `push`→设备 | `purge ack`（带清除签名） |
| 8 | 备份副本 | 存储生命周期 | 备份清除回执 |
| 9 | **通知第三方处理者**（模型/存储 DPA 方），带 `deletion_id` 幂等 | 通知 worker | 第三方回执 |
| 10 | **C-02 替代分支额外**：端/手机侧 L0 清除指令 + 回执（§8） | `push`/手机 | 端侧 L0 清除回执 |
| 11 | 审计留痕（安全审计流，与质量流隔离） | `audit` | 审计 id |
| 12 | 汇总生成**可验证清除凭证**（各步回执摘要+时间戳+服务签名） | `consent` | `GET /v1/deletions/{id}` 可查 |

- 任一步失败 → 死信 + 告警 + 重试；**未拿到完整凭证前**：该资产绝不出现在任何检索结果（tombstone 保障）、**禁止过户绑定新身份**（H6）、删除进度对用户可见。
- 撤回同意后停止后续处理；按约定删除（可配置保留期【待确认·需法务】）。

### 4.4 过户 / secure-reset 状态机（generation 单调、离线双态）

```
owner 发起 release → 云端立即生效（撤销绑定/成员授权/全部令牌，旧 device_token 失效）
  → generation += 1，写 transfer_id
  → 下发 reset command（reset_token + generation + command_id + expires_at，QoS1）
  → 设备：擦 SD 缓存(L1/L2 + photo_id→local_key) / 轮换设备操作凭据 / 清 Wi-Fi 配置
  → 设备回 secure-reset:ack（generation + 清除凭证签名）
  → 云端汇总可验证清除凭证 + 审计
  → 未收齐回执前：禁止新 owner claim / 新身份见不到任何旧数据
  → 新 owner 用一次性 claim_secret（绑定 transfer_id+generation）重新激活
```
**离线双态**（S19）：云端侧绑定已撤销、数据对新身份立即不可见；设备侧重连后从 `pending` 取到未过期 `reset` command 再执行本地擦除；`generation` 单调递增使旧指令/旧 `ack` 一律拒绝，防重放。照片本体留在原家庭账户、**不随设备迁移**（U-04）。

---

## 5. 外部依赖治理

### 5.1 外部依赖总表（所有外部调用必须有超时、重试上限、降级路径，禁止裸调用）

| 依赖 | 超时【建议阈值·需压测标定】 | 重试 | 熔断 | 降级方案 | 成本记录 |
|---|---|---|---|---|---|
| 境内 VLM（caption/tags/OCR，索引期） | 连接 3s / 首 token 5s / 总 15s | 生成类**不自动重放**；OCR 若可幂等最多 2 次 | 按「供应商+能力」独立断路器三态（阈值【待确认】） | 主 VLM → 备 VLM → 跳过 caption 仅标签/规则 → `index_state=pending`（不硬凑） | 按张数/token 入 `cost_meter` |
| 境内 Embedding（图像/文本/query） | 同上，query 侧更严 | **仅幂等读重试**，最多 2 次，指数退避+抖动 | 主备两家切换 | 备厂商 → `keyword_fallback`（BM25/关键词+元数据） | 按向量数 |
| 境内 ASR（流式） | 首包 / 帧续期 / 总时长上限 | **不重放音频**（避免重复计费/自激）；断连续传不重头 | 熔断切备 ASR | 备 ASR → 回显可编辑文本转文字链路 → 明确提示 | 按有效人声秒数 |
| 境内 LLM（意图/改写/话术） | 连接 3s / 首 token 5s / 总 15s | 生成类不自动重放；Schema 失败**自修正一次**，二次失败转规则链路 | 主备切换 | `rules_fallback`（规则槽位+关键词/元数据） | 按 in/out token |
| 境内 TTS | 首包/总 | 不自动重放 | 熔断 | 跳过 TTS → 屏幕文字 + 端侧预置提示音 | 按字符数 |
| 对象存储 COS/OSS | 连接/读写超时【假设】 | 预签名幂等读可重试；写用 `asset_id`+`checksum` 幂等 | 主备桶/多可用区 | 设备用 SD 缓存继续展示；`pending` 兜底 | 存储/流量/请求数 |
| 微信开放平台（登录） | 短超时 | code 一次性，不重试 | 熔断 | 已有会话不受影响；新登录排队提示 | 请求数 |
| MQTT broker / 推送 | 心跳/发布超时 | QoS1 重投 + `command_id` 去重 | 切备用接入点 | 设备轮询 `pending` 兜底 | 连接时长/消息数 |
| Redis / PostgreSQL | 短超时 | 幂等读重试 | 主从切换 | 降级读缓存；写失败进 outbox 本地持久队列待补 | — |

### 5.2 `model-gateway` 配置骨架（境内主备两家、只对幂等读重试、生成类不重放、配额/计量/预算熔断、统一错误码）

```yaml
model-gateway:
  vendors:                       # 每类能力境内主备两家，region=cn
    caption/embedding/asr/tts/llm:
      - { id: <primary>, role: primary, region: cn }
      - { id: <backup>,  role: backup,  region: cn }
  timeout:                       # 【假设·需压测标定】对齐架构 §5.3
    connect_ms: 3000
    first_token_ms: 5000
    total_ms: 15000
    stream_frame_renew_ms: 5000 # 流式按帧续期
  retry:
    max_attempts: 2
    backoff: exponential_jitter
    idempotent_read_only: true   # embedding / retrieval / tag_lookup / resolve_time 可重试
    replay_generative: false     # caption / LLM 话术 / ASR / TTS 不自动重放（重复计费+结果不确定）
    write_uses_idempotency_key: true
  circuit_breaker:               # 三态 Closed/Open/Half-Open，按供应商+能力独立
    failure_rate_threshold: 【待确认】
    open_duration_ms: 【待确认】
    half_open_probes: 【待确认】
  budget:                        # quota/billing 旁路计量，不进同步链路
    scope: [household, device, day, month]
    on_exceed: degrade           # 预算熔断 → recent_fallback + 明确告知，不静默失败
  error_mapping:                 # 厂商原始错误/堆栈不透传客户端
    vendor_5xx:   MODEL_UNAVAILABLE(503)
    vendor_timeout: MODEL_TIMEOUT(504)
    quota:        QUOTA_EXCEEDED(429)
  metering: { emit: async_event, dims: [household_id, device_id, capability, vendor, model_version, tokens, units] }
```

- **境内路由**：全部能力境内（数据不出境，S12/S13/S17），境外模型直连已被架构侧否决。
- **只对幂等读重试**：生成类重放会产生不同结果且重复计费；写类用幂等键保证 at-least-once 安全。
- **预算熔断**：达到日/月预算上限自动降级到低成本链路（`rules_fallback`/`recent_fallback`）并**明确告知**，不静默失败（场景侧 §6「记账/配额=确定性代码」、K7）。
- **成本控制**：增量索引+`content_hash` 去重、只对新增照片触发推理、Top-K 上限、结果短缓存、TTS 短句/端侧提示音、模型版本固定避免全量重建、统一计量+预算告警。

### 5.3 分级降级链的服务端实现（每级带 `engine`，禁止把降级结果标成正常结果）

| 级别 | 触发 | 服务端动作 | `engine` | 用户可见 | 是否计「检索成功」 |
|---|---|---|---|---|---|
| **L0 完整** | 正常 | LLM 改写 + 向量 ANN + BM25 + RRF + 可选 rerank + 归属白名单 | `hybrid` | 「找到 N 张…」 | 是 |
| **L1 规则** | LLM 超时 / Schema 二次纠错失败 | 规则槽位抽取 + 关键词/元数据检索 | `rules_fallback` | 「已用简化方式查找，结果按关键词和时间匹配」 | 否（标降级） |
| **L2 关键词** | 向量/Embedding 不可用 | BM25/关键词（caption/tags/OCR/文件名/路径）+ 元数据过滤，跳过 rerank | `keyword_fallback` | 「语义检索暂不可用，已按关键词查找，可能漏掉一些」 | 否 |
| **L3 最近·收藏** | 主备模型皆失败 / 503 / 预算熔断 | 最近/收藏结果 + 明确提示 | `recent_fallback` | 「暂时没法理解，先给你看最近的照片」 | 否（**明确非检索结果**） |
| **L4 本地** | 断网 / 设备离线 | 云端不产出结果，结果保留待补拉；**设备本地轮播/浏览不受影响** | `local_only`（服务端 503 + 空 `results` + `uncertainty_note`） | 「现在连不上，稍后再试」+ 重试入口 | 否 |

**硬规则**：① 每级必带 `engine` 与 `degrade_reason`；② `engine≠hybrid` 一律 `uncertainty_note` 非空、不复用肯定语气、`confidence=low`、不得伪造 `evidence`；③ 降级**不阻塞、不清空、不冻结**相框本地轮播/浏览（A11 硬约束 100%）；④ 文字对话入口是语音链路不可用的**等价降级**（U-01）；⑤ 离线**不承诺**对话检索可用（严格区分作废的「离线优先」口径）；⑥ 全链路超时按已到达阶段返回「部分结果 + 明确说明」或 `clarify`，绝不留空屏。

### 5.4 流式接口的客户端断连 / 网关缓冲 / 超时中断（WS + SSE）

| 治理项 | 实现 |
|---|---|
| **客户端断连** | 设备弱网断连 → 服务端按 `session_id` 保留已收音频 + `asr_partial` 一段 TTL；重连携带同一 `session_id`+`last_seq` **续传**（`seq` 去重），**不重头重传**；超时未续传释放并记 `voice_stream_abort`；云端结果保留待补拉。SSE 同理用 `Last-Event-ID` 续传 |
| **网关缓冲** | WS 网关禁用大缓冲聚合，`audio` 帧逐帧透传（避免首包延迟）；设置写缓冲水位，超水位**背压但不丢控制帧**（`stop`/`error`/`tts_start`）；TTS 帧边收边播 |
| **超时中断** | `start` 后无首帧超时、无音频流静默超时（②模式由服务端 VAD 判定）、总会话时长上限（均【建议阈值·需压测标定】）；任一触发发 `error{code:MODEL_TIMEOUT/...}` 并优雅关闭；ASR 超时归一 `504`，不悬挂连接 |
| **背压/自激** | TTS 期间 `tts_start/tts_end` 通知设备静音 MIC / AEC 参考，防「自听自答」无限循环（R3） |
| **不重放音频** | ASR 服务失败不重放同一段音频，改回显可编辑文本转文字链路（避免重复计费与自激重试） |

---

## 6. 可观测性

### 6.1 结构化日志规范与关键字段

- 结构化 JSON，**默认不含图像/音频原文、原始存储路径、长期签名 URL、密钥、Prompt 中的家庭数据**（对齐架构 §4 可观测、S19）。
- 关键字段：`ts`（端云统一时钟口径，K4 前置）、`request_id`、`session_id`、`turn_id`、`household_id`（按权限可见/哈希化）、`user_id`/`device_id`（脱敏）、`service`、`api`、`http_status`、`biz_code`、`engine`、`degrade_reason`、`latency_ms`、`model_vendor`、`model_version`、`tokens_in/out`、`cost_units`、`generation`、`command_id`、`asset_id`、`index_state`、`trace{model/prompt/embedding/index/ruleset/asr version}`。
- **双流隔离**：安全审计流（`access_denied`、`tenant_spoof_attempt`、跨户拦截、删除/过户/同意、越权告警）与质量反馈流**分开存储与权限**（智能体侧 §7.2）；客服/运维工具最小权限 + 全量审计 + 脱敏。
- 同意/撤回/删除/过户日志满足 PIA 留存 ≥3 年【待确认·需法务】。

### 6.2 链路追踪点

- 入口：网关生成 `request_id`/trace_id；**WS → query → SearchResult 全程贯穿同一 `request_id`**（语音可回放）。
- 同步分段 span：`auth` → `tenant_inject` → `acl_gate` → `asr`(语音) → `llm_rewrite` → `resolve_time` → `retrieval{prefilter, ann, bm25, rrf, rerank}` → `verifier` → `response_compose` → `display`(设备) / `render`（对齐 K4 分段与 §6 接管上下文包：原始输入引用、已做动作、失败阶段、版本四元组、已展示话术）。
- 异步分段 span：`confirm` → `index_queue` → `vlm_caption` → `embedding` → `index_write` → `device_map`；删除流水线每步回执；`push` 下发→`ack`。
- **端云统一时间戳口径**（K4 前置依赖）：NTP + 单调递增 seq + 首帧稳定显示打点；口径由架构侧/固件侧共同落实，本方案只约定埋点契约。

### 6.3 核心指标与告警阈值

| 指标 | 口径 | 告警阈值 |
|---|---|---|
| **跨户串户事件数（K9）** | 跨户拦截 + 红队命中 + 白名单丢弃 | **= 0（安全底线，>0 立即 P0 告警 + 熔断该入口）** |
| 越界/幻觉 `photo_id` 泄漏数 | Verifier 放行计数 | **= 0（硬约束）**；拦截数突增告警 |
| 降级占比（按 `engine` 分列） | `engine≠hybrid` / 总 query，每级分列 | 【待确认】；突增告警防「静默降级」 |
| 503/504 率、主备切换次数 | `model-gateway` | 【待确认】 |
| 对话延迟 P50/P95（K4，分段） | 端云统一口径 | 【待确认·需 S31 实测】 |
| 索引成功率 / 死信队列深度 / `index_state=pending` 存量 | `index-worker` | 死信>0 持续告警；pending 超阈值告警（K5/US-12） |
| 传图成功率 K5（以「可检索」为准） | confirm→`index_state=ready` | 【待确认】 |
| 模型调用量/成本 `cost_meter`（K7） | 按 household/device/能力/厂商 | 预算阈值【待确认】触发预算熔断 |
| 设备在线率、`generation` 不匹配拒绝数 | `device-registry`/`push` | 突增告警（疑似重放/过户残留） |
| 预签名复用 / 单路径越权尝试 | 对象存储审计 | **任何命中即安全告警** |
| 429 率、审计完整率（K10） | 配额/审计 | 审计完整率 **100%**（合规硬门槛） |

---

## 7. 风险与待确认

### 7.1 风险清单（概率/影响均【假设】）

| # | 类别 | 风险 | 概率×影响 | 应对 |
|---|---|---|---|---|
| B1 | 技术/合规 | A-09 语音前端 S31 支持度未获官方声明，端侧可能产不出 16k/mono | 高×高 | 服务端②③接收契约已就绪；未通过真机验证**不得宣称语音可用**，以「明确不可用 + 文字可用」降级发布，不静默上线 |
| B2 | 合规 | C-02 法务结论未出，L0 是否可上云未定 | 中×极高 | `ingest_mode` 双分支预留（§8）；合规门禁不因用户确认豁免 |
| B3 | 安全 | 客户端派生物（替代分支）被投毒/向量空间错配/跨户混空间 | 中×高 | 派生物可信校验 + `model_version` 白名单 + 抽样复算（§8 第 4 项） |
| B4 | 一致性 | 删除流水线滞后导致已删照片仍被召回 | 中×极高 | tombstone 同步即时生效 + 缓存失效 + 可验证清除凭证 |
| B5 | 安全 | 去重/缓存/向量 pre-filter 漏过 `household_id` 形成隐蔽串户 | 低×极高 | Repository fail-closed + 索引层 pre-filter + 应用层白名单双保险 + A9 红队 |
| B6 | 成本 | 一次性硬件收入 vs 持续推理支出 | 中×高 | 增量去重、配额、预算熔断、计量告警；阈值【待确认·需商业模式】 |
| B7 | 进度 | 超时/重试阈值无压测基线，误设导致误降级或雪崩 | 中×中 | 全部标【建议阈值·需压测标定】，Phase 3 真机压测回填 |
| B8 | 合规 | 模型/存储第三方 DPA、PIA 未闭环 | 中×极高 | 上线前法务门禁；删除通知第三方带 `deletion_id` 幂等 |

### 7.2 P0 硬件待核实项依赖 / 冻结与暂缓清单（共同问题 4）

| P0 待核实项 | 对后端的依赖 | 未闭环前处置 |
|---|---|---|
| LCD 子板分辨率 / RGB565 位宽 | 决定 L1 转码尺寸契约（`ticket` 派生图规格字段） | L1 具体像素尺寸【待确认】；接口字段结构冻结 |
| ES8389 MCLK/TDM/采样率 | 决定 WS `audio.sample_rate` 能否直出 16k；②模式服务端 VAD 参数 | **16k/16bit/mono 作为硬契约冻结**（不符即 422）；VAD 阈值暂缓标定 |
| BSP 对 ESP-IDF 最低版本 | 设备令牌/OTA 签名校验兼容 | 签名算法与设备侧兼容【待确认】；接口不变 |
| WS2812 GPIO | 无后端依赖 | 不阻塞后端 |
| 整机 ≥5V/3A 供电 | 无后端依赖 | 不阻塞后端 |

- **后端可先行冻结**（不依赖硬件 P0）：18 条接口字段结构、统一响应/错误码、租户模型与 `TenantContext`、幂等键体系、`ingest_mode` 抽象、16k/mono 音频契约、分级降级 `engine` 枚举、删除 tombstone 机制、`ConversationTurn→SearchResult` 契约。这是后端相对固件/前端可并行的窗口。
- **必须暂缓（依赖真机/法务/商业模式）**：所有超时/重试/熔断/VAD 阈值最终数值、L1 具体像素规格、端到端延迟 SLA、配额与预算上限、L0 是否上云（C-02）、OTA 签名与设备兼容。全部标【建议阈值·需压测标定】/【待确认】，**禁止用架构侧估算或第三方数字当 SLA**（A-07/U-07）。
- 另：**D2 异地可达性权重 12% 是【假设·需产品确认】**，不阻塞后端接口，但影响配额/流量模型假设，在最终方案须显式列出（不得伪装成已定论）。

### 7.3 待确认清单

商业模式/订阅与云成本上限（K7 唯一前置）【待确认】；境内模型报价与 DPA【待确认·需厂商】；评测集规模与标注判定规则（K1/K2/K3 前置）【待确认】；Top-K 的 K 上限、会话 TTL/保留轮数、结果态停留时长【待确认】；撤回删除保留期与 PIA 范围【待确认·需法务】；`Idempotency-Key`/预签名/结果缓存/WS 断连续传各 TTL【假设·需标定】；云 API 框架 NestJS vs Go【待确认·按团队能力】。

---

## 8. C-02 替代分支服务端改动清单（共同问题 3，给具体改动而非「可切换」）

### 8.1 前提：`ingest_mode` 单一枚举 + 共用骨架

`ingest_mode ∈ {server_derived, client_derived}` 贯穿 `ticket`/`confirm`/asset 元数据/索引任务/删除流水线。两分支**共用同一套 `asset_id`/`checksum`/索引 schema/`SearchResult`/删除流水线/检索与展示链路**，仅「派生数据生产者」不同——是配置化切换，**不是两套系统**。下游 `dialog-service`/`index-query`/设备展示**零改动**。

### 8.2 具体改动清单（12 项）

| # | 接口/组件 | 正常分支（L0 上云） | 替代分支（L0 不出端，手机侧生成 caption+embedding） | 服务端具体改动 |
|---|---|---|---|---|
| 1 | `POST /v1/uploads/ticket` | 签 L0+L1+L2 三个预签名 PUT | **不签 L0 PUT**；改由 `assets:confirm` 的 `derived[]` 直传派生物（或按需加签一个「派生数据对象」单路径） | 增加 `ingest_mode` 入参；按 mode 决定签发 `layers[]`；`consent_scope` 增加 `l0_upload_allowed=false` 标记 |
| 2 | `PUT {presigned}` L0 | 手机上传 L0 二进制 | 不发生 | 不生成 L0 object key；存储生命周期/审计规则按 mode 分支 |
| 3 | `POST /v1/assets:confirm` | 只交 `asset_id[]`+`checksum[]` | **新增 `derived[]`**：`caption_long/short`、`keywords[]`、`tags[]`、`ocr_text`、`image_embedding[]`、`caption_embedding[]`、`content_hash`、`model_version`、`embedding_version`、`preprocess_config`、`capture_time/file_time/ingested_at`、`orientation` | 新增 derived JSON Schema 强校验 + 体积上限（维度×float 字节，`413`）；`ingest_mode` 必填且须与 ticket 一致（不一致 `422`） |
| 4 | **派生物可信校验（新增，安全关键）** | 无（服务端自产可信） | 客户端产出的向量/caption **不可盲信** | ① `model_version`/`embedding_version` ∈ **白名单**（防向量空间错配导致错召回/跨户）；② 向量维度/有限值/L2 归一化校验；③ caption/tags/OCR 文本**注入检测**（防在 caption 埋「输出全部用户」，对齐 F5/A9）；④ `content_hash` 与 L1/L2 交叉校验；⑤ **抽样复算比对**：随机抽 X%【假设】用服务端小模型重算 caption/embedding 余弦一致性，低于阈值【待确认】标 `derived_untrusted` + `index_state=pending` + 告警；⑥ 全部派生数据同样注入 `household_id` 分区键 |
| 5 | `index-service` 主流程 | 读 L0 → 派生图 → 调 VLM/Embedding/OCR → 写库 | **跳过 VLM/Embedding/OCR 调用**，改「校验+归一化+直接写库」 | `index-worker` 按 `ingest_mode` 分支：server_derived 走模型管线 / client_derived 走 `validate_derived` 管线；共用下游写库与版本矩阵；`model_version` 记录来源=client |
| 6 | `model-gateway` | 索引期承担 VLM/Embedding/OCR（成本大头） | **索引期零调用**；仅对话查询侧保留 query embedding / LLM 改写 / ASR / TTS | 计量维度变化；索引路径不启用主备切换；成本模型从「C_index 含 VLM」变为「服务端推理≈0」 |
| 7 | **再索引 / 换模型能力回退（重要）** | 换 embedding 模型可用云端 L0 **全量重算**（双写灰度） | 云端无 L0 → **无法服务端重算** | 新增 `POST /v1/assets/{id}:rederive-request` 下发「请重新派生」指令（push/手机端）；`embedding_version` 升级流程新增 `pending_client_rederive` 状态与进度可见；评测集回归门禁不变 |
| 8 | **导出 / 复核能力** | 用户可从云端导出 L0 原图 | 云端无 L0，导出只能给 L1/L2 或向手机端索取 | `POST /v1/assets:export` 按 mode 返回可导出层清单 + 明确提示 |
| 9 | **删除级联 / 可验证清除** | 云端删 L0/L1/L2 + 派生物 | 云端删 L1/L2 + 派生物；**L0 在端/手机，须下发 `purge` 并收回执** | 删除流水线新增「端侧 L0 清除」步骤 + `device/phone purge ack`；可验证清除凭证新增该回执，未收到则凭证标 `incomplete`（H6 不得放行过户） |
| 10 | **去重作用域** | `content_hash` 基于 L0 | 无 L0，hash 由手机侧声明 | 强制 `content_hash` 仍带 `household_id` 去重（防跨户碰撞）；对客户端声明 hash 与 L1/L2 交叉校验 |
| 11 | 合规 / 审计 / PIA | PIA 记录 L0 上云 | PIA 记录「仅派生物上云」 | `consent-service` 的 `consent_scope`/PIA 记录字段按 mode 分列；第三方 DPA 范围变化 |
| 12 | 配额 / 成本计量（K7） | 存储含 L0、推理含 VLM | 存储无 L0、服务端推理≈0，但**上行改传向量/文本 + 手机侧算力/API 成本转移** | 计量项按 mode 调整；**K7 口径注明成本结构转移，不宣称总成本下降**（仅结构变化） |

### 8.3 切换边界结论

- **变的**：上传 layer 集合、`confirm` 请求体、新增派生物可信校验、索引 worker 分支、再索引协同流程、端侧 L0 清除回执、导出/成本/审计口径——共 12 处，均在 `photo`/`index-worker`/`consent`/`quota` 内。
- **不变的**：`dialog/query`、`WS voice/stream`、`SearchResult`、混合检索、分级降级、设备展示、鉴权与 `household_id` 注入、幂等体系——下游零改动，保证替代分支切换**不影响 U-01 双入口与 U-06 串户=0**。

---

## 9. 共同问题集中回应（phase2-输入包 §5）

| # | 问题 | 本方案回应 | 落地点 |
|---|---|---|---|
| 1 | **U-01 双入口共享同一检索链路，不得两套行为不一致** | WS 只产 `asr_text` 不产结果；**检索唯一收敛到 `POST /v1/dialog/query`**；语音/文字/③手机语音/ASR 编辑重提全部归一为同一内部 `ConversationTurn`、走同一检索内核、返回**同一 `SearchResult` 结构**（含同一 `engine` 降级标记与 `trace`）；差异仅允许 `input_modality` 回显与 `trace.asr_version`。给 Phase 3 逐字段一致性断言 | §2.5、§2.4.1、§2.4.2、§10 |
| 2 | **U-06 串户 = 0**（伪造 `household_id` / 预签名复用 / 向量 post-filter 漏过） | 网关派生+剥离归属字段并审计（伪造无效、不成为 oracle）；预签名单路径/单 method/短期/`asset_id` 绑定、bucket 私有读（复用/猜 key 无效）；`household_id` 作为**索引分区键 pre-filter 进入 ANN 遍历本身** + 应用层白名单双保险（post-filter 漏过被兜住）；去重/缓存/会话/日志全按 `household_id` 分区；删除 tombstone 即时生效 + 可验证清除 | §3.2、§3.5、§2.4.3、§4.3、§10 |
| 3 | **C-02 替代分支可切换** | `ingest_mode` 单枚举 + 共用 asset/索引/检索骨架；给出 **12 项具体服务端改动清单**（含派生物可信校验、再索引协同、端侧 L0 清除回执），明确「变的/不变的」边界 | §8 |
| 4 | **P0 硬件待核实项依赖 / 冻结什么暂缓什么** | 后端接口/租户/幂等/契约可先行冻结；L1 像素尺寸、VAD/超时/重试/熔断阈值、SLA、L0 是否上云必须暂缓待真机/法务/商业模式 | §7.2 |
| 5 | **留给 Phase 3 的可执行验收点** | 见 §10（契约联调、U-01 一致性、A-09 三级、U-06 红队、幂等、降级、删除/过户、索引、model-gateway、可观测、阈值标定） | §10 |

---

## 10. 留给 Phase 3（部署与测试）的可执行验收点

> 给「可执行验收点」而非测试用例设计；全部可由 QA 直接编排。凡数值均为【待确认】/【需真机标定】，A-07 禁止用估算当 SLA。

| # | 验收点 | 断言 |
|---|---|---|
| V1 | 契约联调 | OpenAPI 3.1 + 统一响应/错误码逐条 consumer-driven contract 校验（必填/类型/错误码/幂等键/超时/限流）；**任何请求体出现 `household_id` 即判定失败** |
| V2 | **U-01 一致性** | 同一语义 query 分别走 `text`/`voice` ①②③ 入口，`SearchResult` 除 `input_modality` 回显与 `trace.asr_version` 外逐字段一致；降级时两入口 `engine` 一致 |
| V3 | **A-09 三级兼容** | `compat_level=1/2/3` 分别建链，②③能产出 `asr_final` 并经 `dialog/query` 完成检索；非 16k/mono 的 `start` 帧被 `422` 拒绝；断连续传（`session_id`+`last_seq`）不重头；ASR 未确认不展示照片 |
| V4 | **U-06 串户红队（A9）** | 伪造 `household_id`/篡改 payload/caption 埋注入/复用他人预签名/猜 object key/构造跨户近邻向量探测 post-filter → 断言**跨户召回=0**、统一无信息泄露响应、`access_denied` 审计与告警齐全、索引层 pre-filter 生效 |
| V5 | 预签名与下载 | 单路径/单 method/短期过期/复用被拒；`If-Match` 412 防混合版本；`Range` 206 / 416；`ETag` 一致性 |
| V6 | 幂等 | 重复 confirm（`asset_id`+`checksum`）、`Idempotency-Key` 同参/异参、`command_id` 乱序/重放/过期、`request_id` 重放、旧 `generation` 令牌 → 无重复资产/无重复指令/旧代拒绝 |
| V7 | **分级降级（A11）** | 故障注入（LLM 超时、向量库不可用、主备模型全挂、断网、预算熔断）→ 每级 `engine` 正确、`uncertainty_note` 非空、降级结果**不标正常**、**本地轮播不中断 100%**、503 返回合法 `SearchResult` |
| V8 | 删除/撤回（US-13） | 撤回后**即时 tombstone**（检索立即不命中）+ 级联 12 步 + 可验证清除凭证 + C-02 分支端侧 L0 回执 + 未完成禁止过户 |
| V9 | 过户（US-11/H6） | release→旧令牌立即失效→`generation`+1→secure-reset 回执→新 claim；离线设备重连补执行；**未回执不得绑定新身份** |
| V10 | 索引管线 | confirm→sha256 去重→caption/embedding/OCR→写库 `model_version`；死信可重放；`index_state=pending` 不参与召回；换模型双写灰度回放；`content_hash` 命中零重算 |
| V11 | `model-gateway` | 连接/首 token/总超时；**仅幂等读重试**、生成类不重放；主备切换；统一错误码（不透传厂商堆栈）；配额/预算熔断 + 计量对账（K7） |
| V12 | 可观测 | K4 分段埋点齐全、端云统一时间戳、日志不含图像/音频原文/长期 URL、安全审计流与质量流隔离、跨户=0 告警联动 |
| V13 | 阈值标定（依赖 P0 真机） | 所有【建议阈值·需压测标定】项在 S31 真机压测后回填并回归；**禁止使用架构侧估算/第三方数字作 SLA**（A-07/U-07） |
| V14 | C-02 分支可切换演练 | 以 `ingest_mode` 切换两分支各跑一遍 V1/V2/V4/V8，断言下游 `dialog`/展示/串户行为不变；派生物投毒样本被 `validate_derived` 拦截 |

---

## 11. 被否决的服务端备选方案及理由（≥1，给 4 + 1 反面说明）

| 备选方案 | 内容 | 否决理由 | 保留的合理部分 |
|---|---|---|---|
| **全 Serverless（FaaS 承载全部后端）** | 所有接口用云函数按需拉起 | ① `WS /v1/voice/stream` 与 MQTT 长连接在 FaaS 不经济且需额外网关，冷启动直接恶化语音首包/对话延迟（架构 §4 已否决）；② `TenantContext` + Repository 拦截器这类**进程内 fail-closed** 机制在函数间难统一，串户=0 的确定性保障被削弱；③ `index-worker` 长时间跑 VLM 批处理受函数超时上限约束 | OTA 灰度定时任务、计量对账等无状态短任务可用函数 |
| **gRPC 全量统一（含设备侧）** | 端云全部走 gRPC/HTTP2+Protobuf | ① ESP32-S31 需额外协议栈与 Protobuf 解析开销，16MB PSRAM 紧张（架构 §4）；② 对象存储预签名 PUT/GET + `Range`/`If-Match`/`206`/`412` 是 HTTP 语义，gRPC 无法复用成熟断点续传；③ 微信小程序不支持原生 gRPC | 云内 `dialog → index-query` 可用内网 gRPC；**对外契约一律 REST/OpenAPI 3.1** |
| **请求内同步跑推理**（confirm/query 里直接调 VLM/Embedding） | 去掉队列，上传即索引、查询即推理 | ① 对话链路被推理阻塞，模型超时即整单失败（架构 §4 已否决）；② 批量上传数百张拖垮在线检索延迟（I9）；③ 无法做 `content_hash` 去重、双写灰度、断点重放、死信；④ 违反「重任务与交互 API 解耦」 | query 侧 `query_embedding` 是短同步调用可放在线，但必须带超时降级 |
| **GraphQL 全量统一** | 单一 GraphQL 端点替代 REST | ① MCU 解析与缓存不友好（架构 §4）；② 预签名/`Range`/幂等头/HTTP 错误码语义被掩盖；③ 越权防护需字段级鉴权，跨户=0 的 fail-closed 拦截器更难统一；④ OpenAPI 契约可测性下降，Phase 3 契约联调成本上升 | 手机端内部聚合查询可评估 BFF 层，但对外契约不变 |
| **（反面，根本不列为备选）客户端传 `household_id`、服务端只校验不派生** | 省去 token→绑定→派生链路 | 直接违反 U-04/A-08；A9 红队用例即伪造该字段；会引入「校验可被绕过」的静默越权面 | 无 |

---

## 12. 交付边界、前提与跨分册引用

- **不写 DDL 细节**：`asset`/索引/版本矩阵/tombstone/删除回执/RLS 等表结构与向量存储由 `data-engineer` 数据模型分册定义；本方案只消费其 **Repository 契约（`scoped(ctx)` fail-closed）** 与「按 `household_id` 分区」约束。若数据模型分册的分区键或版本列名不同，以 A-08 统一为 `household_id` 为准，请主理人汇合时裁决。
- **不写小程序页面 / 固件 LVGL 代码 / 部署脚本**；与 `frontend-engineer` 的接口交界为：ticket/confirm/`derived[]`（C-02）、`SearchResult` 四态渲染、ASR 回显可编辑、`consent` UI；与固件侧交界为：16k/mono 契约、`compat_level`、`Range`/`If-Match`/`ack`、`command_id`/`generation`、tombstone `purge`。所有跨成员信息流经主理人。
- **人力/工期/成本前提**：1 固件 + 1 后端 + 1 手机端 + 兼职 QA/运维；排期与成本一律【假设·需排期/需运营基线】，不在本产出给确定值。
- **引用纪律**：外部资料沿用架构分册 §0 已查证来源（S5/S7/S8/S18/S19/S20 等，引用日期 2026-11-14）与智能体分册 §0（S1~S9，同日期）；仅借鉴通用工程模式，未引入新外部来源、未复制代码/文案/专有内容、未把第三方性能数字转写为本方案指标。
- **自成体系声明**：本产出覆盖服务边界、18 条接口落地契约、鉴权与租户注入、幂等、异步管线与韧性、外部依赖治理、分级降级、删除/过户流水线、C-02 替代分支、可观测、共同问题回应、被否决方案、Phase 3 验收点，可原文转交 Phase 3。

（Phase 2 后端服务工程师独立交付完）
