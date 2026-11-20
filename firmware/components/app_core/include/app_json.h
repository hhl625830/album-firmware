/**
 * app_json.h — 零分配 JSON 取值器（技术方案 §4.5 命令通道 / §4.3 检索结果解析）
 *
 * 为什么不用 cJSON：云端响应最坏情况是几十 KB（20 条命令带 asset_ids），
 * cJSON 会把整棵树建成 malloc 节点，峰值几十 KB 且全是内部 SRAM —— 而内部 SRAM
 * 只留给 DMA 缓冲。本模块**不做树、不做分配**，只在原始缓冲里定位值切片，
 * 调用方按需逐字段取值，栈占用恒定。
 *
 * 为什么不用流式 SAX：命令解析要的是「取第 0 条命令的 asset_ids 第 1 个」这种随机访问，
 * SAX 得自己维护状态机，反而更容易写错。
 *
 * 安全边界（这是本模块存在的首要理由）：输入是不可信网络数据，
 * 所有函数都接收 (json, len)，任何情况下都不越界读；非法输入返回 APP_ERR_PARSE，绝不 assert。
 *
 * 路径语法：`commands[0].asset_ids[1]`，键名字符集 [A-Za-z0-9_-]，空路径表示根。
 * 不支持含转义引号的键名（本项目不使用；遇到按「找不到」处理，不会解析错位）。
 *
 * 本文件不包含任何 ESP-IDF 头文件：host 可直接 cc 编译并单测（infra/ci/check_fw_host.sh）。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 值在原始缓冲中的切片：begin 指向首字节，end 指向末尾之后（已去掉尾随空白） */
typedef struct {
    const char *begin;
    const char *end;
} app_json_span_t;

/**
 * 按路径定位一个值。
 * 找不到返回 APP_ERR_NOT_FOUND；结构非法返回 APP_ERR_PARSE。
 */
app_err_t app_json_find(const char *json, size_t len, const char *path, app_json_span_t *out);

/**
 * 取字符串并反转义到 out（含 \uXXXX 与代理对 → UTF-8）。
 * cap 为 out 容量（含结尾 NUL）。截断时仍写 NUL 并返回 APP_ERR_NO_MEM。
 * *inout_len 返回写入字节数（不含 NUL）。
 */
app_err_t app_json_get_str(const char *json, size_t len, const char *path,
                           char *out, size_t cap, size_t *inout_len);

/** 取无符号整数；负数、小数、溢出一律 APP_ERR_PARSE */
app_err_t app_json_get_u64(const char *json, size_t len, const char *path, uint64_t *out);

app_err_t app_json_get_bool(const char *json, size_t len, const char *path, bool *out);

/** 数组元素个数；路径指向的不是数组返回 APP_ERR_PARSE */
app_err_t app_json_array_len(const char *json, size_t len, const char *path, size_t *out);

/** 取数组第 idx 个元素 */
app_err_t app_json_array_at(const char *json, size_t len, const char *path, size_t idx,
                            app_json_span_t *out);

/** 切片是否等于字面量（用于 type 字段比较，无需先拷到缓冲） */
bool app_json_span_equals(const app_json_span_t *span, const char *literal);

#ifdef __cplusplus
}
#endif
