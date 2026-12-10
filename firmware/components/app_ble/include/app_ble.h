/**
 * app_ble.h — 蓝牙配网与配对通道（GATT 从机）
 *
 * 为什么相框要有 BLE：原来的首次使用路径是「相框开热点 → 手机连那个热点（此时
 * 手机断网）→ 浏览器填 Wi-Fi 密码 → 回小程序 → 在相框触屏上戳 6 位数字」。
 * 十个步骤里有三个高危点，其中「在 800×480 的触屏上敲 6 个数字」是体验最差的
 * 一步 —— 而手机就在用户手里。
 *
 * 有了 BLE，这两件事都挪到手机上：
 *   - Wi-Fi 密码从手机写进相框（不再连热点、不再开浏览器）；
 *   - 6 位配对码从手机写进相框（不再戳屏，BLE 链路本身就是"我就在设备旁边"的证明）。
 *
 * 边界：本组件**不碰 LVGL、不碰 Wi-Fi 驱动、不碰 HTTP**。它只把 BLE 上收到的东西
 *   翻译成既有入口：
 *     - Wi-Fi 凭据 → net_apply_wifi()（与 AP 配网共用同一条切网路径）；
 *     - 配对码     → EV_PAIR_KEY（与触屏键盘完全同一条状态机）。
 *   这样 BLE 只是"另一个输入设备"，配对逻辑零新增。
 */
#pragma once

#include <stdbool.h>

#include "app_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** GATT 服务 UUID：9f7d0020-3d5a-4f6b-9f8d-8b6f3a2c0001（与蝴蝶/Nest 同族，序号段不重叠） */
#define APP_BLE_SVC_UUID    "9f7d0020-3d5a-4f6b-9f8d-8b6f3a2c0001"
/** 读 + 通知：信息（JSON）{"paired":0|1,"wifi":0|1,"sn":"..."}。
 *  关键布尔量前置（单次 ATT 读可能只有 20~61B）；必须带 NOTIFY，
 *  iOS 微信对纯只读特征的 read 结果可能不上报，固件在读回调里主动推一份 */
#define APP_BLE_INFO_UUID   "9f7d0021-3d5a-4f6b-9f8d-8b6f3a2c0001"
/**
 * 写：Wi-Fi 凭据。v2 `[0xA5][seq][total][≤15B body]`（逐片 ACK + 重传）；
 * v1 `[总长 u8]SSID\0PASSWORD` 仅作老小程序兼容降级。两版 body 完全同构，
 * 详见 ble_frag.h。STATUS 上的 3 字节 `[0xA5][seq][code]` 是 v2 ACK。
 */
#define APP_BLE_CRED_UUID   "9f7d0022-3d5a-4f6b-9f8d-8b6f3a2c0001"
/** 读 + 通知：2 字节 [stage, code] */
#define APP_BLE_STATUS_UUID "9f7d0023-3d5a-4f6b-9f8d-8b6f3a2c0001"
/** 写：6 位配对码（ASCII 数字） */
#define APP_BLE_PAIR_UUID   "9f7d0024-3d5a-4f6b-9f8d-8b6f3a2c0001"
/** 写：绑定凭据 `device_id\0device_secret`，分片规则与 CRED 完全相同 */
#define APP_BLE_BIND_UUID   "9f7d0025-3d5a-4f6b-9f8d-8b6f3a2c0001"
/** 读：16B ASCII hex 一次性 nonce，独立短特征（放 INFO 会被微信单帧截断） */
#define APP_BLE_NONCE_UUID  "9f7d0026-3d5a-4f6b-9f8d-8b6f3a2c0001"

/**
 * STATUS 的 stage 取值。刻意**不复用** SCENE_* 或 APP_PAIR_ST_*：
 * 那些是"屏幕该画什么"，这里是"手机该显示到哪一步"，两者会分叉
 * （例如配网成功后屏幕仍是配对页 —— 用户还没配对）。
 */
typedef enum {
    APP_BLE_STAGE_IDLE = 0,     /* 还没收到任何东西 */
    APP_BLE_STAGE_CRED_OK,      /* 凭据已落 NVS，正在连 Wi-Fi */
    APP_BLE_STAGE_NET_UP,       /* 已联网，可以写配对码了 */
    APP_BLE_STAGE_BOUND         /* 配对成功：手机侧可以收工 */
} app_ble_stage_t;

/** STATUS 的 code：只在最后一个 stage 有意义时为 0，其余是失败/进度码 */
typedef enum {
    APP_BLE_CODE_OK = 0,
    APP_BLE_CODE_BAD_CRED,      /* 凭据长度/格式不合法（分片丢了或 SSID 为空） */
    APP_BLE_CODE_CLAIM_FAILED,  /* 配对码被拒：不存在 / 已用 / 过期 */
    APP_BLE_CODE_PENDING        /* 正在提交配对码（手机侧据此显示"正在配对"） */
} app_ble_code_t;

/**
 * 起 BLE 从机。
 *
 * 失败**不阻断启动**：没有蓝牙时屏、语音、HTTP 全都能用，只是配网要走 AP 老路。
 * 所以调用方按 stage() 处理即可，不要 ESP_ERROR_CHECK。
 */
app_err_t ble_init(void);

/** 是否已有中心连上（调试与自检用） */
bool ble_connected(void);

/**
 * 诊断：让「下一次 seq 匹配的分片 ACK」故意不发（seq < 0 取消）。
 *
 * 只用于真机验证手机侧的丢 ACK 重传：固件照常收片、next_seq 照常前进，
 * 只是不回 3 字节 ACK，手机 700ms 超时后重传同一片，固件此时回 DUP。
 * 一次生效（匹配后自动复位），不给产品路径留状态。串口 `ble ackdrop <seq>` 调用。
 */
void app_ble_drop_ack(int seq);

#ifdef __cplusplus
}
#endif
