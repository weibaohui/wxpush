/*
 * send.c —— send 子命令与 sendmessage 报文构造。
 *
 * 协议约束：单条文本 4000 字符以内，超过则按 UTF-8 安全边界切分后依次发送；
 * 每次发送都必须带 context_token，否则服务端返回 HTTP 200 但不投递。
 */
#include "send.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "conf.h"
#include "ilink.h"
#include "third_party/yyjson/yyjson.h"
#include "util.h"

#define EXIT_ERR 1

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

/* 构造并发送一条 sendmessage；字段缺一不可，否则不会被投递 */
int wx_ilink_send(WxConf *c, const char *text, char *err, size_t errlen)
{
    const char *ver = c->channel_version[0] != '\0' ? c->channel_version
                                                    : WXPUSH_CHANNEL_VERSION;
    yyjson_mut_doc *md = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(md);
    yyjson_mut_val *msg = yyjson_mut_obj(md);
    yyjson_mut_val *items = yyjson_mut_arr(md);
    yyjson_mut_val *item = yyjson_mut_obj(md);
    yyjson_mut_val *text_item = yyjson_mut_obj(md);
    yyjson_mut_val *base_info = yyjson_mut_obj(md);
    yyjson_doc *doc = NULL;
    char client_id[33];
    char *body;
    int ret;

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
    if (body == NULL) {
        snprintf(err, errlen, "构造发送请求失败");
        return WX_ILINK_ERR;
    }

    if (wx_ilink_post_json(c, "ilink/bot/sendmessage", body, 20, &doc, err,
                           errlen) != 0) {
        free(body);
        return WX_ILINK_ERR;
    }
    free(body);

    ret = json_ret(doc);
    if (ret == -14) {
        snprintf(err, errlen, "bot_token 已失效（ret=-14）");
        yyjson_doc_free(doc);
        return WX_ILINK_TOKEN_EXPIRED;
    }
    if (ret != 0) {
        const char *emsg = jstr(yyjson_doc_get_root(doc), "errmsg");
        snprintf(err, errlen, "发送失败：ret=%d errmsg=%s", ret,
                 emsg != NULL ? emsg : "");
        yyjson_doc_free(doc);
        return WX_ILINK_ERR;
    }
    yyjson_doc_free(doc);
    return WX_ILINK_OK;
}

/*
 * 确保有可用的 context_token。协议要求先有用户发来的消息才有会话凭据，
 * 因此这里主动拉一次 getupdates（最多 40 秒）。
 */
static int ensure_context(WxConf *c)
{
    char err[512] = "";
    int got = 0;
    int rc;

    if (c->context_token[0] != '\0' && c->to_user_id[0] != '\0') {
        return 0;
    }
    printf("还没有会话凭据：请在微信里给 ClawBot 发任意一条消息，"
           "正在等待（最多 40 秒）…\n");
    fflush(stdout);
    rc = wx_ilink_bind(c, 40, &got, err, sizeof(err));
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

/* 按 4000 字节上限切分并逐条发送 */
static int send_all(WxConf *c, const char *text)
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

/* 把标题与正文合成最终文本 */
static char *compose(const char *title, const char *text)
{
    size_t n;
    char *out;

    if (title == NULL || title[0] == '\0') {
        return strdup(text);
    }
    n = strlen(title) + strlen(text) + 2;
    out = malloc(n);
    if (out != NULL) {
        snprintf(out, n, "%s\n%s", title, text);
    }
    return out;
}

int wx_cmd_send(int argc, char **argv)
{
    const char *title = NULL;
    const char *text = NULL;
    char *stdin_text = NULL;
    char *composed;
    WxConf c;
    int i;

    for (i = 0; i < argc; i++) {
        if ((strcmp(argv[i], "-t") == 0 || strcmp(argv[i], "--title") == 0) &&
            i + 1 < argc) {
            title = argv[++i];
        } else if (text == NULL) {
            text = argv[i];
        } else {
            fprintf(stderr, "提示：只接受一段内容，多余参数已忽略\n");
            break;
        }
    }

    /* 先检查登录态，保证未登录时给出最直接的提示 */
    if (wx_conf_load(&c) != 0) {
        fprintf(stderr, "错误：无法定位配置目录\n");
        return EXIT_ERR;
    }
    if (c.bot_token[0] == '\0') {
        fprintf(stderr, "还没登录，请先运行 wxpush login\n");
        return EXIT_ERR;
    }

    if (text == NULL) {
        if (isatty(STDIN_FILENO)) {
            fprintf(stderr,
                    "缺少内容：wxpush send \"内容\" 或 echo ... | wxpush send\n");
            return EXIT_ERR;
        }
        stdin_text = wx_read_stdin();
        if (stdin_text == NULL) {
            fprintf(stderr, "错误：读取标准输入失败\n");
            return EXIT_ERR;
        }
        wx_rtrim(stdin_text);
        text = stdin_text;
    }
    if (text[0] == '\0') {
        fprintf(stderr, "错误：内容为空\n");
        free(stdin_text);
        return EXIT_ERR;
    }

    composed = compose(title, text);
    free(stdin_text);
    if (composed == NULL) {
        fprintf(stderr, "错误：内存不足\n");
        return EXIT_ERR;
    }

    if (ensure_context(&c) != 0) {
        free(composed);
        return EXIT_ERR;
    }
    i = send_all(&c, composed);
    free(composed);
    return i;
}
