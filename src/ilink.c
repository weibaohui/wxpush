/*
 * ilink.c —— 微信 iLink / ClawBot 协议实现。
 *
 * 覆盖扫码登录、getupdates 长轮询、sendmessage 三个接口。
 * 协议与 @tencent-weixin/openclaw-weixin@2.4.10 对齐：
 *   - 公共头 iLink-App-Id / iLink-App-ClientVersion
 *   - POST 额外带 AuthorizationType / Authorization / X-WECHAT-UIN
 *   - GET（取码、轮询）只带公共头
 */
#include "ilink.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "http.h"
#include "third_party/yyjson/yyjson.h"
#include "util.h"

#define DEFAULT_BASE "https://ilinkai.weixin.qq.com/"
#define APP_ID "bot"
/* 读取快照/合并写回时等待配置锁的上限；长轮询期间不持锁 */
#define POLL_LOCK_TIMEOUT_MS 5000L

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

/* 从响应 msgs 里挑最后一条真人用户消息，提取 context_token 等字段 */
static int take_message(yyjson_val *root, char *to_user, size_t user_cap,
                        char *context, size_t ctx_cap, long long *token_at)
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
        snprintf(to_user, user_cap, "%s", from);
        snprintf(context, ctx_cap, "%s", ctx);
        *token_at = wx_now_ms();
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

/* 计算单次临界区的有界锁等待；轮询预算更小时以预算为准 */
static long poll_lock_timeout_ms(long budget_remaining_ms)
{
    long wait = POLL_LOCK_TIMEOUT_MS;

    if (budget_remaining_ms >= 0 && budget_remaining_ms < wait) {
        wait = budget_remaining_ms;
    }
    return wait;
}

/* 计算写回临界区的有界锁等待；调用方有总窗口时收敛到其剩余预算 */
static long writeback_lock_timeout_ms(long long outer_deadline_ms)
{
    long wait = POLL_LOCK_TIMEOUT_MS;

    if (outer_deadline_ms > 0) {
        long long remaining = outer_deadline_ms - wx_now_ms();

        if (remaining <= 0) {
            return 0;
        }
        if (remaining < wait) {
            wait = (long)remaining;
        }
    }
    return wait;
}

/* 填充一次 getupdates 响应的增量更新 */
static void fill_poll_update(WxConfPollUpdate *update, int found,
                             const char *to_user, const char *context,
                             long long context_at, int has_buf, const char *buf)
{
    memset(update, 0, sizeof(*update));
    update->has_context = found;
    update->to_user_id = to_user;
    update->context_token = context;
    update->context_token_at = context_at;
    update->has_buf = has_buf;
    update->get_updates_buf = buf;
}

/* 拉一次 getupdates */
int wx_ilink_poll(WxConf *c, long timeout_ms, long long outer_deadline_ms,
                  int *got, long *next_poll_ms, char *err, size_t errlen)
{
    const char *ver;
    yyjson_mut_doc *md;
    yyjson_mut_val *root;
    yyjson_mut_val *base_info;
    yyjson_doc *doc = NULL;
    WxConf shared;
    WxConf disk;
    WxConf merged;
    WxConfPollUpdate update;
    char sent_cursor[WX_BUF_MAX];
    char new_user[WX_WXID_MAX] = "";
    char new_context[WX_CTX_MAX] = "";
    char new_buf[WX_BUF_MAX] = "";
    long long new_context_at = 0;
    long lock_wait;
    long request_timeout;
    long long deadline;
    int lock_fd = -1;
    int lock_rc;
    char *body;
    const char *buf;
    int ret;
    int found;
    int has_buf = 0;
    int timed_out = 0;

    if (next_poll_ms != NULL) {
        *next_poll_ms = 0;
    }
    *got = 0;
    if (err != NULL && errlen > 0) {
        err[0] = '\0';
    }

    if (timeout_ms <= 0) {
        timeout_ms = 35000L;
    }
    deadline = wx_now_ms() + (long long)timeout_ms;
    if (outer_deadline_ms > 0 && outer_deadline_ms < deadline) {
        deadline = outer_deadline_ms;
    }

    /*
     * 短临界区 1：只读取最新配置快照，拿到本次要发出的游标后立即解锁。
     * HTTP 长轮询期间绝不持有 conf.ini.lock。
     */
    {
        long long remaining = deadline - wx_now_ms();

        lock_wait = poll_lock_timeout_ms(remaining > 0 ? (long)remaining : 0);
    }
    lock_rc = wx_conf_lock(c->path, lock_wait, &lock_fd);
    if (lock_rc == 1) {
        snprintf(err, errlen,
                 "等待会话配置锁超时（%ld 毫秒；可能有其它 wxpush 进程正在"
                 "写入配置）",
                 lock_wait);
        return WX_ILINK_LOCK_TIMEOUT;
    }
    if (lock_rc != 0) {
        snprintf(err, errlen, "无法锁定会话配置：%s", strerror(errno));
        return WX_ILINK_ERR;
    }
    if (wx_conf_load(&shared) != 0 ||
        (shared.bot_token[0] == '\0' && c->bot_token[0] != '\0')) {
        shared = *c;
    }
    wx_conf_unlock(&lock_fd);

    snprintf(sent_cursor, sizeof(sent_cursor), "%s", shared.get_updates_buf);
    *c = shared;
    ver = c->channel_version[0] != '\0' ? c->channel_version
                                        : WXPUSH_CHANNEL_VERSION;

    request_timeout = (long)(deadline - wx_now_ms());
    if (request_timeout <= 0) {
        snprintf(err, errlen, "等待配置快照后长轮询预算已耗尽");
        return WX_ILINK_TIMEOUT;
    }

    md = yyjson_mut_doc_new(NULL);
    if (md == NULL) {
        snprintf(err, errlen, "内存不足，无法构造请求");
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
        return WX_ILINK_ERR;
    }

    if (api_call(c, c->base_url, "POST", "ilink/bot/getupdates", body,
                 request_timeout, &doc, &timed_out, err, errlen) != 0) {
        free(body);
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
        return WX_ILINK_TOKEN_EXPIRED;
    }
    if (ret != 0) {
        snprintf(err, errlen, "getupdates 失败：ret=%d errmsg=%s", ret,
                 json_errmsg(doc));
        yyjson_doc_free(doc);
        return WX_ILINK_ERR;
    }

    buf = jstr(yyjson_doc_get_root(doc), "get_updates_buf");
    if (buf != NULL) {
        has_buf = 1;
        snprintf(new_buf, sizeof(new_buf), "%s", buf);
    }
    found = take_message(yyjson_doc_get_root(doc), new_user,
                         sizeof(new_user), new_context, sizeof(new_context),
                         &new_context_at);
    yyjson_doc_free(doc);
    doc = NULL;

    /*
     * 短临界区 2：重新读取磁盘最新配置，按时间戳与游标 CAS 合并后写回。
     * 旧内存快照不会整体覆盖并发进程刚写入的新凭据或新游标。
     * 等待上限单次 5 秒，并收敛到调用方总窗口的剩余预算。
     */
    lock_wait = writeback_lock_timeout_ms(outer_deadline_ms);
    lock_rc = wx_conf_lock(c->path, lock_wait, &lock_fd);
    if (lock_rc != 0) {
        WxConf local;
        WxConfPollUpdate local_update;

        if (lock_rc == 1) {
            snprintf(err, errlen,
                     "写回会话状态时等待会话配置锁超时（%ld 毫秒）",
                     lock_wait);
        } else {
            snprintf(err, errlen, "无法锁定会话配置写回：%s",
                     strerror(errno));
        }
        /*
         * 无法落盘时仍把本轮响应合并进内存，供当前进程（尤其 send 刷新）
         * 继续使用；游标 CAS 以本次快照为基准，不会凭空回退。
         */
        fill_poll_update(&local_update, found, new_user, new_context,
                         new_context_at, has_buf, new_buf);
        wx_conf_merge_poll(&local, c, sent_cursor, &local_update);
        *c = local;
        if (found) {
            fprintf(stderr,
                    "警告：%s；已收到消息，但会话状态未保存到磁盘，仅保留在"
                    "内存中\n",
                    err);
            *got = 1;
            return WX_ILINK_UNCOMMITTED;
        }
        fprintf(stderr, "警告：%s；本轮响应仅保留在内存中\n", err);
        return lock_rc == 1 ? WX_ILINK_LOCK_TIMEOUT : WX_ILINK_ERR;
    }
    if (wx_conf_load(&disk) != 0) {
        disk = *c;
        fprintf(stderr, "警告：无法读取最新会话配置，按当前快照合并\n");
    }
    fill_poll_update(&update, found, new_user, new_context, new_context_at,
                     has_buf, new_buf);
    wx_conf_merge_poll(&merged, &disk, sent_cursor, &update);
    *c = merged;
    if (wx_conf_save(&merged) != 0) {
        fprintf(stderr, "警告：无法保存会话游标\n");
    }
    wx_conf_unlock(&lock_fd);

    if (found) {
        *got = 1;
        return WX_ILINK_OK;
    }
    return WX_ILINK_NO_MSG;
}
