/**
 * vocab.ts — 版本化演示词表与归一化常量（纯数据，无 IO / 无时钟）
 *
 * mock 模式的 search_text 来源有两条：
 *   1. 种子脚本注入的评测集 20 张（source='seed'，PRD Q2 已拍板由架构冻结词表）；
 *   2. 未注入资产 → 按 content_sha256 前 8 位取模，从本词表确定性分配（household 无关）。
 * 后者仅用于 demo 与链路验收，**不用于准确率判定**，但必须确定性：同一 sha 永远同一文本，
 * 否则同 query 两次结果不同，P0-3 直接红。
 *
 * 索引千万别重排：既有 e2e 上传的那张 sha 前 8 位 = 2664803a，取模 12 = 6，
 * 第 6 条刻意是「海边」主题，这样「找海边的照片」在没跑种子脚本时也能命中。
 */

/** 查询归一化时剔除的虚词；按字面量顺序逐个从文本中剥离（中文无空格也能去掉） */
export const STOPWORDS: readonly string[] = [
  '找',
  '一下',
  '帮我',
  '的',
  '照片',
  '一张',
  '给我'
]

/** 同义词 → 规范词。两边都做归一：query token 与 search_text 都走这张表。 */
export const SYNONYMS: Readonly<Record<string, string>> = {
  海边: '海边',
  沙滩: '海边',
  海滩: '海边',
  猫: '猫',
  猫咪: '猫',
  小猫: '猫'
}

/** 12 条固定演示词；每条都带若干可命中的主题词，保证常见 query 有非零得分 */
export const DEMO_VOCAB: readonly string[] = [
  '孩子 公园 草地 风筝 亲子 小孩', // 0
  '猫咪 猫 宠物 沙发 小猫', // 1
  '雪山 登山 滑雪 冬天 雪景', // 2
  '生日 蛋糕 蜡烛 聚会 庆祝', // 3
  '城市 夜景 灯光 高楼 街道', // 4
  '狗狗 小狗 宠物 草坪 散步', // 5
  '海边 沙滩 海滩 海浪 度假 落日', // 6 —— 既有 e2e 资产落这里
  '火箭 发射 航天 太空 卫星', // 7
  '花朵 鲜花 花园 春天 花海', // 8
  '咖啡 下午茶 甜点 杯子 饮品', // 9
  '汽车 自驾 公路 旅行 车辆', // 10
  '夕阳 日落 晚霞 黄昏 海边' // 11
]

/**
 * 按 content_sha256 前 8 位 hex 取模分配演示文本。
 * 非 hex 输入给确定性兜底（取第 0 条），不抛错 —— 兜底路径不该让检索整体 500。
 */
export function demoTextFor(sha256: string | null | undefined): string {
  const head = String(sha256 || '').slice(0, 8)
  if (!/^[0-9a-fA-F]{1,8}$/.test(head)) return DEMO_VOCAB[0]
  const idx = parseInt(head, 16) % DEMO_VOCAB.length
  return DEMO_VOCAB[idx]
}
