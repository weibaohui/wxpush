/*
 * send.c —— sendmessage 报文构造与发送策略。
 *
 * 默认直接用配置里缓存的 context_token 发送，发送前不做任何 getupdates，
 * 保证零额外延迟。仅当 sendmessage 返回业务失败（ret != 0 且非 -14）时，
 * 完整拉一次 getupdates（默认最多 40 秒，WXPUSH_REFRESH_TIMEOUT_MS 可覆盖）
 * 刷新 context_token / to_user_id，再重发一次；仍失败则以退出码 1 结束并
 * 打印 ret 与 errmsg。
 * ret == -14 表示 bot_token 失效，直接提示重新登录，不重试。
 * 刷新与重试各最多一次，绝不循环。
 * 重发前核对 bot_token / to_user_id 是否仍与首次发送一致：只有同一会话的
 * context_token 更新才用于继续原发送；会话已切换或凭据不完整时报错不重发。
 * 缺少 context_token 时由 wx_send_ensure_context 在总等待窗口内循环
 * 长轮询（与 bind 共用实现，见 wait.c）。
 *
 * 媒体消息复用同一套发送/刷新策略：上传只做一次，业务失败重发同一个
 * 已上传的 CDN 引用，不重复上传。
 */
#define _POSIX_C_SOURCE 200809L

#include "send.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ilink.h"
#include "third_party/yyjson/yyjson.h"
#include "util.h"

#define EXIT_ERR 1
#define SEND_NET_ATTEMPTS 3
#define SEND_NET_RETRY_MS 300L
#define DEFAULT_SEND_TIMEOUT_MS 20000L
#define DEFAULT_REFRESH_TIMEOUT_MS 40000L

/* post_message 的返回状态 */
#define POST_OK 0
#define POST_API_FAIL 1
#define POST_ERROR (-1)
#define POST_TOKEN (-2)

/* 毫秒级睡眠，兼容 C99 + POSIX */
static void sleep_ms(long ms)
{
    struct timespec ts;

    if (ms <= 0) {
        return;
    }
    ts.tv_sec = (time_t)(ms / 1000);
    ts.tv_nsec = (long)((ms % 1000) * 1000000L);
    nanosleep(&ts, NULL);
}

/*
 * 仅连接/DNS/传输中断等网络错误才重试；HTTP 4xx/5xx、业务失败、
 * token 失效以及请求体已上传后的客户端超时（"请求超时"）都不重试。
 */
static int is_transport_error(const char *err)
{
    static const char NET_PREFIX[] = "网络错误：";

    if (err == NULL || err[0] == '\0') {
        return 0;
    }
    return strncmp(err, NET_PREFIX, sizeof(NET_PREFIX) - 1) == 0;
}

static void format_transport_error(char *out, size_t cap, const char *raw,
                                   int attempts)
{
    const char *base = raw;

    if (raw == NULL || raw[0] == '\0') {
        base = "网络错误：请求失败";
    } else if (strcmp(raw, "请求超时") == 0) {
        base = "网络错误：请求超时（curl code=28）";
    }
    if (attempts > 1) {
        snprintf(out, cap, "%s（已尝试 %d 次）", base, attempts);
    } else {
        snprintf(out, cap, "%s", base);
    }
}

/* 从 JSON 对象取字符串字段，不存在或类型不符返回 NULL */
static const char *jstr(yyjson_val *obj, const char *key)
{
    yyjson_val *v = yyjson_obj_get(obj, key);
    return (v != NULL && yyjson_is_str(v)) ? yyjson_get_str(v) : NULL;
}

/* 读取响应里的整数；不存在或类型不符返回 0 */
static int jint(yyjson_val *obj, const char *key)
{
    yyjson_val *v = yyjson_obj_get(obj, key);
    return (v != NULL && yyjson_is_int(v)) ? (int)yyjson_get_int(v) : 0;
}

/* 构造 CDNMedia 引用：aes_key 按官方发送端做法为 base64(hex 字符串) */
static yyjson_mut_val *build_media_ref(yyjson_mut_doc *md,
                                       const WxSendItem *item)
{
    yyjson_mut_val *media = yyjson_mut_obj(md);

    yyjson_mut_obj_add_str(md, media, "encrypt_query_param",
                           item->encrypt_query_param != NULL
                               ? item->encrypt_query_param
                               : "");
    yyjson_mut_obj_add_str(md, media, "aes_key",
                           item->aes_key_b64 != NULL ? item->aes_key_b64 : "");
    yyjson_mut_obj_add_int(md, media, "encrypt_type", 1);
    return media;
}

/* 构造 sendmessage 报文；字段缺一不可，否则服务端不投递 */
static char *build_send_body(const WxConf *c, const WxSendItem *item)
{
    const char *ver = c->channel_version[0] != '\0' ? c->channel_version
                                                    : WXPUSH_CHANNEL_VERSION;
    yyjson_mut_doc *md = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root;
    yyjson_mut_val *msg;
    yyjson_mut_val *items;
    yyjson_mut_val *it;
    yyjson_mut_val *base_info;
    char client_id[33];
    char lenbuf[32];
    char *body;

    if (md == NULL) {
        return NULL;
    }
    root = yyjson_mut_obj(md);
    msg = yyjson_mut_obj(md);
    items = yyjson_mut_arr(md);
    it = yyjson_mut_obj(md);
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
    yyjson_mut_arr_add_val(items, it);
    yyjson_mut_obj_add_int(md, it, "type", item->type);

    switch (item->type) {
    case WX_ITEM_TEXT: {
        yyjson_mut_val *text_item = yyjson_mut_obj(md);

        yyjson_mut_obj_add_val(md, it, "text_item", text_item);
        yyjson_mut_obj_add_str(md, text_item, "text",
                               item->text != NULL ? item->text : "");
        break;
    }
    case WX_ITEM_IMAGE: {
        yyjson_mut_val *image_item = yyjson_mut_obj(md);

        yyjson_mut_obj_add_val(md, it, "image_item", image_item);
        yyjson_mut_obj_add_val(md, image_item, "media",
                               build_media_ref(md, item));
        yyjson_mut_obj_add_int(md, image_item, "mid_size", item->cipher_size);
        break;
    }
    case WX_ITEM_VOICE: {
        yyjson_mut_val *voice_item = yyjson_mut_obj(md);

        yyjson_mut_obj_add_val(md, it, "voice_item", voice_item);
        yyjson_mut_obj_add_val(md, voice_item, "media",
                               build_media_ref(md, item));
        if (item->encode_type > 0) {
            yyjson_mut_obj_add_int(md, voice_item, "encode_type",
                                   item->encode_type);
        }
        if (item->sample_rate > 0) {
            yyjson_mut_obj_add_int(md, voice_item, "sample_rate",
                                   item->sample_rate);
        }
        if (item->bits_per_sample > 0) {
            yyjson_mut_obj_add_int(md, voice_item, "bits_per_sample",
                                   item->bits_per_sample);
        }
        if (item->playtime_ms > 0) {
            yyjson_mut_obj_add_int(md, voice_item, "playtime",
                                   item->playtime_ms);
        }
        break;
    }
    case WX_ITEM_FILE: {
        yyjson_mut_val *file_item = yyjson_mut_obj(md);

        snprintf(lenbuf, sizeof(lenbuf), "%lld", item->raw_size);
        yyjson_mut_obj_add_val(md, it, "file_item", file_item);
        yyjson_mut_obj_add_val(md, file_item, "media",
                               build_media_ref(md, item));
        yyjson_mut_obj_add_str(md, file_item, "file_name",
                               item->file_name != NULL ? item->file_name : "");
        yyjson_mut_obj_add_str(md, file_item, "len", lenbuf);
        break;
    }
    case WX_ITEM_VIDEO: {
        yyjson_mut_val *video_item = yyjson_mut_obj(md);

        yyjson_mut_obj_add_val(md, it, "video_item", video_item);
        yyjson_mut_obj_add_val(md, video_item, "media",
                               build_media_ref(md, item));
        yyjson_mut_obj_add_int(md, video_item, "video_size",
                               item->cipher_size);
        if (item->play_length_ms > 0) {
            yyjson_mut_obj_add_int(md, video_item, "play_length",
                                   item->play_length_ms);
        }
        break;
    }
    default:
        yyjson_mut_doc_free(md);
        return NULL;
    }

    yyjson_mut_obj_add_val(md, root, "msg", msg);
    yyjson_mut_obj_add_val(md, root, "base_info", base_info);
    yyjson_mut_obj_add_str(md, base_info, "channel_version", ver);

    body = yyjson_mut_write(md, 0, NULL);
    yyjson_mut_doc_free(md);
    return body;
}

/* 发送一次已构造好的报文，失败时填 err */
static int post_message_once(WxConf *c, const char *body, int *has_message_id,
                             char *err, size_t errlen)
{
    yyjson_doc *doc = NULL;
    yyjson_val *root;
    yyjson_val *mid;
    long timeout_ms = (long)wx_env_ms(
        "WXPUSH_SEND_TIMEOUT_MS", DEFAULT_SEND_TIMEOUT_MS, 1,
        WX_ENV_TIMEOUT_MAX_MS);
    int ret;
    int errcode;

    if (has_message_id != NULL) {
        *has_message_id = 0;
    }
    if (wx_ilink_post_json(c, "ilink/bot/sendmessage", body, timeout_ms, &doc,
                           err, errlen) != 0) {
        return POST_ERROR;
    }
    root = yyjson_doc_get_root(doc);
    ret = jint(root, "ret");
    errcode = jint(root, "errcode");
    if (ret == -14 || errcode == -14) {
        snprintf(err, errlen, "bot_token 已失效（ret=-14）");
        yyjson_doc_free(doc);
        return POST_TOKEN;
    }
    if (ret != 0 || (errcode != 0 && errcode != -14)) {
        const char *emsg = jstr(root, "errmsg");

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
        } else if (errcode != 0 && errcode != ret) {
            snprintf(err, errlen,
                     "发送失败：ret=%d errcode=%d errmsg=%s", ret, errcode,
                     emsg != NULL ? emsg : "");
        } else {
            snprintf(err, errlen, "发送失败：ret=%d errmsg=%s", ret,
                     emsg != NULL ? emsg : "");
        }
        yyjson_doc_free(doc);
        return POST_API_FAIL;
    }
    mid = yyjson_obj_get(root, "message_id");
    if (has_message_id != NULL && mid != NULL) {
        if (yyjson_is_str(mid) && yyjson_get_str(mid)[0] != '\0') {
            *has_message_id = 1;
        } else if (yyjson_is_uint(mid) && yyjson_get_uint(mid) != 0) {
            *has_message_id = 1;
        } else if (yyjson_is_sint(mid) && yyjson_get_sint(mid) != 0) {
            *has_message_id = 1;
        }
    }
    yyjson_doc_free(doc);
    return POST_OK;
}

/* 传输层网络错误做有界重试；API 业务/协议错误和 token 失效立即返回 */
static int post_message(WxConf *c, const char *body, int *has_message_id,
                        char *err, size_t errlen)
{
    char last[512] = "";
    int attempt;

    for (attempt = 1; attempt <= SEND_NET_ATTEMPTS; attempt++) {
        int rc = post_message_once(c, body, has_message_id, last,
                                   sizeof(last));

        if (rc != POST_ERROR) {
            snprintf(err, errlen, "%s", last);
            return rc;
        }
        if (strcmp(last, "请求超时") == 0) {
            snprintf(err, errlen,
                     "发送请求超时：请求体已上传，服务端可能已处理；"
                     "为避免重复投递不自动重试（curl code=28）");
            return rc;
        }
        if (!is_transport_error(last) || attempt == SEND_NET_ATTEMPTS) {
            format_transport_error(err, errlen, last,
                                   is_transport_error(last) ? attempt : 1);
            return rc;
        }
        fprintf(stderr,
                "警告：发送请求网络失败：%s（%d/%d 次，稍后重试）\n", last,
                attempt, SEND_NET_ATTEMPTS);
        sleep_ms(SEND_NET_RETRY_MS);
    }
    snprintf(err, errlen, "%s", last);
    return POST_ERROR;
}

static int conf_has_session(const WxConf *c)
{
    return c->bot_token[0] != '\0' && c->to_user_id[0] != '\0' &&
           c->context_token[0] != '\0';
}

/* 登录主体与收件人是否仍与首次发送时一致 */
static int session_matches(const WxConf *c, const char *bot_token,
                           const char *to_user_id)
{
    return c->bot_token[0] != '\0' && c->to_user_id[0] != '\0' &&
           strcmp(c->bot_token, bot_token) == 0 &&
           strcmp(c->to_user_id, to_user_id) == 0;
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

int wx_send_prepare(WxConf *c, char *err, size_t errlen)
{
    return reload_shared_conf(c, err, errlen);
}

/*
 * 刷新会话凭据：getupdates 遇到传输层网络错误时有界重试，
 * 总耗时仍受原来的 40 秒刷新窗口约束。
 */
static int poll_refresh_with_retry(WxConf *c, int *got, char *err,
                                   size_t errlen)
{
    long refresh_timeout_ms = (long)wx_env_ms(
        "WXPUSH_REFRESH_TIMEOUT_MS", DEFAULT_REFRESH_TIMEOUT_MS, 1,
        WX_ENV_TIMEOUT_MAX_MS);
    long long deadline = wx_now_ms() + (long long)refresh_timeout_ms;
    char last[512] = "";
    int attempt;

    *got = 0;
    for (attempt = 1; attempt <= SEND_NET_ATTEMPTS; attempt++) {
        long remaining = (long)(deadline - wx_now_ms());
        int rc;

        if (remaining <= 0) {
            snprintf(err, errlen, "刷新会话凭据超时");
            return WX_ILINK_TIMEOUT;
        }
        rc = wx_ilink_poll(c, remaining, deadline, got, NULL, last,
                           sizeof(last));
        if (rc != WX_ILINK_ERR || !is_transport_error(last) ||
            attempt == SEND_NET_ATTEMPTS) {
            if (rc == WX_ILINK_ERR && is_transport_error(last) &&
                attempt > 1) {
                format_transport_error(err, errlen, last, attempt);
            } else {
                snprintf(err, errlen, "%s", last);
            }
            return rc;
        }
        {
            long backoff = SEND_NET_RETRY_MS;
            long left = (long)(deadline - wx_now_ms());

            if (left <= backoff) {
                format_transport_error(err, errlen, last, attempt);
                return rc;
            }
            fprintf(stderr,
                    "警告：刷新会话凭据网络失败：%s（%d/%d 次，稍后重试）\n",
                    last, attempt, SEND_NET_ATTEMPTS);
            sleep_ms(backoff);
        }
    }
    snprintf(err, errlen, "%s", last);
    return WX_ILINK_ERR;
}

/*
 * 刷新轮询为空/超时/等锁/出错时，检查磁盘是否有其它进程写入的新凭据：
 *   1  同一会话（bot_token/to_user_id 相同）的新 context_token，已采用；
 *   0  没有可采用的更新；
 *  -1  磁盘上的登录主体或收件人已切换，不能继续原发送。
 */
static int adopt_newer_shared_conf(WxConf *c, const char *sent_bot,
                                   const char *sent_user,
                                   const char *sent_context)
{
    WxConf latest;

    if (wx_conf_load(&latest) != 0) {
        return 0;
    }
    if (latest.bot_token[0] != '\0' &&
        strcmp(latest.bot_token, sent_bot) != 0) {
        return -1;
    }
    if (latest.to_user_id[0] != '\0' &&
        strcmp(latest.to_user_id, sent_user) != 0) {
        return -1;
    }
    if (conf_has_session(&latest) &&
        strcmp(latest.context_token, sent_context) != 0) {
        *c = latest;
        return 1;
    }
    return 0;
}

static void append_refresh_diag(char *err, size_t errlen, const char *rerr,
                                int rrc)
{
    const char *detail =
        (rerr != NULL && rerr[0] != '\0') ? rerr : "没有收到可用消息";
    size_t used = strlen(err);

    if (used >= errlen) {
        return;
    }
    if (rrc == WX_ILINK_TIMEOUT) {
        snprintf(err + used, errlen - used,
                 "；刷新会话凭据失败：长轮询超时，未收到新消息（%s）。"
                 "请稍后重试，或在微信里给 ClawBot 发一条消息",
                 detail);
    } else if (rrc == WX_ILINK_LOCK_TIMEOUT) {
        snprintf(err + used, errlen - used,
                 "；刷新会话凭据失败：%s。请检查是否有其它 wxpush 进程长期"
                 "占用配置锁",
                 detail);
    } else if (rrc == WX_ILINK_UNCOMMITTED) {
        snprintf(err + used, errlen - used,
                 "；刷新会话凭据失败：%s。已收到消息，但会话状态未保存到"
                 "磁盘，仅保留在内存中；请稍后重试或重新运行 wxpush bind",
                 detail);
    } else if (is_transport_error(detail)) {
        snprintf(err + used, errlen - used,
                 "；刷新会话凭据失败：%s。请检查网络/DNS、base_url 或 daemon "
                 "日志后重试",
                 detail);
    } else if (rrc == WX_ILINK_ERR) {
        snprintf(err + used, errlen - used,
                 "；刷新会话凭据失败：%s（协议或服务端业务错误）", detail);
    } else {
        snprintf(err + used, errlen - used,
                 "；刷新会话凭据失败：%s。请在微信里给 ClawBot 发一条消息，"
                 "并检查 daemon 日志是否有 DNS/网络错误",
                 detail);
    }
}

int wx_send_item(WxConf *c, const WxSendItem *item, int *has_message_id,
                 char *err, size_t errlen)
{
    char sent_bot[WX_TOKEN_MAX];
    char sent_user[WX_WXID_MAX];
    char sent_context[WX_CTX_MAX];
    char *body;
    int rc;

    if (has_message_id != NULL) {
        *has_message_id = 0;
    }
    if (reload_shared_conf(c, err, errlen) != 0) {
        return WX_ILINK_ERR;
    }
    snprintf(sent_bot, sizeof(sent_bot), "%s", c->bot_token);
    snprintf(sent_user, sizeof(sent_user), "%s", c->to_user_id);
    snprintf(sent_context, sizeof(sent_context), "%s", c->context_token);
    body = build_send_body(c, item);
    if (body == NULL) {
        snprintf(err, errlen, "构造发送请求失败");
        return WX_ILINK_ERR;
    }
    rc = post_message(c, body, has_message_id, err, errlen);
    free(body);
    if (rc == POST_OK) {
        return WX_ILINK_OK;
    }
    if (rc == POST_ERROR) {
        return WX_ILINK_ERR; /* 传输重试已耗尽或 HTTP/协议错误 */
    }
    if (rc == POST_TOKEN) {
        return WX_ILINK_TOKEN_EXPIRED;
    }

    /*
     * 业务失败：完整刷新一次，拿到新 token 后重发一次。
     * 无论刷新返回成功、空响应、超时、等锁还是协议/网络错误，只要内存
     * 或磁盘已有更新的会话凭据就重发一次；没有新凭据时不重复投递旧凭据。
     */
    {
        char rerr[512] = "";
        char second_err[512] = "";
        int got = 0;
        int rrc = poll_refresh_with_retry(c, &got, rerr, sizeof(rerr));
        int creds_changed;
        int refreshed;
        int adopt_rc = 0;

        if (rrc == WX_ILINK_TOKEN_EXPIRED) {
            snprintf(err, errlen, "bot_token 已失效（ret=-14）");
            return WX_ILINK_TOKEN_EXPIRED;
        }
        /*
         * 重发只能继续原会话：刷新期间若登录主体或收件人已切换，
         * 不得把原内容改发给新会话。
         */
        if (!session_matches(c, sent_bot, sent_user)) {
            snprintf(err, errlen,
                     "发送失败：刷新期间登录会话已切换（bot_token 或收件人"
                     "已变化），原内容未重发；请确认当前会话后重新运行 "
                     "wxpush send");
            return WX_ILINK_ERR;
        }
        creds_changed = strcmp(c->context_token, sent_context) != 0;
        refreshed = (rrc == WX_ILINK_OK && got);
        if (!refreshed) {
            adopt_rc = adopt_newer_shared_conf(c, sent_bot, sent_user,
                                               sent_context);
            if (adopt_rc < 0) {
                snprintf(err, errlen,
                         "发送失败：刷新期间磁盘上的登录会话已切换（"
                         "bot_token 或收件人已变化），原内容未重发；请确认"
                         "当前会话后重新运行 wxpush send");
                return WX_ILINK_ERR;
            }
            if (adopt_rc > 0 || creds_changed) {
                refreshed = 1;
            }
        }
        if (!refreshed) {
            append_refresh_diag(err, errlen, rerr, rrc);
            return WX_ILINK_ERR;
        }
        if (!conf_has_session(c)) {
            snprintf(err, errlen,
                     "发送失败：刷新后会话凭据不完整，原内容未重发；"
                     "请在微信里给 ClawBot 发一条消息，或重新运行 "
                     "wxpush login");
            return WX_ILINK_ERR;
        }
        body = build_send_body(c, item);
        if (body == NULL) {
            snprintf(err, errlen, "构造发送请求失败");
            return WX_ILINK_ERR;
        }
        rc = post_message(c, body, has_message_id, second_err,
                          sizeof(second_err));
        free(body);
        if (rc == POST_OK) {
            return WX_ILINK_OK;
        }
        if (rc == POST_ERROR) {
            snprintf(err, errlen, "刷新后重发失败：%s", second_err);
            return WX_ILINK_ERR;
        }
        if (rc == POST_TOKEN) {
            snprintf(err, errlen, "%s", second_err);
            return WX_ILINK_TOKEN_EXPIRED;
        }
        snprintf(err, errlen, "%s", second_err);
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

/* 发送单条文本；业务失败时刷新 token 并重发一次 */
int wx_ilink_send(WxConf *c, const char *text, char *err, size_t errlen)
{
    WxSendItem item;

    memset(&item, 0, sizeof(item));
    item.type = WX_ITEM_TEXT;
    item.text = text;
    return wx_send_item(c, &item, NULL, err, errlen);
}

/* 按 4000 字节上限切分并逐条发送 */
int wx_send_text(WxConf *c, const char *text)
{
    size_t total = strlen(text);
    size_t off = 0;
    int sent = 0;

    do {
        size_t n = wx_utf8_clip(text + off, total - off, WXPUSH_MAX_TEXT);
        char err[1024] = "";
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
    char err[1024] = "";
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
    if (rc == WX_ILINK_UNCOMMITTED) {
        if (conf_has_session(c)) {
            fprintf(stderr,
                    "警告：已收到消息，但会话凭据未能保存到磁盘，仅使用当前"
                    "进程内存中的凭据继续发送；如需其它命令或重启后使用，"
                    "请稍后重新运行 wxpush bind\n");
            return 0;
        }
        fprintf(stderr, "获取会话凭据失败：%s\n", err);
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
