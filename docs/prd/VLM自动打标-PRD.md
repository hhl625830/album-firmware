# VLM 自动打标 —— 简单 PRD

> 版本 v1.0 · 作者：许清楚（产品经理） · 中文
> 上游口径：`docs/prd/语义检索-PRD.md`（`search_text` 是检索文本源）、`backend/src/search/label-text.ts`（唯一装配点）、`PapillonLumi/.../uploader.js`（小程序真源）。
> 本文只描述本次新增，不重复既有产品 PRD；不含竞品/市场分析。

---

## 一、产品目标

本次要把「对话找照片」从「链路通但找不准」补成「真能按内容找到」：**① 给每张真实照片异步生成 caption/tags 文本标签**，让 `asset_index.search_text` 不再只靠哈希兜底（后端目前零 VLM 能力、小程序 `confirm()` 从不带标签，是本次要补的核心缺口）；**② 确立「用户手填描述优先于机器标签」的覆盖语义**，人写的说了算；**③ 全程安全可控**——不上传原图、不串户、不打日志内容、不阻塞上传主链路。三个目标正交：打标解决「有没有标签」，覆盖解决「听谁的」，约束解决「安不安全」。方案已拍板为**后端异步 VLM 自动打标 + 小程序描述可覆盖**，端侧不做推理，默认 mock 可离线跑，真供应商靠配置切换。

---

## 二、用户故事

| # | 故事 |
|---|---|
| US1 | 作为刚传完照片的用户，我希望系统自动给照片生成描述和标签，以便我直接说「找海边的照片」就能找到，而不用逐张手动标注。 |
| US2 | 作为注重表达的用户，我希望自己写的描述最终说了算，以便机器自动打的标签不会覆盖我写的「孩子的周岁宴」。 |
| US3 | 作为家里独立相册的成员，我希望打标与检索严格按家庭隔离，以便我绝不会看到别人家的照片或标签。 |
| US4 | 作为弱网或供应商故障时的用户，我希望打标慢一点、失败一次都不影响我把照片传完，以便增强能力不拖垮上传主链路。 |
| US5 | 作为运维，我希望打标失败可查询、可重试，且日志里看不到家庭的私事内容，以便排障时不泄露隐私。 |

---

## 三、需求池

### P0（本次交付，必须全绿）

| 编号 | 需求 | 验收口径 |
|---|---|---|
| P0-1 | 后端新增异步 VLM 打标能力，默认 `mock` 可离线跑，`real` 经配置切供应商，业务代码不改 | mock 模式零出网、同一 L0 副本产出确定性 caption/tags；仅改环境变量即可切真 provider；provider 拼错启动即失败，不静默跑桩 |
| P0-2 | 不上传原图：打标输入只能是已剥 GPS/EXIF 的 **L0 去标识化副本，长边 ≤1024** | 出网请求体的二进制 hash 与 L0 副本一致、与原图不同；代码审查确认无任何原图出网路径 |
| P0-3 | 跨户串户为 0：`household_id` 服务端派生，打标任务与回写均绑定 household_id | 红队注入跨户 `asset_id` / 伪造 `household_id` / 标签内容夹带归属键，跨户命中 = 0；回写 SQL 恒带 `household_id` 条件 |
| P0-4 | 标签内容不进日志，只记长度与条数 | 全量日志扫描无 caption/tags 明文；打标相关日志仅有 `caption_len`、`tags_count` 等计数/长度字段 |
| P0-5 | 异步失败不阻塞 confirm/上传，且失败可重试、可观测 | 注入 VLM 超时/5xx 时 confirm 仍成功返回、上传链路不受影响；失败资产状态 `failed` 可查询并能重跑成功（复用 `label_assets.mjs` real 模式清 embedding + requeue 语义） |
| P0-6 | 用户手填描述优先于 VLM 自动标签（覆盖语义） | 同一资产先手填、后打标，`search_text` 仍保留手填语义；仅「用户未填」时 VLM 结果才写入 |
| P0-7 | 小程序 `confirm()` 支持可选 `caption`/`tags`（改 `uploader.js` 真源），缺省行为不变 | 不带描述时提交体与现网逐字段一致（向后兼容）；带描述时经既有 `label-text.ts` 校验（caption 200 / 单 tag 32 / tags 12 / text 512 码点，类型错 400）正确写入 `search_text`，`source='pipeline'` |
| P0-8 | 打标只写 `search_text`，不动 embedding / `index_status` | 打标前后 `embedding`、`index_status` 逐字段不变；与 `label-text.ts`「只落 `search_text`」口径一致 |

### P1（紧随其后，本期可不做）

| 编号 | 需求 | 说明 |
|---|---|---|
| P1-1 | 打标任务状态与重试次数落库，供运维查询 | 本期仅满足 P0-5 的可观测最小集，完整状态看板另行排期 |
| P1-2 | 用户对已上传照片补/改描述的编辑入口 | 需小程序/相框新增 UI，属跨端改动 |
| P1-3 | 同 `content_sha256` 的打标结果缓存，避免重复调用供应商 | 依赖真模式上线后计量数据 |
| P1-4 | caption/tags 质量评测集与阈值冻结 | 先跑通 P0，再冻结相关性阈值 |

### P2（本期不做，仅登记）

| 编号 | 需求 | 触发条件 |
|---|---|---|
| P2-1 | 多语言 caption | 出现非中文高频检索需求时再开 |
| P2-2 | OCR 文本精确召回 | 评测显示「照片里的字」为高频 query 时再开 |

---

## 四、关键流程

```mermaid
sequenceDiagram
    autonumber
    participant MP as 小程序 uploader
    participant BE as 后端 confirm
    participant Q as 异步打标队列/Worker
    participant VLM as VLM Provider (mock|real)
    participant DB as 资产库 / asset_index
    participant SR as 检索 run()

    MP->>BE: confirm(upload_id, etags, [可选 caption/tags 用户手填])
    BE->>DB: 写 search_text (source=pipeline, index_version=v1；仅在有有效标签时)
    Note over BE,DB: 不动 embedding / index_status
    BE->>Q: enqueue(asset_id, household_id[服务端派生], L0副本引用)
    BE-->>MP: 返回 confirm 结果（不等打标，主链路不阻塞）

    Q->>VLM: 送 L0 去标识化副本 (已剥 GPS/EXIF, 长边≤1024)
    alt VLM 成功产出 caption/tags
        VLM-->>Q: caption + tags
        alt 用户已手填描述（覆盖分支）
            Q->>DB: 不回写，保留用户描述语义 (source=pipeline)
            Note over Q,DB: 用户描述优先，机器标签不覆盖
        else 用户未手填
            Q->>DB: 回写 search_text (source=vlm, 绑定 household_id)
        end
    else VLM 超时 / 5xx / 失败
        VLM-->>Q: 失败
        Q->>Q: 状态=failed，可重试；日志仅记 caption_len / tags_count（不记内容）
    end

    MP->>SR: query 文本 / 相框语音(query)
    SR->>DB: 按 search_text 命中 (household_id 隔离, deleted_at IS NULL)
    DB-->>SR: 命中资产（本户）
    SR-->>MP: 照片结果
```

> 说明：mock/lexical 检索读 `search_text`；real 模式的 embedding 召回仍由既有 `indexer` 照常处理，本次不改。图中「回写」指文本字段，绝不动 embedding/`index_status`。

---

## 五、验收口径

1. **门禁全绿**：现有 CI 门禁（`build` / `lint` / `typecheck` / 单测 / mock 回归脚本）全部通过；`label-text.ts` 既有单测零回归；小程序 `uploader.js` 不带描述时的请求体与现网逐字段一致。
2. **语音评测不退化**：`eval_voice` 的 `recall@9 ≥ 0.9`、`FPR ≤ 0.34`，与基线相比不下降（本需求不碰语音链路，`VOICE_ENABLED=0` 保持默认）。
3. **空 caption 与真 caption 两条路径都覆盖**：
   - 空路径：用户未填且 VLM 产出为空 → `buildSearchText` 返回 `null`，**不写** `asset_index`，既有兜底行为逐字节不变；
   - 真路径：有 caption/tags → 正确写入 `search_text`，`source` 标注正确，检索可按词命中。
4. **安全红线（阻断式，任一不过即判失败）**：跨户命中 = 0（P0-3）；出网图像仅为 L0 去标识化副本且长边 ≤1024（P0-2）；日志无任何 caption/tags 明文（P0-4）；注入 VLM 故障时 confirm 成功率 = 100%（P0-5）；用户手填后打标不覆盖其语义（P0-6）。
5. **可重试可观测**：人为制造一次失败后，失败状态可查询，重跑后资产恢复为可用；失败/重试在日志与状态中有记录（仅计数，无内容）。

---

## 六、明确不做（边界）

- **不做端侧推理**：端侧（固件/设备）不承担任何 VLM 打标，仅云端异步处理。
- **不碰语音链路**：`VOICE_ENABLED=0` 保持默认（内部 RAM 缺 32KB），本需求不修改任何语音相关代码或配置。
- **不上传原图给外部服务**：只送 L0 去标识化副本；不新增数据集外传通道。
- **不改存储架构**：不新增大数据组件；不动三层存储契约、`embedding`、`index_status`、命令/轮询链路（照旧）。
- **不做人脸相关**：不做人脸识别 / 人脸聚类 / 按人找照片（合规与定位未授权）。
- **不改固件载荷与两入口契约**：`app_search_parse()` 定长载荷、`search_text` 之外的返回字段形状均不动。
- **工程师不得触碰 `PapillonLumi` 工作区两个硬件文件的既有改动**（`.opj` / `.dra`）：本次改动仅限后端打标模块与小程序 `uploader.js` 的描述字段，任何情况下不要修改、覆盖或提交这两个硬件文件的既有变更。
