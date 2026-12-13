# V1.7 发版检查清单

> 每一项**指向 gate 输出行或证据路径**，签字人只需确认、不需判断。
> 数据来源：一次 `bash infra/ci/gate_all.sh` 的 7 行判定表 + 本目录证据文件。
> 当前快照：6/7 PASS（G-1/G-2/G-4/G-5/G-6/G-7），**G-3 FAIL（0/18 真机证据）** → 总判定 FAIL，**对外版不可发**。
> `MINIPROGRAM_ALBUM_DIR`、`COPY_SRC` 均指向 `/Users/huhonglin/Documents/PapillonLumi/wechat_miniprogram/miniprogram/album`。

## 一、门禁勾选（对应 gate_all.sh 的 7 行）

| # | 门禁 | 判定依据（gate 输出行 / 证据路径） | 当前状态 | 签字 | 日期 |
|---|---|---|---|---|---|
| G-1 | 跨户隔离 | `infra/ci/gate_cross_household.sh` 的「G-1 判定」行；红队清单逐条命中 27/27 | PASS | 待 QA | — |
| G-2 | 零回归 | `gate_all.sh` 的 `[G-2]` 行：`backend npm test` + `check_fw_{layering,host,rt}.sh` + 小程序测试（需 `MINIPROGRAM_ALBUM_DIR`） | **PASS**：后端 31 组/1096 断言全过 + 固件 host/layering/rt 全过 + 小程序测试全接入 | 待 QA | — |
| G-3 | 真机协议 | `docs/delivery/qa/v1.7/evidence/S{1..6}-{01,02,03}-*.` 共 18 份；`gate_real_device_evidence.sh` 输出 | **FAIL（0/18）**｜唯一 FAIL，不可勾 | 不可签 | — |
| G-4 | 数值标定 | `infra/ci/gate_calibration.sh` 的三条检查行（分档无入口 / 去重无自动删 / 构图开关不存在） | PASS | 待 PM | — |
| G-5 | 隐私口径 | `backend/test/place-privacy-e2e.mjs` 的 `ALL PASS` 行；`privacy-copy-review.md` 签字页 | PASS（服务端真源 + 客户端文案扫描） | 待 PM | — |
| G-6 | 指标快照 | `docs/delivery/qa/v1.7/metrics-snapshot.md`（五项三态）+ `gate_metrics_snapshot.sh` 判定行 | PASS（五项均「未测」） | 待 PM | — |
| G-7 | 文案一致 | `COPY_SRC=<小程序相册目录> bash infra/ci/gate_copy_consistency.sh` 的判定行 | **PASS**：47 文件扫描 0 命中 | 待 QA | — |

## 二、发版分级（PRD §6.2，不许含糊）

| 版本 | 硬条件 | 当前结论 |
|---|---|---|
| 内部测试版（仅内部 3 台） | G-2 + G-3 过 | **不可发**：G-2 已 PASS，但 G-3 仍 0/18 真机证据（唯一卡点） |
| 对外版 | G-1 ~ G-7 **全绿**（G-6 缺一项也只可发内部版） | **不可发**：G-3 FAIL（0/18），其余 6 项均 PASS |
| 世界一流宣称 | S1–S10 至少 8 条达标，且 **S6/S7/S8 全达标**，PM 逐条签字 | **不可用**：G-3 真机零证据 + 指标全未测（S1–S10 无真人/真机数据支撑），见下表 S6/S7/S8 未签 |

> G-2/G-7 已随小程序目录接入转 PASS（不再是"未执行/SKIP"）；G-5 服务端真源 + 客户端文案扫描均绿。
> 现在**唯一 FAIL 是 G-3**：0/18 真机证据。证据补齐后必须重跑 `gate_all.sh`，不能用旧清单发版。
> 真机采集步骤见 `docs/delivery/qa/v1.7/真机验收操作手册.md`。

## 三、世界一流宣称 S1–S10 签字表

> 判定依据来自 PRD §三的真实状态表；本表**不把代码已实现写成用户已达标**。
> 每条达标都需要证据路径 + PM 签字；缺一条不许用"世界一流"字样。

| # | 用户可感知标准 | 当前 | 证据路径 | 达标 | PM 签字 | 日期 |
|---|---|---|---|---|---|---|
| S1 | 长辈第一次用不用人教 | 未测 | 无真机证据 | 否 | 未签 | — |
| S2 | 传完 3 分钟内上屏 | 未测 | `metrics-snapshot.md` 第 2 行 | 否 | 未签 | — |
| S3 | 找不到时敢说没找到 | 未测 | `eval_search.mjs` exit 2（无标注集） | 否 | 未签 | — |
| S4 | 断网还有照片 | 达标（旧证据） | `evidence/S2-*` 三份（**当前缺失，需重取**） | 待复核 | 未签 | — |
| S5 | 看不到别人家的照片 | 达标 | `gate_cross_household.sh` G-1 行 | 是 | 待 QA | — |
| S6 | 上屏有确定答案，失败说得出原因 | 未测 | `display-result-e2e.mjs` + `evidence/S5-*`（缺） | 否 | 未签 | — |
| S7 | 隐私一眼说清 | 未测 | `privacy-copy-review.md`（未签） | 否 | 未签 | — |
| S8 | 每位家庭成员都能传 | 未测 | `member-e2e.mjs` + `evidence/S6-*`（缺） | 否 | 未签 | — |
| S9 | 照片是主角 | 部分 | 无用户研究 | 否 | 未签 | — |
| S10 | 30 天不管也不坏 | 未测 | `metrics-snapshot.md` 第 4 行 | 否 | 未签 | — |

**结论**：达标 1/10（S5，且需 QA 签字）；S6/S7/S8 全部未签 → 不满足"世界一流"宣称门槛。

## 四、一次重放命令

```bash
cd /Users/huhonglin/Documents/album_firmware
bash infra/ci/gate_all.sh
```

> 需带环境：`MINIPROGRAM_ALBUM_DIR=/Users/huhonglin/Documents/PapillonLumi/wechat_miniprogram/miniprogram/album COPY_SRC=/Users/huhonglin/Documents/PapillonLumi/wechat_miniprogram/miniprogram/album bash infra/ci/gate_all.sh`

输出 7 行判定表 + 每项日志路径；当前预期 **6 PASS / 1 FAIL、exit 1**（唯一 FAIL 是 G-3 真机证据 0/18；G-2/G-7 已 PASS）。G-3 证据补齐后应变为 7/7 PASS、exit 0。
