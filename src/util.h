#ifndef WXPUSH_UTIL_H
#define WXPUSH_UTIL_H

#include <stddef.h>
#include <stdint.h>

/* base64 编码所需的输出缓冲区大小（含结尾 '\0'） */
size_t wx_b64_encoded_len(size_t in_len);

/*
 * 将二进制数据编码为标准 base64（带 '=' 填充）。
 * out 必须至少有 wx_b64_encoded_len(in_len) 字节；返回写入的字符数。
 */
size_t wx_b64_encode(const unsigned char *in, size_t in_len, char *out);

/* 生成一个加密安全的随机 uint32，用于 X-WECHAT-UIN 等场景 */
uint32_t wx_rand_u32(void);

/* 生成 nbytes 字节随机数的十六进制串（小写），out 至少 2*nbytes+1 字节 */
void wx_rand_hex(char *out, size_t nbytes);

/* 当前毫秒级 Unix 时间戳 */
long long wx_now_ms(void);

/*
 * 环境变量超时/退避配置的合理上限（24 小时，毫秒）。
 * 上限保证 wx_now_ms() + timeout 不会溢出 64 位有符号整数。
 */
#define WX_ENV_TIMEOUT_MAX_MS 86400000LL

/*
 * 读取环境变量里的毫秒数并限制在 [min_ms, max_ms] 内。
 * 未设置、空串、非数字、尾随字符、溢出或越界时返回 def。
 */
long long wx_env_ms(const char *name, long long def, long long min_ms,
                    long long max_ms);

/* 就地去行尾的换行与空白字符 */
void wx_rtrim(char *s);

/* 对字符串做 URL 百分号编码，out 至少 3*strlen(s)+1 字节 */
void wx_url_encode(char *out, size_t cap, const char *s);

/* 读取全部标准输入，返回 malloc 字符串（可能为空串），失败返回 NULL */
char *wx_read_stdin(void);

/* 判断字节是否为 UTF-8 续字节（10xxxxxx） */
int wx_utf8_is_cont(unsigned char c);

/*
 * 计算从 s 开始、不超过 max_bytes 的最大 UTF-8 安全切分长度。
 * 避免把一个多字节字符切成两半；len 是 s 的可读字节数。
 */
size_t wx_utf8_clip(const char *s, size_t len, size_t max_bytes);

#endif /* WXPUSH_UTIL_H */
