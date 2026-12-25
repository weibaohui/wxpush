/*
 * util.c —— 基础工具：base64、随机数、时间戳、UTF-8 切分。
 * 不依赖任何第三方库，保持可在 C99 环境下单独编译。
 */
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static const char B64_TAB[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

size_t wx_b64_encoded_len(size_t in_len)
{
    return ((in_len + 2) / 3) * 4 + 1;
}

size_t wx_b64_encode(const unsigned char *in, size_t in_len, char *out)
{
    size_t i = 0;
    size_t o = 0;

    while (i + 3 <= in_len) {
        unsigned int v = ((unsigned int)in[i] << 16) |
                         ((unsigned int)in[i + 1] << 8) |
                         (unsigned int)in[i + 2];
        out[o++] = B64_TAB[(v >> 18) & 0x3f];
        out[o++] = B64_TAB[(v >> 12) & 0x3f];
        out[o++] = B64_TAB[(v >> 6) & 0x3f];
        out[o++] = B64_TAB[v & 0x3f];
        i += 3;
    }

    if (in_len - i == 1) {
        unsigned int v = (unsigned int)in[i] << 16;
        out[o++] = B64_TAB[(v >> 18) & 0x3f];
        out[o++] = B64_TAB[(v >> 12) & 0x3f];
        out[o++] = '=';
        out[o++] = '=';
    } else if (in_len - i == 2) {
        unsigned int v = ((unsigned int)in[i] << 16) |
                         ((unsigned int)in[i + 1] << 8);
        out[o++] = B64_TAB[(v >> 18) & 0x3f];
        out[o++] = B64_TAB[(v >> 12) & 0x3f];
        out[o++] = B64_TAB[(v >> 6) & 0x3f];
        out[o++] = '=';
    }

    out[o] = '\0';
    return o;
}

uint32_t wx_rand_u32(void)
{
    uint32_t v = 0;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        ssize_t n = read(fd, &v, sizeof(v));
        close(fd);
        if (n == (ssize_t)sizeof(v)) {
            return v;
        }
    }
    /* 极端情况下退化为时间 + pid 混合，仍保证每次不同 */
    {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        v = (uint32_t)tv.tv_sec ^ ((uint32_t)tv.tv_usec << 11) ^
            ((uint32_t)getpid() << 3);
    }
    return v;
}

void wx_rand_hex(char *out, size_t nbytes)
{
    uint32_t pool = 0;
    size_t i;
    static const char HEX[] = "0123456789abcdef";

    for (i = 0; i < nbytes; i++) {
        if ((i % 4) == 0) {
            pool = wx_rand_u32();
        }
        out[i * 2] = HEX[(pool >> ((i % 4) * 8 + 4)) & 0x0f];
        out[i * 2 + 1] = HEX[(pool >> ((i % 4) * 8)) & 0x0f];
    }
    out[nbytes * 2] = '\0';
}

long long wx_now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000LL + (long long)(tv.tv_usec / 1000);
}

long long wx_env_ms(const char *name, long long def, long long min_ms,
                    long long max_ms)
{
    const char *v = getenv(name);
    char *end = NULL;
    long long n;

    if (v == NULL || v[0] == '\0') {
        return def;
    }
    errno = 0;
    n = strtoll(v, &end, 10);
    if (errno == ERANGE || end == v || *end != '\0' || n < min_ms ||
        n > max_ms) {
        return def;
    }
    return n;
}

void wx_rtrim(char *s)
{
    size_t n;

    if (s == NULL) {
        return;
    }
    n = strlen(s);
    while (n > 0) {
        char c = s[n - 1];
        if (c == '\n' || c == '\r' || c == ' ' || c == '\t') {
            s[--n] = '\0';
        } else {
            break;
        }
    }
}

void wx_url_encode(char *out, size_t cap, const char *s)
{
    static const char HEX[] = "0123456789ABCDEF";
    size_t o = 0;

    for (; *s != '\0' && o + 3 < cap; s++) {
        unsigned char ch = (unsigned char)*s;
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
            (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' ||
            ch == '.' || ch == '~') {
            out[o++] = (char)ch;
        } else {
            out[o++] = '%';
            out[o++] = HEX[ch >> 4];
            out[o++] = HEX[ch & 0x0f];
        }
    }
    out[o] = '\0';
}

char *wx_read_stdin(void)
{
    size_t cap = 4096;
    size_t len = 0;
    char *buf = malloc(cap);

    if (buf == NULL) {
        return NULL;
    }
    for (;;) {
        size_t n;
        if (len + 1024 + 1 > cap) {
            char *grown = realloc(buf, cap * 2);
            if (grown == NULL) {
                free(buf);
                return NULL;
            }
            buf = grown;
            cap *= 2;
        }
        n = fread(buf + len, 1, 1024, stdin);
        len += n;
        if (n < 1024) {
            break;
        }
    }
    buf[len] = '\0';
    return buf;
}

int wx_utf8_is_cont(unsigned char c)
{
    return (c & 0xc0) == 0x80;
}

size_t wx_utf8_clip(const char *s, size_t len, size_t max_bytes)
{
    size_t cut;

    if (len <= max_bytes) {
        return len;
    }
    cut = max_bytes;
    /* 回退到字符起始位置：若切点落在续字节上则继续回退 */
    while (cut > 0 && wx_utf8_is_cont((unsigned char)s[cut])) {
        cut--;
    }
    if (cut == 0) {
        cut = max_bytes; /* 理论上不会发生：单字符不会超过 4 字节 */
    }
    return cut;
}
