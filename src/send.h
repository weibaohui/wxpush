#ifndef WXPUSH_SEND_H
#define WXPUSH_SEND_H

#include <stddef.h>

#include "conf.h"

/* sendmessage 的 item 类型，与 iLink 协议一致 */
#define WX_ITEM_TEXT 1
#define WX_ITEM_IMAGE 2
#define WX_ITEM_VOICE 3
#define WX_ITEM_FILE 4
#define WX_ITEM_VIDEO 5

/* 一条 sendmessage 里唯一的 item（协议不支持多 item 混发） */
typedef struct {
    int type;
    const char *text;
    const char *encrypt_query_param;
    const char *aes_key_b64;
    long long cipher_size;
    long long raw_size;
    const char *file_name;
    int encode_type;
    int sample_rate;
    int bits_per_sample;
    long long playtime_ms;
    long long play_length_ms;
} WxSendItem;

/*
 * 确保有可用的 context_token：没有时提示用户给 ClawBot 发消息，
 * 并阻塞拉一次 getupdates（40 秒）。成功返回 0。
 */
int wx_send_ensure_context(WxConf *c);

/*
 * 发送前重新读取 daemon 刚写回的最新会话配置；缺少会话凭据时返回 -1。
 */
int wx_send_prepare(WxConf *c, char *err, size_t errlen);

/*
 * 发送一个 item：直接用缓存的 context_token 发送；仅在业务失败时完整刷新
 * 一次并重发一次（不重新上传媒体）。has_message_id 非空时写入是否拿到
 * 服务端 message_id。返回 WX_ILINK_OK / WX_ILINK_TOKEN_EXPIRED / WX_ILINK_ERR。
 */
int wx_send_item(WxConf *c, const WxSendItem *item, int *has_message_id,
                 char *err, size_t errlen);

/*
 * 发送文本：直接用缓存的 context_token 发送，按 4000 字节切分逐条发送；
 * 仅在业务失败时完整刷新一次并重发一次。成功返回 0，失败返回 1。
 */
int wx_send_text(WxConf *c, const char *text);

#endif /* WXPUSH_SEND_H */
