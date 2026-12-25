#ifndef WXPUSH_ILINK_H
#define WXPUSH_ILINK_H

#include <stddef.h>

#include "conf.h"

/* 前置声明，避免头文件暴露 yyjson 完整定义 */
struct yyjson_doc;

/* 返回值约定 */
#define WX_ILINK_OK 0
#define WX_ILINK_NO_MSG 1      /* getupdates 没有可用的用户消息 */
#define WX_ILINK_TIMEOUT 2     /* 客户端长轮询超时（视为空响应） */
#define WX_ILINK_LOCK_TIMEOUT 3 /* 等待轮询锁超出调用方超时预算 */
#define WX_ILINK_UNCOMMITTED 4 /* 已收到消息，但会话状态未能写入磁盘 */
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
 * timeout_ms 为请求超时（毫秒）。成功返回 0，*doc 由调用方 yyjson_doc_free。
 */
int wx_ilink_get_json(const WxConf *c, const char *base, const char *endpoint,
                      long timeout_ms, struct yyjson_doc **doc, char *err,
                      size_t errlen);

/*
 * 向 c->base_url 发起一次带鉴权的 POST 并解析 JSON。
 * 约定同 wx_ilink_get_json。
 */
int wx_ilink_post_json(const WxConf *c, const char *endpoint, const char *body,
                       long timeout_ms, struct yyjson_doc **doc, char *err,
                       size_t errlen);

/*
 * 拉一次 getupdates，保存 context_token / to_user_id / 游标。
 * timeout_ms 为本次长轮询超时（毫秒）；outer_deadline_ms 为调用方总窗口的
 * 绝对截止时间（wx_now_ms 基准），<=0 表示没有总窗口（写回锁最多等 5 秒），
 * 否则写回锁等待收敛到该截止时间。
 * next_poll_ms 非空时写入服务端返回的 longpolling_timeout_ms（>0 才写入，
 * 否则置 0）。
 * got 置 1 表示拿到了可用消息（包括已收到但未能落盘的 WX_ILINK_UNCOMMITTED）。
 * 返回 WX_ILINK_OK / WX_ILINK_NO_MSG / WX_ILINK_TIMEOUT /
 *      WX_ILINK_LOCK_TIMEOUT / WX_ILINK_UNCOMMITTED /
 *      WX_ILINK_TOKEN_EXPIRED / WX_ILINK_ERR。
 */
int wx_ilink_poll(WxConf *c, long timeout_ms, long long outer_deadline_ms,
                  int *got, long *next_poll_ms, char *err, size_t errlen);

/*
 * 在总等待窗口内循环调用 wx_ilink_poll，直到拿到消息或窗口结束。
 * window_ms <= 0 时依次取 WXPUSH_BIND_WAIT_MS / 默认 60 秒。
 * 单次长轮询默认 35 秒，并跟随响应的 longpolling_timeout_ms；客户端超时
 * 或等待会话锁超时视为空响应继续，普通错误等 2 秒重试
 * （WXPUSH_RETRY_MS 可覆盖）。
 * 返回 WX_ILINK_OK（*got == 1）、WX_ILINK_NO_MSG（窗口结束无消息）或
 *      WX_ILINK_UNCOMMITTED（已收到消息但未能落盘，*got == 1）、
 *      WX_ILINK_TOKEN_EXPIRED（ret == -14，需重新登录）。
 */
int wx_ilink_bind(WxConf *c, long window_ms, int *got, char *err,
                  size_t errlen);

/*
 * 发送一条文本（调用方保证不超过 4000 字节）。
 * 返回 WX_ILINK_OK / WX_ILINK_TOKEN_EXPIRED / WX_ILINK_ERR。
 */
int wx_ilink_send(WxConf *c, const char *text, char *err, size_t errlen);

/*
 * 常驻长轮询，持续刷新 context_token。
 * poll_timeout_ms <= 0 时使用环境变量 WXPUSH_POLL_TIMEOUT_MS 或默认 35 秒。
 * 返回 WX_ILINK_OK（收到信号退出）或 WX_ILINK_TOKEN_EXPIRED。
 */
int wx_ilink_daemon(WxConf *c, long poll_timeout_ms);

#endif /* WXPUSH_ILINK_H */
