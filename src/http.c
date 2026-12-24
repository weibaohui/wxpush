/*
 * http.c —— libcurl 的最小封装。
 * 只提供 GET 与 POST(JSON)，把传输错误透出到 WxHttpResp.err，
 * 由调用方负责检查 HTTP 状态码和响应正文。
 */
#include "http.h"

#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char *data;
    size_t len;
} BodyBuf;

void wx_http_resp_free(WxHttpResp *r)
{
    if (r == NULL) {
        return;
    }
    free(r->body);
    r->body = NULL;
    r->body_len = 0;
}

int wx_http_check(const WxHttpResp *r, char *err, size_t errlen)
{
    size_t n;

    if (r->err[0] != '\0') {
        if (r->transport_code == CURLE_COULDNT_RESOLVE_HOST) {
            snprintf(err, errlen,
                     "网络错误：%s（curl code=%d；通常是 DNS、离线或 "
                     "base_url 配置错误）",
                     r->err, r->transport_code);
        } else if (r->transport_code == CURLE_COULDNT_CONNECT) {
            snprintf(err, errlen,
                     "网络错误：%s（curl code=%d；无法建立到服务端的连接）",
                     r->err, r->transport_code);
        } else if (r->transport_code == CURLE_OPERATION_TIMEDOUT) {
            snprintf(err, errlen,
                     "网络错误：%s（curl code=%d；DNS 或连接服务端超时）",
                     r->err, r->transport_code);
        } else {
            snprintf(err, errlen, "网络错误：%s（curl code=%d）", r->err,
                     r->transport_code);
        }
        return -1;
    }
    if (r->status < 200 || r->status >= 300) {
        n = r->body != NULL ? r->body_len : 0;
        if (n > 200) {
            n = 200;
        }
        snprintf(err, errlen, "HTTP %ld：%.*s", r->status, (int)n,
                 r->body != NULL ? r->body : "");
        return -1;
    }
    if (r->body == NULL) {
        snprintf(err, errlen, "服务器返回空响应（HTTP %ld）", r->status);
        return -1;
    }
    return 0;
}

/* libcurl 写回调：按需扩容并追加 */
static size_t write_cb(char *ptr, size_t size, size_t nmemb, void *ud)
{
    BodyBuf *buf = (BodyBuf *)ud;
    size_t add = size * nmemb;
    char *grown;

    grown = realloc(buf->data, buf->len + add + 1);
    if (grown == NULL) {
        return 0;
    }
    buf->data = grown;
    memcpy(buf->data + buf->len, ptr, add);
    buf->len += add;
    buf->data[buf->len] = '\0';
    return add;
}

static void set_err(WxHttpResp *out, const char *msg)
{
    if (out == NULL) {
        return;
    }
    snprintf(out->err, sizeof(out->err), "%s", msg != NULL ? msg : "未知错误");
}

/* 构造 curl_slist，调用方负责释放 */
static struct curl_slist *make_headers(const char *const *headers)
{
    struct curl_slist *list = NULL;
    size_t i;

    if (headers == NULL) {
        return NULL;
    }
    for (i = 0; headers[i] != NULL; i++) {
        list = curl_slist_append(list, headers[i]);
    }
    return list;
}

/*
 * 公共请求过程：method 为 "GET" 或 "POST"。
 * 返回值同头文件说明。
 */
static int do_request(const char *method, const char *url,
                      const char *const *headers, const char *body,
                      long timeout_ms, WxHttpResp *out)
{
    static int curl_inited = 0;
    CURL *curl;
    CURLcode rc;
    struct curl_slist *list;
    BodyBuf buf = {NULL, 0};

    if (out == NULL || url == NULL) {
        return -1;
    }
    memset(out, 0, sizeof(*out));

    if (!curl_inited) {
        if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
            set_err(out, "libcurl 初始化失败");
            return -1;
        }
        curl_inited = 1;
    }

    curl = curl_easy_init();
    if (curl == NULL) {
        set_err(out, "无法创建 curl 句柄");
        return -1;
    }

    list = make_headers(headers);
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "wxpush/1.0");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, list);
    /* 微信网关有时返回 gzip，交给 curl 自动解压 */
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");

    if (strcmp(method, "POST") == 0) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body != NULL ? body : "");
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE,
                         (long)(body != NULL ? strlen(body) : 0));
    } else {
        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    }

    rc = curl_easy_perform(curl);
    if (rc != CURLE_OK) {
        double uploaded = 0.0;

        set_err(out, curl_easy_strerror(rc));
        out->transport_code = (int)rc;
        if (rc == CURLE_OPERATION_TIMEDOUT) {
            size_t upload_len =
                (body != NULL && strcmp(method, "POST") == 0)
                    ? strlen(body)
                    : 0;

            /*
             * 只有请求体已经完整发出后的超时才是正常长轮询空响应；
             * DNS、建连或 TLS 协商阶段的超时必须作为网络错误暴露出来。
             */
            curl_easy_getinfo(curl, CURLINFO_SIZE_UPLOAD, &uploaded);
            out->timed_out =
                upload_len > 0 && uploaded >= (double)upload_len ? 1 : 0;
        }
    }
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &out->status);

    curl_slist_free_all(list);
    curl_easy_cleanup(curl);

    out->body = buf.data;
    out->body_len = buf.len;
    return rc == CURLE_OK ? 0 : -1;
}

int wx_http_get(const char *url, const char *const *headers, long timeout_ms,
                WxHttpResp *out)
{
    return do_request("GET", url, headers, NULL, timeout_ms, out);
}

int wx_http_post_json(const char *url, const char *const *headers,
                      const char *body, long timeout_ms, WxHttpResp *out)
{
    return do_request("POST", url, headers, body, timeout_ms, out);
}
