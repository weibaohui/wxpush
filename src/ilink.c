/*
 * ilink.c —— 微信 iLink / ClawBot 协议实现。
 *
 * 覆盖扫码登录、getupdates 长轮询、sendmessage 三个接口。
 * 协议与 @tencent-weixin/openclaw-weixin@2.4.10 对齐：
 *   - 公共头 iLink-App-Id / iLink-App-ClientVersion
 *   - POST 额外带 AuthorizationType / Authorization / X-WECHAT-UIN
 *   - GET（取码、轮询）只带公共头
 */
#define _POSIX_C_SOURCE 200809L

#include "ilink.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "http.h"
#include "third_party/yyjson/yyjson.h"
#include "util.h"

#define DEFAULT_BASE "https://ilinkai.weixin.qq.com/"
#define APP_ID "bot"

/* 一次请求需要的头字符串及其指针数组 */
typedef struct {
    char app[32];
    char ver[32];
    char ct[48];
    char uin[64];
    char auth[WX_TOKEN_MAX + 32];
    const char *list[7];
} HdrSet;

/* 把 "2.4.10" 换算成 (major<<16)|(minor<<8)|patch */
static unsigned long app_client_version(const char *ver)
{
    unsigned int a = 0, b = 0, c = 0;

    if (ver == NULL || sscanf(ver, "%u.%u.%u", &a, &b, &c) != 3) {
        return 0;
    }
    return ((unsigned long)(a & 0xff) << 16) | ((unsigned long)(b & 0xff) << 8) |
           (unsigned long)(c & 0xff);
}

/* 组装请求头；auth=1 表示带 bot_token 的 POST */
static void headers_init(HdrSet *h, const WxConf *c, int auth)
{
    const char *ver = c->channel_version[0] != '\0' ? c->channel_version
                                                    : WXPUSH_CHANNEL_VERSION;
    size_t n = 0;

    snprintf(h->app, sizeof(h->app), "iLink-App-Id: %s", APP_ID);
    snprintf(h->ver, sizeof(h->ver), "iLink-App-ClientVersion: %lu",
             app_client_version(ver));
    h->list[n++] = h->app;
    h->list[n++] = h->ver;
    if (auth) {
        char u32[16], b64[32];
        snprintf(h->ct, sizeof(h->ct), "%s", "Content-Type: application/json");
        snprintf(u32, sizeof(u32), "%u", wx_rand_u32());
        wx_b64_encode((const unsigned char *)u32, strlen(u32), b64);
        snprintf(h->uin, sizeof(h->uin), "X-WECHAT-UIN: %s", b64);
        snprintf(h->auth, sizeof(h->auth), "Authorization: Bearer %s",
                 c->bot_token);
        h->list[n++] = h->ct;
        h->list[n++] = "AuthorizationType: ilink_bot_token";
        h->list[n++] = h->uin;
        h->list[n++] = h->auth;
    }
    h->list[n] = NULL;
}

/* 拼接 URL，自动补 base 末尾斜杠 */
static void url_join(char *out, size_t cap, const char *base,
                     const char *endpoint)
{
    size_t len = strlen(base);

    snprintf(out, cap, "%s%s%s", base, (len > 0 && base[len - 1] == '/') ? "" : "/",
             endpoint);
}

/* 从 JSON 对象取字符串字段，不存在或类型不符返回 NULL */
static const char *jstr(yyjson_val *obj, const char *key)
{
    yyjson_val *v = yyjson_obj_get(obj, key);
    return (v != NULL && yyjson_is_str(v)) ? yyjson_get_str(v) : NULL;
}

/*
 * getupdates 游标是服务端会话状态。daemon 和 send 可能同时运行，
 * 必须串行化轮询并共享配置里的最新游标，避免用旧快照刷新凭据。
 */
static int poll_lock(const WxConf *c, int *lock_fd)
{
    char dir[WX_PATH_MAX_];
    char path[WX_PATH_MAX_ + 8];
    char *slash;
    struct flock lock;
    int fd;

    *lock_fd = -1;
    snprintf(path, sizeof(path), "%s.lock", c->path);
    snprintf(dir, sizeof(dir), "%s", c->path);
    slash = strrchr(dir, '/');
    if (slash != NULL) {
        *slash = '\0';
        if (wx_conf_mkdir_p(dir) != 0) {
            return -1;
        }
    }
    fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) {
        return -1;
    }
    memset(&lock, 0, sizeof(lock));
    lock.l_type = F_WRLCK;
    lock.l_whence = SEEK_SET;
    if (fcntl(fd, F_SETLKW, &lock) != 0) {
        close(fd);
        return -1;
    }
    *lock_fd = fd;
    return 0;
}

static void poll_unlock(int *lock_fd)
{
    if (*lock_fd >= 0) {
        struct flock lock;

        memset(&lock, 0, sizeof(lock));
        lock.l_type = F_UNLCK;
        lock.l_whence = SEEK_SET;
        fcntl(*lock_fd, F_SETLK, &lock);
        close(*lock_fd);
        *lock_fd = -1;
    }
}

/*
 * 发起一次 GET/POST 并把响应解析成 yyjson 文档。
 * 成功返回 0，doc 由调用方 yyjson_doc_free。
 */
static int api_call(const WxConf *c, const char *base, const char *method,
                    const char *endpoint, const char *body, long timeout_ms,
                    yyjson_doc **doc, int *timed_out, char *err, size_t errlen)
{
    char url[2048];
    WxHttpResp resp;
    HdrSet h;
    int rc;

    if (timed_out != NULL) {
        *timed_out = 0;
    }
    headers_init(&h, c, strcmp(method, "POST") == 0);
    url_join(url, sizeof(url), base, endpoint);
    if (strcmp(method, "POST") == 0) {
        rc = wx_http_post_json(url, h.list, body, timeout_ms, &resp);
    } else {
        rc = wx_http_get(url, h.list, timeout_ms, &resp);
    }
    if (rc != 0) {
        if (resp.timed_out) {
            if (timed_out != NULL) *timed_out = 1;
            snprintf(err, errlen, "请求超时");
        } else {
            wx_http_check(&resp, err, errlen);
        }
        wx_http_resp_free(&resp);
        return -1;
    }
    if (wx_http_check(&resp, err, errlen) != 0) {
        wx_http_resp_free(&resp);
        return -1;
    }
    *doc = yyjson_read(resp.body, resp.body_len, 0);
    wx_http_resp_free(&resp);
    if (*doc == NULL || !yyjson_is_obj(yyjson_doc_get_root(*doc))) {
        snprintf(err, errlen, "响应不是合法 JSON");
        yyjson_doc_free(*doc);
        *doc = NULL;
        return -1;
    }
    return 0;
}

int wx_ilink_get_json(const WxConf *c, const char *base, const char *endpoint,
                      long timeout_ms, yyjson_doc **doc, char *err,
                      size_t errlen)
{
    return api_call(c, base, "GET", endpoint, NULL, timeout_ms, doc, NULL, err,
                    errlen);
}

int wx_ilink_post_json(const WxConf *c, const char *endpoint, const char *body,
                       long timeout_ms, yyjson_doc **doc, char *err,
                       size_t errlen)
{
    return api_call(c, c->base_url, "POST", endpoint, body, timeout_ms, doc,
                    NULL, err, errlen);
}

/* 读取响应里的 ret 字段，缺省视为 0 */
static int json_ret(yyjson_doc *doc)
{
    yyjson_val *v = yyjson_obj_get(yyjson_doc_get_root(doc), "ret");
    return (v != NULL && yyjson_is_int(v)) ? (int)yyjson_get_int(v) : 0;
}

/* 读取 errmsg，缺省返回空串 */
static const char *json_errmsg(yyjson_doc *doc)
{
    const char *s = jstr(yyjson_doc_get_root(doc), "errmsg");
    return s != NULL ? s : "";
}

/* 从响应 msgs 里挑最后一条真人用户消息，更新 context_token 等字段 */
static int take_message(WxConf *c, yyjson_val *root)
{
    yyjson_val *msgs = yyjson_obj_get(root, "msgs");
    size_t idx, n;

    if (msgs == NULL || !yyjson_is_arr(msgs)) {
        return 0;
    }
    n = yyjson_arr_size(msgs);
    for (idx = n; idx > 0; idx--) {
        yyjson_val *m = yyjson_arr_get(msgs, idx - 1);
        const char *from, *ctx;
        yyjson_val *type;

        if (!yyjson_is_obj(m)) {
            continue;
        }
        type = yyjson_obj_get(m, "message_type");
        if (type != NULL && yyjson_is_int(type) && yyjson_get_int(type) == 2) {
            continue; /* bot 自己发出的消息 */
        }
        from = jstr(m, "from_user_id");
        ctx = jstr(m, "context_token");
        if (from == NULL || from[0] == '\0' || ctx == NULL || ctx[0] == '\0') {
            continue;
        }
        snprintf(c->to_user_id, sizeof(c->to_user_id), "%s", from);
        snprintf(c->context_token, sizeof(c->context_token), "%s", ctx);
        c->context_token_at = wx_now_ms();
        return 1;
    }
    return 0;
}

/* 读取响应里的 longpolling_timeout_ms；缺省或非正数返回 0 */
static long json_longpoll_timeout_ms(yyjson_val *root)
{
    yyjson_val *v = yyjson_obj_get(root, "longpolling_timeout_ms");

    if (v != NULL && yyjson_is_int(v)) {
        long long ms = (long long)yyjson_get_int(v);
        if (ms > 0) {
            return (long)ms;
        }
    }
    return 0;
}

/* 拉一次 getupdates */
int wx_ilink_poll(WxConf *c, long timeout_ms, int *got, long *next_poll_ms,
                  char *err, size_t errlen)
{
    const char *ver;
    yyjson_mut_doc *md;
    yyjson_mut_val *root;
    yyjson_mut_val *base_info;
    yyjson_doc *doc = NULL;
    WxConf shared;
    int lock_fd = -1;
    char *body;
    const char *buf;
    int ret;
    int found;
    int timed_out = 0;

    if (next_poll_ms != NULL) {
        *next_poll_ms = 0;
    }
    *got = 0;

    if (poll_lock(c, &lock_fd) != 0) {
        snprintf(err, errlen, "无法锁定会话状态：%s", strerror(errno));
        return WX_ILINK_ERR;
    }
    if (wx_conf_load(&shared) != 0) {
        shared = *c;
    }
    *c = shared;
    ver = c->channel_version[0] != '\0' ? c->channel_version
                                        : WXPUSH_CHANNEL_VERSION;

    md = yyjson_mut_doc_new(NULL);
    if (md == NULL) {
        snprintf(err, errlen, "内存不足，无法构造请求");
        poll_unlock(&lock_fd);
        return WX_ILINK_ERR;
    }
    root = yyjson_mut_obj(md);
    base_info = yyjson_mut_obj(md);
    yyjson_mut_doc_set_root(md, root);
    yyjson_mut_obj_add_str(md, root, "get_updates_buf", c->get_updates_buf);
    yyjson_mut_obj_add_val(md, root, "base_info", base_info);
    yyjson_mut_obj_add_str(md, base_info, "channel_version", ver);
    body = yyjson_mut_write(md, 0, NULL);
    yyjson_mut_doc_free(md);
    if (body == NULL) {
        snprintf(err, errlen, "构造请求失败");
        poll_unlock(&lock_fd);
        return WX_ILINK_ERR;
    }

    if (api_call(c, c->base_url, "POST", "ilink/bot/getupdates", body,
                 timeout_ms, &doc, &timed_out, err, errlen) != 0) {
        free(body);
        poll_unlock(&lock_fd);
        return timed_out ? WX_ILINK_TIMEOUT : WX_ILINK_ERR;
    }
    free(body);

    if (next_poll_ms != NULL) {
        *next_poll_ms = json_longpoll_timeout_ms(yyjson_doc_get_root(doc));
    }
    ret = json_ret(doc);
    if (ret == -14) {
        snprintf(err, errlen, "bot_token 已失效（ret=-14）");
        yyjson_doc_free(doc);
        poll_unlock(&lock_fd);
        return WX_ILINK_TOKEN_EXPIRED;
    }
    if (ret != 0) {
        snprintf(err, errlen, "getupdates 失败：ret=%d errmsg=%s", ret,
                 json_errmsg(doc));
        yyjson_doc_free(doc);
        poll_unlock(&lock_fd);
        return WX_ILINK_ERR;
    }

    buf = jstr(yyjson_doc_get_root(doc), "get_updates_buf");
    if (buf != NULL) {
        snprintf(c->get_updates_buf, sizeof(c->get_updates_buf), "%s", buf);
    }
    found = take_message(c, yyjson_doc_get_root(doc));
    yyjson_doc_free(doc);

    if (wx_conf_save(c) != 0) {
        fprintf(stderr, "警告：无法保存会话游标\n");
    }
    poll_unlock(&lock_fd);

    if (found) {
        *got = 1;
        return WX_ILINK_OK;
    }
    return WX_ILINK_NO_MSG;
}
