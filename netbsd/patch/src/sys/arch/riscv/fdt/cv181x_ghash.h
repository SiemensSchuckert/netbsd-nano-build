/*
 * Constant-time GHASH for 64-bit CPUs without carry-less multiply.
 * Method of BearSSL ghash_ctmul64.c, Copyright (c) 2016 Thomas Pornin,
 * MIT license: integer multiplications with "holes" to stop carries.
 */
#ifndef _CV181X_GHASH_H_
#define _CV181X_GHASH_H_

static inline uint64_t
cvc_bmul64(uint64_t x, uint64_t y)
{
	const uint64_t m0 = 0x1111111111111111ULL, m1 = m0 << 1;
	const uint64_t m2 = m0 << 2, m3 = m0 << 3;
	const uint64_t x0 = x & m0, x1 = x & m1, x2 = x & m2, x3 = x & m3;
	const uint64_t y0 = y & m0, y1 = y & m1, y2 = y & m2, y3 = y & m3;
	uint64_t z0, z1, z2, z3;

	z0 = (x0 * y0) ^ (x1 * y3) ^ (x2 * y2) ^ (x3 * y1);
	z1 = (x0 * y1) ^ (x1 * y0) ^ (x2 * y3) ^ (x3 * y2);
	z2 = (x0 * y2) ^ (x1 * y1) ^ (x2 * y0) ^ (x3 * y3);
	z3 = (x0 * y3) ^ (x1 * y2) ^ (x2 * y1) ^ (x3 * y0);
	return (z0 & m0) | (z1 & m1) | (z2 & m2) | (z3 & m3);
}

static inline uint64_t
cvc_rev64(uint64_t x)
{
#define RMS(m, s) (x = ((x & (uint64_t)(m)) << (s)) | ((x >> (s)) & (uint64_t)(m)))
	RMS(0x5555555555555555ULL, 1);
	RMS(0x3333333333333333ULL, 2);
	RMS(0x0F0F0F0F0F0F0F0FULL, 4);
	RMS(0x00FF00FF00FF00FFULL, 8);
	RMS(0x0000FFFF0000FFFFULL, 16);
#undef RMS
	return (x << 32) | (x >> 32);
}

/* y = GHASH_h(y, data); a partial last block is zero padded. */
static inline void
cvc_ghash(uint8_t y[16], const uint8_t h[16], const uint8_t *data, size_t len)
{
	uint64_t y0, y1, y2, h0, h1, h2, h0r, h1r, h2r;

	y1 = be64dec(y);
	y0 = be64dec(y + 8);
	h1 = be64dec(h);
	h0 = be64dec(h + 8);
	h0r = cvc_rev64(h0);
	h1r = cvc_rev64(h1);
	h2 = h0 ^ h1;
	h2r = h0r ^ h1r;

	while (len > 0) {
		uint8_t tmp[16];
		const uint8_t *src;
		uint64_t y0r, y1r, y2r, z0, z1, z2, z0h, z1h, z2h;
		uint64_t v0, v1, v2, v3;

		if (len >= 16) {
			src = data;
			data += 16;
			len -= 16;
		} else {
			memset(tmp, 0, sizeof(tmp));
			memcpy(tmp, data, len);
			src = tmp;
			len = 0;
		}
		y1 ^= be64dec(src);
		y0 ^= be64dec(src + 8);

		y0r = cvc_rev64(y0);
		y1r = cvc_rev64(y1);
		y2 = y0 ^ y1;
		y2r = y0r ^ y1r;

		z0 = cvc_bmul64(y0, h0);
		z1 = cvc_bmul64(y1, h1);
		z2 = cvc_bmul64(y2, h2);
		z0h = cvc_bmul64(y0r, h0r);
		z1h = cvc_bmul64(y1r, h1r);
		z2h = cvc_bmul64(y2r, h2r);
		z2 ^= z0 ^ z1;
		z2h ^= z0h ^ z1h;
		z0h = cvc_rev64(z0h) >> 1;
		z1h = cvc_rev64(z1h) >> 1;
		z2h = cvc_rev64(z2h) >> 1;

		v0 = z0;
		v1 = z0h ^ z2;
		v2 = z1 ^ z2h;
		v3 = z1h;

		v3 = (v3 << 1) | (v2 >> 63);
		v2 = (v2 << 1) | (v1 >> 63);
		v1 = (v1 << 1) | (v0 >> 63);
		v0 = (v0 << 1);

		v2 ^= v0 ^ (v0 >> 1) ^ (v0 >> 2) ^ (v0 >> 7);
		v1 ^= (v0 << 63) ^ (v0 << 62) ^ (v0 << 57);
		v3 ^= v1 ^ (v1 >> 1) ^ (v1 >> 2) ^ (v1 >> 7);
		v2 ^= (v1 << 63) ^ (v1 << 62) ^ (v1 << 57);

		y0 = v2;
		y1 = v3;
	}
	be64enc(y, y1);
	be64enc(y + 8, y0);
}

#endif /* _CV181X_GHASH_H_ */
