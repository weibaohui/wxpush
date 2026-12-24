#ifndef WXPUSH_HTTP_H
#define WXPUSH_HTTP_H

#include <stddef.h>

#define WX_HTTP_PARAM_MAX 2048
#define WX_HTTP_ERRMSG_MAX 512

/* 一次 HTTP 调用的结果 */
typedef struct {
    long status;        /* HTTP 状态码，0 表示没拿到响应 */
    int transport_code; /* libcurl CURLE_ 编码；0 表示没有传输错误 */
    char *body;         /* 响应正文（可能为 NULL），以 '\0' 结尾 */
    size_t body_len;    /* 正文实际长度 */
    char err[256];      /* 传输层错误描述（非空表示 curl 失败） */
    int timed_out;      /* 1 表示传输因客户端超时被中止 */
    char x_encrypted_param[WX_HTTP_PARAM_MAX]; /* CDN 上传响应头 */
    char x_error_message[WX_HTTP_ERRMSG_MAX];  /* CDN 错误响应头 */
} WxHttpResp;

/* 释放 body */
void wx_http_resp_free(WxHttpResp *r);

/*
 * 校验一次调用是否成功：传输无错、HTTP 2xx、响应非空。
 * 失败时把「HTTP code + body 前 200 字节」写入 err，返回 -1。
 */
int wx_http_check(const WxHttpResp *r, char *err, size_t errlen);

/*
 * 发起 GET 请求。headers 是以 NULL 结尾的 "Name: value" 数组，可为 NULL。
 * timeout_ms 为整个请求的超时（毫秒）。传输成功返回 0（即便 HTTP 4xx/5xx）。
 */
int wx_http_get(const char *url, const char *const *headers, long timeout_ms,
                WxHttpResp *out);

/*
 * 发起 POST 请求，body 为 JSON 字符串（可为 NULL）。
 * 返回约定同 wx_http_get。
 */
int wx_http_post_json(const char *url, const char *const *headers,
                      const char *body, long timeout_ms, WxHttpResp *out);

/*
 * 发起二进制 POST（用于 CDN 上传）。data/len 为请求体，可为二进制。
 * 返回约定同 wx_http_get。
 */
int wx_http_post_bytes(const char *url, const char *const *headers,
                       const void *data, size_t len, long timeout_ms,
                       WxHttpResp *out);

#endif /* WXPUSH_HTTP_H */
