/* $NetBSD$ */

/*
 * CV181x / SG2002 CryptoDMA driver for opencrypto(9).
 *
 * AES-CBC, AES-CTR, AES-GCM (engine CTR, CPU GHASH), HMAC-SHA1 and
 * HMAC-SHA2-256, for /dev/crypto and IPsec.
 *
 * Every request is copied through the driver's own DMA buffers and polled
 * to completion, so process() never sleeps and the engine can never write
 * into memory that belongs to somebody else.
 *
 * Do not change these without long stress tests (they hang the engine or
 * the whole SoC): one operation per descriptor, no descriptor chains,
 * never encrypt in place, write burst 2.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/types.h>
#include <sys/bus.h>
#include <sys/cprng.h>
#include <sys/device.h>
#include <sys/endian.h>
#include <sys/evcnt.h>
#include <sys/kmem.h>
#include <sys/mbuf.h>
#include <sys/mutex.h>
#include <sys/systm.h>
#include <sys/time.h>
#include <sys/uio.h>

#include <opencrypto/cryptodev.h>

#include <dev/fdt/fdtvar.h>

#include <arch/riscv/fdt/cv181x_ghash.h>

/* Registers */
#define CVC_CTRL		0x000
#define CVC_INT_MASK		0x004
#define CVC_DESC_LO		0x008
#define CVC_DESC_HI		0x00c
#define CVC_STATUS		0x010
#define  CVC_STATUS_CIPHER	1
#define  CVC_STATUS_HASH	2
#define  CVC_STATUS_ALL		7
#define CVC_HASH_STATE(i)	(0x1c0 + (i) * 4)

/* write burst 2, read burst 16, descriptor mode, enable */
#define CVC_CTRL_GO		((2 << 24) | (16 << 16) | 3)

/* Descriptor: 32 little-endian words */
#define CVC_DESC_SIZE		128
#define CVC_D_CTRL		0
#define  CVC_C_BASE		(0xf | __BIT(19))
#define  CVC_C_KEY		__BIT(9)
#define  CVC_C_HASH		__BIT(12)
#define  CVC_C_IV		__BIT(23)
#define CVC_D_ALG		1
#define  CVC_A_ENCRYPT		__BIT(0)
#define  CVC_A_CBC		__BIT(1)
#define  CVC_A_CTR		__BIT(2)
#define  CVC_A_AES256		__BIT(3)
#define  CVC_A_AES192		__BIT(4)
#define  CVC_A_AES128		__BIT(5)
#define  CVC_A_SHA1		1
#define  CVC_A_SHA256		3
#define CVC_D_SRC		4
#define CVC_D_DST		6
#define CVC_D_LEN		8
#define CVC_D_KEY		10	/* cipher key, or hash state */
#define CVC_D_IVW		18

#define CVC_MAXLEN		65536	/* largest region of one request */
#define CVC_BUFLEN		(CVC_MAXLEN + 128) /* + padding / E(J0) */
#define CVC_MAXAAD		256
#define CVC_NSESSIONS		256
#define CVC_TIMEOUT_MS		20

enum cvc_mode { CVC_ECB, CVC_CBC, CVC_CTR };

struct cvc_dma {
	bus_dmamap_t		map;
	bus_dma_segment_t	seg;
	void			*kva;
	size_t			size;
};

struct cvc_session {
	bool		used;
	int		calg;		/* CRYPTO_* cipher, or 0 */
	int		aalg;		/* CRYPTO_* MAC, or 0 */
	u_int		klen;		/* AES key bytes */
	uint8_t		key[32];
	uint8_t		nonce[4];	/* CTR, GCM salt */
	uint64_t	ivcnt;		/* CTR, GCM IV generator */
	uint8_t		h[16];		/* GHASH key */
	uint8_t		istate[32];	/* HMAC inner and outer states */
	uint8_t		ostate[32];
};

struct cvc_softc {
	device_t		sc_dev;
	bus_space_tag_t		sc_bst;
	bus_space_handle_t	sc_bsh;
	bus_dma_tag_t		sc_dmat;

	kmutex_t		sc_lock;	/* everything below */
	struct cvc_dma		sc_desc, sc_in, sc_out;
	bool			sc_dead;
	int32_t			sc_cid;
	struct cvc_session	sc_ses[CVC_NSESSIONS];
	uint8_t			sc_aad[CVC_MAXAAD];

	struct evcnt		sc_ev_aes, sc_ev_sha, sc_ev_fail;
};

static int	cvc_match(device_t, cfdata_t, void *);
static void	cvc_attach(device_t, device_t, void *);

CFATTACH_DECL_NEW(cv181x_crypto, sizeof(struct cvc_softc),
    cvc_match, cvc_attach, NULL, NULL);

static const struct device_compatible_entry compat_data[] = {
	{ .compat = "sophgo,sg2002-cryptodma" },
	{ .compat = "cvitek,cv181x-cryptodma" },
	DEVICE_COMPAT_EOL
};

#define RD4(sc, r)	bus_space_read_4((sc)->sc_bst, (sc)->sc_bsh, (r))
#define WR4(sc, r, v)	bus_space_write_4((sc)->sc_bst, (sc)->sc_bsh, (r), (v))

/* ---- engine ---------------------------------------------------------- */

static void
cvc_sync(struct cvc_softc *sc, struct cvc_dma *d, size_t len, int ops)
{

	bus_dmamap_sync(sc->sc_dmat, d->map, 0,
	    roundup2(len, COHERENCY_UNIT), ops);
}

static bool
cvc_expired(const struct bintime *end)
{
	struct bintime now;

	binuptime(&now);
	return bintimecmp(&now, end, >);
}

/*
 * Run the descriptor in sc_desc.  On failure the engine is never used again
 * (it has no abort) and it may still own the three buffers, which is why
 * they are never freed or handed out again.
 */
static int
cvc_run(struct cvc_softc *sc, size_t inlen, size_t outlen, uint32_t done)
{
	const bus_addr_t da = sc->sc_desc.map->dm_segs[0].ds_addr;
	struct bintime end;
	uint32_t status, mask;
	u_int polls = 0;

	KASSERT(mutex_owned(&sc->sc_lock));
	if (sc->sc_dead)
		return EIO;

	cvc_sync(sc, &sc->sc_in, inlen, BUS_DMASYNC_PREWRITE);
	if (outlen)
		cvc_sync(sc, &sc->sc_out, outlen, BUS_DMASYNC_PREREAD);
	cvc_sync(sc, &sc->sc_desc, CVC_DESC_SIZE,
	    BUS_DMASYNC_PREREAD | BUS_DMASYNC_PREWRITE);

	mask = RD4(sc, CVC_INT_MASK);
	WR4(sc, CVC_INT_MASK, CVC_STATUS_ALL);
	WR4(sc, CVC_STATUS, CVC_STATUS_ALL);
	WR4(sc, CVC_DESC_LO, BUS_ADDR_LO32(da));
	WR4(sc, CVC_DESC_HI, BUS_ADDR_HI32(da));
	WR4(sc, CVC_CTRL, CVC_CTRL_GO);

	const struct bintime tmo = ms2bintime(CVC_TIMEOUT_MS);
	binuptime(&end);
	bintime_add(&end, &tmo);
	while ((status = RD4(sc, CVC_STATUS)) == 0) {
		if ((++polls & 63) == 0 && cvc_expired(&end)) {
			status = RD4(sc, CVC_STATUS);
			break;
		}
	}
	if (status != done) {
		sc->sc_dead = true;
		sc->sc_ev_fail.ev_count++;
		printf("%s: DMA failed, status %#x; engine disabled until "
		    "reboot\n", device_xname(sc->sc_dev), status);
		return EIO;
	}
	WR4(sc, CVC_STATUS, CVC_STATUS_ALL);
	WR4(sc, CVC_INT_MASK, mask);

	cvc_sync(sc, &sc->sc_desc, CVC_DESC_SIZE,
	    BUS_DMASYNC_POSTREAD | BUS_DMASYNC_POSTWRITE);
	cvc_sync(sc, &sc->sc_in, inlen, BUS_DMASYNC_POSTWRITE);
	if (outlen)
		cvc_sync(sc, &sc->sc_out, outlen, BUS_DMASYNC_POSTREAD);
	return 0;
}

static void
cvc_desc_init(struct cvc_softc *sc, uint32_t ctrl, uint32_t alg, size_t len)
{
	uint32_t *d = sc->sc_desc.kva;
	const bus_addr_t src = sc->sc_in.map->dm_segs[0].ds_addr;

	memset(d, 0, CVC_DESC_SIZE);
	d[CVC_D_CTRL] = htole32(ctrl);
	d[CVC_D_ALG] = htole32(alg);
	d[CVC_D_SRC] = htole32(BUS_ADDR_LO32(src));
	d[CVC_D_SRC + 1] = htole32(BUS_ADDR_HI32(src));
	d[CVC_D_LEN] = htole32(len);
}

/* AES over sc_in[0..len) into sc_out; len is rounded up to whole blocks. */
static int
cvc_aes(struct cvc_softc *sc, enum cvc_mode mode, bool enc,
    const uint8_t *key, u_int klen, const uint8_t *iv, size_t len)
{
	const size_t n = roundup2(len, 16);
	const bus_addr_t dst = sc->sc_out.map->dm_segs[0].ds_addr;
	uint32_t *d = sc->sc_desc.kva;
	uint32_t ctrl = CVC_C_BASE | CVC_C_KEY;
	uint32_t alg;

	KASSERT(n > 0 && n <= CVC_BUFLEN);

	alg = klen == 16 ? CVC_A_AES128 :
		klen == 24 ? CVC_A_AES192 : CVC_A_AES256;
	if (mode != CVC_ECB) {
		ctrl |= CVC_C_IV;
		alg |= mode == CVC_CBC ? CVC_A_CBC : CVC_A_CTR;
	}
	if (enc || mode == CVC_CTR)
		alg |= CVC_A_ENCRYPT;

	memset((uint8_t *)sc->sc_in.kva + len, 0, n - len);
	cvc_desc_init(sc, ctrl, alg, n);
	d[CVC_D_DST] = htole32(BUS_ADDR_LO32(dst));
	d[CVC_D_DST + 1] = htole32(BUS_ADDR_HI32(dst));
	memcpy(&d[CVC_D_KEY], key, klen);
	if (mode != CVC_ECB)
		memcpy(&d[CVC_D_IVW], iv, 16);

	sc->sc_ev_aes.ev_count++;
	return cvc_run(sc, n, n, CVC_STATUS_CIPHER);
}

/* Compress the whole blocks in sc_in[0..len) into state (big-endian). */
static int
cvc_compress(struct cvc_softc *sc, bool sha256, uint8_t *state, size_t len)
{
	uint32_t *d = sc->sc_desc.kva;
	const u_int words = sha256 ? 8 : 5;
	int error;

	KASSERT(len > 0 && len % 64 == 0 && len <= CVC_BUFLEN);

	cvc_desc_init(sc, CVC_C_BASE | CVC_C_HASH,
	    sha256 ? CVC_A_SHA256 : CVC_A_SHA1, len);
	memcpy(&d[CVC_D_KEY], state, words * 4);

	sc->sc_ev_sha.ev_count++;
	error = cvc_run(sc, len, 0, CVC_STATUS_HASH);
	if (error)
		return error;
	for (u_int i = 0; i < words; i++)
		le32enc(state + i * 4, RD4(sc, CVC_HASH_STATE(i)));
	return 0;
}

static const uint8_t cvc_sha1_iv[20] = {
	0x67,0x45,0x23,0x01, 0xef,0xcd,0xab,0x89, 0x98,0xba,0xdc,0xfe,
	0x10,0x32,0x54,0x76, 0xc3,0xd2,0xe1,0xf0,
};
static const uint8_t cvc_sha256_iv[32] = {
	0x6a,0x09,0xe6,0x67, 0xbb,0x67,0xae,0x85, 0x3c,0x6e,0xf3,0x72,
	0xa5,0x4f,0xf5,0x3a, 0x51,0x0e,0x52,0x7f, 0x9b,0x05,0x68,0x8c,
	0x1f,0x83,0xd9,0xab, 0x5b,0xe0,0xcd,0x19,
};

/*
 * Pad the len bytes in sc_in, which follow "prefix" bytes already hashed
 * into state, and finish the hash.
 */
static int
cvc_sha_final(struct cvc_softc *sc, bool sha256, uint8_t *state,
    size_t len, size_t prefix)
{
	uint8_t *in = sc->sc_in.kva;
	const size_t n = roundup2(len + 9, 64);

	in[len] = 0x80;
	memset(in + len + 1, 0, n - len - 1);
	be64enc(in + n - 8, (uint64_t)(prefix + len) * 8);
	return cvc_compress(sc, sha256, state, n);
}

/* HMAC of the len bytes in sc_in. */
static int
cvc_hmac(struct cvc_softc *sc, const struct cvc_session *s, size_t len,
    uint8_t mac[32])
{
	const bool sha256 = s->aalg == CRYPTO_SHA2_256_HMAC;
	const size_t dlen = sha256 ? 32 : 20;
	uint8_t inner[32];
	int error;

	memcpy(inner, s->istate, dlen);
	error = cvc_sha_final(sc, sha256, inner, len, 64);
	if (error)
		return error;
	memcpy(sc->sc_in.kva, inner, dlen);
	memcpy(mac, s->ostate, dlen);
	error = cvc_sha_final(sc, sha256, mac, dlen, 64);
	explicit_memset(inner, 0, sizeof(inner));
	return error;
}

static int
cvc_hmac_setkey(struct cvc_softc *sc, struct cvc_session *s,
    const uint8_t *key, size_t klen)
{
	const bool sha256 = s->aalg == CRYPTO_SHA2_256_HMAC;
	uint8_t *in = sc->sc_in.kva;
	int error = 0;

	if (klen > 64)
		return EINVAL;
	for (u_int pass = 0; pass < 2 && error == 0; pass++) {
		uint8_t *state = pass ? s->ostate : s->istate;

		memset(in, pass ? HMAC_OPAD_VAL : HMAC_IPAD_VAL, 64);
		for (size_t i = 0; i < klen; i++)
			in[i] ^= key[i];
		if (sha256)
			memcpy(state, cvc_sha256_iv, 32);
		else
			memcpy(state, cvc_sha1_iv, 20);
		error = cvc_compress(sc, sha256, state, 64);
	}
	explicit_memset(in, 0, 64);
	return error;
}

/*
 * Clear the key from the descriptor.  The data buffers are private to the
 * driver and are not cleared: doing so cost two extra passes over the data.
 */
static void
cvc_scrub(struct cvc_softc *sc)
{

	if (!sc->sc_dead)
		explicit_memset(sc->sc_desc.kva, 0, CVC_DESC_SIZE);
}

/* ---- request buffers ------------------------------------------------- */

static size_t
cvc_buflen(struct cryptop *crp)
{

	if (crp->crp_flags & CRYPTO_F_IMBUF)
		return m_length(crp->crp_buf);
	if (crp->crp_flags & CRYPTO_F_IOV) {
		const struct uio *uio = crp->crp_buf;
		size_t n = 0;

		for (int i = 0; i < uio->uio_iovcnt; i++)
			n += uio->uio_iov[i].iov_len;
		return n;
	}
	return crp->crp_ilen;
}

static bool
cvc_inside(struct cryptop *crp, size_t off, size_t len)
{
	const size_t total = cvc_buflen(crp);

	return off <= total && len <= total - off;
}

static void
cvc_get(struct cryptop *crp, int off, int len, void *dst)
{

	if (len == 0)
		return;
	if (crp->crp_flags & CRYPTO_F_IMBUF)
		m_copydata(crp->crp_buf, off, len, dst);
	else if (crp->crp_flags & CRYPTO_F_IOV)
		cuio_copydata(crp->crp_buf, off, len, dst);
	else
		memcpy(dst, (char *)crp->crp_buf + off, len);
}

static void
cvc_put(struct cryptop *crp, int off, int len, void *src)
{

	if (len == 0)
		return;
	if (crp->crp_flags & CRYPTO_F_IMBUF)
		m_copyback(crp->crp_buf, off, len, src);
	else if (crp->crp_flags & CRYPTO_F_IOV)
		cuio_copyback(crp->crp_buf, off, len, src);
	else
		memcpy((char *)crp->crp_buf + off, src, len);
}

/* A computed MAC goes into the data, or for uio requests to crp_mac. */
static int
cvc_put_mac(struct cryptop *crp, const struct cryptodesc *crd,
    uint8_t *mac, size_t len)
{

	if (crp->crp_flags & CRYPTO_F_IOV) {
		if (crp->crp_mac == NULL)
			return EINVAL;
		memcpy(crp->crp_mac, mac, len);
		return 0;
	}
	if (!cvc_inside(crp, crd->crd_inject, len))
		return EINVAL;
	cvc_put(crp, crd->crd_inject, len, mac);
	return 0;
}

/*
 * Fetch or make the IV, writing it into the data where opencrypto wants
 * that.  Same rules as cryptosoft.
 */
static int
cvc_iv(struct cryptop *crp, const struct cryptodesc *crd,
    struct cvc_session *s, uint8_t *iv, size_t ivlen)
{
	const bool enc = crd->crd_flags & CRD_F_ENCRYPT;
	const bool explicit = crd->crd_flags & CRD_F_IV_EXPLICIT;
	const bool inbuf = enc ?
	    !(crd->crd_flags & CRD_F_IV_PRESENT) : !explicit;

	if (inbuf && !cvc_inside(crp, crd->crd_inject, ivlen))
		return EINVAL;
	if (explicit) {
		memcpy(iv, crd->crd_iv, ivlen);
	} else if (!enc) {
		cvc_get(crp, crd->crd_inject, ivlen, iv);
	} else if (s->calg == CRYPTO_AES_CBC) {
		cprng_fast(iv, ivlen);
	} else {
		/* counter mode: must never repeat under one key */
		s->ivcnt++;
		memcpy(iv, &s->ivcnt, ivlen);
	}
	if (enc && inbuf)
		cvc_put(crp, crd->crd_inject, ivlen, iv);
	return 0;
}

static bool
cvc_region_ok(struct cryptop *crp, const struct cryptodesc *crd)
{

	return crd->crd_len <= CVC_MAXLEN &&
	    cvc_inside(crp, crd->crd_skip, crd->crd_len);
}

/* ---- operations ------------------------------------------------------ */

static int
cvc_cipher(struct cvc_softc *sc, struct cvc_session *s, struct cryptop *crp,
    const struct cryptodesc *crd)
{
	const bool cbc = s->calg == CRYPTO_AES_CBC;
	const size_t len = crd->crd_len;
	uint8_t iv[16];
	int error;

	if (!cvc_region_ok(crp, crd) || (cbc && len % 16 != 0))
		return EINVAL;
	if (cbc) {
		error = cvc_iv(crp, crd, s, iv, 16);
	} else {
		memcpy(iv, s->nonce, 4);
		be32enc(iv + 12, 1);
		error = cvc_iv(crp, crd, s, iv + 4, 8);
	}
	if (error || len == 0)
		return error;

	cvc_get(crp, crd->crd_skip, len, sc->sc_in.kva);
	error = cvc_aes(sc, cbc ? CVC_CBC : CVC_CTR,
	    crd->crd_flags & CRD_F_ENCRYPT, s->key, s->klen, iv, len);
	if (error == 0)
		cvc_put(crp, crd->crd_skip, len, sc->sc_out.kva);
	cvc_scrub(sc);
	return error;
}

static int
cvc_auth(struct cvc_softc *sc, const struct cvc_session *s,
    struct cryptop *crp, const struct cryptodesc *crd)
{
	const size_t len = crd->crd_len;
	const size_t maclen = s->aalg == CRYPTO_SHA1_HMAC ? 20 :
		s->aalg == CRYPTO_SHA1_HMAC_96 ? 12 : 16;
	uint8_t mac[32];
	int error;

	if (!cvc_region_ok(crp, crd))
		return EINVAL;
	cvc_get(crp, crd->crd_skip, len, sc->sc_in.kva);
	error = cvc_hmac(sc, s, len, mac);
	if (error == 0)
		error = cvc_put_mac(crp, crd, mac, maclen);
	cvc_scrub(sc);
	return error;
}

/*
 * AES-GCM.  The engine encrypts a zero block followed by the text with the
 * counter starting at J0, which yields E(J0) and the CTR result in one go.
 */
static int
cvc_gcm(struct cvc_softc *sc, struct cvc_session *s, struct cryptop *crp,
    const struct cryptodesc *crde, const struct cryptodesc *crda)
{
	const bool enc = crde->crd_flags & CRD_F_ENCRYPT;
	const size_t len = crde->crd_len, aadlen = crda->crd_len;
	uint8_t *in = sc->sc_in.kva, *out = sc->sc_out.kva;
	uint8_t j0[16], tag[16] = { 0 }, lens[16];
	int error;

	if (!cvc_region_ok(crp, crde) || !cvc_region_ok(crp, crda) ||
	    aadlen > CVC_MAXAAD)
		return EINVAL;

	/* Read the AAD before the IV or the text is written back. */
	cvc_get(crp, crda->crd_skip, aadlen, sc->sc_aad);

	memcpy(j0, s->nonce, 4);
	be32enc(j0 + 12, 1);
	error = cvc_iv(crp, crde, s, j0 + 4, 8);
	if (error)
		return error;

	memset(in, 0, 16);
	cvc_get(crp, crde->crd_skip, len, in + 16);
	error = cvc_aes(sc, CVC_CTR, true, s->key, s->klen, j0, 16 + len);
	if (error)
		goto out;

	cvc_ghash(tag, s->h, sc->sc_aad, aadlen);
	cvc_ghash(tag, s->h, (enc ? out : in) + 16, len);
	be64enc(lens, (uint64_t)aadlen * 8);
	be64enc(lens + 8, (uint64_t)len * 8);
	cvc_ghash(tag, s->h, lens, sizeof(lens));
	for (u_int i = 0; i < 16; i++)
		tag[i] ^= out[i];

	/* As with cryptosoft, the caller compares the tag on decryption. */
	cvc_put(crp, crde->crd_skip, len, out + 16);
	error = cvc_put_mac(crp, crda, tag, 16);
out:
	cvc_scrub(sc);
	return error;
}

static bool
cvc_is_gmac(int alg)
{

	return alg == CRYPTO_AES_128_GMAC || alg == CRYPTO_AES_192_GMAC ||
	    alg == CRYPTO_AES_256_GMAC;
}

/* ---- opencrypto glue ------------------------------------------------- */

static int
cvc_session_setup(struct cvc_softc *sc, struct cvc_session *s,
    const struct cryptoini *cri)
{

	for (; cri != NULL; cri = cri->cri_next) {
		const size_t klen = cri->cri_klen / 8;
		const uint8_t *key = (const uint8_t *)cri->cri_key;

		switch (cri->cri_alg) {
		case CRYPTO_AES_CBC:
		case CRYPTO_AES_CTR:
		case CRYPTO_AES_GCM_16: {
			const size_t salt =
			    cri->cri_alg == CRYPTO_AES_CBC ? 0 : 4;

			if (s->calg || (klen != 16 + salt &&
			    klen != 24 + salt && klen != 32 + salt))
				return EINVAL;
			s->calg = cri->cri_alg;
			s->klen = klen - salt;
			memcpy(s->key, key, s->klen);
			memcpy(s->nonce, key + s->klen, salt);
			cprng_fast(&s->ivcnt, sizeof(s->ivcnt));
			break;
		}
		case CRYPTO_SHA1_HMAC:
		case CRYPTO_SHA1_HMAC_96:
		case CRYPTO_SHA2_256_HMAC: {
			int error;

			if (s->aalg)
				return EINVAL;
			s->aalg = cri->cri_alg;
			error = cvc_hmac_setkey(sc, s, key, klen);
			if (error)
				return error;
			break;
		}
		case CRYPTO_AES_128_GMAC:
		case CRYPTO_AES_192_GMAC:
		case CRYPTO_AES_256_GMAC:
			if (s->aalg)
				return EINVAL;
			s->aalg = cri->cri_alg;
			break;
		default:
			return EINVAL;
		}
	}

	if ((s->calg == CRYPTO_AES_GCM_16) != cvc_is_gmac(s->aalg))
		return EINVAL;
	if (s->calg == CRYPTO_AES_GCM_16) {
		/*
		 * H = E_K(0), from the engine: the kernel's aes(9) is not
		 * usable during autoconfiguration.
		 */
		int error;

		memset(sc->sc_in.kva, 0, 16);
		error = cvc_aes(sc, CVC_ECB, true, s->key, s->klen, NULL, 16);
		if (error)
			return error;
		memcpy(s->h, sc->sc_out.kva, 16);
		cvc_scrub(sc);
	}
	return 0;
}

static int
cvc_newsession(void *arg, uint32_t *lid, struct cryptoini *cri)
{
	struct cvc_softc * const sc = arg;
	int error = ENOSPC;

	mutex_enter(&sc->sc_lock);
	for (u_int i = 0; i < CVC_NSESSIONS; i++) {
		struct cvc_session * const s = &sc->sc_ses[i];

		if (s->used)
			continue;
		error = sc->sc_dead ? EIO : cvc_session_setup(sc, s, cri);
		if (error) {
			explicit_memset(s, 0, sizeof(*s));
		} else {
			s->used = true;
			*lid = i + 1;
		}
		break;
	}
	mutex_exit(&sc->sc_lock);
	return error;
}

static void
cvc_freesession(void *arg, uint64_t sid)
{
	struct cvc_softc * const sc = arg;
	const uint32_t lid = CRYPTO_SESID2LID(sid);

	if (lid == 0 || lid > CVC_NSESSIONS)
		return;
	mutex_enter(&sc->sc_lock);
	explicit_memset(&sc->sc_ses[lid - 1], 0, sizeof(sc->sc_ses[0]));
	mutex_exit(&sc->sc_lock);
}

static int
cvc_process(void *arg, struct cryptop *crp, int hint)
{
	struct cvc_softc * const sc = arg;
	const uint32_t lid = CRYPTO_SESID2LID(crp->crp_sid);
	const struct cryptodesc *crd, *crde = NULL, *crda = NULL;
	struct cvc_session *s;
	int error = 0;

	mutex_enter(&sc->sc_lock);
	if (lid == 0 || lid > CVC_NSESSIONS || !sc->sc_ses[lid - 1].used) {
		error = EINVAL;
		goto done;
	}
	s = &sc->sc_ses[lid - 1];
	if (sc->sc_dead) {
		error = EIO;
		goto done;
	}

	if (s->calg == CRYPTO_AES_GCM_16) {
		for (crd = crp->crp_desc; crd != NULL; crd = crd->crd_next) {
			if (crd->crd_alg == s->calg)
				crde = crd;
			else if (crd->crd_alg == s->aalg)
				crda = crd;
		}
		error = (crde && crda) ?
		    cvc_gcm(sc, s, crp, crde, crda) : EINVAL;
		goto done;
	}

	/* Chain order is the order of operations (ESP relies on it). */
	for (crd = crp->crp_desc; crd != NULL && !error; crd = crd->crd_next) {
		if (s->calg && crd->crd_alg == s->calg)
			error = cvc_cipher(sc, s, crp, crd);
		else if (s->aalg && crd->crd_alg == s->aalg)
			error = cvc_auth(sc, s, crp, crd);
		else
			error = EINVAL;
	}
done:
	mutex_exit(&sc->sc_lock);
	crp->crp_etype = error;
	crypto_done(crp);
	return 0;
}

/* ---- attachment ------------------------------------------------------ */

static int
cvc_dma_alloc(struct cvc_softc *sc, struct cvc_dma *d, size_t size)
{
	int nseg, error;

	d->size = size;
	error = bus_dmamem_alloc(sc->sc_dmat, size, COHERENCY_UNIT, 0,
	    &d->seg, 1, &nseg, BUS_DMA_WAITOK);
	if (error)
		return error;
	error = bus_dmamem_map(sc->sc_dmat, &d->seg, nseg, size, &d->kva,
	    BUS_DMA_WAITOK);
	if (error)
		return error;
	error = bus_dmamap_create(sc->sc_dmat, size, 1, size, 0,
	    BUS_DMA_WAITOK, &d->map);
	if (error)
		return error;
	error = bus_dmamap_load(sc->sc_dmat, d->map, d->kva, size, NULL,
	    BUS_DMA_WAITOK);
	if (error)
		return error;
	memset(d->kva, 0, size);
	return 0;
}

/*
 * Known answers, plus a 4 KiB encrypt/decrypt round trip, which catches
 * stale cache lines.  Nothing is registered if any of it fails.  This runs
 * during autoconfiguration, before the aes module is initialized, so it
 * must not call aes(9).
 */
static int
cvc_selftest(struct cvc_softc *sc)
{
	/* FIPS 197 C.1 */
	static const uint8_t key[16] = {
		0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
	};
	static const uint8_t pt[16] = {
		0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,
		0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff
	};
	static const uint8_t ct[16] = {
		0x69,0xc4,0xe0,0xd8,0x6a,0x7b,0x04,0x30,
		0xd8,0xcd,0xb7,0x80,0x70,0xb4,0xc5,0x5a
	};
	/* FIPS 180 "abc" */
	static const uint8_t sha1abc[20] = {
		0xa9,0x99,0x3e,0x36,0x47,0x06,0x81,0x6a,0xba,0x3e,
		0x25,0x71,0x78,0x50,0xc2,0x6c,0x9c,0xd0,0xd8,0x9d
	};
	static const uint8_t sha256abc[32] = {
		0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,
		0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
		0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,
		0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
	};
	uint8_t *in = sc->sc_in.kva, *out = sc->sc_out.kva;
	uint8_t state[32];
	int error;

	memcpy(in, pt, 16);
	error = cvc_aes(sc, CVC_ECB, true, key, 16, NULL, 16);
	if (error || memcmp(out, ct, 16) != 0)
		return EIO;

	for (u_int i = 0; i < 4096; i++)
		in[i] = i * 7 + (i >> 8);
	error = cvc_aes(sc, CVC_ECB, true, key, 16, NULL, 4096);
	if (error)
		return error;
	memcpy(in, out, 4096);
	error = cvc_aes(sc, CVC_ECB, false, key, 16, NULL, 4096);
	if (error)
		return error;
	for (u_int i = 0; i < 4096; i++) {
		if (out[i] != (uint8_t)(i * 7 + (i >> 8)))
			return EIO;
	}

	memcpy(in, "abc", 3);
	memcpy(state, cvc_sha1_iv, 20);
	error = cvc_sha_final(sc, false, state, 3, 0);
	if (error || memcmp(state, sha1abc, 20) != 0)
		return EIO;

	memcpy(in, "abc", 3);
	memcpy(state, cvc_sha256_iv, 32);
	error = cvc_sha_final(sc, true, state, 3, 0);
	if (error || memcmp(state, sha256abc, 32) != 0)
		return EIO;

	cvc_scrub(sc);
	return 0;
}

static int
cvc_match(device_t parent, cfdata_t cf, void *aux)
{
	const struct fdt_attach_args * const faa = aux;

	return of_compatible_match(faa->faa_phandle, compat_data);
}

static void
cvc_attach(device_t parent, device_t self, void *aux)
{
	static const int algs[] = {
		CRYPTO_AES_CBC, CRYPTO_AES_CTR, CRYPTO_AES_GCM_16,
		CRYPTO_AES_128_GMAC, CRYPTO_AES_192_GMAC,
		CRYPTO_AES_256_GMAC, CRYPTO_SHA1_HMAC,
		CRYPTO_SHA1_HMAC_96, CRYPTO_SHA2_256_HMAC,
	};
	struct cvc_softc * const sc = device_private(self);
	const struct fdt_attach_args * const faa = aux;
	const int phandle = faa->faa_phandle;
	bus_addr_t addr;
	bus_size_t size;
	int error;

	sc->sc_dev = self;
	sc->sc_dmat = faa->faa_dmat;
	sc->sc_bst = faa->faa_bst;
	mutex_init(&sc->sc_lock, MUTEX_DEFAULT, IPL_NET);

	if (fdtbus_get_reg(phandle, 0, &addr, &size) != 0 ||
	    bus_space_map(sc->sc_bst, addr, size, 0, &sc->sc_bsh) != 0) {
		aprint_error(": couldn't map registers\n");
		return;
	}
	if (RD4(sc, CVC_CTRL) & 1)
		WR4(sc, CVC_STATUS, CVC_STATUS_ALL);

	aprint_naive("\n");
	aprint_normal(": CryptoDMA engine\n");

	/* Failures here happen only at boot; the little memory is left. */
	error = cvc_dma_alloc(sc, &sc->sc_desc, CVC_DESC_SIZE);
	if (!error)
		error = cvc_dma_alloc(sc, &sc->sc_in, CVC_BUFLEN);
	if (!error)
		error = cvc_dma_alloc(sc, &sc->sc_out, CVC_BUFLEN);
	if (error) {
		aprint_error_dev(self, "DMA setup failed: %d\n", error);
		return;
	}

	evcnt_attach_dynamic(&sc->sc_ev_aes, EVCNT_TYPE_MISC, NULL,
	    device_xname(self), "aes");
	evcnt_attach_dynamic(&sc->sc_ev_sha, EVCNT_TYPE_MISC, NULL,
	    device_xname(self), "sha");
	evcnt_attach_dynamic(&sc->sc_ev_fail, EVCNT_TYPE_MISC, NULL,
	    device_xname(self), "failed");

	mutex_enter(&sc->sc_lock);
	error = cvc_selftest(sc);
	mutex_exit(&sc->sc_lock);
	if (error) {
		aprint_error_dev(self, "self-test failed, not registered\n");
		return;
	}

	sc->sc_cid = crypto_get_driverid(CRYPTOCAP_F_SYNC);
	if (sc->sc_cid < 0) {
		aprint_error_dev(self, "couldn't get driver id\n");
		return;
	}
	for (u_int i = 0; i < __arraycount(algs); i++) {
		crypto_register(sc->sc_cid, algs[i], 0, 0, cvc_newsession,
		    cvc_freesession, cvc_process, sc);
	}
	aprint_normal_dev(self, "AES-CBC/CTR/GCM, HMAC-SHA1/SHA2-256\n");
}
