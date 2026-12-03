/**
 * prov_http.c — 见 prov_http.h。SoftAP 配网页。
 *
 * 只依赖 esp_http_server + app_core(provision)；不碰 Wi-Fi。
 */
#include "prov_http.h"

#include <stdlib.h>
#include <string.h>

#include "esp_http_server.h"
#include "esp_log.h"

#include "app_log.h"

static const char *TAG = "prov_http";

/** POST body 上限：ssid 32 + psk 63 的 urlencoded 展开最多约 4*95=380，留足 1KB */
#define PROV_BODY_MAX 1024U

static httpd_handle_t      s_httpd;
static prov_http_on_creds_t s_on_creds;
static void               *s_user;

/* 配网主页：大字、中文、单列表单。浏览器由手机访问，视口按手机宽度。
 * 密码框 type=password；提交后整页替换成结果，不依赖 JS（老浏览器也能用）。 */
static const char *HTML_FORM =
    "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>相册配网</title>"
    "<style>body{font-family:sans-serif;background:#f7f7f7;color:#1c1c1e;"
    "margin:0;padding:24px;font-size:20px}h1{font-size:28px}label{display:block;"
    "margin:20px 0 8px}input,button{width:100%;box-sizing:border-box;font-size:20px;"
    "padding:14px;border:1px solid #ccc;border-radius:10px}button{background:#1c1c1e;"
    "color:#fff;border:0;margin-top:28px}small{color:#666}</style></head><body>"
    "<h1>给相框配网</h1><p>选择家里 2.4GHz 的 Wi-Fi</p>"
    "<form method=\"post\" action=\"/provision\">"
    "<label>网络名称</label><input name=\"ssid\" required maxlength=\"32\" "
    "autocapitalize=\"off\" autocorrect=\"off\" placeholder=\"Wi-Fi 名称\">"
    "<label>密码</label><input name=\"psk\" type=\"password\" maxlength=\"63\" "
    "placeholder=\"不加密可留空\">"
    /* A08：扫码落地页直接 POST claim_code；这里也给手输降级留一个可选框，
     * 留空就是原纯配网流程，主路径不出现这一步。maxlength 限 6 位数字口径。 */
    "<label>配对码（扫码可留空）</label><input name=\"claim_code\" maxlength=\"6\" "
    "inputmode=\"numeric\" placeholder=\"6 位数字\">"
    "<button type=\"submit\">连接</button></form>"
    "<p><small>提交后相框会自动连接，本页会显示结果。</small></p></body></html>";

static const char *HTML_OK =
    "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>配网成功</title><style>body{font-family:sans-serif;background:#f7f7f7;"
    "color:#1c1c1e;margin:0;padding:24px;font-size:22px}h1{font-size:30px}</style>"
    "</head><body><h1>已提交，正在连接</h1><p>相框屏幕上会显示连接结果。"
    "你可以关闭本页，并断开这个热点。</p></body></html>";

static const char *HTML_FAIL =
    "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>配网失败</title><style>body{font-family:sans-serif;background:#fff;"
    "color:#1c1c1e;margin:0;padding:24px;font-size:22px}h1{font-size:30px;color:#c0392b}"
    "</style></head><body><h1>信息有误</h1><p>网络名称或密码不符合要求，"
    "请返回重试。</p><p><a href=\"/\">重新填写</a></p></body></html>";

static esp_err_t send_html(httpd_req_t *req, const char *html)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t get_root(httpd_req_t *req)
{
    return send_html(req, HTML_FORM);
}

static esp_err_t post_provision(httpd_req_t *req)
{
    const size_t len = req->content_len;
    if (len == 0 || len > PROV_BODY_MAX) {
        httpd_resp_set_status(req, "413 Payload Too Large");
        return send_html(req, HTML_FAIL);
    }

    char *body = (char *)malloc(len + 1);
    if (body == NULL) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return send_html(req, HTML_FAIL);
    }

    /* content_len 可能分多个 TCP 段到达，必须循环 recv 直到收满 */
    size_t got = 0;
    while (got < len) {
        const int r = httpd_req_recv(req, body + got, (int)(len - got));
        if (r <= 0) {
            free(body);
            httpd_resp_set_status(req, "400 Bad Request");
            return send_html(req, HTML_FAIL);
        }
        got += (size_t)r;
    }
    body[got] = '\0';

    prov_creds_t creds;
    const app_err_t err = prov_parse(body, got, &creds);
    free(body);

    if (err != APP_OK || s_on_creds == NULL || !s_on_creds(&creds, s_user)) {
        httpd_resp_set_status(req, "400 Bad Request");
        return send_html(req, HTML_FAIL);
    }
    return send_html(req, HTML_OK);
}

app_err_t prov_http_start(prov_http_on_creds_t on_creds, void *user)
{
    if (s_httpd != NULL) {
        return APP_ERR_BUSY;
    }
    s_on_creds = on_creds;
    s_user = user;

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = 80;
    cfg.max_uri_handlers = 4;
    cfg.stack_size = 4096;
    if (httpd_start(&s_httpd, &cfg) != ESP_OK) {
        s_on_creds = NULL;
        s_user = NULL;
        return APP_ERR_WIFI;
    }

    httpd_uri_t root = {
        .uri = "/", .method = HTTP_GET, .handler = get_root, .user_ctx = NULL,
    };
    httpd_uri_t prov = {
        .uri = "/provision", .method = HTTP_POST, .handler = post_provision, .user_ctx = NULL,
    };
    if (httpd_register_uri_handler(s_httpd, &root) != ESP_OK ||
        httpd_register_uri_handler(s_httpd, &prov) != ESP_OK) {
        prov_http_stop();
        return APP_ERR_WIFI;
    }

    APP_LOGI(TAG, "prov_http_ready", "port=80");
    return APP_OK;
}

void prov_http_stop(void)
{
    if (s_httpd != NULL) {
        (void)httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    s_on_creds = NULL;
    s_user = NULL;
}

bool prov_http_running(void)
{
    return s_httpd != NULL;
}
