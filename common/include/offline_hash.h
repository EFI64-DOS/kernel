// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include <stdint.h>
#include <stddef.h>
/* public domain sha256 implementation based on fips180-3 */

struct sha256 {
	uint64_t len;    /* processed message length */
	uint32_t h[8];   /* hash state */
	uint8_t buf[64]; /* message block buffer */
};

void sha256_init(struct sha256 *);
void sha256_update(struct sha256 *,const void *,size_t);
void sha256_sum(struct sha256 *,uint8_t *);
void AccountEncode(char encoded[160],const char *password,const unsigned char salt[16]);
void AccountKey(uint8_t out[32],const char *password,const char *salt,unsigned rounds);
void SecureClear(void *,size_t);
