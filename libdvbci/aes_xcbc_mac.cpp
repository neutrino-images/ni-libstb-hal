#include <stdint.h>
#include <string.h>
#include <openssl/evp.h>

#include "aes_xcbc_mac.h"

static int aes_128_crypt(const EVP_CIPHER *cipher, const uint8_t *key, const uint8_t *iv, const uint8_t *in, uint8_t *out, unsigned int len, int encrypt)
{
	EVP_CIPHER_CTX *c;
	int outl = 0;
	int ret = -1;

	/* nothing to hold back for a final block without padding */
	len &= ~15U;

	c = EVP_CIPHER_CTX_new();
	if (!c)
		return -1;

	if (EVP_CipherInit_ex(c, cipher, NULL, key, iv, encrypt) == 1 &&
		EVP_CIPHER_CTX_set_padding(c, 0) == 1 &&
		EVP_CipherUpdate(c, out, &outl, in, len) == 1 &&
		outl == (int)len)
		ret = 0;

	EVP_CIPHER_CTX_free(c);

	return ret;
}

int aes_128_ecb_encrypt(const uint8_t *key, const uint8_t *in, uint8_t *out, unsigned int len)
{
	return aes_128_crypt(EVP_aes_128_ecb(), key, NULL, in, out, len, 1);
}

int aes_128_cbc_crypt(const uint8_t *key, const uint8_t *iv, const uint8_t *in, uint8_t *out, unsigned int len, int encrypt)
{
	return aes_128_crypt(EVP_aes_128_cbc(), key, iv, in, out, len, encrypt);
}

int aes_xcbc_mac_init(struct aes_xcbc_mac_ctx *ctx, const uint8_t *key)
{
	int y, x;

	for (y = 0; y < 3; y++)
	{
		for (x = 0; x < 16; x++)
			ctx->K[y][x] = y + 1;
	}

	/* K1, K2 and K3 are 0x01.., 0x02.. and 0x03.. under the key */
	if (aes_128_ecb_encrypt(key, ctx->K[0], ctx->K[0], sizeof(ctx->K)))
		return -1;

	memset(ctx->IV, 0, 16);
	ctx->buflen = 0;

	return 0;
}

int aes_xcbc_mac_process(struct aes_xcbc_mac_ctx *ctx, const uint8_t *in, unsigned int len)
{
	while (len)
	{
		if (ctx->buflen == 16)
		{
			/* under K1 */
			if (aes_128_ecb_encrypt(ctx->K[0], ctx->IV, ctx->IV, 16))
				return -1;
			ctx->buflen = 0;
		}
		ctx->IV[ctx->buflen++] ^= *in++;
		--len;
	}

	return 0;
}

int aes_xcbc_mac_done(struct aes_xcbc_mac_ctx *ctx, uint8_t *out)
{
	int i;

	if (ctx->buflen == 16)
	{
		/* K2 */
		for (i = 0; i < 16; i++)
			ctx->IV[i] ^= ctx->K[1][i];
	}
	else
	{
		ctx->IV[ctx->buflen] ^= 0x80;
		/* K3 */
		for (i = 0; i < 16; i++)
			ctx->IV[i] ^= ctx->K[2][i];
	}

	/* under K1 */
	if (aes_128_ecb_encrypt(ctx->K[0], ctx->IV, ctx->IV, 16))
		return -1;
	memcpy(out, ctx->IV, 16);

	return 0;
}
