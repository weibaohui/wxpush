/*
 * crypto_check.c —— 自测用：校验 MD5、AES-128-ECB 与 PKCS#7 填充实现。
 * 无参数时运行内置向量；`dec <hexkey> <in> <out>` 用于解密自测上传密文。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "crypto.h"

static int hex_to_bytes(const char *hex, unsigned char *out, size_t cap)
{
    size_t len = strlen(hex);
    size_t i;

    if ((len % 2) != 0 || len / 2 > cap) {
        return -1;
    }
    for (i = 0; i < len / 2; i++) {
        char hi = hex[i * 2];
        char lo = hex[i * 2 + 1];
        int h = (hi >= '0' && hi <= '9')   ? hi - '0'
                : (hi >= 'a' && hi <= 'f') ? hi - 'a' + 10
                : (hi >= 'A' && hi <= 'F') ? hi - 'A' + 10
                                           : -1;
        int l = (lo >= '0' && lo <= '9')   ? lo - '0'
                : (lo >= 'a' && lo <= 'f') ? lo - 'a' + 10
                : (lo >= 'A' && lo <= 'F') ? lo - 'A' + 10
                                           : -1;
        if (h < 0 || l < 0) {
            return -1;
        }
        out[i] = (unsigned char)((h << 4) | l);
    }
    return (int)(len / 2);
}

static int check_md5(void)
{
    static const struct {
        const char *input;
        const char *want;
    } cases[] = {
        {"", "d41d8cd98f00b204e9800998ecf8427e"},
        {"abc", "900150983cd24fb0d6963f7d28e17f72"},
        {"message digest", "f96b697d7cb7938d525a2f31aaf161d0"},
        {"abcdefghijklmnopqrstuvwxyz", "c3fcd3d76192e4007dfb496cca67e13b"},
        {"123456789012345678901234567890123456789012345678901234567890123456789"
         "01234567890",
         "57edf4a22be3c955ac49da2e2107b67a"},
    };
    size_t i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char got[33];

        wx_md5_hex((const unsigned char *)cases[i].input,
                   strlen(cases[i].input), got);
        if (strcmp(got, cases[i].want) != 0) {
            fprintf(stderr, "md5 mismatch for %s: %s != %s\n", cases[i].input,
                    got, cases[i].want);
            return -1;
        }
    }
    return 0;
}

static int check_aes(void)
{
    static const unsigned char key[16] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05,
                                          0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b,
                                          0x0c, 0x0d, 0x0e, 0x0f};
    static const unsigned char pt[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55,
                                         0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb,
                                         0xcc, 0xdd, 0xee, 0xff};
    unsigned char expect[16] = {0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30,
                                0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a};
    unsigned char got[16];
    unsigned char back[16];
    size_t sizes[] = {0, 1, 15, 16, 17, 31, 32, 33, 1000};
    size_t si;

    wx_aes128_encrypt_block(pt, key, got);
    if (memcmp(got, expect, 16) != 0) {
        fprintf(stderr, "aes encrypt block mismatch\n");
        return -1;
    }
    wx_aes128_decrypt_block(got, key, back);
    if (memcmp(back, pt, 16) != 0) {
        fprintf(stderr, "aes decrypt block mismatch\n");
        return -1;
    }

    for (si = 0; si < sizeof(sizes) / sizeof(sizes[0]); si++) {
        size_t n = sizes[si];
        size_t padded = wx_aes_ecb_padded_len(n);
        unsigned char *buf = malloc(n > 0 ? n : 1);
        unsigned char *enc = malloc(padded);
        unsigned char *dec = malloc(padded);
        size_t out_len = 0;
        size_t i;

        if (buf == NULL || enc == NULL || dec == NULL) {
            free(buf);
            free(enc);
            free(dec);
            return -1;
        }
        for (i = 0; i < n; i++) {
            buf[i] = (unsigned char)((i * 37 + 11) & 0xff);
        }
        if (padded != ((n / 16) + 1) * 16) {
            fprintf(stderr, "padded len mismatch for %zu\n", n);
            free(buf);
            free(enc);
            free(dec);
            return -1;
        }
        wx_aes128_ecb_encrypt(buf, n, key, enc, &out_len);
        if (out_len != padded) {
            fprintf(stderr, "encrypt out_len mismatch for %zu\n", n);
            free(buf);
            free(enc);
            free(dec);
            return -1;
        }
        if (wx_aes128_ecb_decrypt(enc, padded, key, dec, &out_len) != 0 ||
            out_len != n || (n > 0 && memcmp(buf, dec, n) != 0)) {
            fprintf(stderr, "roundtrip mismatch for %zu\n", n);
            free(buf);
            free(enc);
            free(dec);
            return -1;
        }
        free(buf);
        free(enc);
        free(dec);
    }
    return 0;
}

static int decrypt_file(const char *hexkey, const char *in_path,
                        const char *out_path)
{
    unsigned char key[16];
    unsigned char *in = NULL;
    unsigned char *out = NULL;
    FILE *fp;
    long size;
    size_t out_len = 0;
    int rc = 1;

    if (hex_to_bytes(hexkey, key, sizeof(key)) != 16) {
        fprintf(stderr, "invalid key\n");
        return 1;
    }
    fp = fopen(in_path, "rb");
    if (fp == NULL) {
        fprintf(stderr, "cannot open %s\n", in_path);
        return 1;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return 1;
    }
    size = ftell(fp);
    if (size < 0 || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return 1;
    }
    in = malloc((size_t)size > 0 ? (size_t)size : 1);
    out = malloc((size_t)size > 0 ? (size_t)size : 1);
    if (in == NULL || out == NULL) {
        goto done;
    }
    if (size > 0 && fread(in, 1, (size_t)size, fp) != (size_t)size) {
        goto done;
    }
    fclose(fp);
    fp = NULL;
    if (wx_aes128_ecb_decrypt(in, (size_t)size, key, out, &out_len) != 0) {
        fprintf(stderr, "decrypt failed\n");
        goto done;
    }
    fp = fopen(out_path, "wb");
    if (fp == NULL) {
        goto done;
    }
    if (out_len > 0 && fwrite(out, 1, out_len, fp) != out_len) {
        goto done;
    }
    rc = 0;

done:
    if (fp != NULL) {
        fclose(fp);
    }
    free(in);
    free(out);
    return rc;
}

int main(int argc, char **argv)
{
    if (argc == 5 && strcmp(argv[1], "dec") == 0) {
        return decrypt_file(argv[2], argv[3], argv[4]);
    }
    if (argc != 1) {
        fprintf(stderr, "usage: crypto_check [dec <hexkey> <in> <out>]\n");
        return 2;
    }
    if (check_md5() != 0 || check_aes() != 0) {
        return 1;
    }
    printf("crypto ok\n");
    return 0;
}
