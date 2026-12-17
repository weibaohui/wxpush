#ifndef WXPUSH_SEND_H
#define WXPUSH_SEND_H

#include "conf.h"

/*
 * 确保有可用的 context_token：没有时提示用户给 ClawBot 发消息，
 * 并阻塞拉一次 getupdates（40 秒）。成功返回 0。
 */
int wx_send_ensure_context(WxConf *c);

/*
 * 发送文本：直接用缓存的 context_token 发送，按 4000 字节切分逐条发送；
 * 仅在业务失败时完整刷新一次并重发一次。成功返回 0，失败返回 1。
 */
int wx_send_text(WxConf *c, const char *text);

#endif /* WXPUSH_SEND_H */
