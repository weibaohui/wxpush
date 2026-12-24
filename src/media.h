#ifndef WXPUSH_MEDIA_H
#define WXPUSH_MEDIA_H

#include "conf.h"

typedef enum {
    WX_MEDIA_IMAGE = 1,
    WX_MEDIA_AUDIO = 2, /* 音频文件附件：media_type=3 / file_item */
    WX_MEDIA_VIDEO = 3,
    WX_MEDIA_VOICE = 4 /* 原生 VOICE：media_type=4 / voice_item（实验性） */
} WxMediaKind;

/*
 * 读取本地媒体、AES-128-ECB 加密上传到微信 CDN，再发送 sendmessage。
 * caption 非空时先作为独立文本消息发送（协议不支持多 item 混发）。
 * 成功返回 0 并打印「已发送」，失败返回 1 并打印可读错误。
 */
int wx_send_media(WxConf *c, WxMediaKind kind, const char *path,
                  const char *caption);

#endif /* WXPUSH_MEDIA_H */
