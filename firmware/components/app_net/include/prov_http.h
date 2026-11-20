/**
 * prov_http.h — SoftAP 配网页（本地 HTTP 服务）
 *
 * 只做三件事：在 AP 的网关地址上起一个服务、把配网表单发给浏览器、
 * 把浏览器 POST 上来的字节交给 prov_parse() 解析后回调上层。
 *
 * **本模块不碰 Wi-Fi**：存凭据、停 AP、切回 STA 由 app_net 在回调里做。
 * 这样 HTTP 层可以只关心"收字节、回页面"，Wi-Fi 状态机只在 app_net 一处。
 */
#pragma once

#include <stdbool.h>

#include "app_err.h"
#include "provision.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 收到一份合法凭据时回调。运行在 httpd 工作线程，回调里**不要做阻塞很久的事**；
 * app_net 的实现应当只做 nvs 写入 + 置一个标志，让 net 任务去停 AP/重连。
 *
 * 返回 true 表示接受（回"配置成功"页），false 表示上层拒绝（回"配置失败"页）。
 */
typedef bool (*prov_http_on_creds_t)(const prov_creds_t *creds, void *user);

app_err_t prov_http_start(prov_http_on_creds_t on_creds, void *user);
void      prov_http_stop(void);
bool      prov_http_running(void);

#ifdef __cplusplus
}
#endif
