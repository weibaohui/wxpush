/*
 * media.c —— 图片 / 音频 / 视频上传与发送。
 *
 * 流程与官方 @tencent-weixin/openclaw-weixin 2.4.10 对齐：
 *   1. 读取明文，计算 rawsize / MD5 / AES-128-ECB(PKCS#7) 密文大小；
 *   2. 生成随机 filekey 与 16 字节 AES key，调用 ilink/bot/getuploadurl；
 *   3. 优先用返回的 upload_full_url，否则按 cdn_base_url + upload_param 拼接；
 *   4. 用 AES-128-ECB 加密后 POST 密文（octet-stream），从响应头
 *      x-encrypted-param 取得下载参数；4xx 立即失败，其它错误最多重试 3 次；
 *   5. 把下载参数、base64(hex aeskey)、媒体类型与 context_token 放进
 *      sendmessage 的唯一 item 里发送。
 *
 * 音频默认走文件附件（media_type=3 / file_item），因为微信客户端当前不渲染
 * 第三方机器人发出的原生 VOICE 气泡；--voice 仍按协议发送 voice_item。
 */
#define _POSIX_C_SOURCE 200809L

#include "media.h"

#include <curl/curl.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "crypto.h"
#include "http.h"
#include "ilink.h"
#include "send.h"
#include "third_party/yyjson/yyjson.h"
#include "util.h"

#define DEFAULT_MAX_MEDIA_BYTES (100LL * 1024LL * 1024LL)
#define DEFAULT_API_TIMEOUT_MS 15000L
#define DEFAULT_UPLOAD_TIMEOUT_MS 120000L
#define DEFAULT_RETRY_MS 1000L
#define UPLOAD_ATTEMPTS 3
#define UPLOAD_API_ATTEMPTS 2

static const char *IMAGE_EXTS[] = {".jpg",  ".jpeg", ".png",
                                   ".gif",  ".webp", ".bmp", NULL};
static const char *AUDIO_EXTS[] = {".mp3", ".wav", ".ogg", ".opus", ".m4a",
                                   ".aac", ".flac", ".amr", ".silk", NULL};
static const char *VIDEO_EXTS[] = {".mp4", ".mov", ".m4v", ".webm",
                                   ".mkv", ".avi", NULL};
static const char *VOICE_EXTS[] = {".silk", ".mp3", ".amr", ".ogg", NULL};

typedef struct {
    int encode_type;
    int sample_rate;
    int bits_per_sample;
    long long duration_ms;
} WxMediaMeta;

static void sleep_ms(long ms)
{
    struct timespec ts;

    if (ms <= 0) {
        return;
    }
    ts.tv_sec = (time_t)(ms / 1000);
    ts.tv_nsec = (long)((ms % 1000) * 1000000L);
    nanosleep(&ts, NULL);
}

static long long env_ll(const char *name, long long def)
{
    const char *v = getenv(name);
    char *end = NULL;
    long long n;

    if (v == NULL || v[0] == '\0') {
        return def;
    }
    errno = 0;
    n = strtoll(v, &end, 10);
    if (errno == ERANGE || end == v || *end != '\0' || n <= 0) {
        return def;
    }
    return n;
}

static int list_has(const char *const *list, const char *ext)
{
    size_t i;

    for (i = 0; list[i] != NULL; i++) {
        if (strcmp(list[i], ext) == 0) {
            return 1;
        }
    }
    return 0;
}

static const char *kind_exts(WxMediaKind kind)
{
    switch (kind) {
    case WX_MEDIA_IMAGE:
        return "jpg/jpeg/png/gif/webp/bmp";
    case WX_MEDIA_AUDIO:
        return "mp3/wav/ogg/opus/m4a/aac/flac/amr/silk";
    case WX_MEDIA_VIDEO:
        return "mp4/mov/m4v/webm/mkv/avi";
    case WX_MEDIA_VOICE:
        return "silk/mp3/amr/ogg（其它格式请用 --audio 作为音频附件发送）";
    default:
        return "";
    }
}

static void ext_of(const char *path, char *out, size_t cap)
{
    const char *base = strrchr(path, '/');
    const char *dot;
    size_t i;
    size_t n;

    base = base != NULL ? base + 1 : path;
    dot = strrchr(base, '.');
    if (dot == NULL || cap == 0) {
        if (cap > 0) {
            out[0] = '\0';
        }
        return;
    }
    n = strlen(dot);
    if (n >= cap) {
        n = cap - 1;
    }
    for (i = 0; i < n; i++) {
        char ch = dot[i];

        if (ch >= 'A' && ch <= 'Z') {
            ch = (char)(ch - 'A' + 'a');
        }
        out[i] = ch;
    }
    out[n] = '\0';
}

static int starts_with(const unsigned char *h, size_t n, const char *sig,
                       size_t sig_len)
{
    return n >= sig_len && memcmp(h, sig, sig_len) == 0;
}

/* 按扩展名校验文件头，避免把错误文件上传成媒体 */
static int magic_ok(const char *ext, const unsigned char *h, size_t n)
{
    if (strcmp(ext, ".png") == 0) {
        return starts_with(h, n, "\x89PNG\r\n\x1a\n", 8);
    }
    if (strcmp(ext, ".jpg") == 0 || strcmp(ext, ".jpeg") == 0) {
        return n >= 3 && h[0] == 0xff && h[1] == 0xd8 && h[2] == 0xff;
    }
    if (strcmp(ext, ".gif") == 0) {
        return starts_with(h, n, "GIF87a", 6) ||
               starts_with(h, n, "GIF89a", 6);
    }
    if (strcmp(ext, ".webp") == 0) {
        return n >= 12 && memcmp(h, "RIFF", 4) == 0 &&
               memcmp(h + 8, "WEBP", 4) == 0;
    }
    if (strcmp(ext, ".bmp") == 0) {
        return n >= 2 && h[0] == 'B' && h[1] == 'M';
    }
    if (strcmp(ext, ".mp4") == 0 || strcmp(ext, ".mov") == 0 ||
        strcmp(ext, ".m4v") == 0 || strcmp(ext, ".m4a") == 0) {
        return n >= 12 && memcmp(h + 4, "ftyp", 4) == 0;
    }
    if (strcmp(ext, ".webm") == 0 || strcmp(ext, ".mkv") == 0) {
        return n >= 4 && h[0] == 0x1a && h[1] == 0x45 && h[2] == 0xdf &&
               h[3] == 0xa3;
    }
    if (strcmp(ext, ".avi") == 0) {
        return n >= 12 && memcmp(h, "RIFF", 4) == 0 &&
               memcmp(h + 8, "AVI ", 4) == 0;
    }
    if (strcmp(ext, ".wav") == 0) {
        return n >= 12 && memcmp(h, "RIFF", 4) == 0 &&
               memcmp(h + 8, "WAVE", 4) == 0;
    }
    if (strcmp(ext, ".mp3") == 0) {
        return starts_with(h, n, "ID3", 3) ||
               (n >= 2 && h[0] == 0xff && (h[1] & 0xe0) == 0xe0);
    }
    if (strcmp(ext, ".ogg") == 0 || strcmp(ext, ".opus") == 0) {
        return starts_with(h, n, "OggS", 4);
    }
    if (strcmp(ext, ".aac") == 0) {
        return n >= 2 && h[0] == 0xff && (h[1] & 0xf6) == 0xf0;
    }
    if (strcmp(ext, ".flac") == 0) {
        return starts_with(h, n, "fLaC", 4);
    }
    if (strcmp(ext, ".amr") == 0) {
        return starts_with(h, n, "#!AMR", 5);
    }
    if (strcmp(ext, ".silk") == 0) {
        return starts_with(h, n, "#!SILK", 6) ||
               (n >= 10 && h[0] == 0x02 &&
                memcmp(h + 1, "#!SILK", 6) == 0);
    }
    return 0;
}

static int kind_extension_ok(WxMediaKind kind, const char *ext,
                             char *err, size_t errlen)
{
    int ok = 0;

    switch (kind) {
    case WX_MEDIA_IMAGE:
        ok = list_has(IMAGE_EXTS, ext);
        if (!ok) {
            snprintf(err, errlen, "不支持的图片格式：%s（支持 %s）",
                     ext[0] != '\0' ? ext : "无扩展名", kind_exts(kind));
        }
        break;
    case WX_MEDIA_AUDIO:
        ok = list_has(AUDIO_EXTS, ext);
        if (!ok) {
            snprintf(err, errlen, "不支持的音频格式：%s（支持 %s）",
                     ext[0] != '\0' ? ext : "无扩展名", kind_exts(kind));
        }
        break;
    case WX_MEDIA_VIDEO:
        ok = list_has(VIDEO_EXTS, ext);
        if (!ok) {
            snprintf(err, errlen, "不支持的视频格式：%s（支持 %s）",
                     ext[0] != '\0' ? ext : "无扩展名", kind_exts(kind));
        }
        break;
    case WX_MEDIA_VOICE:
        ok = list_has(VOICE_EXTS, ext);
        if (!ok) {
            snprintf(err, errlen, "原生语音格式不支持：%s（支持 %s）",
                     ext[0] != '\0' ? ext : "无扩展名", kind_exts(kind));
        }
        break;
    default:
        snprintf(err, errlen, "未知媒体类型");
        break;
    }
    return ok;
}

static int read_media_file(const char *path, unsigned char **out,
                           size_t *out_len, char *err, size_t errlen)
{
    struct stat st;
    long long max_bytes = env_ll("WXPUSH_MEDIA_MAX_BYTES",
                                 DEFAULT_MAX_MEDIA_BYTES);
    FILE *fp;
    unsigned char *buf;
    size_t got;

    if (stat(path, &st) != 0) {
        snprintf(err, errlen, "找不到文件：%s：%s", path, strerror(errno));
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        snprintf(err, errlen, "路径不是普通文件：%s", path);
        return -1;
    }
    if (st.st_size <= 0) {
        snprintf(err, errlen, "文件为空：%s", path);
        return -1;
    }
    if ((long long)st.st_size > max_bytes) {
        snprintf(err, errlen,
                 "文件过大：%s（%lld 字节，上限 %lld 字节；可用 "
                 "WXPUSH_MEDIA_MAX_BYTES 调整）",
                 path, (long long)st.st_size, max_bytes);
        return -1;
    }
    fp = fopen(path, "rb");
    if (fp == NULL) {
        snprintf(err, errlen, "无法读取文件：%s：%s", path, strerror(errno));
        return -1;
    }
    buf = malloc((size_t)st.st_size);
    if (buf == NULL) {
        fclose(fp);
        snprintf(err, errlen, "内存不足（%lld 字节）",
                 (long long)st.st_size);
        return -1;
    }
    got = fread(buf, 1, (size_t)st.st_size, fp);
    fclose(fp);
    if (got != (size_t)st.st_size) {
        free(buf);
        snprintf(err, errlen, "读取文件失败：%s", path);
        return -1;
    }
    *out = buf;
    *out_len = got;
    return 0;
}

/* ---------------- 媒体元数据 ---------------- */

static uint16_t rd_le16(const unsigned char *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_le32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd_le64(const unsigned char *p)
{
    return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}

static uint32_t rd_be32(const unsigned char *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t rd_be64(const unsigned char *p)
{
    return ((uint64_t)rd_be32(p) << 32) | (uint64_t)rd_be32(p + 4);
}

static void meta_silk(const unsigned char *d, size_t n, WxMediaMeta *m)
{
    size_t pos;
    size_t frames_inc = 0;
    size_t frames_pay = 0;
    size_t p;

    if (n >= 10 && d[0] == 0x02 && memcmp(d + 1, "#!SILK_V3", 9) == 0) {
        pos = 10;
    } else if (n >= 9 && memcmp(d, "#!SILK_V3", 9) == 0) {
        pos = 9;
    } else {
        pos = 0;
    }
    /* 兼容「帧长包含 2 字节长度字段」与「帧长仅指 payload」两种写法 */
    p = pos;
    while (p + 2 <= n) {
        size_t flen = rd_le16(d + p);

        if (flen < 2 || p + flen > n) {
            break;
        }
        p += flen;
        frames_inc++;
    }
    p = pos;
    while (p + 2 <= n) {
        size_t flen = rd_le16(d + p);

        if (flen == 0 || p + 2 + flen > n) {
            break;
        }
        p += 2 + flen;
        frames_pay++;
    }
    if (frames_pay > frames_inc) {
        frames_inc = frames_pay;
    }
    m->encode_type = 6;
    m->sample_rate = 24000;
    m->bits_per_sample = 16;
    m->duration_ms = (long long)frames_inc * 20;
}

static int mp3_frame(const unsigned char *p, size_t avail, int *sr,
                     int *frame_size, int *samples)
{
    static const int BR1[16] = {0,  32,  40,  48,  56,  64,  80,  96,
                                112, 128, 160, 192, 224, 256, 320, 0};
    static const int BR2[16] = {0,  8,  16,  24,  32,  40,  48, 56,
                                64, 80, 96, 112, 128, 144, 160, 0};
    static const int SR1[4] = {44100, 48000, 32000, 0};
    static const int SR2[4] = {22050, 24000, 16000, 0};
    static const int SR3[4] = {11025, 12000, 8000, 0};
    int version;
    int layer;
    int br_idx;
    int sr_idx;
    int padding;
    int bitrate;
    int rate;

    if (avail < 4 || p[0] != 0xff || (p[1] & 0xe0) != 0xe0) {
        return 0;
    }
    version = (p[1] >> 3) & 3;
    layer = (p[1] >> 1) & 3;
    br_idx = (p[2] >> 4) & 0x0f;
    sr_idx = (p[2] >> 2) & 3;
    padding = (p[2] >> 1) & 1;
    if (version == 1 || layer != 1 || br_idx == 0 || br_idx == 15 ||
        sr_idx == 3) {
        return 0;
    }
    if (version == 3) {
        bitrate = BR1[br_idx];
        rate = SR1[sr_idx];
        *samples = 1152;
    } else if (version == 2) {
        bitrate = BR2[br_idx];
        rate = SR2[sr_idx];
        *samples = 576;
    } else {
        bitrate = BR2[br_idx];
        rate = SR3[sr_idx];
        *samples = 576;
    }
    if (bitrate <= 0 || rate <= 0) {
        return 0;
    }
    *sr = rate;
    *frame_size =
        (version == 3 ? 144 : 72) * bitrate * 1000 / rate + padding;
    return *frame_size >= 4;
}

static void meta_mp3(const unsigned char *d, size_t n, WxMediaMeta *m)
{
    size_t start = 0;
    size_t pos;
    size_t scanned = 0;
    long long frames = 0;
    int sr = 0;
    int samples = 0;

    m->encode_type = 7;
    m->sample_rate = 44100;
    m->bits_per_sample = 16;
    m->duration_ms = 0;
    if (n >= 10 && memcmp(d, "ID3", 3) == 0) {
        size_t tag = ((size_t)(d[6] & 0x7f) << 21) |
                     ((size_t)(d[7] & 0x7f) << 14) |
                     ((size_t)(d[8] & 0x7f) << 7) |
                     (size_t)(d[9] & 0x7f);
        start = 10 + tag;
    }
    pos = start;
    while (pos + 4 <= n && scanned < 65536) {
        int frame_size = 0;
        int rate = 0;
        int frame_samples = 0;

        if (!mp3_frame(d + pos, n - pos, &rate, &frame_size,
                       &frame_samples)) {
            if (frames == 0) {
                pos++;
                scanned++;
                continue;
            }
            break;
        }
        if (frames == 0) {
            sr = rate;
            samples = frame_samples;
        }
        frames++;
        pos += (size_t)frame_size;
    }
    if (frames > 0 && sr > 0 && samples > 0) {
        m->sample_rate = sr;
        m->duration_ms = frames * samples * 1000LL / sr;
    }
}

static void meta_amr(const unsigned char *d, size_t n, WxMediaMeta *m)
{
    static const unsigned char NB_SIZE[16] = {13, 14, 16, 18, 20, 21,
                                              27, 32, 6,  0,  0,  0,
                                              0,  0,  0,  0};
    static const unsigned char WB_SIZE[16] = {18, 24, 33, 37, 41, 47,
                                              51, 59, 61, 6,  0,  0,
                                              0,  0,  0,  0};
    const unsigned char *sizes;
    size_t pos;
    long long frames = 0;
    int wide = 0;

    m->encode_type = 5;
    m->bits_per_sample = 16;
    if (n >= 9 && memcmp(d, "#!AMR-WB\n", 9) == 0) {
        wide = 1;
        pos = 9;
    } else if (n >= 6 && memcmp(d, "#!AMR\n", 6) == 0) {
        pos = 6;
    } else {
        m->sample_rate = 8000;
        m->duration_ms = 0;
        return;
    }
    sizes = wide ? WB_SIZE : NB_SIZE;
    while (pos < n) {
        unsigned int ft = d[pos] >> 3;
        unsigned char flen = sizes[ft & 0x0f];

        if (ft > 15 || flen == 0 || pos + flen > n) {
            break;
        }
        pos += flen;
        frames++;
    }
    m->sample_rate = wide ? 16000 : 8000;
    m->duration_ms = frames * 20;
}

static void meta_ogg(const unsigned char *d, size_t n, WxMediaMeta *m)
{
    size_t pos = 0;
    uint64_t last_gran = 0;
    int have_gran = 0;
    int sr = 0;

    m->encode_type = 8;
    m->sample_rate = 48000;
    m->bits_per_sample = 16;
    m->duration_ms = 0;
    while (pos + 27 <= n && memcmp(d + pos, "OggS", 4) == 0) {
        uint64_t gran = rd_le64(d + pos + 6);
        size_t nseg = d[pos + 26];
        size_t payload_len = 0;
        size_t payload;
        size_t i;

        if (pos + 27 + nseg > n) {
            break;
        }
        for (i = 0; i < nseg; i++) {
            payload_len += d[pos + 27 + i];
        }
        payload = pos + 27 + nseg;
        if (payload + payload_len > n) {
            break;
        }
        if (pos == 0 && payload_len >= 8) {
            if (memcmp(d + payload, "Speex   ", 8) == 0) {
                if (payload_len >= 40) {
                    sr = (int)rd_le32(d + payload + 36);
                }
                if (sr <= 0) {
                    sr = 16000;
                }
            } else if (memcmp(d + payload, "OpusHead", 8) == 0) {
                sr = 48000;
            } else if (memcmp(d + payload, "vorbis", 6) == 0) {
                sr = 44100;
            }
        }
        if (gran != UINT64_MAX) {
            last_gran = gran;
            have_gran = 1;
        }
        pos = payload + payload_len;
    }
    if (sr > 0) {
        m->sample_rate = sr;
    }
    if (have_gran && m->sample_rate > 0) {
        m->duration_ms =
            (long long)((double)last_gran * 1000.0 / (double)m->sample_rate);
    }
}

static void meta_for_voice(const char *ext, const unsigned char *d, size_t n,
                           WxMediaMeta *m)
{
    memset(m, 0, sizeof(*m));
    m->bits_per_sample = 16;
    if (strcmp(ext, ".silk") == 0) {
        meta_silk(d, n, m);
    } else if (strcmp(ext, ".mp3") == 0) {
        meta_mp3(d, n, m);
    } else if (strcmp(ext, ".amr") == 0) {
        meta_amr(d, n, m);
    } else if (strcmp(ext, ".ogg") == 0) {
        meta_ogg(d, n, m);
    }
}

static int mp4_play_length(const unsigned char *d, size_t n, long long *ms)
{
    size_t pos = 0;

    while (pos + 8 <= n) {
        uint64_t size = rd_be32(d + pos);
        size_t hdr = 8;
        size_t end;

        if (size == 1) {
            if (pos + 16 > n) {
                break;
            }
            size = rd_be64(d + pos + 8);
            hdr = 16;
        } else if (size == 0) {
            size = (uint64_t)(n - pos);
        }
        if (size < hdr || (uint64_t)pos + size > n) {
            break;
        }
        end = pos + (size_t)size;
        if (memcmp(d + pos + 4, "moov", 4) == 0) {
            size_t p = pos + hdr;

            while (p + 8 <= end) {
                uint64_t s2 = rd_be32(d + p);
                size_t h2 = 8;
                size_t e2;

                if (s2 == 1) {
                    if (p + 16 > end) {
                        break;
                    }
                    s2 = rd_be64(d + p + 8);
                    h2 = 16;
                } else if (s2 == 0) {
                    s2 = (uint64_t)(end - p);
                }
                if (s2 < h2 || p + s2 > end) {
                    break;
                }
                e2 = p + (size_t)s2;
                if (memcmp(d + p + 4, "mvhd", 4) == 0) {
                    size_t q = p + h2;

                    if (q + 20 <= e2) {
                        unsigned int version = d[q];
                        uint64_t timescale;
                        uint64_t duration;

                        if (version == 0) {
                            timescale = rd_be32(d + q + 12);
                            duration = rd_be32(d + q + 16);
                        } else if (q + 32 <= e2) {
                            timescale = rd_be32(d + q + 20);
                            duration = rd_be64(d + q + 24);
                        } else {
                            return -1;
                        }
                        if (timescale == 0 || duration == 0) {
                            return -1;
                        }
                        *ms = (long long)((double)duration * 1000.0 /
                                          (double)timescale);
                        return 0;
                    }
                    return -1;
                }
                p = e2;
            }
        }
        pos = end;
    }
    return -1;
}

/* ---------------- 上传 ---------------- */

static void copy_snippet(const WxHttpResp *r, char *out, size_t cap)
{
    size_t n;
    size_t i;

    if (cap == 0) {
        return;
    }
    if (r->x_error_message[0] != '\0') {
        snprintf(out, cap, "%s", r->x_error_message);
        return;
    }
    n = r->body != NULL ? r->body_len : 0;
    if (n > 200) {
        n = 200;
    }
    for (i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)r->body[i];
        out[i] = (ch >= 0x20 && ch < 0x7f) ? (char)ch : '?';
    }
    out[n] = '\0';
}

static int error_looks_transient(const char *err)
{
    return strstr(err, "网络错误") != NULL || strstr(err, "请求超时") != NULL ||
           strstr(err, "HTTP 5") != NULL;
}

static int get_upload_url(const WxConf *c, int media_type, const char *filekey,
                          long long rawsize, const char *md5hex,
                          long long filesize, const char *aeskey_hex,
                          char **url_out, int *token_expired, char *err,
                          size_t errlen)
{
    long long timeout_ms = wx_env_ms("WXPUSH_API_TIMEOUT_MS",
                                     DEFAULT_API_TIMEOUT_MS, 1,
                                     WX_ENV_TIMEOUT_MAX_MS);
    long long retry_ms = wx_env_ms("WXPUSH_UPLOAD_RETRY_MS",
                                   DEFAULT_RETRY_MS, 1,
                                   WX_ENV_TIMEOUT_MAX_MS);
    const char *ver = c->channel_version[0] != '\0' ? c->channel_version
                                                    : WXPUSH_CHANNEL_VERSION;
    int attempt;

    *url_out = NULL;
    *token_expired = 0;

    for (attempt = 1; attempt <= UPLOAD_API_ATTEMPTS; attempt++) {
        yyjson_mut_doc *md = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *root;
        yyjson_mut_val *base_info;
        yyjson_val *resp_root;
        char *body;
        yyjson_doc *doc = NULL;
        int rc;
        int ret;
        int errcode;
        const char *emsg;
        const char *full_url;
        const char *upload_param;

        if (md == NULL) {
            snprintf(err, errlen, "构造上传请求失败");
            return -1;
        }
        root = yyjson_mut_obj(md);
        base_info = yyjson_mut_obj(md);
        yyjson_mut_doc_set_root(md, root);
        yyjson_mut_obj_add_str(md, root, "filekey", filekey);
        yyjson_mut_obj_add_int(md, root, "media_type", media_type);
        yyjson_mut_obj_add_str(md, root, "to_user_id", c->to_user_id);
        yyjson_mut_obj_add_int(md, root, "rawsize", (int64_t)rawsize);
        yyjson_mut_obj_add_str(md, root, "rawfilemd5", md5hex);
        yyjson_mut_obj_add_int(md, root, "filesize", (int64_t)filesize);
        yyjson_mut_obj_add_bool(md, root, "no_need_thumb", 1);
        yyjson_mut_obj_add_str(md, root, "aeskey", aeskey_hex);
        yyjson_mut_obj_add_val(md, root, "base_info", base_info);
        yyjson_mut_obj_add_str(md, base_info, "channel_version", ver);
        body = yyjson_mut_write(md, 0, NULL);
        yyjson_mut_doc_free(md);
        if (body == NULL) {
            snprintf(err, errlen, "构造上传请求失败");
            return -1;
        }
        rc = wx_ilink_post_json(c, "ilink/bot/getuploadurl", body,
                               (long)timeout_ms, &doc, err, errlen);
        free(body);
        if (rc != 0) {
            if (attempt < UPLOAD_API_ATTEMPTS &&
                error_looks_transient(err)) {
                fprintf(stderr, "警告：获取上传地址失败：%s（重试中）\n", err);
                sleep_ms((long)retry_ms);
                continue;
            }
            return -1;
        }
        resp_root = yyjson_doc_get_root(doc);
        {
            yyjson_val *v = yyjson_obj_get(resp_root, "ret");
            ret = (v != NULL && yyjson_is_int(v)) ? (int)yyjson_get_int(v) : 0;
        }
        {
            yyjson_val *v = yyjson_obj_get(resp_root, "errcode");
            errcode = (v != NULL && yyjson_is_int(v))
                          ? (int)yyjson_get_int(v)
                          : 0;
        }
        {
            yyjson_val *v = yyjson_obj_get(resp_root, "errmsg");
            emsg = (v != NULL && yyjson_is_str(v)) ? yyjson_get_str(v) : "";
        }
        if (ret == -14 || errcode == -14) {
            snprintf(err, errlen, "bot_token 已失效（ret=-14）");
            *token_expired = 1;
            yyjson_doc_free(doc);
            return -1;
        }
        if (ret != 0 || (errcode != 0 && errcode != -14)) {
            if (errcode != 0 && errcode != ret) {
                snprintf(err, errlen,
                         "获取上传地址失败：ret=%d errcode=%d errmsg=%s"
                         "（可能是媒体权限、会话过期或频率限制）",
                         ret, errcode, emsg);
            } else {
                snprintf(err, errlen,
                         "获取上传地址失败：ret=%d errmsg=%s"
                         "（可能是媒体权限、会话过期或频率限制）",
                         ret, emsg);
            }
            yyjson_doc_free(doc);
            return -1;
        }
        {
            yyjson_val *v = yyjson_obj_get(resp_root, "upload_full_url");
            full_url = (v != NULL && yyjson_is_str(v)) ? yyjson_get_str(v)
                                                       : NULL;
        }
        {
            yyjson_val *v = yyjson_obj_get(resp_root, "upload_param");
            upload_param = (v != NULL && yyjson_is_str(v)) ? yyjson_get_str(v)
                                                           : NULL;
        }
        while (full_url != NULL && (*full_url == ' ' || *full_url == '\t')) {
            full_url++;
        }
        if (full_url != NULL && full_url[0] != '\0') {
            size_t len = strlen(full_url);

            while (len > 0 && (full_url[len - 1] == ' ' ||
                               full_url[len - 1] == '\t' ||
                               full_url[len - 1] == '\r' ||
                               full_url[len - 1] == '\n')) {
                len--;
            }
            if ((len > 8 && strncmp(full_url, "https://", 8) == 0) ||
                (len > 7 && strncmp(full_url, "http://", 7) == 0)) {
                *url_out = malloc(len + 1);
                if (*url_out == NULL) {
                    snprintf(err, errlen, "错误：内存不足");
                    yyjson_doc_free(doc);
                    return -1;
                }
                memcpy(*url_out, full_url, len);
                (*url_out)[len] = '\0';
                yyjson_doc_free(doc);
                return 0;
            }
        }
        if (upload_param != NULL && upload_param[0] != '\0') {
            const char *base = c->cdn_base_url[0] != '\0'
                                   ? c->cdn_base_url
                                   : "https://novac2c.cdn.weixin.qq.com/c2c";
            size_t base_len = strlen(base);
            size_t need = base_len + strlen(upload_param) * 3 +
                          strlen(filekey) * 3 + 64;
            char *enc_param;
            char *enc_key;
            char *url;

            while (base_len > 0 && base[base_len - 1] == '/') {
                base_len--;
            }
            enc_param = malloc(strlen(upload_param) * 3 + 1);
            enc_key = malloc(strlen(filekey) * 3 + 1);
            url = malloc(need);
            if (enc_param == NULL || enc_key == NULL || url == NULL) {
                free(enc_param);
                free(enc_key);
                free(url);
                snprintf(err, errlen, "错误：内存不足");
                yyjson_doc_free(doc);
                return -1;
            }
            wx_url_encode(enc_param, strlen(upload_param) * 3 + 1,
                          upload_param);
            wx_url_encode(enc_key, strlen(filekey) * 3 + 1, filekey);
            snprintf(url, need, "%.*s/upload?encrypted_query_param=%s&filekey=%s",
                     (int)base_len, base, enc_param, enc_key);
            free(enc_param);
            free(enc_key);
            *url_out = url;
            yyjson_doc_free(doc);
            return 0;
        }
        yyjson_doc_free(doc);
        snprintf(err, errlen,
                 "获取上传地址失败：服务端未返回 upload_full_url 或 "
                 "upload_param");
        return -1;
    }
    return -1;
}

static int upload_to_cdn(const char *url, const unsigned char *cipher,
                         size_t len, char *download_param, size_t cap,
                         char *err, size_t errlen)
{
    static const char *const HEADERS[] = {
        "Content-Type: application/octet-stream", "Expect:", NULL};
    long long timeout_ms = wx_env_ms("WXPUSH_UPLOAD_TIMEOUT_MS",
                                     DEFAULT_UPLOAD_TIMEOUT_MS, 1,
                                     WX_ENV_TIMEOUT_MAX_MS);
    long long retry_ms = wx_env_ms("WXPUSH_UPLOAD_RETRY_MS",
                                   DEFAULT_RETRY_MS, 1,
                                   WX_ENV_TIMEOUT_MAX_MS);
    int attempt;

    for (attempt = 1; attempt <= UPLOAD_ATTEMPTS; attempt++) {
        WxHttpResp resp;
        char reason[1024] = "";
        int rc;

        memset(&resp, 0, sizeof(resp));
        rc = wx_http_post_bytes(url, HEADERS, cipher, len,
                                (long)timeout_ms, &resp);

        if (rc != 0) {
            if (resp.timed_out) {
                snprintf(reason, sizeof(reason), "CDN 上传超时（%lld 毫秒）",
                         timeout_ms);
            } else if (resp.transport_code ==
                       CURLE_OPERATION_TIMEDOUT) {
                snprintf(reason, sizeof(reason),
                         "CDN 上传超时（连接或传输超时）");
            } else {
                wx_http_check(&resp, reason, sizeof(reason));
            }
        } else if (resp.status >= 400 && resp.status < 500) {
            char detail[512];

            copy_snippet(&resp, detail, sizeof(detail));
            snprintf(err, errlen, "CDN 上传被拒绝：HTTP %ld：%s",
                     resp.status, detail);
            wx_http_resp_free(&resp);
            return -1;
        } else if (resp.status != 200) {
            char detail[512];

            copy_snippet(&resp, detail, sizeof(detail));
            snprintf(reason, sizeof(reason), "HTTP %ld：%s", resp.status,
                     detail);
        } else if (resp.x_encrypted_param[0] == '\0') {
            snprintf(reason, sizeof(reason),
                     "响应缺少 x-encrypted-param 头");
        } else {
            snprintf(download_param, cap, "%s", resp.x_encrypted_param);
            wx_http_resp_free(&resp);
            return 0;
        }
        wx_http_resp_free(&resp);
        if (attempt < UPLOAD_ATTEMPTS) {
            fprintf(stderr, "警告：CDN 上传失败：%s（稍后重试）\n", reason);
            sleep_ms((long)retry_ms);
        } else {
            snprintf(err, errlen, "CDN 上传失败：%s（已尝试 %d 次）", reason,
                     UPLOAD_ATTEMPTS);
        }
    }
    return -1;
}

/* ---------------- 发送 ---------------- */

static int send_caption(WxConf *c, const char *caption)
{
    size_t total = strlen(caption);
    size_t off = 0;

    while (off < total) {
        size_t n = wx_utf8_clip(caption + off, total - off, WXPUSH_MAX_TEXT);
        char chunk[WXPUSH_MAX_TEXT + 1];
        char err[1024] = "";
        WxSendItem item;
        int rc;

        if (n == 0) {
            break;
        }
        memcpy(chunk, caption + off, n);
        chunk[n] = '\0';
        memset(&item, 0, sizeof(item));
        item.type = WX_ITEM_TEXT;
        item.text = chunk;
        rc = wx_send_item(c, &item, NULL, err, sizeof(err));
        if (rc == WX_ILINK_TOKEN_EXPIRED) {
            fprintf(stderr, "bot_token 已失效，请重新运行 wxpush login\n");
            return -1;
        }
        if (rc != WX_ILINK_OK) {
            fprintf(stderr, "%s\n", err);
            return -1;
        }
        off += n;
    }
    return 0;
}

static void hex_decode16(const char *hex, unsigned char out[16])
{
    size_t i;

    for (i = 0; i < 16; i++) {
        char hi = hex[i * 2];
        char lo = hex[i * 2 + 1];
        int h = (hi >= '0' && hi <= '9') ? hi - '0' : hi - 'a' + 10;
        int l = (lo >= '0' && lo <= '9') ? lo - '0' : lo - 'a' + 10;

        out[i] = (unsigned char)((h << 4) | l);
    }
}

int wx_send_media(WxConf *c, WxMediaKind kind, const char *path,
                  const char *caption)
{
    char ext[16];
    char err[1024] = "";
    char md5hex[33];
    char filekey[33];
    char aeskey_hex[33];
    char aes_key_b64[64];
    char download_param[WX_HTTP_PARAM_MAX];
    unsigned char aes_key[16];
    unsigned char *plain = NULL;
    unsigned char *cipher = NULL;
    size_t plain_len = 0;
    size_t cipher_len = 0;
    size_t cipher_cap;
    char *upload_url = NULL;
    int token_expired = 0;
    WxMediaMeta meta;
    WxSendItem item;
    int has_message_id = 0;
    int rc;
    int ret = 1;
    const char *base;
    long long play_length = 0;
    int upload_media_type;

    memset(&meta, 0, sizeof(meta));
    memset(&item, 0, sizeof(item));
    if (path == NULL || path[0] == '\0') {
        fprintf(stderr, "错误：缺少媒体文件路径\n");
        return 1;
    }
    ext_of(path, ext, sizeof(ext));
    if (!kind_extension_ok(kind, ext, err, sizeof(err))) {
        fprintf(stderr, "错误：%s\n", err);
        return 1;
    }
    if (read_media_file(path, &plain, &plain_len, err, sizeof(err)) != 0) {
        fprintf(stderr, "错误：%s\n", err);
        return 1;
    }
    {
        size_t head_len = plain_len < 64 ? plain_len : 64;

        if (!magic_ok(ext, plain, head_len)) {
            fprintf(stderr, "错误：文件内容与扩展名不符：%s（%s）\n", path,
                    ext);
            goto done;
        }
    }
    if (kind == WX_MEDIA_VIDEO) {
        mp4_play_length(plain, plain_len, &play_length);
    } else if (kind == WX_MEDIA_VOICE) {
        meta_for_voice(ext, plain, plain_len, &meta);
    }

    cipher_cap = wx_aes_ecb_padded_len(plain_len);
    cipher = malloc(cipher_cap);
    if (cipher == NULL) {
        fprintf(stderr, "错误：内存不足（%zu 字节）\n", cipher_cap);
        goto done;
    }
    wx_md5_hex(plain, plain_len, md5hex);
    wx_rand_hex(filekey, 16);
    wx_rand_hex(aeskey_hex, 16);
    hex_decode16(aeskey_hex, aes_key);
    if (wx_aes128_ecb_encrypt(plain, plain_len, aes_key, cipher,
                              &cipher_len) != 0) {
        fprintf(stderr, "错误：加密媒体失败\n");
        goto done;
    }
    if (wx_send_prepare(c, err, sizeof(err)) != 0) {
        if (wx_send_ensure_context(c) != 0) {
            goto done;
        }
        if (wx_send_prepare(c, err, sizeof(err)) != 0) {
            fprintf(stderr, "错误：%s\n", err);
            goto done;
        }
    }

    if (kind == WX_MEDIA_IMAGE) {
        upload_media_type = 1;
    } else if (kind == WX_MEDIA_VIDEO) {
        upload_media_type = 2;
    } else if (kind == WX_MEDIA_AUDIO) {
        upload_media_type = 3;
    } else {
        upload_media_type = 4;
    }

    if (get_upload_url(c, upload_media_type, filekey, (long long)plain_len,
                       md5hex, (long long)cipher_len, aeskey_hex, &upload_url,
                       &token_expired, err, sizeof(err)) != 0) {
        if (token_expired) {
            fprintf(stderr, "bot_token 已失效，请重新运行 wxpush login\n");
        } else {
            fprintf(stderr, "错误：%s\n", err);
        }
        goto done;
    }
    if (upload_to_cdn(upload_url, cipher, cipher_len, download_param,
                      sizeof(download_param), err, sizeof(err)) != 0) {
        fprintf(stderr, "错误：%s\n", err);
        goto done;
    }
    if (wx_b64_encode((const unsigned char *)aeskey_hex, 32,
                      aes_key_b64) == 0) {
        fprintf(stderr, "错误：编码 AES key 失败\n");
        goto done;
    }
    base = strrchr(path, '/');
    base = base != NULL ? base + 1 : path;

    item.encrypt_query_param = download_param;
    item.aes_key_b64 = aes_key_b64;
    item.cipher_size = (long long)cipher_len;
    item.raw_size = (long long)plain_len;
    item.file_name = base;
    item.encode_type = meta.encode_type;
    item.sample_rate = meta.sample_rate;
    item.bits_per_sample = meta.bits_per_sample;
    item.playtime_ms = meta.duration_ms;
    item.play_length_ms = play_length;
    switch (kind) {
    case WX_MEDIA_IMAGE:
        item.type = WX_ITEM_IMAGE;
        break;
    case WX_MEDIA_AUDIO:
        item.type = WX_ITEM_FILE;
        break;
    case WX_MEDIA_VIDEO:
        item.type = WX_ITEM_VIDEO;
        break;
    case WX_MEDIA_VOICE:
        item.type = WX_ITEM_VOICE;
        break;
    default:
        fprintf(stderr, "错误：未知媒体类型\n");
        goto done;
    }
    if (caption != NULL && caption[0] != '\0') {
        if (send_caption(c, caption) != 0) {
            goto done;
        }
    }
    rc = wx_send_item(c, &item, &has_message_id, err, sizeof(err));
    if (rc == WX_ILINK_TOKEN_EXPIRED) {
        fprintf(stderr, "bot_token 已失效，请重新运行 wxpush login\n");
        goto done;
    }
    if (rc != WX_ILINK_OK) {
        fprintf(stderr, "%s\n", err);
        goto done;
    }
    if (!has_message_id) {
        fprintf(stderr,
                "提示：服务端未返回 message_id，媒体消息可能未实际投递\n");
    }
    if (kind == WX_MEDIA_VOICE) {
        fprintf(stderr,
                "提示：原生语音消息已提交，但微信客户端当前可能不显示第三方"
                "语音气泡；如需可靠收到请改用 --audio 发送音频附件\n");
    }
    printf("已发送\n");
    ret = 0;

done:
    free(upload_url);
    free(plain);
    free(cipher);
    return ret;
}
