#ifndef WXPUSH_CRYPTO_H
#define WXPUSH_CRYPTO_H

#include <stddef.h>

/* MD5 摘要（16 字节）与十六进制串（33 字节，小写） */
void wx_md5(const unsigned char *data, size_t len, unsigned char out[16]);
void wx_md5_hex(const unsigned char *data, size_t len, char out[33]);

/* AES-128-ECB + PKCS#7 填充后的密文长度 */
size_t wx_aes_ecb_padded_len(size_t len);

/* 单块 AES-128 加解密，in/out 均为 16 字节 */
void wx_aes128_encrypt_block(const unsigned char in[16],
                             const unsigned char key[16],
                             unsigned char out[16]);
void wx_aes128_decrypt_block(const unsigned char in[16],
                             const unsigned char key[16],
                             unsigned char out[16]);

/*
 * AES-128-ECB + PKCS#7。encrypt 的 out 至少 wx_aes_ecb_padded_len(len)
 * 字节；decrypt 的 out 至少 in_len 字节。成功返回 0，填充非法返回 -1。
 */
int wx_aes128_ecb_encrypt(const unsigned char *in, size_t len,
                          const unsigned char key[16], unsigned char *out,
                          size_t *out_len);
int wx_aes128_ecb_decrypt(const unsigned char *in, size_t len,
                          const unsigned char key[16], unsigned char *out,
                          size_t *out_len);

#endif /* WXPUSH_CRYPTO_H */
