/*
 * qr.c —— 终端二维码渲染，以及 macOS 下的 PNG 导出。
 * 二维码矩阵由 Nayuki 的 qrcodegen（MIT）生成。
 */
#include "qr.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "third_party/qrcodegen/qrcodegen.h"

#define QUIET_ZONE 2

/* 编码文本到二维码矩阵；成功返回矩阵边长，失败返回 -1 */
static int encode(const char *text, uint8_t *qrcode, uint8_t *temp)
{
    int size;

    if (!qrcodegen_encodeText(text, temp, qrcode, qrcodegen_Ecc_LOW,
                              qrcodegen_VERSION_MIN, qrcodegen_VERSION_MAX,
                              qrcodegen_Mask_AUTO, true)) {
        return -1;
    }
    size = qrcodegen_getSize(qrcode);
    return size;
}

/* 取模块值，越界（白边）返回 false */
static int module_at(const uint8_t *qrcode, int size, int x, int y)
{
    if (x < 0 || y < 0 || x >= size || y >= size) {
        return 0;
    }
    return qrcodegen_getModule(qrcode, x, y) ? 1 : 0;
}

int wx_qr_render(const char *text, FILE *out)
{
    uint8_t qrcode[qrcodegen_BUFFER_LEN_MAX];
    uint8_t temp[qrcodegen_BUFFER_LEN_MAX];
    int size;
    int full;
    int x;
    int y;

    if (text == NULL || out == NULL) {
        return -1;
    }
    size = encode(text, qrcode, temp);
    if (size < 0) {
        return -1;
    }
    full = size + QUIET_ZONE * 2;

    /* 每次输出两行模块：上模块用 ▀、下模块用 ▄、两行都有用 █ */
    for (y = 0; y < full; y += 2) {
        for (x = 0; x < full; x++) {
            int top = module_at(qrcode, size, x - QUIET_ZONE, y - QUIET_ZONE);
            int bottom =
                module_at(qrcode, size, x - QUIET_ZONE, y + 1 - QUIET_ZONE);
            const char *ch = " ";
            if (top && bottom) {
                ch = "\xE2\x96\x88"; /* █ */
            } else if (top) {
                ch = "\xE2\x96\x80"; /* ▀ */
            } else if (bottom) {
                ch = "\xE2\x96\x84"; /* ▄ */
            }
            fputs(ch, out);
        }
        fputc('\n', out);
    }
    fflush(out);
    return 0;
}

#ifdef __APPLE__

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <sys/wait.h>
#include <unistd.h>

/* 把模块矩阵按 scale 倍数画成黑白位图并写成 PNG */
static int write_png(const uint8_t *qrcode, int size, int scale,
                     const char *path)
{
    int full = size + QUIET_ZONE * 2;
    size_t dim = (size_t)full * (size_t)scale;
    uint8_t *pixels;
    CGColorSpaceRef cs;
    CGContextRef ctx;
    CGImageRef img;
    CFURLRef url;
    CGImageDestinationRef dest;
    int ok = 0;
    size_t px;
    size_t py;

    pixels = (uint8_t *)calloc(dim * dim, 4);
    if (pixels == NULL) {
        return -1;
    }
    /* 先填白，再把暗模块涂黑（RGBA，alpha 忽略） */
    memset(pixels, 0xff, dim * dim * 4);
    for (py = 0; py < dim; py++) {
        for (px = 0; px < dim; px++) {
            int mx = (int)(px / (size_t)scale) - QUIET_ZONE;
            int my = (int)(py / (size_t)scale) - QUIET_ZONE;
            if (module_at(qrcode, size, mx, my)) {
                size_t idx = (py * dim + px) * 4;
                pixels[idx + 0] = 0;
                pixels[idx + 1] = 0;
                pixels[idx + 2] = 0;
            }
        }
    }

    cs = CGColorSpaceCreateDeviceRGB();
    ctx = CGBitmapContextCreate(pixels, dim, dim, 8, dim * 4, cs,
                                kCGImageAlphaNoneSkipLast);
    if (ctx == NULL) {
        CGColorSpaceRelease(cs);
        free(pixels);
        return -1;
    }
    img = CGBitmapContextCreateImage(ctx);
    url = CFURLCreateFromFileSystemRepresentation(
        NULL, (const UInt8 *)path, (CFIndex)strlen(path), false);
    dest = url != NULL
               ? CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1,
                                                 NULL)
               : NULL;
    if (dest != NULL) {
        CGImageDestinationAddImage(dest, img, NULL);
        if (CGImageDestinationFinalize(dest)) {
            ok = 1;
        }
        CFRelease(dest);
    }
    if (url != NULL) {
        CFRelease(url);
    }
    CGImageRelease(img);
    CGContextRelease(ctx);
    CGColorSpaceRelease(cs);
    free(pixels);
    return ok ? 0 : -1;
}

int wx_qr_write_png(const char *text, const char *path)
{
    uint8_t qrcode[qrcodegen_BUFFER_LEN_MAX];
    uint8_t temp[qrcodegen_BUFFER_LEN_MAX];
    int size;
    pid_t pid;

    size = encode(text, qrcode, temp);
    if (size < 0 || path == NULL) {
        return -1;
    }
    if (write_png(qrcode, size, 8, path) != 0) {
        return -1;
    }

    /* 用系统默认看图工具打开，失败不影响主流程 */
    pid = fork();
    if (pid == 0) {
        execlp("open", "open", path, (char *)NULL);
        _exit(127);
    } else if (pid > 0) {
        int status = 0;
        waitpid(pid, &status, 0);
    }
    return 0;
}

#else /* !__APPLE__ */

int wx_qr_write_png(const char *text, const char *path)
{
    (void)text;
    (void)path;
    return -1;
}

#endif /* __APPLE__ */
