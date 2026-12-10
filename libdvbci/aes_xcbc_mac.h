#ifndef __AES_XCBC_H_
#define __AES_XCBC_H_

struct aes_xcbc_mac_ctx
{
	uint8_t K[3][16];
	uint8_t IV[16];
	int buflen;
};

int aes_xcbc_mac_init(struct aes_xcbc_mac_ctx *ctx, const uint8_t *key);
int aes_xcbc_mac_process(struct aes_xcbc_mac_ctx *ctx, const uint8_t *in, unsigned int len);
int aes_xcbc_mac_done(struct aes_xcbc_mac_ctx *ctx, uint8_t *out);

/* AES-128 without padding, on whole blocks of 16 bytes; in and out may be
 * the same buffer. They return 0, or -1 when OpenSSL fails. */
int aes_128_ecb_encrypt(const uint8_t *key, const uint8_t *in, uint8_t *out, unsigned int len);
int aes_128_cbc_crypt(const uint8_t *key, const uint8_t *iv, const uint8_t *in, uint8_t *out, unsigned int len, int encrypt);

#endif
