/**
 * phash.config.ts — 感知哈希阈值标定位（T05 用评测集标定后写回）
 *
 * 64bit dHash：手机端对归一后的 L0 计算，写成 16 位 hex 存 assets.perceptual_hash。
 *
 * ⚠️ 标定状态：**功能已实现，阈值仍未标定**。DEFAULT_THRESHOLD = 8 只是
 * **便于骨架联调的保守初值**（阈值越小越不容易把不同裁剪/连拍误判为重复，
 * 代价是漏报），不是评测结论。T05 的候选组 / 保留建议 / 用户确认删除已落地，
 * 但仓库现有图片均为随机字节测试桩，不能替代真实家庭照片评测集。
 * QA 仍须用真实照片统计「不同裁剪 / 连拍 / 相似场景」与「近似重复」的汉明距离
 * 分布后冻结数值，写回 HAMMING_THRESHOLD 并补齐下方标定来源与日期。
 *
 * 标定工具：backend/scripts/calibrate_phash.mjs
 *   1) export <household_id> 导出本户带 hash 资产 → 人工配对标注 duplicate/distinct；
 *   2) report <pairs.json> 出距离分布 + 保守阈值建议 + 写回片段（不自动改本文件）；
 *   3) --self-test 验证工具算法本身（合成样例，非标定结论）。
 * 工具只给建议、绝不虚构数值；真实数值须由评测集得出后人工写回。
 * **G07 尚未关闭；在标定写回前，本文件不得被表述为“已验收”。**
 */

/** dHash 位数：64bit → 16 位 hex；与小程序侧 / assets.perceptual_hash 的列注释保持一致 */
export const DHASH_BITS = 64

/** 骨架联调用的保守初值；T05 标定后由 HAMMING_THRESHOLD 替代为冻结值 */
export const DEFAULT_THRESHOLD = 8

/**
 * 冻结值写回点：T05 标定完成前等于保守初值；标定时改成评测结论并更新下面的注释。
 * 标定来源：待 T05 填写（真实家庭照片评测集名称 / 样本量）
 * 标定日期：待 T05 填写（YYYY-MM-DD）
 */
export const HAMMING_THRESHOLD = DEFAULT_THRESHOLD

/** 供 A06 接口回显，便于 QA 一眼看出当前跑的是初值还是冻结值 */
export const PHASH_CONFIG = Object.freeze({
  bits: DHASH_BITS,
  threshold: HAMMING_THRESHOLD,
  calibrated: false,
  source: 'T05 功能已实现；待真实家庭照片评测集标定后写回（G07 尚未关闭）',
  calibrated_at: null as string | null
})
