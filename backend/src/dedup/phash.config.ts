/**
 * phash.config.ts — 感知哈希阈值标定位（T05 用评测集标定后写回）
 *
 * 64bit dHash：手机端对归一后的 L0 计算，写成 16 位 hex 存 assets.perceptual_hash。
 *
 * ⚠️ 标定状态：未标定。DEFAULT_THRESHOLD = 8 只是**便于骨架联调的保守初值**
 * （阈值越小越不容易把不同裁剪/连拍误判为重复，代价是漏报），不是评测结论。
 * T05 由 QA 用真实家庭照片评测集统计「不同裁剪 / 连拍 / 相似场景」与「近似重复」
 * 的汉明距离分布后冻结数值，写回 HAMMING_THRESHOLD 并补齐下方标定来源与日期。
 * G07 门禁会核对这里的来源注释与日期；未写回不得合入。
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
  source: '待 T05 用真实家庭照片评测集标定后写回（G07 核对标定来源注释与日期）',
  calibrated_at: null as string | null
})
