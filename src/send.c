/*
 * send.c —— sendmessage 报文构造与发送策略。
 *
 * 默认直接用配置里缓存的 context_token 发送，发送前不做任何 getupdates，
 * 保证零额外延迟。仅当 sendmessage 返回业务失败（ret != 0 且非 -14）时，
 * 完整拉一次 getupdates（最多 40 秒）刷新 context_token / to_user_id，
 * 再重发一次；仍失败则以退出码 1 结束并打印 ret 与 errmsg。
 * ret == -14 表示 bot_token 失效，直接提示重新登录，不重试。
 * 刷新与重试各最多一次，绝不循环。
 * 缺少 context_token 时由 wx_send_ensure_context 在总等待窗口内循环
 * 长轮询（与 bind 共用实现，见 wait.c）。
 */
#include "send.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ilink.h"
#include "third_party/yyjson/yyjson.h"
#include "util.h"

#define EXIT_ERR 1

/* post_message 的返回状态 */
#define POST_OK 0
#define POST_API_FAIL 1
#define POST_ERROR (-1)
#define POST_TOKEN (-2)

/* 从 JSON 对象取字符串字段，不存在或类型不符返回 NULL */
static const char *jstr(yyjson_val *obj, const char *key)
{
    yyjson_val *v = yyjson_obj_get(obj, key);
    return (v != NULL && yyjson_is_str(v)) ? yyjson_get_str(v) : NULL;
}

/* 读取响应里的 ret，缺省视为 0 */
static int json_ret(yyjson_doc *doc)
{
    yyjson_val *v = yyjson_obj_get(yyjson_doc_get_root(doc), "ret");
    return (v != NULL && yyjson_is_int(v)) ? (int)yyjson_get_int(v) : 0;
}

/* 构造 sendmessage 报文；字段缺一不可，否则服务端不投递 */
static char *build_send_body(const WxConf *c, const char *text)
{
    const char *ver = c->channel_version[0] != '\0' ? c->channel_version
                                                    : WXPUSH_CHANNEL_VERSION;
    yyjson_mut_doc *md = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root;
    yyjson_mut_val *msg;
    yyjson_mut_val *items;
    yyjson_mut_val *item;
    yyjson_mut_val *text_item;
    yyjson_mut_val *base_info;
    char client_id[33];
    char *body;

    if (md == NULL) {
        return NULL;
    }
    root = yyjson_mut_obj(md);
    msg = yyjson_mut_obj(md);
    items = yyjson_mut_arr(md);
    item = yyjson_mut_obj(md);
    text_item = yyjson_mut_obj(md);
    base_info = yyjson_mut_obj(md);
    wx_rand_hex(client_id, 16);

    yyjson_mut_doc_set_root(md, root);
    yyjson_mut_obj_add_str(md, msg, "from_user_id", "");
    yyjson_mut_obj_add_str(md, msg, "to_user_id", c->to_user_id);
    yyjson_mut_obj_add_str(md, msg, "client_id", client_id);
    yyjson_mut_obj_add_int(md, msg, "message_type", 2);
    yyjson_mut_obj_add_int(md, msg, "message_state", 2);
    yyjson_mut_obj_add_str(md, msg, "context_token", c->context_token);
    yyjson_mut_obj_add_val(md, msg, "item_list", items);
    yyjson_mut_arr_add_val(items, item);
    yyjson_mut_obj_add_int(md, item, "type", 1);
    yyjson_mut_obj_add_val(md, item, "text_item", text_item);
    yyjson_mut_obj_add_str(md, text_item, "text", text);
    yyjson_mut_obj_add_val(md, root, "msg", msg);
    yyjson_mut_obj_add_val(md, root, "base_info", base_info);
    yyjson_mut_obj_add_str(md, base_info, "channel_version", ver);

    body = yyjson_mut_write(md, 0, NULL);
    yyjson_mut_doc_free(md);
    return body;
}

/* 发送一次已构造好的报文，失败时填 err */
static int post_message(WxConf *c, const char *body, char *err, size_t errlen)
{
    yyjson_doc *doc = NULL;
    int ret;

    if (wx_ilink_post_json(c, "ilink/bot/sendmessage", body, 20000, &doc, err,
                           errlen) != 0) {
        return POST_ERROR;
    }
    ret = json_ret(doc);
    if (ret == -14) {
        snprintf(err, errlen, "bot_token 已失效（ret=-14）");
        yyjson_doc_free(doc);
        return POST_TOKEN;
    }
    if (ret != 0) {
        const char *emsg = jstr(yyjson_doc_get_root(doc), "errmsg");
        if (ret == -2) {
            char age[48];
            long long age_ms;

            if (c->context_token_at > 0) {
                age_ms = wx_now_ms() - c->context_token_at;
                if (age_ms < 0) {
                    snprintf(age, sizeof(age), "%s", "刷新时间未知");
                } else {
                    snprintf(age, sizeof(age), "%lld 秒前刷新",
                             age_ms / 1000);
                }
            } else {
                snprintf(age, sizeof(age), "%s", "刷新时间未知");
            }
            snprintf(err, errlen,
                     "发送失败：ret=-2 errmsg=%s（通常是 context_token "
                     "缺失或已过期；当前凭据%s）",
                     emsg != NULL ? emsg : "", age);
        } else {
            snprintf(err, errlen, "发送失败：ret=%d errmsg=%s", ret,
                     emsg != NULL ? emsg : "");
        }
        yyjson_doc_free(doc);
        return POST_API_FAIL;
    }
    yyjson_doc_free(doc);
    return POST_OK;
}

static int conf_has_session(const WxConf *c)
{
    return c->bot_token[0] != '\0' && c->to_user_id[0] != '\0' &&
           c->context_token[0] != '\0';
}

/* 发送前读取 daemon 刚写回的最新会话状态，同时保留刚取得的未落盘凭据 */
static int reload_shared_conf(WxConf *c, char *err, size_t errlen)
{
    WxConf latest;

    if (wx_conf_load(&latest) != 0) {
        if (conf_has_session(c)) {
            return 0;
        }
        snprintf(err, errlen, "读取会话配置失败");
        return -1;
    }
    if (c->bot_token[0] != '\0' && latest.bot_token[0] != '\0' &&
        strcmp(c->bot_token, latest.bot_token) != 0) {
        *c = latest;
    } else if (conf_has_session(&latest) &&
               (!conf_has_session(c) ||
                latest.context_token_at >= c->context_token_at)) {
        *c = latest;
    }
    if (!conf_has_session(c)) {
        snprintf(err, errlen,
                 "缺少会话凭据：请先在微信里给 ClawBot 发一条消息");
        return -1;
    }
    return 0;
}

/* 发送单条文本；业务失败时刷新 token 并重发一次 */
int wx_ilink_send(WxConf *c, const char *text, char *err, size_t errlen)
{
    char sent_bot[WX_TOKEN_MAX];
    char sent_user[WX_WXID_MAX];
    char sent_context[WX_CTX_MAX];
    char *body;
    int rc;

    if (reload_shared_conf(c, err, errlen) != 0) {
        return WX_ILINK_ERR;
    }
    snprintf(sent_bot, sizeof(sent_bot), "%s", c->bot_token);
    snprintf(sent_user, sizeof(sent_user), "%s", c->to_user_id);
    snprintf(sent_context, sizeof(sent_context), "%s", c->context_token);
    body = build_send_body(c, text);
    if (body == NULL) {
        snprintf(err, errlen, "构造发送请求失败");
        return WX_ILINK_ERR;
    }
    rc = post_message(c, body, err, errlen);
    free(body);
    if (rc == POST_OK) {
        return WX_ILINK_OK;
    }
    if (rc == POST_ERROR) {
        return WX_ILINK_ERR; /* 网络/HTTP 错误不重试 */
    }
    if (rc == POST_TOKEN) {
        return WX_ILINK_TOKEN_EXPIRED;
    }

    /* 业务失败：完整刷新一次，拿到新 token 后重发一次 */
    {
        char rerr[512] = "";
        int got = 0;
        int rrc = wx_ilink_poll(c, 40000, &got, NULL, rerr, sizeof(rerr));

        if (rrc == WX_ILINK_TOKEN_EXPIRED) {
            snprintf(err, errlen, "bot_token 已失效（ret=-14）");
            return WX_ILINK_TOKEN_EXPIRED;
        }
        {
            int creds_changed =
                strcmp(c->bot_token, sent_bot) != 0 ||
                strcmp(c->to_user_id, sent_user) != 0 ||
                strcmp(c->context_token, sent_context) != 0;
            int refreshed = (rrc == WX_ILINK_OK && got) ||
                            ((rrc == WX_ILINK_NO_MSG || rrc == WX_ILINK_TIMEOUT) &&
                             creds_changed);

            if (!refreshed) {
                if (strstr(err, "ret=-2") != NULL) {
                    size_t used = strlen(err);

                    if (used < errlen) {
                        snprintf(err + used, errlen - used,
                                 "；刷新会话凭据失败：%s。请在微信里给 "
                                 "ClawBot 发一条消息，并检查 daemon 日志是否有 "
                                 "DNS/网络错误",
                                 rerr[0] != '\0' ? rerr : "没有收到可用消息");
                    }
                }
                return WX_ILINK_ERR;
            }
        }
        body = build_send_body(c, text);
        if (body == NULL) {
            snprintf(err, errlen, "构造发送请求失败");
            return WX_ILINK_ERR;
        }
        rc = post_message(c, body, err, errlen);
        free(body);
        if (rc == POST_OK) {
            return WX_ILINK_OK;
        }
        if (rc == POST_TOKEN) {
            return WX_ILINK_TOKEN_EXPIRED;
        }
        if (rc == POST_API_FAIL && strstr(err, "ret=-2") != NULL) {
            size_t used = strlen(err);

            if (used < errlen) {
                snprintf(err + used, errlen - used,
                         "；刷新后仍失败，请在微信里给 ClawBot 发一条新消息");
            }
        }
        return WX_ILINK_ERR;
    }
}

/* 按 4000 字节上限切分并逐条发送 */
int wx_send_text(WxConf *c, const char *text)
{
    size_t total = strlen(text);
    size_t off = 0;
    int sent = 0;

    do {
        size_t n = wx_utf8_clip(text + off, total - off, WXPUSH_MAX_TEXT);
        char err[512] = "";
        char *chunk;
        int rc;

        if (n == 0) {
            break;
        }
        chunk = malloc(n + 1);
        if (chunk == NULL) {
            fprintf(stderr, "错误：内存不足\n");
            return EXIT_ERR;
        }
        memcpy(chunk, text + off, n);
        chunk[n] = '\0';
        rc = wx_ilink_send(c, chunk, err, sizeof(err));
        free(chunk);
        if (rc == WX_ILINK_TOKEN_EXPIRED) {
            fprintf(stderr, "bot_token 已失效，请重新运行 wxpush login\n");
            return EXIT_ERR;
        }
        if (rc != WX_ILINK_OK) {
            fprintf(stderr, "%s\n", err);
            return EXIT_ERR;
        }
        sent++;
        off += n;
    } while (off < total);

    if (sent == 0) {
        fprintf(stderr, "错误：内容为空\n");
        return EXIT_ERR;
    }
    printf("已发送\n");
    return 0;
}

/*
 * 确保有可用的 context_token。协议要求先有用户发来的消息才有会话凭据，
 * 因此这里在总等待窗口内循环长轮询（默认 60 秒，与 bind 共用同一套逻辑）。
 */
int wx_send_ensure_context(WxConf *c)
{
    char err[512] = "";
    int got = 0;
    int rc;

    if (c->context_token[0] != '\0' && c->to_user_id[0] != '\0') {
        return 0;
    }
    printf("还没有会话凭据：请在微信里给 ClawBot 发任意一条消息，"
           "正在等待（默认最多 60 秒）…\n");
    fflush(stdout);
    rc = wx_ilink_bind(c, 0, &got, err, sizeof(err));
    if (rc == WX_ILINK_TOKEN_EXPIRED) {
        fprintf(stderr, "bot_token 已失效，请重新运行 wxpush login\n");
        return -1;
    }
    if (rc == WX_ILINK_ERR) {
        fprintf(stderr, "获取会话凭据失败：%s\n", err);
        return -1;
    }
    if (rc != WX_ILINK_OK || !got) {
        fprintf(stderr,
                "没有收到消息：请先在微信里给 ClawBot 发一条任意消息，"
                "再重新运行本命令\n");
        return -1;
    }
    return 0;
}
