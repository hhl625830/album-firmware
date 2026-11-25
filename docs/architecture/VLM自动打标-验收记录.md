# VLM 自动打标 —— 独立验收记录（T05）

> 版本 v1.0 · 验收人：严过关（QA） · 中文
> 依据：`docs/prd/VLM自动打标-PRD.md` v1.0、`docs/architecture/VLM自动打标-系统设计与任务分解.md` v1.0（Part B / T05）
> 受验 commit：album_firmware `48de7f00dc81009595ae8f1c585715467b41658f`；PapillonLumi `593f441b46d4e0773d96dd07e455be3c0b4f230e`
> 本文只记录**结果、数字与证据**，不含实现描述。

---

## 一、总结判定

| 项 | 结论 |
|---|---|
| **总判定** | **PASS** |
| 阻断项（Blocker） | **0** |
| WARN 项 | **3**（均为已知边界/环境告警，非本改动引入，详见 §七） |
| 智能路由判定 | **NoOne**（未发现源码 Bug；本轮发现的 9 处失败全部为 QA 测试代码自身缺陷，已由 QA 自行修复并回归） |
| 验收轮次 | 第 1 轮发现问题 → 自修测试 → 第 2 轮全量回归通过（未超 2 轮上限） |

证据可复现命令见 §八；本轮新增的独立验收测试文件见 §九。

---

## 二、验证 1：全量门禁（PRD §五.1）

所有命令由 QA 本人执行，数字取自实际 stdout，未采信工程师自报。

| 门禁 | 命令 | 结果 |
|---|---|---|
| 后端编译 | `npm run build` | PASS，0 error |
| 后端类型检查 | `npm run typecheck` | PASS，0 error |
| 后端全套 `npm test` | `node test/*.mjs` + `eval_voice` | **308 pass / 0 fail** |
| ai-service 单测 | `.venv/bin/python -m pytest` | **117 passed / 0 failed**（含 QA 新增 8 条） |
| 固件 host 单测 | `firmware/test/host/./run.sh` | **1839 pass / 0 fail**（22 个测试二进制，ASan/UBSan 开启） |

`npm test` 分项通过数：

| 测试文件 | pass | fail |
|---|---|---|
| `test/e2e.mjs` | 189 | 0 |
| `test/maintenance.mjs` | 13 | 0 |
| `test/search-lexical.mjs` | 27 | 0 |
| `test/search-service.mjs` | 15 | 0 |
| `test/search-e2e.mjs` | 16 | 0 |
| `test/labels.mjs` | 21 | 0 |
| `test/labels-e2e.mjs` | 19 | 0 |
| `test/label-worker.mjs` | 8 | 0 |
| **合计** | **308** | **0** |

**结论：全量门禁全绿。**

---

## 三、验证 2：real / mock 两档回写分支（工程师自认盲区）

独立测试：`backend/test/qa-accept-writeback.mjs`，以 `INDEX_MODE` 外层环境变量驱动同一 harness，逐字段读 `asset_index` / `assets`。

### 3.1 real 档（4/4 PASS）

| 断言 | 结果 |
|---|---|
| VLM 回写成功后 `embedding=NULL`、`index_status='queued'`、`index_version`/`model` 逐字段不变 | PASS |
| 守卫①：`label_source='user'` 锁定时文本、`embedding`、`index_status` 全部不变（job 记 `user_label`） | PASS |
| 守卫②：`index_status='processing'`（非 ready/failed）时 REQUEUE 不改写，文本与清向量仍生效 | PASS |
| 编译产物中两句 real SQL 的守卫条件逐字存在 | PASS |

### 3.2 mock 档（2/2 PASS）

| 断言 | 结果 |
|---|---|
| 回写后 `embedding` / `index_status` / `index_version` / `model` 逐字段不变（前置断言 `embedding` 非空） | PASS |
| worker 仅在 `index_mode === 'real'` 时执行附加 SQL（且本档 VLM 确实被调过，证明回写路径真走到） | PASS |

**结论：设计 §0.3 的「mock 严格不变 / real 复用既有失效语义」两档均成立，守卫有效。**

---

## 四、验证 3：真并发竞态（工程师自认盲区）

独立测试：`backend/test/qa-accept-http.mjs`，**真起 backend 子进程**（`LABEL_ENABLED=true`、`LABEL_SCAN_MS=40`、`INDEX_MODE=mock`），挂 QA 可控的 `/caption` 桩（VLM 响应延时 260ms，专门制造 worker 在途窗口）。

- 场景：每轮先 `confirm` **不带描述**（只入队）→ 轮询确认 worker **已真正发出** `/caption` 调用 → 在 VLM 响应返回前并发 `confirm` **带手填 caption/tags** → 等任务 `succeeded` → 收尾后从同一份文件型 pglite 逐字段读库。
- **实际触发重叠 6/6 轮**（手填 confirm 完成时刻 < VLM 桩响应完成时刻），不是顺序路径。

| 断言 | 结果 |
|---|---|
| 6/6 轮首次 confirm 与并发手填 confirm 均成功 | PASS |
| 6/6 轮 worker 确实发出 VLM 调用 | PASS |
| 6/6 轮任务最终 `succeeded` | PASS |
| 6/6 轮最终 `search_text` 逐字等于手填内容（含 tags 拼接），`label_source='user'`、`source='pipeline'` | PASS |
| 6/6 轮 VLM 文本（`QA天穹极光瀑布`）从未进入 `search_text` | PASS |

**结论：两道保证（同事务入队 + 回写 CASE 守卫）在真实重叠窗口下有效，用户手填 100% 胜出。**

---

## 五、验证 4：HTTP 层跨户 + 去标识化闭环（工程师自认盲区）

同一独立测试，全部交互走 HTTP。

### 5.1 跨户与注入（6/6 PASS）

| 断言 | 结果 |
|---|---|
| `confirm` body 注入 `household_id` → 400 `HOUSEHOLD_ID_FORBIDDEN` | PASS |
| `dialog/query` body 注入 `household_id` → 400 `HOUSEHOLD_ID_FORBIDDEN` | PASS |
| 两个不同 code 落在不同 household | PASS |
| B 户用 A 户手填独有词检索，A 户资产命中 = **0** | PASS |
| B 户不能 confirm A 户资产（非 200） | PASS |
| B 户查 A 户任务状态 → 404 `LABEL_JOB_NOT_FOUND` | PASS |

### 5.2 去标识化闭环（4/4 PASS，6 次真实出网调用）

| 断言 | 结果 |
|---|---|
| `/caption` 请求体 keys 恰为 `household_id,image_b64,request_id` | 6/6 PASS |
| `sha256(base64 解码 image_b64)` == 该轮 L0 对象 sha256 | 6/6 PASS |
| 出网体 == L1/L2 字节的次数 | 0（PASS） |
| 请求体无 `layers`/`L1`/`L2`/原图路径键 | PASS |

### 5.3 openai_compat 真响应解析与户号隔离（ai-service，8/8 PASS）

独立测试：`ai-service/tests/test_qa_accept_caption.py`

| 断言 | 结果 |
|---|---|
| 纯 JSON 响应 `{"caption":...,"tags":[...]}` 正确解析（空项清洗、顺序保留） | PASS |
| `caption:` / `tags:` 逐行文本响应正确解析（含中英文冒号、`[,，、\s]` 分隔） | PASS |
| 无前缀首行兜底当 caption；空文本抛 `server` 类错误 | PASS |
| tags 上限 12；端到端 `CaptionService` 去重生效 | PASS |
| 发给供应商的 payload **无 `household_id` 键、无户号值**；图片为 data URI 且解码后字节 == 原始 L0 | PASS |
| `VlmGateway.describe` 调用 provider 时不传户号；网关无 `metering` 属性 | PASS |

**结论：跨户命中 0、出网仅 L0、户号不下发模型，两种模型响应格式均可正确解析。**

---

## 六、验证 5：安全红线（阻断式，逐条有证据）

| 红线 | 证据 | 结果 |
|---|---|---|
| P0-4 日志无 caption/tag 明文、无 `image_b64`、无图片 hash 全文、无异常正文 | 真起 backend 全量 stdout/stderr 扫描：4 类敏感串均 0 次命中；`label_fail` 日志 19 条仅含枚举码 | PASS |
| 标签日志不打 household_id | `label_*` 行扫描户号 UUID 命中 0 | PASS |
| P0-5 注入 VLM 5xx/超时时 confirm 成功率 | 5 次 5xx + 3 次超时注入，8/8 confirm 返回 2xx 且 `upload_status=verified`，**成功率 100%** | PASS |
| 故障可观测 | 8/8 故障任务带枚举错误码 `UPSTREAM_ERROR`/`UPSTREAM_TIMEOUT`；达熔断阈值（5）后本地快速失败，属设计预期 | PASS |
| eval_voice 不退化 | `recall@9=1.000 ≥ 0.9`，`FPR=0.000 ≤ 0.34`，与基线持平 | PASS |
| PapillonLumi 两硬件文件既有改动未被触碰 | commit `593f441` 的 `--name-status` 仅 `uploader.js`；`.opj`/`.dra` 文件在本次提交中出现数 **0**；其 mtime（2026-11-20 / 2026-11-05）均早于提交时间（2026-11-25 09:49:40） | PASS |

**结论：安全红线 6 条全部通过，0 阻断。**

---

## 七、WARN 项（非阻断，不判失败）

1. **单实例假设**：worker 为进程内 `setInterval` + `running` 重入保护，未做多副本 `SKIP LOCKED` 验证。设计 §5.2 已将其登记为 P1；本验收按单实例口径执行。
2. **`eval_voice` 已知词表缺口**：`过年`/`三亚`/`宝宝`/`周岁` 四类仍不命中，设计明确「不参与门禁，属后续热词/语义标签需求」，本次无回归。
3. **pytest 环境告警**：`StarletteDeprecationWarning`（httpx 与 `starlette.testclient` 配合），为既有依赖告警，与本次改动无关；117 passed / 0 failed。

---

## 八、验收轮次与测试代码自修记录

- **第 1 轮**：全量门禁一次通过；4 类独立验收测试共出现 9 处失败。逐条归因后确认**全部是 QA 测试代码自身缺陷**，无一处指向源码：
  - 正则期望编译产物用双引号、实际 TS 输出单引号（1 处）；
  - 预签名 PUT 未使用票据签发的 Content-Type（1 处）；
  - confirm 返回 201 而断言写死 200（多轮累计）；
  - 重叠检测在桩写入 `finishedAt` 之前读取（多轮累计）；
  - C4 正则在随机 base64 中误匹配子串 `L1`（1 处）；
  - 故障注入的 confirm 误带 caption，导致标签被正确锁定、worker 跳过 VLM（多轮累计）；
  - 断言精确等于手填文本，忽略 `buildSearchText` 合法追加 tags（多轮累计）；
  - 两处断言依赖全局 fail 计数，形成自证失败；
  - 一处等待变量 `sawFailures` 被误删且因 `&&` 短路未暴露（多次时序误判）。
  - ai-service：误以为解析层负责去重（实为服务层职责）、误以为-markdown 文本不可解析（设计为无前缀首行兜底）（2 处）。
  - **全部由 QA 自行修复，未修改任何实现源码。**
- **第 2 轮**：全量回归，结果见 §二 ~ §六，全绿。
- **源码 Bug：0**；**测试代码 Bug：9 类，已全部自修并回归通过**。

---

## 九、证据与可复现命令

```bash
# 全量门禁
cd backend && npm run build && npm run typecheck && npm test
cd ai-service && .venv/bin/python -m pytest
cd firmware/test/host && ./run.sh

# QA 独立验收（本次新增）
cd backend
INDEX_MODE=real node --test test/qa-accept-writeback.mjs   # 4/4 PASS
INDEX_MODE=mock node --test test/qa-accept-writeback.mjs   # 2/2 PASS
node test/qa-accept-http.mjs                               # 54/54 PASS
cd ../ai-service && .venv/bin/python -m pytest tests/test_qa_accept_caption.py  # 8/8 PASS

# 硬件文件未触碰证据
cd ../../PapillonLumi
git show --name-status --format="" 593f441b46d4e0773d96dd07e455be3c0b4f230e
git show -s --format=%cI 593f441b46d4e0773d96dd07e455be3c0b4f230e
```

QA 新增测试文件（仅测试，未改实现）：

- `backend/test/qa-accept-writeback.mjs`
- `backend/test/qa-accept-http.mjs`
- `ai-service/tests/test_qa_accept_caption.py`

日志留存：`/tmp/qa_npm_test.log`、`/tmp/qa_pytest.log`、`/tmp/qa_firmware.log`、`/tmp/qa_writeback_real.log`、`/tmp/qa_writeback_mock.log`、`/tmp/qa_http_final.log`。

---

## 十、验收结论

PRD §五 五条验收口径逐条有证据且全部通过；五项必做验证（全量门禁、real/mock 分支、真并发竞态、HTTP 跨户+去标识化、安全红线）**全部 PASS**。判定 **PASS / 阻断 0 / WARN 3**，路由 **NoOne**，可交付。
