/* Known-answer and speed test through /dev/crypto.  cc -O2 -o cvctest cvctest.c */
#include <sys/ioctl.h>
#include <sys/time.h>
#include <crypto/cryptodev.h>
#include <err.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int fd, bad;

static size_t
hex(const char *s, uint8_t *o)
{
    size_t n = 0;
    unsigned v;

    for (; s[0] && s[1]; s += 2) {
	sscanf(s, "%2x", &v);
	o[n++] = v;
    }
    return n;
}

static void
kat(const char *name, int cipher, int mac, const char *key, const char *mkey,
    const char *iv, const uint8_t *in, size_t len, const char *want_out,
    const char *want_mac)
{
    uint8_t k[64], mk[64] = { 0 }, v[16], out[256], tag[64], w[256];
    struct session_op s;
    struct crypt_op c;
    int ok = 1;

    memset(&s, 0, sizeof(s));
    memset(&c, 0, sizeof(c));
    s.cipher = cipher;
    s.mac = mac;
    if (cipher) {
	s.keylen = hex(key, k);
	s.key = (void *)k;
    }
    if (mac) {
	/* cryptodev wants a fixed length; zero padding keeps the HMAC */
	size_t n = hex(mkey, mk);

	s.mackeylen = mac == CRYPTO_SHA1_HMAC ? 20 :
	    mac == CRYPTO_SHA2_256_HMAC ? 32 : n;
	s.mackey = (void *)mk;
    }
    if (ioctl(fd, CIOCGSESSION, &s) == -1) {
	warn("%s: session", name);
	bad++;
	return;
    }
    c.ses = s.ses;
    c.op = COP_ENCRYPT;
    c.len = len;
    c.src = (void *)(uintptr_t)in;
    c.dst = cipher ? (void *)out : NULL;
    c.mac = mac ? (void *)tag : NULL;
    if (iv != NULL) {
	hex(iv, v);
	c.iv = (void *)v;
    }
    if (ioctl(fd, CIOCCRYPT, &c) == -1) {
	warn("%s: crypt", name);
	ok = 0;
    } else {
	if (want_out) {
	    size_t n = hex(want_out, w);
	    ok &= memcmp(out, w, n) == 0;
	}
	if (want_mac) {
	    size_t n = hex(want_mac, w);
	    ok &= memcmp(tag, w, n) == 0;
	}
    }
    printf("%-18s %s\n", name, ok ? "ok" : "FAILED");
    bad += !ok;
    ioctl(fd, CIOCFSESSION, &s.ses);
}

static void
speed(void)
{
    static const size_t sizes[] = {
        64, 1024, 4096, 8192, 16368, 16384, 32768, 65520
    };
    static uint8_t k[16], iv[16], buf[65536];
    struct session_op s;
    struct crypt_op c;
    struct timeval a, b;
    double t;
    size_t j;
    int i, n;

    memset(&s, 0, sizeof(s));
    s.cipher = CRYPTO_AES_CBC;
    s.keylen = 16;
    s.key = (void *)k;
    if (ioctl(fd, CIOCGSESSION, &s) == -1)
	err(1, "session");
    printf("AES-128-CBC encrypt\n   bytes    us/op    MB/s\n");
    for (j = 0; j < sizeof(sizes) / sizeof(sizes[0]); j++) {
	memset(&c, 0, sizeof(c));
	c.ses = s.ses;
	c.op = COP_ENCRYPT;
	c.len = sizes[j];
	c.src = c.dst = (void *)buf;
	c.iv = (void *)iv;
	n = 2000;
	gettimeofday(&a, NULL);
	for (i = 0; i < n; i++)
	    if (ioctl(fd, CIOCCRYPT, &c) == -1)
		err(1, "crypt");
	gettimeofday(&b, NULL);
	t = (b.tv_sec - a.tv_sec) + (b.tv_usec - a.tv_usec) / 1e6;
	printf("%8zu %8.1f %7.1f\n", sizes[j], t / n * 1e6,
	    (double)n * sizes[j] / t / 1e6);
    }
}

int
main(void)
{
    uint8_t p[64];

    if ((fd = open("/dev/crypto", O_RDWR)) == -1)
	err(1, "/dev/crypto");

    hex("6bc1bee22e409f96e93d7e117393172a", p);
    kat("AES-128-CBC", CRYPTO_AES_CBC, 0, "2b7e151628aed2a6abf7158809cf4f3c",
        NULL, "000102030405060708090a0b0c0d0e0f", p, 16,
        "7649abac8119b246cee98e9b12e9197d", NULL);
    kat("AES-128-CTR", CRYPTO_AES_CTR, 0,
        "ae6852f8121067cc4bf7a5765577f39e00000030", NULL,
        "0000000000000000", (const uint8_t *)"Single block msg", 16,
        "e4095d4fb7a7b3792d6175a3261311b8", NULL);
    hex("d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a72"
        "1c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b391aafd255", p);
    kat("AES-128-GCM", CRYPTO_AES_GCM_16, CRYPTO_AES_128_GMAC,
        "feffe9928665731c6d6a8f9467308308cafebabe",
        "feffe9928665731c6d6a8f9467308308cafebabe",
        "facedbaddecaf888", p, 64,
        "42831ec2217774244b7221b784d0d49ce3aa212f2c02a4e035c17e2329aca12e"
        "21d514b25466931c7d8f6a5aac84aa051ba30b396a0aac973d58e091473f5985",
        "4d5c2af327cd64a62cf35abd2ba6fab4");
    kat("HMAC-SHA1", 0, CRYPTO_SHA1_HMAC, NULL, "4a656665", NULL,
        (const uint8_t *)"what do ya want for nothing?", 28, NULL,
        "effcdf6ae5eb2fa2d27416d5f184df9c259a7c79");
    kat("HMAC-SHA2-256", 0, CRYPTO_SHA2_256_HMAC, NULL, "4a656665", NULL,
        (const uint8_t *)"what do ya want for nothing?", 28, NULL,
        "5bdcc146bf60754e6a042426089575c7");

    speed();
    return bad != 0;
}