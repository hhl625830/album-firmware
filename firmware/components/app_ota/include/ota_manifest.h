/**
 * ota_manifest.h — 升级清单的线上契约与解析（技术方案 §4.8 OTA）
 *
 * 清单是**不可信输入**里权限最大的那种：它决定设备去下载哪个地址、写进哪个分区。
 * 所以这里不是"把字段读出来"这么简单，而是逐条把危险的形状挡在外面：
 *
 *   非 https 的 url   → 拒绝。明文 OTA 等于把设备的执行权交给同网段任何人，
 *                       sha256 也救不了 —— 清单本身也是明文传下来的，改清单即可。
 *   url 含控制字符   → 拒绝。CR/LF 进了 HTTP 请求行就是请求拆分，能把
 *                       授权头连带泄给另一个主机。
 *   sha256 不是 64 hex→ 拒绝。半个摘要只会让"校验通过"变成永远不通过。
 *   size 为 0 / 超槽  → 拒绝。超槽的镜像写一半才发现没地方，白费一次擦写。
 *   version_code 非正 → 拒绝。它是唯一的大小判据（见 ota_sm 的防降级规则）。
 *
 * `version` 只是给人看的字符串，缺失时退化成 "build-<code>"：
 * 一个拼写错误不该挡住一次安全更新，但也不能在屏上显示空白让用户以为升级坏了。
 *
 * 本文件不依赖 ESP-IDF / FreeRTOS，host 可单测（infra/ci/check_fw_host.sh）。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OTA_URL_MAX        512U
#define OTA_SHA256_HEX      64U
#define OTA_VERSION_MAX     32U /* esp_app_desc_t::version 上限 */

/** 分区表 ota_0/ota_1 各 5MB（partitions.csv）。真实槽容量运行时从分区句柄读，这里只是硬上限 */
#define OTA_IMAGE_HARD_MAX (5U * 1024U * 1024U)

typedef struct {
    /** 唯一的大小判据。严格大于当前才升（相等即拒绝，理由见 ota_sm 的防降级规则） */
    uint32_t version_code;
    uint32_t size;                      /* 镜像字节数 */
    char     version[OTA_VERSION_MAX];  /* 展示用，缺失时填 "build-<code>" */
    char     sha256[OTA_SHA256_HEX + 1];/* 已归一化为小写 */
    char     url[OTA_URL_MAX];          /* 必须是 https */
} ota_manifest_t;

/**
 * 解析并校验清单。任何一条不过：*out 整体清零并返回错误，
 * **绝不留下半成品** —— 半份清单会让上层拿 0 字节的 size 去开始下载。
 *
 * 返回 APP_ERR_PARSE（结构非法 / 字段不合法）、APP_ERR_NOT_FOUND（字段缺失）。
 * 服务端"已是最新"应回 204 或空体，不要用错误对象：空体在这里就是 NOT_FOUND。
 */
app_err_t ota_manifest_parse(const char *json, size_t len, ota_manifest_t *out);

/** 摘要比较：长度必须都是 64，大小写不敏感（服务端可能给大写，归一化只做一次不现实） */
bool ota_sha256_equal(const char *a, const char *b);

/**
 * 把编译期版本串（`"1.4.2"`）换算成单调的比较码：major*10000 + minor*100 + patch。
 *
 * 为什么需要它：`esp_app_desc_t` 只有版本**字符串**，而清单里必须是可比大小的整数。
 * 换算放在这里而不是 app_ota.c，是因为它是纯算术、要能被断言 —— 一旦算错，
 * 表现是"设备认为永远没有新版本"或"每天重复升级同一条"，都不会报错。
 *
 * 无法识别（空串 / 不含数字 / 段超出 2 位）返回 0；调用方把 0 当"升级功能关闭"。
 */
uint32_t ota_version_code_from_str(const char *ver);

#ifdef __cplusplus
}
#endif
