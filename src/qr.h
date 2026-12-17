#ifndef WXPUSH_QR_H
#define WXPUSH_QR_H

#include <stdio.h>

/*
 * 将文本编码为二维码并输出到终端。
 * 使用半块字符（▀ ▄ █）把两行模块压成一行，白边 2 模块。
 * 返回 0 成功，-1 编码失败。
 */
int wx_qr_render(const char *text, FILE *out);

/*
 * 另存为 PNG（仅 macOS 编译 ImageIO 支持）。
 * 成功返回 0 并尝试用 `open` 打开；非 macOS 返回 -1。
 */
int wx_qr_write_png(const char *text, const char *path);

#endif /* WXPUSH_QR_H */
