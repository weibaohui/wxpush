/*
 * crypto.c —— 媒体上传所需的 MD5 与 AES-128-ECB/PKCS#7 实现。
 * 不依赖 OpenSSL 等外部库，保持 wxpush 的单二进制零依赖特性。
 */
#include "crypto.h"

#include <stdint.h>
#include <string.h>

/* ---------------- MD5 ---------------- */

static const uint32_t MD5_K[64] = {
    0xd76aa478U, 0xe8c7b756U, 0x242070dbU, 0xc1bdceeeU, 0xf57c0fafU,
    0x4787c62aU, 0xa8304613U, 0xfd469501U, 0x698098d8U, 0x8b44f7afU,
    0xffff5bb1U, 0x895cd7beU, 0x6b901122U, 0xfd987193U, 0xa679438eU,
    0x49b40821U, 0xf61e2562U, 0xc040b340U, 0x265e5a51U, 0xe9b6c7aaU,
    0xd62f105dU, 0x02441453U, 0xd8a1e681U, 0xe7d3fbc8U, 0x21e1cde6U,
    0xc33707d6U, 0xf4d50d87U, 0x455a14edU, 0xa9e3e905U, 0xfcefa3f8U,
    0x676f02d9U, 0x8d2a4c8aU, 0xfffa3942U, 0x8771f681U, 0x6d9d6122U,
    0xfde5380cU, 0xa4beea44U, 0x4bdecfa9U, 0xf6bb4b60U, 0xbebfbc70U,
    0x289b7ec6U, 0xeaa127faU, 0xd4ef3085U, 0x04881d05U, 0xd9d4d039U,
    0xe6db99e5U, 0x1fa27cf8U, 0xc4ac5665U, 0xf4292244U, 0x432aff97U,
    0xab9423a7U, 0xfc93a039U, 0x655b59c3U, 0x8f0ccc92U, 0xffeff47dU,
    0x85845dd1U, 0x6fa87e4fU, 0xfe2ce6e0U, 0xa3014314U, 0x4e0811a1U,
    0xf7537e82U, 0xbd3af235U, 0x2ad7d2bbU, 0xeb86d391U};

static const unsigned char MD5_S[64] = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};

static uint32_t rotl32(uint32_t x, unsigned int n)
{
    return (x << n) | (x >> (32 - n));
}

static uint32_t load_le32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void md5_block(uint32_t state[4], const unsigned char block[64])
{
    uint32_t m[16];
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    int i;

    for (i = 0; i < 16; i++) {
        m[i] = load_le32(block + i * 4);
    }
    for (i = 0; i < 64; i++) {
        uint32_t f;
        int g;
        uint32_t tmp;

        if (i < 16) {
            f = (b & c) | (~b & d);
            g = i;
        } else if (i < 32) {
            f = (d & b) | (~d & c);
            g = (5 * i + 1) % 16;
        } else if (i < 48) {
            f = b ^ c ^ d;
            g = (3 * i + 5) % 16;
        } else {
            f = c ^ (b | ~d);
            g = (7 * i) % 16;
        }
        tmp = d;
        d = c;
        c = b;
        b = b + rotl32(a + f + MD5_K[i] + m[g], MD5_S[i]);
        a = tmp;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
}

void wx_md5(const unsigned char *data, size_t len, unsigned char out[16])
{
    uint32_t state[4] = {0x67452301U, 0xefcdab89U, 0x98badcfeU, 0x10325476U};
    unsigned char tail[128];
    size_t full = len / 64;
    size_t rem = len % 64;
    size_t tail_len;
    uint64_t bits = (uint64_t)len * 8U;
    size_t i;

    for (i = 0; i < full; i++) {
        md5_block(state, data + i * 64);
    }
    memset(tail, 0, sizeof(tail));
    if (rem > 0) {
        memcpy(tail, data + full * 64, rem);
    }
    tail[rem] = 0x80;
    tail_len = (rem < 56) ? 64 : 128;
    for (i = 0; i < 8; i++) {
        tail[tail_len - 8 + i] = (unsigned char)((bits >> (8 * i)) & 0xff);
    }
    md5_block(state, tail);
    if (tail_len == 128) {
        md5_block(state, tail + 64);
    }
    for (i = 0; i < 4; i++) {
        out[i * 4] = (unsigned char)(state[i] & 0xff);
        out[i * 4 + 1] = (unsigned char)((state[i] >> 8) & 0xff);
        out[i * 4 + 2] = (unsigned char)((state[i] >> 16) & 0xff);
        out[i * 4 + 3] = (unsigned char)((state[i] >> 24) & 0xff);
    }
}

void wx_md5_hex(const unsigned char *data, size_t len, char out[33])
{
    static const char HEX[] = "0123456789abcdef";
    unsigned char digest[16];
    size_t i;

    wx_md5(data, len, digest);
    for (i = 0; i < 16; i++) {
        out[i * 2] = HEX[digest[i] >> 4];
        out[i * 2 + 1] = HEX[digest[i] & 0x0f];
    }
    out[32] = '\0';
}

/* ---------------- AES-128 ---------------- */

static const unsigned char AES_SBOX[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b,
    0xfe, 0xd7, 0xab, 0x76, 0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0,
    0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0, 0xb7, 0xfd, 0x93, 0x26,
    0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2,
    0xeb, 0x27, 0xb2, 0x75, 0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0,
    0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84, 0x53, 0xd1, 0x00, 0xed,
    0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f,
    0x50, 0x3c, 0x9f, 0xa8, 0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5,
    0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2, 0xcd, 0x0c, 0x13, 0xec,
    0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14,
    0xde, 0x5e, 0x0b, 0xdb, 0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c,
    0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79, 0xe7, 0xc8, 0x37, 0x6d,
    0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f,
    0x4b, 0xbd, 0x8b, 0x8a, 0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e,
    0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e, 0xe1, 0xf8, 0x98, 0x11,
    0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f,
    0xb0, 0x54, 0xbb, 0x16};

static const unsigned char AES_INV_SBOX[256] = {
    0x52, 0x09, 0x6a, 0xd5, 0x30, 0x36, 0xa5, 0x38, 0xbf, 0x40, 0xa3, 0x9e,
    0x81, 0xf3, 0xd7, 0xfb, 0x7c, 0xe3, 0x39, 0x82, 0x9b, 0x2f, 0xff, 0x87,
    0x34, 0x8e, 0x43, 0x44, 0xc4, 0xde, 0xe9, 0xcb, 0x54, 0x7b, 0x94, 0x32,
    0xa6, 0xc2, 0x23, 0x3d, 0xee, 0x4c, 0x95, 0x0b, 0x42, 0xfa, 0xc3, 0x4e,
    0x08, 0x2e, 0xa1, 0x66, 0x28, 0xd9, 0x24, 0xb2, 0x76, 0x5b, 0xa2, 0x49,
    0x6d, 0x8b, 0xd1, 0x25, 0x72, 0xf8, 0xf6, 0x64, 0x86, 0x68, 0x98, 0x16,
    0xd4, 0xa4, 0x5c, 0xcc, 0x5d, 0x65, 0xb6, 0x92, 0x6c, 0x70, 0x48, 0x50,
    0xfd, 0xed, 0xb9, 0xda, 0x5e, 0x15, 0x46, 0x57, 0xa7, 0x8d, 0x9d, 0x84,
    0x90, 0xd8, 0xab, 0x00, 0x8c, 0xbc, 0xd3, 0x0a, 0xf7, 0xe4, 0x58, 0x05,
    0xb8, 0xb3, 0x45, 0x06, 0xd0, 0x2c, 0x1e, 0x8f, 0xca, 0x3f, 0x0f, 0x02,
    0xc1, 0xaf, 0xbd, 0x03, 0x01, 0x13, 0x8a, 0x6b, 0x3a, 0x91, 0x11, 0x41,
    0x4f, 0x67, 0xdc, 0xea, 0x97, 0xf2, 0xcf, 0xce, 0xf0, 0xb4, 0xe6, 0x73,
    0x96, 0xac, 0x74, 0x22, 0xe7, 0xad, 0x35, 0x85, 0xe2, 0xf9, 0x37, 0xe8,
    0x1c, 0x75, 0xdf, 0x6e, 0x47, 0xf1, 0x1a, 0x71, 0x1d, 0x29, 0xc5, 0x89,
    0x6f, 0xb7, 0x62, 0x0e, 0xaa, 0x18, 0xbe, 0x1b, 0xfc, 0x56, 0x3e, 0x4b,
    0xc6, 0xd2, 0x79, 0x20, 0x9a, 0xdb, 0xc0, 0xfe, 0x78, 0xcd, 0x5a, 0xf4,
    0x1f, 0xdd, 0xa8, 0x33, 0x88, 0x07, 0xc7, 0x31, 0xb1, 0x12, 0x10, 0x59,
    0x27, 0x80, 0xec, 0x5f, 0x60, 0x51, 0x7f, 0xa9, 0x19, 0xb5, 0x4a, 0x0d,
    0x2d, 0xe5, 0x7a, 0x9f, 0x93, 0xc9, 0x9c, 0xef, 0xa0, 0xe0, 0x3b, 0x4d,
    0xae, 0x2a, 0xf5, 0xb0, 0xc8, 0xeb, 0xbb, 0x3c, 0x83, 0x53, 0x99, 0x61,
    0x17, 0x2b, 0x04, 0x7e, 0xba, 0x77, 0xd6, 0x26, 0xe1, 0x69, 0x14, 0x63,
    0x55, 0x21, 0x0c, 0x7d};

static unsigned char xtime(unsigned char x)
{
    return (unsigned char)((x << 1) ^ ((x & 0x80) ? 0x1b : 0));
}

static unsigned char gf_mul(unsigned char a, unsigned char b)
{
    unsigned char p = 0;
    int i;

    for (i = 0; i < 8; i++) {
        if ((b & 1) != 0) {
            p ^= a;
        }
        a = xtime(a);
        b >>= 1;
    }
    return p;
}

static void aes_key_expand(const unsigned char key[16],
                           unsigned char rk[176])
{
    static const unsigned char RCON[10] = {0x01, 0x02, 0x04, 0x08, 0x10,
                                           0x20, 0x40, 0x80, 0x1b, 0x36};
    int i;

    memcpy(rk, key, 16);
    for (i = 4; i < 44; i++) {
        unsigned char t[4];
        const unsigned char *prev = rk + (i - 1) * 4;

        memcpy(t, prev, 4);
        if ((i % 4) == 0) {
            unsigned char tmp = t[0];

            t[0] = AES_SBOX[t[1]] ^ RCON[i / 4 - 1];
            t[1] = AES_SBOX[t[2]];
            t[2] = AES_SBOX[t[3]];
            t[3] = AES_SBOX[tmp];
        }
        rk[i * 4] = rk[(i - 4) * 4] ^ t[0];
        rk[i * 4 + 1] = rk[(i - 4) * 4 + 1] ^ t[1];
        rk[i * 4 + 2] = rk[(i - 4) * 4 + 2] ^ t[2];
        rk[i * 4 + 3] = rk[(i - 4) * 4 + 3] ^ t[3];
    }
}

static void add_round_key(unsigned char s[16], const unsigned char *rk)
{
    int i;

    for (i = 0; i < 16; i++) {
        s[i] ^= rk[i];
    }
}

static void sub_bytes(unsigned char s[16])
{
    int i;

    for (i = 0; i < 16; i++) {
        s[i] = AES_SBOX[s[i]];
    }
}

static void inv_sub_bytes(unsigned char s[16])
{
    int i;

    for (i = 0; i < 16; i++) {
        s[i] = AES_INV_SBOX[s[i]];
    }
}

static void shift_rows(unsigned char s[16])
{
    unsigned char t[16];

    memcpy(t, s, 16);
    s[1] = t[5];
    s[5] = t[9];
    s[9] = t[13];
    s[13] = t[1];
    s[2] = t[10];
    s[6] = t[14];
    s[10] = t[2];
    s[14] = t[6];
    s[3] = t[15];
    s[7] = t[3];
    s[11] = t[7];
    s[15] = t[11];
}

static void inv_shift_rows(unsigned char s[16])
{
    unsigned char t[16];

    memcpy(t, s, 16);
    s[1] = t[13];
    s[5] = t[1];
    s[9] = t[5];
    s[13] = t[9];
    s[2] = t[10];
    s[6] = t[14];
    s[10] = t[2];
    s[14] = t[6];
    s[3] = t[7];
    s[7] = t[11];
    s[11] = t[15];
    s[15] = t[3];
}

static void mix_columns(unsigned char s[16])
{
    int c;

    for (c = 0; c < 4; c++) {
        unsigned char *col = s + c * 4;
        unsigned char a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
        unsigned char t = a0 ^ a1 ^ a2 ^ a3;

        col[0] = a0 ^ t ^ xtime(a0 ^ a1);
        col[1] = a1 ^ t ^ xtime(a1 ^ a2);
        col[2] = a2 ^ t ^ xtime(a2 ^ a3);
        col[3] = a3 ^ t ^ xtime(a3 ^ a0);
    }
}

static void inv_mix_columns(unsigned char s[16])
{
    int c;

    for (c = 0; c < 4; c++) {
        unsigned char *col = s + c * 4;
        unsigned char a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];

        col[0] = gf_mul(a0, 14) ^ gf_mul(a1, 11) ^ gf_mul(a2, 13) ^
                 gf_mul(a3, 9);
        col[1] = gf_mul(a0, 9) ^ gf_mul(a1, 14) ^ gf_mul(a2, 11) ^
                 gf_mul(a3, 13);
        col[2] = gf_mul(a0, 13) ^ gf_mul(a1, 9) ^ gf_mul(a2, 14) ^
                 gf_mul(a3, 11);
        col[3] = gf_mul(a0, 11) ^ gf_mul(a1, 13) ^ gf_mul(a2, 9) ^
                 gf_mul(a3, 14);
    }
}

void wx_aes128_encrypt_block(const unsigned char in[16],
                             const unsigned char key[16],
                             unsigned char out[16])
{
    unsigned char rk[176];
    unsigned char s[16];
    int round;

    aes_key_expand(key, rk);
    memcpy(s, in, 16);
    add_round_key(s, rk);
    for (round = 1; round <= 9; round++) {
        sub_bytes(s);
        shift_rows(s);
        mix_columns(s);
        add_round_key(s, rk + round * 16);
    }
    sub_bytes(s);
    shift_rows(s);
    add_round_key(s, rk + 160);
    memcpy(out, s, 16);
}

void wx_aes128_decrypt_block(const unsigned char in[16],
                             const unsigned char key[16],
                             unsigned char out[16])
{
    unsigned char rk[176];
    unsigned char s[16];
    int round;

    aes_key_expand(key, rk);
    memcpy(s, in, 16);
    add_round_key(s, rk + 160);
    for (round = 9; round >= 1; round--) {
        inv_shift_rows(s);
        inv_sub_bytes(s);
        add_round_key(s, rk + round * 16);
        inv_mix_columns(s);
    }
    inv_shift_rows(s);
    inv_sub_bytes(s);
    add_round_key(s, rk);
    memcpy(out, s, 16);
}

size_t wx_aes_ecb_padded_len(size_t len)
{
    return ((len / 16) + 1) * 16;
}

int wx_aes128_ecb_encrypt(const unsigned char *in, size_t len,
                          const unsigned char key[16], unsigned char *out,
                          size_t *out_len)
{
    size_t total = wx_aes_ecb_padded_len(len);
    size_t pad = total - len;
    size_t off;

    if (in != NULL && len > 0) {
        memcpy(out, in, len);
    }
    memset(out + len, (int)pad, pad);
    for (off = 0; off < total; off += 16) {
        wx_aes128_encrypt_block(out + off, key, out + off);
    }
    if (out_len != NULL) {
        *out_len = total;
    }
    return 0;
}

int wx_aes128_ecb_decrypt(const unsigned char *in, size_t len,
                          const unsigned char key[16], unsigned char *out,
                          size_t *out_len)
{
    size_t off;
    unsigned char last;
    size_t pad;
    size_t i;

    if (in == NULL || len == 0 || (len % 16) != 0) {
        return -1;
    }
    for (off = 0; off < len; off += 16) {
        wx_aes128_decrypt_block(in + off, key, out + off);
    }
    last = out[len - 1];
    pad = (size_t)last;
    if (pad == 0 || pad > 16 || pad > len) {
        return -1;
    }
    for (i = len - pad; i < len; i++) {
        if (out[i] != last) {
            return -1;
        }
    }
    if (out_len != NULL) {
        *out_len = len - pad;
    }
    return 0;
}
