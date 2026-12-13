# V1.7 交付门禁与证据目录

> 本目录是**判定材料**，不是宣传材料。规则来自 PRD §6.2/§6.3/§6.4 与架构 §6。
> 一句话纪律：**无证据 = 未验收**；**SKIP ≠ PASS**；**未测就是未测**。

## 一、真机证据命名规范（G-3）

目录：`docs/delivery/qa/v1.7/evidence/`

```
<S 场景>-<取样序号>-<YYYYMMDDTHHMMSS>Z.<扩展名>
```

- `<S 场景>`：`S1` 冷启动 / `S2` 断网 / `S3` 在线换图 / `S4` 离线补发 / `S5` 失败可见 / `S6` 成员全链路；
- `<取样序号>`：`01`、`02`、`03`（每项必须 3 次取样，全部通过才算过）；
- `<YYYYMMDDTHHMMSS>Z`：**UTC** 时间戳，精确到秒，例如 `20261213T101500Z`；
- `<扩展名>`：`mp4` / `mov` / `log` / `txt` / `png` / `jpg`（录屏 + 串口日志可各存一份，用同前缀）。

示例：

```
evidence/S1-01-20261213T101500Z.mp4
evidence/S1-01-20261213T101500Z.log
evidence/S5-03-20261213T112200Z.txt
```

`infra/ci/gate_real_device_evidence.sh` 按 6×3=18 个组合逐一检查，**缺一份即 FAIL**。
它还会把证据时间戳与 `backend/src`、`firmware/components` 最近一次修改比较：
证据早于代码改动 → 判 **STALE（过期）**，必须重新取样，不能沿用旧录屏。

**当前状态：0/18。本仓库没有任何真机证据，脚本必然 FAIL（这是 G-3 唯一卡点，也是总门禁 exit 1 的唯一原因）。不许造证据。**
采集步骤见同目录 `真机验收操作手册.md`；采集后跑 `bash infra/ci/gate_real_device_evidence.sh`，18/18 且 0 STALE 才算 G-3 PASS。

## 二、报告与快照

- 检索评测报告：`docs/delivery/qa/v1.7/reports/<YYYYMMDDTHHMM>-qs-<version>-<mode>.json` + 同名 `.md`
  （由 `backend/scripts/eval_search.mjs` 生成，文件带时间戳，永不覆盖）；
- 指标快照：`docs/delivery/qa/v1.7/metrics-snapshot.md`（G-6 校验三态）；
- 隐私文案复核：`docs/delivery/qa/v1.7/privacy-copy-review.md`（PM 逐条签字）；
- 发版清单：`docs/delivery/qa/v1.7/release-checklist.md`（每一项指向 gate 输出行或证据路径）。

## 三、门禁一览

| # | 脚本 | 当前能否通过 |
|---|---|---|
| G-1 | `infra/ci/gate_cross_household.sh` | PASS（Batch A 已交） |
| G-2 | `infra/ci/gate_all.sh` 编排 `npm test` + `check_fw_*.sh` + 小程序测试 | **PASS**：后端 31 组/1096 断言 + 固件 host/layering/rt + 小程序测试全接入（`MINIPROGRAM_ALBUM_DIR`） |
| G-3 | `infra/ci/gate_real_device_evidence.sh` | **FAIL**（0/18，无证据）｜唯一 FAIL |
| G-4 | `infra/ci/gate_calibration.sh` | PASS（未标定能力仍用户不可见） |
| G-5 | `backend/test/place-privacy-e2e.mjs` | PASS（服务端真源 + 客户端文案扫描） |
| G-6 | `infra/ci/gate_metrics_snapshot.sh` | PASS（五项均为「未测」） |
| G-7 | `infra/ci/gate_copy_consistency.sh` | **PASS**：47 文件扫描 0 命中（`COPY_SRC` 已指向小程序相册目录） |

一键汇总（实测 6 PASS / 1 FAIL、exit 1）：
`MINIPROGRAM_ALBUM_DIR=/Users/huhonglin/Documents/PapillonLumi/wechat_miniprogram/miniprogram/album COPY_SRC=/Users/huhonglin/Documents/PapillonLumi/wechat_miniprogram/miniprogram/album bash infra/ci/gate_all.sh`
（7 行判定表；任一 FAIL / 未执行 / SKIP → exit 1；当前唯一 FAIL 为 G-3 真机证据 0/18）。
