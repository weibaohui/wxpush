#ifndef WXPUSH_SEND_H
#define WXPUSH_SEND_H

/* send 子命令入口：解析参数、从 stdin 取内容、按 4000 字节分段发送 */
int wx_cmd_send(int argc, char **argv);

#endif /* WXPUSH_SEND_H */
