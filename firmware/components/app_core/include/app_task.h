/**
 * app_task.h — 固件任务表（技术方案 §4.2.2 唯一真相）
 *
 * 全工程只允许通过本模块创建任务：核、优先级、栈只有一处定义，改这里等于改架构。
 * 直接调 xTaskCreate()/xTaskCreatePinnedToCore() 一律被 CI 门禁拒绝（infra/ci/check_fw_rt.sh）。
 *
 * 两条硬规则：
 *   1. 实时域（audio_in / audio_out / voice / display / evt）固定 CPU1，且订阅任务看门狗；
 *   2. 非实时域固定 CPU0，不订阅看门狗（它们会在 socket 上合法阻塞数秒）。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    /* 只读 I2S 20ms 帧 → 双通道降单声道 → 推给 voice 任务。**不做 AFE、不做唤醒**：
     * AFE 跑在 APP_TASK_VOICE（prio 19），理由见 app_task.c 文件头「为什么 AFE 不放 audio_in」。 */
    APP_TASK_AUDIO_IN = 0,
    APP_TASK_AUDIO_OUT,    /* 播放喂 I2S；同时把 TX PCM 按 20ms 时隙存为 AEC 回采参考 */
    /* AFE feed/fetch + WakeNet9 + VAD + 语音状态机 + 上行 ASR（v1.1 插入，见 app_task.c）。
     * 插在第 3 位而不是末尾：枚举值必须等于表下标（app_task_check_table 校验），
     * 而表里「同一核内优先级严格递减」正是按这一列排下来的 —— 插到末尾会让 voice 行
     * 落在 display(18) 之后，优先级就得写成比 15 还低，AFE 的 8ms 推理就会被 LVGL 抢占。
     * 枚举值不落盘、不进协议、不进日志（全仓只有符号引用），所以插入是安全的。 */
    APP_TASK_VOICE,
    APP_TASK_DISPLAY,      /* LVGL 渲染 + 触摸 indev + 状态灯 */
    APP_TASK_EVT,          /* 事件分发（订阅回调上下文） */
    APP_TASK_NET,          /* HTTPS / 凭证 / 时间同步 */
    APP_TASK_MQTT,         /* M2：MQTT 加速器（只喊「立刻拉一次」，不做准入/ack；未接入时不建任务） */
    APP_TASK_STORAGE,      /* SD 独占者：挂载、.part 落盘、LRU 淘汰 */
    APP_TASK_PHOTO,        /* 命令执行机：轮询 / 下载 / 落盘 / 交展示 / ack */
    APP_TASK_PAIR,         /* 配对：6 位码输入 → claim → 凭据。配对成功后自行退出 */
    APP_TASK_TELEMETRY,    /* 60s 遥测摘要 */
    APP_TASK_OTA,          /* 双槽升级（最低优先级，任何前台工作都能抢占） */
    /* 配对成功后延时重启：NimBLE 无法运行时卸载，只能重启把 35KB 内部 RAM 还给
     * 语音/麦克风。一次性任务，跑完即 esp_restart()，不常驻。
     * 优先级 1 排在 ota(2) 之后：此刻用户已在等开机，没有任何前台工作需要抢占。 */
    APP_TASK_PAIR_REBOOT,
    APP_TASK_MAX
} app_task_id_t;

/* 任务函数签名：与 FreeRTOS TaskFunction_t 二进制兼容，但不把 FreeRTOS 头文件泄进公开契约 */
typedef void (*app_task_fn_t)(void *arg);

typedef struct {
    app_task_id_t id;       /* 必须等于数组下标，app_task_check_table() 校验，防止插行错位 */
    const char *name;
    uint8_t     core;       /* 0 = 非实时域，1 = 实时域 */
    uint8_t     prio;       /* 同一核内严格递减，见 §4.2.2 */
    uint16_t    stack_bytes;
    bool        wdt;        /* 是否订阅任务看门狗（全局 10s） */
    bool        realtime;   /* 实时域标记，用于自检与 CI 交叉校验 */
    const char *deadline;   /* 该任务的硬期限，写进运行期日志便于对账 */
} app_task_desc_t;

/** 查表：返回只读描述符，id 非法返回 NULL */
const app_task_desc_t *app_task_desc(app_task_id_t id);

/**
 * 端口自带任务的看门狗自订阅。
 *
 * 有一类任务不是 app_task_create 建的：esp_lvgl_port 的 taskLVGL、esp_console 的 REPL。
 * 它们由端口内部 xTaskCreate，任务表管不到订阅路径，但表里的约束（实时域必须订阅看门狗）
 * 依然要成立。所以在这些任务体里调用本函数，add 的是当前任务。
 *
 * 只允许端口侧任务调用：普通任务走 app_task_create 自动订阅，自己再 add 一次等于绕过表。
 */
app_err_t app_task_wdt_self_join(void);

/**
 * 按表创建任务。重复创建同一 id 返回 APP_ERR_INVALID_STATE。
 * 创建成功且 desc->wdt 为真时自动 esp_task_wdt_add()。
 */
app_err_t app_task_create(app_task_id_t id, app_task_fn_t fn, void *arg);

/** 表自检：实时域必须在核 1、优先级单调、栈 ≥2048、实时域必须订阅看门狗。启动时调用 */
app_err_t app_task_check_table(void);

/** 栈水位报告：返回剩余字节最少的那个任务的剩余量，并打印全部任务 */
size_t app_task_stack_report(void);

/**
 * 饥饿扫描：连续两拍 eReady 的任务报一条 W 日志（单拍不报，避免采样假象误判）。
 * 由 event 任务的 1s 喂狗节拍调用，不新建任务、不改调度；返回本拍新报出的任务数。
 * 判读口径见 app_task.c 的 task_state_name 注释。
 */
uint8_t app_task_starve_scan(void);

/** 今日已创建的任务数（装配完整性检查用） */
uint8_t app_task_created_count(void);

/**
 * 唤醒某个任务（计数型通知），用于「有活干了，别睡到超时」。
 *
 * 为什么需要它：轮询类任务靠 `vTaskDelay` 睡到下一次轮询，配对完成 / MQTT 通知
 * 这类外部事件若只能等下次睡醒，用户看到的就是「手机上点了，相框半分钟后才动」。
 * 语义与 `xTaskNotifyGive` 一致：多次通知合并一次，被唤醒者必须自己重新判断状态，
 * 不能假设通知等价于某个具体事件。
 */
app_err_t app_task_notify(app_task_id_t id);

/**
 * 任务即将自删除（vTaskDelete(NULL)）前调用：清掉任务表里的句柄。
 * 不清的话，已退订失败或迟到的 app_task_notify() 会写已释放的 TCB。
 * 调用方必须先退订自己的事件，再调本函数，最后才 vTaskDelete。
 */
void app_task_mark_deleted(app_task_id_t id);

#ifdef __cplusplus
}
#endif
