#ifndef WXPUSH_ILINK_H
#define WXPUSH_ILINK_H

#include <stddef.h>

#include "conf.h"

/* 前置声明，避免头文件暴露 yyjson 完整定义 */
struct yyjson_doc;

/* 返回值约定 */
#define WX_ILINK_OK 0
#define WX_ILINK_NO_MSG 1      /* getupdates 没有可用的用户消息 */
#define WX_ILINK_ERR (-1)      /* 网络 / 协议错误 */
#define WX_ILINK_TOKEN_EXPIRED (-2) /* ret == -14，需要重新登录 */

/* 与腾讯 npm 包 @tencent-weixin/openclaw-weixin 2.4.10 对齐 */
#define WXPUSH_CHANNEL_VERSION "2.4.10"
/* 单条文本上限（字符/字节安全切分在 main 里完成） */
#define WXPUSH_MAX_TEXT 4000

/*
 * 扫码登录：取二维码、在终端展示、轮询扫码状态，成功后把
 * bot_token / baseurl 写回 c 并落盘。png_path 非空时额外导出 PNG。
 * 返回 WX_ILINK_OK 或 WX_ILINK_ERR。
 */
int wx_ilink_login(WxConf *c, const char *png_path);

/*
 * 向指定 base 发起一次 GET 并解析 JSON（供登录流程使用）。
 * 成功返回 0，*doc 由调用方 yyjson_doc_free。
 */
int wx_ilink_get_json(const WxConf *c, const char *base, const char *endpoint,
                      long timeout, struct yyjson_doc **doc, char *err,
                      size_t errlen);

/*
 * 向 c->base_url 发起一次带鉴权的 POST 并解析 JSON。
 * 约定同 wx_ilink_get_json。
 */
int wx_ilink_post_json(const WxConf *c, const char *endpoint, const char *body,
                       long timeout, struct yyjson_doc **doc, char *err,
                       size_t errlen);

/*
 * 拉一次 getupdates，保存 context_token / to_user_id / 游标。
 * got 置 1 表示拿到了可用消息。
 * 返回 WX_ILINK_OK / WX_ILINK_NO_MSG / WX_ILINK_TOKEN_EXPIRED / WX_ILINK_ERR。
 */
int wx_ilink_poll(WxConf *c, int timeout_s, int *got, char *err,
                  size_t errlen);

/*
 * bind 与 poll 相同，只是错误文案更贴近首次绑定场景。
 */
int wx_ilink_bind(WxConf *c, int timeout_s, int *got, char *err,
                  size_t errlen);

/*
 * 发送一条文本（调用方保证不超过 4000 字节）。
 * 返回 WX_ILINK_OK / WX_ILINK_TOKEN_EXPIRED / WX_ILINK_ERR。
 */
int wx_ilink_send(WxConf *c, const char *text, char *err, size_t errlen);

/*
 * 常驻长轮询，持续刷新 context_token。
 * 返回 WX_ILINK_OK（收到信号退出）或 WX_ILINK_TOKEN_EXPIRED。
 */
int wx_ilink_daemon(WxConf *c, int interval_s);

#endif /* WXPUSH_ILINK_H */
