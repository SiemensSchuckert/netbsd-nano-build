/* $NetBSD$ */

/*
 * Sophgo/CVITEK CV181x (SG2002) USB 2.0 OTG controller, device mode.
 * Synopsys DWC2 core rev 4.20a, DT compatible "cvitek,cv182x-usb".
 *
 * Numbers come from the LicheeRV Nano DT (usb@4340000) and the vendor
 * Linux 5.10 drivers/usb/dwc2/platform.c.
 *
 * Functions are selected with boot arguments, one or both:
 *	usbotg.rndis=on		Ethernet interface usbg0 (RNDIS)
 *	usbotg.tty=on		CDC ACM serial port (tty)
 * With neither the driver does not attach.
 *
 * Data is moved by the CPU (PIO) unless built with CVUSBD_DMA (buffer DMA).
 * Other options: CVUSBD_DEBUG, CVUSBD_FORCE_FS.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/device.h>
#include <sys/intr.h>
#include <sys/callout.h>
#include <sys/endian.h>
#include <sys/mutex.h>
#include <sys/stdarg.h>
#include <sys/optstr.h>
#include <sys/conf.h>
#include <sys/ioctl.h>
#include <sys/tty.h>
#include <sys/kauth.h>
#include <sys/fcntl.h>
#include <sys/proc.h>
#include <sys/mbuf.h>
#include <sys/socket.h>
#include <sys/sockio.h>

#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_ether.h>
#include <net/bpf.h>

#include <dev/ic/rndisreg.h>
#include <dev/usb/usb.h>
#include <dev/usb/usbcdc.h>

#include <dev/clk/clk.h>
#include <dev/fdt/fdtvar.h>
#include <dev/fdt/fdt_boot.h>

#include "cv181x_usbdreg.h"

#ifndef IPL_USB
#define	IPL_USB		IPL_VM	/* no IPL_USB on riscv */
#endif

#define	USBD_EP0_MPS		64
/* endpoint numbers are fixed, whichever functions are enabled */
#define	USBD_EP_NET		1	/* RNDIS bulk IN and OUT */
#define	USBD_EP_NETNOTIFY	2	/* RNDIS interrupt IN */
#define	USBD_EP_SER		3	/* ACM bulk IN and OUT */
#define	USBD_EP_SERNOTIFY	4	/* ACM interrupt IN */
#define	USBD_EP_MAX		4

/*
 * FIFO layout, in 32-bit words: copied from the vendor DT (g-rx-fifo-size,
 * g-np-tx-fifo-size, g-tx-fifo-size).  TODO: read these from the DT.
 */
#define	USBD_RXFIFO_WORDS	0x218
#define	USBD_NPTXFIFO_WORDS	0x20
static const u_int usbd_txfifo_words[] =
    { 0x300, 0x200, 0x200, 0x180, 0x80, 0x80 };	/* ep1 .. ep6 */

#define	USBD_RNDIS_HDRLEN	44
#define	USBD_RNDIS_MAXXFER	1580
#define	USBD_BUFSIZE		2048	/* multiple of 512 and 64 */
#define	USBD_TTYRING		4096	/* power of 2 */

/*
 * One block of DMA-able memory, also used as the buffers in PIO mode.
 * Every member starts on a cache line (64 bytes on the C906).
 */
struct cvusbd_dmabuf {
	uint8_t		setup[64];	/* up to 3 SETUP packets */
	uint8_t		ep0out[64];
	uint8_t		ep0in[64];
	uint8_t		notify[64];
	uint8_t		nettx[USBD_BUFSIZE];
	uint8_t		netrx[USBD_BUFSIZE];
	uint8_t		sertx[USBD_BUFSIZE];
	uint8_t		serrx[USBD_BUFSIZE];
};
#define	DMAOFF(m)	offsetof(struct cvusbd_dmabuf, m)

/* a bulk IN/OUT endpoint pair */
struct cvusbd_pipe {
	u_int		ep;
	bool		tx_busy;
	u_int		tx_len, tx_off;
	u_int		txbuf, rxbuf;	/* offsets in cvusbd_dmabuf */
	u_int		rxsize;		/* as armed */
	u_int		rxlen;		/* received so far (PIO) */
};

struct cvusbd_softc {
	device_t		sc_dev;
	bus_space_tag_t		sc_bst;
	bus_space_handle_t	sc_bsh;		/* DWC2 core */
	bus_space_handle_t	sc_top;		/* SoC top block */
	bus_dma_tag_t		sc_dmat;
	bus_dmamap_t		sc_dmap;
	struct cvusbd_dmabuf	*sc_buf;
	void			*sc_ih;
	void			*sc_si;
	/* protects everything below; never take tty_lock while held */
	kmutex_t		sc_lock;
	bool			sc_rndis, sc_acm;	/* enabled functions */
	uint32_t		sc_snpsid;
	u_int			sc_nep;		/* endpoints, including ep0 */
	bool			sc_hs;		/* enumerated at high speed */
	u_int			sc_mps;		/* bulk max packet size */
	u_int			sc_config;

	/* ep0 */
	uint32_t		sc_setup[2];
	const uint8_t		*sc_ep0_buf;
	u_int			sc_ep0_rem;
	bool			sc_ep0_zlp;
	uint8_t			sc_ep0_tmp[64];
	uint8_t			sc_cfg[160];	/* config descriptor */
	uint8_t			sc_ep0_out[256];
	bool			sc_ep0_out_acm;	/* control write is for ACM */
	bool			sc_setup_early;	/* handled before phase done */
	u_int			sc_ep0_out_want;
	u_int			sc_ep0_out_have;
	u_int			sc_ep0_out_last;

	struct cvusbd_pipe	sc_net, sc_ser;

	/* RNDIS */
	uint8_t			sc_rndis_resp[256];
	u_int			sc_rndis_resp_len;
	bool			sc_rndis_resp_pending;
	bool			sc_notify_busy;
	bool			sc_notify_again;
	uint32_t		sc_filter;
	callout_t		sc_txco;	/* RNDIS transmit timeout */
#ifdef CVUSBD_DEBUG
	callout_t		sc_dbgco;	/* ep0 state dump */
#endif
	struct ethercom		sc_ec;
	uint32_t		sc_rxok, sc_txok;

	/* ACM / tty */
	struct tty		*sc_tty;
	uint8_t			sc_linecoding[7];
	bool			sc_dtr;
	bool			sc_modem_changed;
	bool			sc_txdone;
	bool			sc_rx_stalled;	/* ring full, OUT not armed */
	uint8_t			sc_ring[USBD_TTYRING];
	u_int			sc_ring_head, sc_ring_tail;

#ifdef CVUSBD_DEBUG
	/* deferred logging: the console is far too slow for an ISR */
	char			sc_log[128][96];
	u_int			sc_log_head, sc_log_tail;
#endif
};

#ifdef CVUSBD_DMA
static const bool cvusbd_dma = true;
#else
static const bool cvusbd_dma = false;
#endif

#define	RD4(sc, r)	bus_space_read_4((sc)->sc_bst, (sc)->sc_bsh, (r))
#define	WR4(sc, r, v)	bus_space_write_4((sc)->sc_bst, (sc)->sc_bsh, (r), (v))

static const struct device_compatible_entry compat_data[] = {
	{ .compat = "cvitek,cv182x-usb" },
	DEVICE_COMPAT_EOL
};

/* one controller on this SoC; used by the tty entry points */
static struct cvusbd_softc *cvusbd_tty_sc;

/* caller holds sc_lock */
#ifdef CVUSBD_DEBUG
static void	cvusbd_log(struct cvusbd_softc *, const char *, ...)
			__printflike(2, 3);

static void
cvusbd_log(struct cvusbd_softc *sc, const char *fmt, ...)
{
	va_list ap;

	if (sc->sc_log_head - sc->sc_log_tail >= __arraycount(sc->sc_log))
		return;
	va_start(ap, fmt);
	vsnprintf(sc->sc_log[sc->sc_log_head % __arraycount(sc->sc_log)],
	    sizeof(sc->sc_log[0]), fmt, ap);
	va_end(ap);
	sc->sc_log_head++;
	softint_schedule(sc->sc_si);
}
#define	DPRINTF(sc, ...)	cvusbd_log(sc, __VA_ARGS__)
#else
#define	DPRINTF(sc, ...)	__nothing
#endif

static int
cvusbd_wait(struct cvusbd_softc *sc, bus_size_t reg, uint32_t mask,
    uint32_t val, u_int usec)
{

	while (usec-- > 0) {
		if ((RD4(sc, reg) & mask) == val)
			return 0;
		delay(1);
	}
	return ETIMEDOUT;
}

static int
cvusbd_clocks(device_t self, int phandle)
{
	static const char *const names[] =
	    { "clk_axi", "clk_apb", "clk_125m", "clk_33k", "clk_12m" };
	struct clk *clk;
	u_int i;

	for (i = 0; i < __arraycount(names); i++) {
		clk = fdtbus_clock_get(phandle, names[i]);
		if (clk == NULL || clk_enable(clk) != 0) {
			aprint_error_dev(self, "couldn't enable clock %s\n",
			    names[i]);
			return ENXIO;
		}
	}
	return 0;
}

static int
cvusbd_core_reset(struct cvusbd_softc *sc)
{
	uint32_t v;

	if (cvusbd_wait(sc, GRSTCTL, GRSTCTL_AHBIDLE,
	    GRSTCTL_AHBIDLE, 100000))
		return ETIMEDOUT;

	WR4(sc, GRSTCTL, GRSTCTL_CSFTRST);

	if (sc->sc_snpsid >= CVUSBD_SNPSID_4_20A) {
		if (cvusbd_wait(sc, GRSTCTL, GRSTCTL_CSFTRST_DONE,
		    GRSTCTL_CSFTRST_DONE, 100000))
			return ETIMEDOUT;
		v = RD4(sc, GRSTCTL);
		v &= ~GRSTCTL_CSFTRST;
		v |= GRSTCTL_CSFTRST_DONE;
		WR4(sc, GRSTCTL, v);
	} else {
		if (cvusbd_wait(sc, GRSTCTL, GRSTCTL_CSFTRST, 0, 100000))
			return ETIMEDOUT;
	}

	if (cvusbd_wait(sc, GRSTCTL, GRSTCTL_AHBIDLE,
	    GRSTCTL_AHBIDLE, 100000))
		return ETIMEDOUT;
	delay(100);
	return 0;
}

static void
cvusbd_txflush(struct cvusbd_softc *sc, u_int fifo)
{

	WR4(sc, GRSTCTL,
	    GRSTCTL_TXFFLSH | __SHIFTIN(fifo, GRSTCTL_TXFNUM_MASK));
	cvusbd_wait(sc, GRSTCTL, GRSTCTL_TXFFLSH, 0, 1000);
}

static void
cvusbd_rxflush(struct cvusbd_softc *sc)
{

	WR4(sc, GRSTCTL, GRSTCTL_RXFFLSH);
	cvusbd_wait(sc, GRSTCTL, GRSTCTL_RXFFLSH, 0, 1000);
}

static void
cvusbd_fifo_setup(struct cvusbd_softc *sc)
{
	u_int addr, i;

	addr = USBD_RXFIFO_WORDS;
	WR4(sc, GRXFSIZ, USBD_RXFIFO_WORDS);
	WR4(sc, GNPTXFSIZ, addr | (USBD_NPTXFIFO_WORDS << 16));
	addr += USBD_NPTXFIFO_WORDS;
	for (i = 0; i < __arraycount(usbd_txfifo_words); i++) {
		WR4(sc, DPTXFSIZN(i + 1), addr | (usbd_txfifo_words[i] << 16));
		addr += usbd_txfifo_words[i];
	}
}

/* ---- DMA buffers ------------------------------------------------------- */

static void
cvusbd_sync(struct cvusbd_softc *sc, u_int off, u_int len, int ops)
{

	if (cvusbd_dma)
		bus_dmamap_sync(sc->sc_dmat, sc->sc_dmap, off,
		    roundup(len, 64), ops);
#ifdef CVUSBD_THEAD_SYNC
	if (cvusbd_dma)
		__asm volatile(".long 0x0190000b" ::: "memory"); /* th.sync.s */
#endif
}

static uint32_t
cvusbd_dmaaddr(struct cvusbd_softc *sc, u_int off)
{

	return sc->sc_dmap->dm_segs[0].ds_addr + off;
}

#define	cvusbd_ptr(sc, off)	((uint8_t *)(sc)->sc_buf + (off))

static int
cvusbd_dma_alloc(struct cvusbd_softc *sc)
{
	const bus_size_t size = sizeof(struct cvusbd_dmabuf);
	bus_dma_segment_t seg;
	void *kva;
	int nseg, error;

	error = bus_dmamem_alloc(sc->sc_dmat, size, PAGE_SIZE, 0, &seg, 1,
	    &nseg, BUS_DMA_WAITOK);
	if (error)
		return error;
#ifdef CVUSBD_DMA_UNCACHED
	error = bus_dmamem_map(sc->sc_dmat, &seg, nseg, size, &kva,
	    BUS_DMA_WAITOK | BUS_DMA_COHERENT);
#else
	error = bus_dmamem_map(sc->sc_dmat, &seg, nseg, size, &kva,
	    BUS_DMA_WAITOK);
#endif
	if (error)
		return error;
	error = bus_dmamap_create(sc->sc_dmat, size, 1, size, 0,
	    BUS_DMA_WAITOK, &sc->sc_dmap);
	if (error)
		return error;
	error = bus_dmamap_load(sc->sc_dmat, sc->sc_dmap, kva, size, NULL,
	    BUS_DMA_WAITOK);
	if (error)
		return error;
	sc->sc_buf = kva;
	memset(kva, 0, size);
	return 0;
}

/* ---- descriptors ------------------------------------------------------ */

/* class triple and PID are patched according to the enabled functions */
static const uint8_t cvusbd_dev_desc[] = {
	0x12, 0x01, 0x00, 0x02, 0x00, 0x00, 0x00, 0x40,
	0x9f, 0x35, 0x00, 0x00,		/* VID 359f, PID */
	0x00, 0x03, 0x01, 0x02, 0x03, 0x01
};

/* interfaces 0 and 1 */
static const uint8_t cvusbd_fn_rndis[] = {
	0x08, 0x0b, 0x00, 0x02, 0xe0, 0x01, 0x03, 0x06,
	0x09, 0x04, 0x00, 0x00, 0x01, 0x02, 0x02, 0xff, 0x04,
	0x05, 0x24, 0x00, 0x10, 0x01,
	0x05, 0x24, 0x01, 0x00, 0x01,
	0x04, 0x24, 0x02, 0x00,
	0x05, 0x24, 0x06, 0x00, 0x01,
	0x07, 0x05, 0x80 | USBD_EP_NETNOTIFY, 0x03, 0x08, 0x00, 0x09,
	0x09, 0x04, 0x01, 0x00, 0x02, 0x0a, 0x00, 0x00, 0x05,
	0x07, 0x05, 0x80 | USBD_EP_NET, 0x02, 0x00, 0x02, 0x00,
	0x07, 0x05, USBD_EP_NET, 0x02, 0x00, 0x02, 0x00,
};

/* interface numbers relative to 0; the IAD is used only when composite */
static const uint8_t cvusbd_fn_acm[] = {
	0x08, 0x0b, 0x00, 0x02, 0x02, 0x02, 0x01, 0x00,
	0x09, 0x04, 0x00, 0x00, 0x01, 0x02, 0x02, 0x01, 0x07,
	0x05, 0x24, 0x00, 0x10, 0x01,		/* CDC header */
	0x05, 0x24, 0x01, 0x00, 0x01,		/* call management */
	0x04, 0x24, 0x02, 0x02,			/* ACM: line coding/state */
	0x05, 0x24, 0x06, 0x00, 0x01,		/* union */
	0x07, 0x05, 0x80 | USBD_EP_SERNOTIFY, 0x03, 0x0a, 0x00, 0x09,
	0x09, 0x04, 0x01, 0x00, 0x02, 0x0a, 0x00, 0x00, 0x08,
	0x07, 0x05, 0x80 | USBD_EP_SER, 0x02, 0x00, 0x02, 0x00,
	0x07, 0x05, USBD_EP_SER, 0x02, 0x00, 0x02, 0x00,
};
__CTASSERT(9 + sizeof(cvusbd_fn_rndis) == 75);
__CTASSERT(sizeof(cvusbd_fn_acm) == 66);

#define	cvusbd_acm_if(sc)	((sc)->sc_rndis ? 2 : 0)

static u_int
cvusbd_build_config(struct cvusbd_softc *sc, bool hs, u_int type)
{
	const u_int mps = hs ? 512 : 64;
	uint8_t * const d = sc->sc_cfg;
	u_int len = 9, off, base;

	if (sc->sc_rndis) {
		memcpy(d + len, cvusbd_fn_rndis, sizeof(cvusbd_fn_rndis));
		len += sizeof(cvusbd_fn_rndis);
	}
	if (sc->sc_acm) {
		/* without RNDIS, skip the 8-byte IAD */
		const u_int skip = sc->sc_rndis ? 0 : 8;

		base = len;
		memcpy(d + len, cvusbd_fn_acm + skip,
		    sizeof(cvusbd_fn_acm) - skip);
		len += sizeof(cvusbd_fn_acm) - skip;

		/* renumber the interfaces */
		for (off = base; off < len; off += d[off]) {
			if (d[off + 1] == UDESC_INTERFACE_ASSOC ||
			    d[off + 1] == UDESC_INTERFACE)
				d[off + 2] += cvusbd_acm_if(sc);
			else if (d[off + 1] == UDESC_CS_INTERFACE && d[off + 2] == 0x01)
				d[off + 4] += cvusbd_acm_if(sc);
			else if (d[off + 1] == UDESC_CS_INTERFACE && d[off + 2] == 0x06) {
				d[off + 3] += cvusbd_acm_if(sc);
				d[off + 4] += cvusbd_acm_if(sc);
			}
		}
	}

	d[0] = 9;
	d[1] = type;	/* CONFIGURATION or OTHER_SPEED_CONFIGURATION */
	le16enc(d + 2, len);
	d[4] = (sc->sc_rndis ? 2 : 0) + (sc->sc_acm ? 2 : 0);
	d[5] = 1;
	d[6] = 0;
	d[7] = 0x80;
	d[8] = 0xfa;

	for (off = 9; off < len; off += d[off]) {
		if (d[off + 1] != UDESC_ENDPOINT)
			continue;
		if (d[off + 3] == 0x02)
			le16enc(&d[off + 4], mps);
		else
			d[off + 6] = hs ? 9 : 32;	/* about 32 ms */
	}
	return len;
}

/* ---- ep0 -------------------------------------------------------------- */

static void
cvusbd_ep0_arm_len(struct cvusbd_softc *sc, u_int off, u_int len)
{

	if (cvusbd_dma) {
		cvusbd_sync(sc, off, 64, BUS_DMASYNC_PREREAD);
		WR4(sc, DOEPDMA(0), cvusbd_dmaaddr(sc, off));
	}
	WR4(sc, DOEPTSIZ(0),
	    __SHIFTIN(3, DOEPTSIZ0_SUPCNT_MASK) |
	    __SHIFTIN(1, DOEPTSIZ0_PKTCNT) |
	    __SHIFTIN(len, DOEPTSIZ0_XFERSIZE_MASK));
	WR4(sc, DOEPCTL(0),
	    RD4(sc, DOEPCTL(0)) | DXEPCTL_EPENA | DXEPCTL_CNAK);
}

/* for the next SETUP, or a status stage */
static void
cvusbd_ep0_arm(struct cvusbd_softc *sc)
{

	cvusbd_ep0_arm_len(sc, DMAOFF(setup), 24);
}

static void
cvusbd_ep0_arm_data(struct cvusbd_softc *sc)
{

	cvusbd_ep0_arm_len(sc, DMAOFF(ep0out), USBD_EP0_MPS);
}

static void
cvusbd_fifo_write(struct cvusbd_softc *sc, u_int ep, const uint8_t *p,
    u_int n)
{
	uint8_t b[4];
	u_int i;

	for (i = 0; i < n; i += 4) {
		memset(b, 0, sizeof(b));
		memcpy(b, p + i, MIN(4, n - i));
		WR4(sc, EPFIFO(ep), le32dec(b));
	}
}

/* Start an IN transfer of len bytes found at offset off in the buffers. */
static void
cvusbd_in_start(struct cvusbd_softc *sc, u_int ep, u_int off, u_int len,
    u_int tsiz)
{

	if (cvusbd_dma) {
		if (len != 0)
			cvusbd_sync(sc, off, len, BUS_DMASYNC_PREWRITE);
		WR4(sc, DIEPDMA(ep), cvusbd_dmaaddr(sc, off));
	}
	WR4(sc, DIEPTSIZ(ep), tsiz);
	WR4(sc, DIEPCTL(ep),
	    RD4(sc, DIEPCTL(ep)) | DXEPCTL_EPENA | DXEPCTL_CNAK);
	if (!cvusbd_dma)
		cvusbd_fifo_write(sc, ep, cvusbd_ptr(sc, off), len);
}

/* One packet of the ep0 IN data stage, or the final zero-length packet. */
static void
cvusbd_ep0_in_chunk(struct cvusbd_softc *sc)
{
	u_int n;

	n = MIN(sc->sc_ep0_rem, USBD_EP0_MPS);
	if (n == 0) {
		if (!sc->sc_ep0_zlp)
			return;
		sc->sc_ep0_zlp = false;
	} else {
		memcpy(sc->sc_buf->ep0in, sc->sc_ep0_buf, n);
		sc->sc_ep0_buf += n;
		sc->sc_ep0_rem -= n;
	}
	cvusbd_in_start(sc, 0, DMAOFF(ep0in), n,
	    __SHIFTIN(1, DIEPTSIZ0_PKTCNT_MASK) |
	    __SHIFTIN(n, DIEPTSIZ0_XFERSIZE_MASK));
}

static void
cvusbd_ep0_send(struct cvusbd_softc *sc, const void *buf, u_int len,
    u_int wlength)
{

	if (len > wlength)
		len = wlength;
	sc->sc_ep0_buf = buf;
	sc->sc_ep0_rem = len;
	sc->sc_ep0_zlp = (len == 0) ||
	    (len < wlength && (len % USBD_EP0_MPS) == 0);
	cvusbd_ep0_in_chunk(sc);
}

static void
cvusbd_ep0_ack(struct cvusbd_softc *sc)
{

	cvusbd_ep0_send(sc, NULL, 0, 0);
}

/* Stop an IN endpoint, flush its FIFO and drop latched completions. */
static void
cvusbd_in_abort(struct cvusbd_softc *sc, u_int ep)
{
	uint32_t v;

	v = RD4(sc, DIEPCTL(ep));
	if (v & DXEPCTL_EPENA) {
		WR4(sc, DIEPCTL(ep), v | DXEPCTL_SNAK);
		cvusbd_wait(sc, DIEPINT(ep), DXEPINT_INEPNAKEFF,
		    DXEPINT_INEPNAKEFF, 200);
		WR4(sc, DIEPCTL(ep),
		    RD4(sc, DIEPCTL(ep)) | DXEPCTL_EPDIS |
		    DXEPCTL_SNAK);
		cvusbd_wait(sc, DIEPINT(ep), DXEPINT_EPDISBLD,
		    DXEPINT_EPDISBLD, 200);
	}
	WR4(sc, DIEPINT(ep), 0xffffffff);
	cvusbd_txflush(sc, ep);		/* FIFO number == ep number */
}

static void
cvusbd_out_abort(struct cvusbd_softc *sc, u_int ep)
{

	if (RD4(sc, DOEPCTL(ep)) & DXEPCTL_EPENA) {
		WR4(sc, DCTL, RD4(sc, DCTL) | DCTL_SGOUTNAK);
		cvusbd_wait(sc, GINTSTS, GINTSTS_GOUTNAKEFF,
		    GINTSTS_GOUTNAKEFF, 100);
		WR4(sc, DOEPCTL(ep), RD4(sc, DOEPCTL(ep)) |
		    DXEPCTL_EPDIS | DXEPCTL_SNAK);
		cvusbd_wait(sc, DOEPINT(ep), DXEPINT_EPDISBLD,
		    DXEPINT_EPDISBLD, 200);
		WR4(sc, DCTL, RD4(sc, DCTL) | DCTL_CGOUTNAK);
	}
	WR4(sc, DOEPINT(ep), 0xffffffff);
}

/* ---- bulk endpoints ---------------------------------------------------- */

static void
cvusbd_out_arm(struct cvusbd_softc *sc, struct cvusbd_pipe *pp)
{
	/* RNDIS: a whole message; tty: one packet, so input is prompt */
	pp->rxsize = pp == &sc->sc_net ? USBD_BUFSIZE : sc->sc_mps;
	pp->rxlen = 0;

	if (cvusbd_dma) {
		cvusbd_sync(sc, pp->rxbuf, pp->rxsize, BUS_DMASYNC_PREREAD);
		WR4(sc, DOEPDMA(pp->ep), cvusbd_dmaaddr(sc, pp->rxbuf));
	}
	WR4(sc, DOEPTSIZ(pp->ep),
	    __SHIFTIN(pp->rxsize / sc->sc_mps, DXEPTSIZ_PKTCNT_MASK) |
	    __SHIFTIN(pp->rxsize, DXEPTSIZ_XFERSIZE_MASK));
	WR4(sc, DOEPCTL(pp->ep), RD4(sc, DOEPCTL(pp->ep)) |
	    DXEPCTL_EPENA | DXEPCTL_CNAK);
}

/*
 * Program the next part of a bulk IN transfer.  PIO at full speed goes one
 * packet at a time: a whole frame in one go was seen to hang there.
 */
static void
cvusbd_bulk_in_next(struct cvusbd_softc *sc, struct cvusbd_pipe *pp)
{
	const u_int off = pp->tx_off;
	u_int n = pp->tx_len - off;

	if (!cvusbd_dma && !sc->sc_hs)
		n = MIN(n, sc->sc_mps);
	pp->tx_off += n;
	cvusbd_in_start(sc, pp->ep, pp->txbuf + off, n,
	    __SHIFTIN(howmany(n, sc->sc_mps), DXEPTSIZ_PKTCNT_MASK) |
	    __SHIFTIN(n, DXEPTSIZ_XFERSIZE_MASK));
}

static void
cvusbd_bulk_in(struct cvusbd_softc *sc, struct cvusbd_pipe *pp, u_int len)
{

	pp->tx_busy = true;
	pp->tx_len = len;
	pp->tx_off = 0;
	cvusbd_bulk_in_next(sc, pp);
	/* a serial port nobody has open may wait for ever: no timeout */
	if (pp == &sc->sc_net)
		callout_schedule(&sc->sc_txco, 2 * hz);
}

/* The host did not take a frame (e.g. its interface is down): drop it. */
static void
cvusbd_tx_timeout(void *arg)
{
	struct cvusbd_softc * const sc = arg;

	mutex_spin_enter(&sc->sc_lock);
	if (sc->sc_net.tx_busy) {
		cvusbd_in_abort(sc, USBD_EP_NET);
		sc->sc_net.tx_busy = false;
		if_statinc(&sc->sc_ec.ec_if, if_oerrors);
		if_schedule_deferred_start(&sc->sc_ec.ec_if);
	}
	mutex_spin_exit(&sc->sc_lock);
}

/* Announce "response available" on the interrupt IN endpoint. */
static void
cvusbd_rndis_notify(struct cvusbd_softc *sc)
{

	if (sc->sc_config == 0)
		return;
	if (sc->sc_notify_busy) {
		sc->sc_notify_again = true;
		return;
	}
	sc->sc_notify_busy = true;
	le32enc(sc->sc_buf->notify, 1);
	le32enc(sc->sc_buf->notify + 4, 0);
	cvusbd_in_start(sc, USBD_EP_NETNOTIFY, DMAOFF(notify), 8,
	    __SHIFTIN(1, DXEPTSIZ_PKTCNT_MASK) |
	    __SHIFTIN(8, DXEPTSIZ_XFERSIZE_MASK));
}

/* ---- network interface ------------------------------------------------- */

/* device side MAC; the host's NIC gets :02 */
static const uint8_t cvusbd_dev_mac[ETHER_ADDR_LEN] =
    { 0x02, 0xc1, 0x81, 0x00, 0x00, 0x01 };
static const uint8_t cvusbd_host_mac[ETHER_ADDR_LEN] =
    { 0x02, 0xc1, 0x81, 0x00, 0x00, 0x02 };

static void
cvusbd_link(struct cvusbd_softc *sc)
{

	if (!sc->sc_rndis)
		return;
	if_link_state_change(&sc->sc_ec.ec_if,
	    sc->sc_config != 0 && sc->sc_filter != 0 ?
	    LINK_STATE_UP : LINK_STATE_DOWN);
}

/*
 * Not IFEF_MPSAFE: KERNEL_LOCK serialises callers.  bpf_mtap() may not be
 * called with a spin mutex held, so sc_lock is taken only around the
 * hardware.  Only this function starts a bulk IN transfer in RNDIS mode.
 */
static void
cvusbd_if_start(struct ifnet *ifp)
{
	struct cvusbd_softc * const sc = ifp->if_softc;
	uint8_t * const p = sc->sc_buf->nettx;
	struct mbuf *m;
	u_int len, total;
	bool busy;

	for (;;) {
		mutex_spin_enter(&sc->sc_lock);
		busy = sc->sc_net.tx_busy;
		mutex_spin_exit(&sc->sc_lock);
		if (busy)
			break;
		IFQ_DEQUEUE(&ifp->if_snd, m);
		if (m == NULL)
			break;
		len = m->m_pkthdr.len;
		if (len > ETHER_MAX_LEN) {
			if_statinc(ifp, if_oerrors);
			m_freem(m);
			continue;
		}
		bpf_mtap(ifp, m, BPF_D_OUT);

		mutex_spin_enter(&sc->sc_lock);
		if (sc->sc_config != 0 && sc->sc_filter != 0) {
			total = USBD_RNDIS_HDRLEN + len;
			memset(p, 0, USBD_RNDIS_HDRLEN);
			le32enc(p + 0, REMOTE_NDIS_PACKET_MSG);
			le32enc(p + 4, total);
			le32enc(p + 8, USBD_RNDIS_HDRLEN - 8); /* data offset */
			le32enc(p + 12, len);
			m_copydata(m, 0, len, p + USBD_RNDIS_HDRLEN);
			/* like Linux u_ether: pad a byte, no ZLP needed */
			if (total % sc->sc_mps == 0)
				p[total++] = 0;
			if_statadd2(ifp, if_opackets, 1, if_obytes, len);
			sc->sc_txok++;
			cvusbd_bulk_in(sc, &sc->sc_net, total);
		} else
			if_statinc(ifp, if_oerrors);
		mutex_spin_exit(&sc->sc_lock);
		m_freem(m);
	}
}

/* A completed bulk OUT transfer: one or more REMOTE_NDIS_PACKET_MSG. */
static void
cvusbd_rndis_rx(struct cvusbd_softc *sc, u_int left)
{
	struct ifnet * const ifp = &sc->sc_ec.ec_if;
	const uint8_t *p = sc->sc_buf->netrx;
	uint32_t mlen, doff, dlen;
	struct mbuf *m;

	while (left >= USBD_RNDIS_HDRLEN) {
		mlen = le32dec(p + 4);
		doff = le32dec(p + 8);
		dlen = le32dec(p + 12);
		if (le32dec(p) != REMOTE_NDIS_PACKET_MSG ||
		    mlen < USBD_RNDIS_HDRLEN || mlen > left ||
		    doff > mlen - 8 || dlen > mlen - 8 - doff ||
		    dlen < ETHER_HDR_LEN || dlen > ETHER_MAX_LEN) {
			if_statinc(ifp, if_ierrors);
			return;
		}
		if ((ifp->if_flags & IFF_RUNNING) != 0) {
			MGETHDR(m, M_DONTWAIT, MT_DATA);
			if (m != NULL && dlen + 2 > MHLEN) {
				MCLGET(m, M_DONTWAIT);
				if ((m->m_flags & M_EXT) == 0) {
					m_freem(m);
					m = NULL;
				}
			}
			if (m == NULL) {
				if_statinc(ifp, if_iqdrops);
			} else {
				m->m_data += 2;		/* ETHER_ALIGN */
				memcpy(mtod(m, void *), p + 8 + doff, dlen);
				m->m_len = m->m_pkthdr.len = dlen;
				m_set_rcvif(m, ifp);
				sc->sc_rxok++;
				if_percpuq_enqueue(ifp->if_percpuq, m);
			}
		}
		p += mlen;
		left -= mlen;
	}
}

static int
cvusbd_if_init(struct ifnet *ifp)
{

	ifp->if_flags |= IFF_RUNNING;
	return 0;
}

static void
cvusbd_if_stop(struct ifnet *ifp, int disable)
{

	ifp->if_flags &= ~IFF_RUNNING;
}

static int
cvusbd_if_ioctl(struct ifnet *ifp, u_long cmd, void *data)
{
	const int s = splnet();
	int error;

	error = ether_ioctl(ifp, cmd, data);
	if (error == ENETRESET)
		error = 0;	/* no hardware filter to program */
	splx(s);
	return error;
}

static void
cvusbd_if_attach(struct cvusbd_softc *sc)
{
	struct ifnet * const ifp = &sc->sc_ec.ec_if;

	strlcpy(ifp->if_xname, "usbg0", IFNAMSIZ);
	ifp->if_softc = sc;
	ifp->if_flags = IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST;
	ifp->if_start = cvusbd_if_start;
	ifp->if_ioctl = cvusbd_if_ioctl;
	ifp->if_init = cvusbd_if_init;
	ifp->if_stop = cvusbd_if_stop;
	IFQ_SET_READY(&ifp->if_snd);

	if_initialize(ifp);
	ifp->if_percpuq = if_percpuq_create(ifp);
	if_deferred_start_init(ifp, NULL);
	ether_ifattach(ifp, cvusbd_dev_mac);
	ifp->if_link_state = LINK_STATE_DOWN;
	if_register(ifp);
}

/* ---- RNDIS control plane ----------------------------------------------- */

#define	UD_OID_GEN_PHYSICAL_MEDIUM	0x00010202
#define	UD_OID_GEN_XMIT_OK		0x00020101
#define	UD_OID_GEN_RCV_OK		0x00020102
#define	UD_OID_GEN_XMIT_ERROR		0x00020103
#define	UD_OID_GEN_RCV_ERROR		0x00020104
#define	UD_OID_GEN_RCV_NO_BUFFER	0x00020105

static const struct {
	uint32_t oid, val;
} cvusbd_oidvals[] = {
	{ OID_GEN_HARDWARE_STATUS,	0 },
	{ OID_GEN_MEDIA_SUPPORTED,	RNDIS_MEDIUM_802_3 },
	{ OID_GEN_MEDIA_IN_USE,		RNDIS_MEDIUM_802_3 },
	{ UD_OID_GEN_PHYSICAL_MEDIUM,	0 },
	{ OID_GEN_MAXIMUM_LOOKAHEAD,	1514 },
	{ OID_GEN_MAXIMUM_FRAME_SIZE,	1500 },
	{ OID_GEN_TRANSMIT_BUFFER_SPACE, USBD_RNDIS_MAXXFER },
	{ OID_GEN_RECEIVE_BUFFER_SPACE,	USBD_RNDIS_MAXXFER },
	{ OID_GEN_TRANSMIT_BLOCK_SIZE,	1514 },
	{ OID_GEN_RECEIVE_BLOCK_SIZE,	1514 },
	{ OID_GEN_VENDOR_ID,		0x00ffffff },
	{ OID_GEN_CURRENT_LOOKAHEAD,	1514 },
	{ OID_GEN_DRIVER_VERSION,	0x00010001 },
	{ OID_GEN_MAXIMUM_TOTAL_SIZE,	1514 },
	{ OID_GEN_MAC_OPTIONS,		0x00000012 },
	{ OID_GEN_MEDIA_CONNECT_STATUS,	0 },		/* connected */
	{ OID_GEN_MAXIMUM_SEND_PACKETS,	1 },
	{ OID_GEN_VENDOR_DRIVER_VERSION, 0x00010001 },
	{ UD_OID_GEN_XMIT_ERROR,	0 },
	{ UD_OID_GEN_RCV_ERROR,		0 },
	{ UD_OID_GEN_RCV_NO_BUFFER,	0 },
	{ OID_802_3_MAXIMUM_LIST_SIZE,	32 },
	{ OID_802_3_MAC_OPTIONS,	0 },
	{ OID_802_3_RCV_ERROR_ALIGNMENT, 0 },
	{ OID_802_3_XMIT_ONE_COLLISION,	0 },
	{ OID_802_3_XMIT_MORE_COLLISIONS, 0 },
};

static const uint32_t cvusbd_oid_special[] = {
	OID_GEN_SUPPORTED_LIST, OID_GEN_VENDOR_DESCRIPTION,
	OID_GEN_CURRENT_PACKET_FILTER, OID_802_3_PERMANENT_ADDRESS,
	OID_802_3_CURRENT_ADDRESS, OID_802_3_MULTICAST_LIST,
	OID_GEN_LINK_SPEED, UD_OID_GEN_XMIT_OK, UD_OID_GEN_RCV_OK,
};

static uint32_t
cvusbd_rndis_query(struct cvusbd_softc *sc, uint32_t oid, uint8_t *o,
    u_int *lenp)
{
	static const char vdesc[] = "NetBSD CV181x RNDIS";
	u_int i, n;

	*lenp = 4;
	for (i = 0; i < __arraycount(cvusbd_oidvals); i++) {
		if (cvusbd_oidvals[i].oid == oid) {
			le32enc(o, cvusbd_oidvals[i].val);
			return RNDIS_STATUS_SUCCESS;
		}
	}
	switch (oid) {
	case OID_GEN_LINK_SPEED:	/* units of 100 bit/s */
		le32enc(o, sc->sc_hs ? 4800000 : 120000);
		return RNDIS_STATUS_SUCCESS;
	case UD_OID_GEN_XMIT_OK:
		le32enc(o, sc->sc_txok);
		return RNDIS_STATUS_SUCCESS;
	case UD_OID_GEN_RCV_OK:
		le32enc(o, sc->sc_rxok);
		return RNDIS_STATUS_SUCCESS;
	case OID_GEN_SUPPORTED_LIST:
		n = 0;
		for (i = 0; i < __arraycount(cvusbd_oidvals); i++)
			le32enc(o + 4 * n++, cvusbd_oidvals[i].oid);
		for (i = 0; i < __arraycount(cvusbd_oid_special); i++)
			le32enc(o + 4 * n++, cvusbd_oid_special[i]);
		*lenp = 4 * n;
		return RNDIS_STATUS_SUCCESS;
	case OID_GEN_VENDOR_DESCRIPTION:
		memcpy(o, vdesc, sizeof(vdesc));
		*lenp = sizeof(vdesc);
		return RNDIS_STATUS_SUCCESS;
	case OID_GEN_CURRENT_PACKET_FILTER:
		le32enc(o, sc->sc_filter);
		return RNDIS_STATUS_SUCCESS;
	case OID_802_3_PERMANENT_ADDRESS:
	case OID_802_3_CURRENT_ADDRESS:
		memcpy(o, cvusbd_host_mac, ETHER_ADDR_LEN);
		*lenp = ETHER_ADDR_LEN;
		return RNDIS_STATUS_SUCCESS;
	case OID_802_3_MULTICAST_LIST:
		*lenp = 0;
		return RNDIS_STATUS_SUCCESS;
	default:
		*lenp = 0;
		return RNDIS_STATUS_NOT_SUPPORTED;
	}
}

static uint32_t
cvusbd_rndis_set(struct cvusbd_softc *sc, uint32_t oid, const uint8_t *p,
    u_int len)
{

	switch (oid) {
	case OID_GEN_CURRENT_PACKET_FILTER:
		if (len < 4)
			return RNDIS_STATUS_INVALID_DATA;
		sc->sc_filter = le32dec(p);
		cvusbd_link(sc);
		return RNDIS_STATUS_SUCCESS;
	case OID_802_3_MULTICAST_LIST:
	case OID_GEN_CURRENT_LOOKAHEAD:
	case OID_GEN_RNDIS_CONFIG_PARAMETER:
	case OID_GEN_NETWORK_LAYER_ADDRESSES:
		return RNDIS_STATUS_SUCCESS;
	default:
		return RNDIS_STATUS_NOT_SUPPORTED;
	}
}

/* One complete message from SEND_ENCAPSULATED_COMMAND. */
static void
cvusbd_rndis_command(struct cvusbd_softc *sc, const uint8_t *m, u_int len)
{
	uint8_t * const r = sc->sc_rndis_resp;
	uint32_t type, mlen, rid, oid, status;
	u_int ilen, ioff, rlen;

	if (len < 12)
		return;
	type = le32dec(m);
	mlen = le32dec(m + 4);
	rid = le32dec(m + 8);
	if (mlen > len || mlen < 12)
		return;
#ifdef CVUSBD_DEBUG
	DPRINTF(sc, "RNDIS msg %#x len %u id %u\n", type, mlen, rid);
#endif
	memset(r, 0, 64);
	switch (type) {
	case REMOTE_NDIS_INITIALIZE_MSG:
		le32enc(r + 0, REMOTE_NDIS_INITIALIZE_CMPLT);
		le32enc(r + 4, 52);
		le32enc(r + 8, rid);
		le32enc(r + 12, RNDIS_STATUS_SUCCESS);
		le32enc(r + 16, RNDIS_MAJOR_VERSION);
		le32enc(r + 20, RNDIS_MINOR_VERSION);
		le32enc(r + 24, RNDIS_DF_CONNECTIONLESS);
		le32enc(r + 28, RNDIS_MEDIUM_802_3);
		le32enc(r + 32, 1);		/* packets per transfer */
		le32enc(r + 36, USBD_RNDIS_MAXXFER);
		le32enc(r + 40, 2);		/* alignment: 2^2 */
		rlen = 52;
		break;
	case REMOTE_NDIS_QUERY_MSG:
		if (mlen < 28)
			return;
		oid = le32dec(m + 12);
		status = cvusbd_rndis_query(sc, oid, r + 24, &ilen);
		le32enc(r + 0, REMOTE_NDIS_QUERY_CMPLT);
		le32enc(r + 4, 24 + ilen);
		le32enc(r + 8, rid);
		le32enc(r + 12, status);
		le32enc(r + 16, ilen);
		le32enc(r + 20, ilen != 0 ? 16 : 0);
		rlen = 24 + ilen;
		break;
	case REMOTE_NDIS_SET_MSG:
		if (mlen < 28)
			return;
		oid = le32dec(m + 12);
		ilen = le32dec(m + 16);
		ioff = le32dec(m + 20);
		if (ilen > mlen - 8 || ioff > mlen - 8 - ilen)
			status = RNDIS_STATUS_INVALID_DATA;
		else
			status = cvusbd_rndis_set(sc, oid, m + 8 + ioff, ilen);
		le32enc(r + 0, REMOTE_NDIS_SET_CMPLT);
		le32enc(r + 4, 16);
		le32enc(r + 8, rid);
		le32enc(r + 12, status);
		rlen = 16;
		break;
	case REMOTE_NDIS_RESET_MSG:
		sc->sc_filter = 0;
		cvusbd_link(sc);
		le32enc(r + 0, REMOTE_NDIS_RESET_CMPLT);
		le32enc(r + 4, 16);
		le32enc(r + 8, RNDIS_STATUS_SUCCESS);
		le32enc(r + 12, 1);
		rlen = 16;
		break;
	case REMOTE_NDIS_KEEPALIVE_MSG:
		le32enc(r + 0, REMOTE_NDIS_KEEPALIVE_CMPLT);
		le32enc(r + 4, 16);
		le32enc(r + 8, rid);
		le32enc(r + 12, RNDIS_STATUS_SUCCESS);
		rlen = 16;
		break;
	case REMOTE_NDIS_HALT_MSG:
		sc->sc_filter = 0;
		cvusbd_link(sc);
		return;
	default:
		DPRINTF(sc, "RNDIS unknown message %#x\n", type);
		return;
	}
	sc->sc_rndis_resp_len = rlen;
	sc->sc_rndis_resp_pending = true;
	cvusbd_rndis_notify(sc);
}

/* ---- tty (CDC ACM) ----------------------------------------------------- */

static dev_type_open(cvusbd_ttyopen);
static dev_type_close(cvusbd_ttyclose);
static dev_type_read(cvusbd_ttyread);
static dev_type_write(cvusbd_ttywrite);
static dev_type_ioctl(cvusbd_ttyioctl);
static dev_type_stop(cvusbd_ttystop);
static dev_type_tty(cvusbd_ttytty);
static dev_type_poll(cvusbd_ttypoll);

static const struct cdevsw cvusbd_cdevsw = {
	.d_open = cvusbd_ttyopen,
	.d_close = cvusbd_ttyclose,
	.d_read = cvusbd_ttyread,
	.d_write = cvusbd_ttywrite,
	.d_ioctl = cvusbd_ttyioctl,
	.d_stop = cvusbd_ttystop,
	.d_tty = cvusbd_ttytty,
	.d_poll = cvusbd_ttypoll,
	.d_mmap = nommap,
	.d_kqfilter = ttykqfilter,
	.d_discard = nodiscard,
	.d_flag = D_TTY | D_MPSAFE
};

/* called with tty_lock held */
static void
cvusbd_ttystart(struct tty *tp)
{
	struct cvusbd_softc * const sc = cvusbd_tty_sc;
	struct cvusbd_pipe * const pp = &sc->sc_ser;
	u_int cnt;

	if (ISSET(tp->t_state, TS_BUSY | TS_TIMEOUT | TS_TTSTOP))
		return;
	if (!ttypull(tp))
		return;
	cnt = ndqb(&tp->t_outq, 0);

	mutex_spin_enter(&sc->sc_lock);
	if (cnt != 0 && sc->sc_config != 0 && !pp->tx_busy) {
		/* stay below one packet boundary: no ZLP needed */
		cnt = MIN(cnt, sc->sc_mps - 1);
		memcpy(sc->sc_buf->sertx, tp->t_outq.c_cf, cnt);
		SET(tp->t_state, TS_BUSY);
		cvusbd_bulk_in(sc, pp, cnt);
		ndflush(&tp->t_outq, cnt);
	}
	mutex_spin_exit(&sc->sc_lock);
}

static int
cvusbd_ttyparam(struct tty *tp, struct termios *t)
{

	/* line settings mean nothing on a USB pipe */
	tp->t_ispeed = t->c_ispeed;
	tp->t_ospeed = t->c_ospeed;
	tp->t_cflag = t->c_cflag;
	return 0;
}

static int
cvusbd_ttyopen(dev_t dev, int flag, int mode, struct lwp *l)
{
	struct cvusbd_softc * const sc = cvusbd_tty_sc;
	struct tty *tp;
	struct termios t;
	bool dtr;
	int error;

	if (sc == NULL || minor(dev) != 0)
		return ENXIO;
	tp = sc->sc_tty;

	if (kauth_authorize_device_tty(l->l_cred, KAUTH_DEVICE_TTY_OPEN, tp))
		return EBUSY;

	if (!ISSET(tp->t_state, TS_ISOPEN) && tp->t_wopen == 0) {
		tp->t_dev = dev;
		t.c_ispeed = t.c_ospeed = TTYDEF_SPEED;
		t.c_cflag = TTYDEF_CFLAG;
		cvusbd_ttyparam(tp, &t);
		tp->t_iflag = TTYDEF_IFLAG;
		tp->t_oflag = TTYDEF_OFLAG;
		tp->t_lflag = TTYDEF_LFLAG;
		ttychars(tp);
		ttsetwater(tp);

		mutex_spin_enter(&sc->sc_lock);
		dtr = sc->sc_dtr;
		mutex_spin_exit(&sc->sc_lock);
		(*tp->t_linesw->l_modem)(tp, dtr);
	}

	/* without CLOCAL this waits until the host opens the port (DTR) */
	error = ttyopen(tp, 0, ISSET(flag, O_NONBLOCK));
	if (error)
		return error;
	return (*tp->t_linesw->l_open)(dev, tp);
}

static int
cvusbd_ttyclose(dev_t dev, int flag, int mode, struct lwp *l)
{
	struct tty * const tp = cvusbd_tty_sc->sc_tty;

	if (!ISSET(tp->t_state, TS_ISOPEN))
		return 0;
	(*tp->t_linesw->l_close)(tp, flag);
	ttyclose(tp);
	return 0;
}

static int
cvusbd_ttyread(dev_t dev, struct uio *uio, int flag)
{
	struct tty * const tp = cvusbd_tty_sc->sc_tty;

	return (*tp->t_linesw->l_read)(tp, uio, flag);
}

static int
cvusbd_ttywrite(dev_t dev, struct uio *uio, int flag)
{
	struct tty * const tp = cvusbd_tty_sc->sc_tty;

	return (*tp->t_linesw->l_write)(tp, uio, flag);
}

static int
cvusbd_ttypoll(dev_t dev, int events, struct lwp *l)
{
	struct tty * const tp = cvusbd_tty_sc->sc_tty;

	return (*tp->t_linesw->l_poll)(tp, events, l);
}

static struct tty *
cvusbd_ttytty(dev_t dev)
{

	return cvusbd_tty_sc->sc_tty;
}

static int
cvusbd_ttyioctl(dev_t dev, u_long cmd, void *data, int flag, struct lwp *l)
{
	struct tty * const tp = cvusbd_tty_sc->sc_tty;
	int error;

	error = (*tp->t_linesw->l_ioctl)(tp, cmd, data, flag, l);
	if (error != EPASSTHROUGH)
		return error;
	return ttioctl(tp, cmd, data, flag, l);
}

static void
cvusbd_ttystop(struct tty *tp, int flag)
{
	/* data already in the FIFO cannot be recalled */
}

static void
cvusbd_tty_attach(struct cvusbd_softc *sc)
{
	devmajor_t bmaj = -1, cmaj = -1;
	struct tty *tp;
	int error;

	tp = tty_alloc();
	tp->t_oproc = cvusbd_ttystart;
	tp->t_param = cvusbd_ttyparam;
	tty_attach(tp);
	sc->sc_tty = tp;
	cvusbd_tty_sc = sc;

	/* 115200 8N1 */
	le32enc(sc->sc_linecoding, 115200);
	sc->sc_linecoding[6] = 8;

	error = devsw_attach("cvusbtty", NULL, &bmaj, &cvusbd_cdevsw, &cmaj);
	if (error)
		aprint_error_dev(sc->sc_dev, "devsw_attach failed: %d\n",
		    error);
	else
		aprint_normal_dev(sc->sc_dev,
		    "tty: mknod /dev/ttyGS0 c %d 0\n", (int)cmaj);
}

/* ---- configuration ----------------------------------------------------- */

static void
cvusbd_deactivate(struct cvusbd_softc *sc)
{
	u_int ep;

	for (ep = 1; ep <= USBD_EP_MAX; ep++)
		cvusbd_in_abort(sc, ep);
	cvusbd_out_abort(sc, USBD_EP_NET);
	cvusbd_out_abort(sc, USBD_EP_SER);
	WR4(sc, DAINTMSK, __BIT(0) | __BIT(16));
	sc->sc_config = 0;
	sc->sc_net.tx_busy = sc->sc_ser.tx_busy = false;
	callout_stop(&sc->sc_txco);
	sc->sc_notify_busy = false;
	sc->sc_notify_again = false;
	sc->sc_rndis_resp_pending = false;
	sc->sc_rx_stalled = false;
	sc->sc_filter = 0;
	sc->sc_dtr = false;
	sc->sc_txdone = true;
	sc->sc_modem_changed = true;
	softint_schedule(sc->sc_si);
	cvusbd_link(sc);
}

static void
cvusbd_ep_in_init(struct cvusbd_softc *sc, u_int ep, u_int type, u_int mps)
{

	WR4(sc, DIEPCTL(ep),
	    DXEPCTL_USBACTEP | DXEPCTL_SETD0PID | DXEPCTL_SNAK |
	    __SHIFTIN(type, DXEPCTL_EPTYPE_MASK) |
	    __SHIFTIN(ep, DXEPCTL_TXFNUM_MASK) |
	    __SHIFTIN(mps, DXEPCTL_MPS_MASK));
	WR4(sc, DAINTMSK, RD4(sc, DAINTMSK) | __BIT(ep));
}

static void
cvusbd_pipe_init(struct cvusbd_softc *sc, struct cvusbd_pipe *pp)
{

	cvusbd_ep_in_init(sc, pp->ep, UE_BULK, sc->sc_mps);
	WR4(sc, DOEPCTL(pp->ep),
	    DXEPCTL_USBACTEP | DXEPCTL_SETD0PID | DXEPCTL_SNAK |
	    __SHIFTIN(UE_BULK, DXEPCTL_EPTYPE_MASK) |
	    __SHIFTIN(sc->sc_mps, DXEPCTL_MPS_MASK));
	WR4(sc, DAINTMSK, RD4(sc, DAINTMSK) | __BIT(16 + pp->ep));
	cvusbd_out_arm(sc, pp);
}

static void
cvusbd_activate(struct cvusbd_softc *sc)
{

	if (sc->sc_rndis) {
		cvusbd_ep_in_init(sc, USBD_EP_NETNOTIFY, UE_INTERRUPT, 8);
		cvusbd_pipe_init(sc, &sc->sc_net);
	}
	if (sc->sc_acm) {
		cvusbd_ep_in_init(sc, USBD_EP_SERNOTIFY, UE_INTERRUPT, 10);
		cvusbd_pipe_init(sc, &sc->sc_ser);
	}
	sc->sc_txdone = true;	/* restart queued tty output */
	softint_schedule(sc->sc_si);
}

/* SET_FEATURE / CLEAR_FEATURE(ENDPOINT_HALT) */
static bool
cvusbd_ep_halt(struct cvusbd_softc *sc, u_int addr, bool halt)
{
	const u_int ep = addr & 0x0f;
	bus_size_t reg;
	uint32_t v;

	if (ep == 0)
		return true;
	if (sc->sc_config == 0 || ep > USBD_EP_MAX)
		return false;
	reg = (addr & 0x80) ? DIEPCTL(ep) : DOEPCTL(ep);
	v = RD4(sc, reg) & ~(DXEPCTL_EPENA | DXEPCTL_EPDIS);
	if (halt)
		v |= DXEPCTL_STALL;
	else
		v = (v & ~DXEPCTL_STALL) | DXEPCTL_SETD0PID;
	WR4(sc, reg, v);
	return true;
}

static bool
cvusbd_get_descriptor(struct cvusbd_softc *sc, u_int val, u_int len)
{
	static const char * const strings[] = {
		NULL, "sipeed", "licheervnano", "cvusbd0001",
		"RNDIS Communications Control", "RNDIS Ethernet Data",
		"RNDIS", "CDC ACM Control", "CDC ACM Data",
	};
	const bool acmonly = !sc->sc_rndis;
	uint8_t *t = sc->sc_ep0_tmp;
	u_int i, n, idx = val & 0xff;

	switch (val >> 8) {
	case UDESC_DEVICE:
	case UDESC_DEVICE_QUALIFIER:
		memcpy(t, cvusbd_dev_desc, sizeof(cvusbd_dev_desc));
		if (acmonly) {
			t[4] = 0x02;	/* CDC */
		} else {
			t[4] = 0xef; t[5] = 0x02; t[6] = 0x01;
		}
		/* one PID per combination: Windows caches driver bindings */
		le16enc(t + 10, acmonly ? 0x2121 :
		    sc->sc_acm ? 0x2122 : 0x2120);
		if ((val >> 8) == UDESC_DEVICE) {
			cvusbd_ep0_send(sc, t, sizeof(cvusbd_dev_desc), len);
			return true;
		}
		t[0] = 10; t[1] = UDESC_DEVICE_QUALIFIER;
		t[8] = 1;	/* bNumConfigurations */
		t[9] = 0;
		cvusbd_ep0_send(sc, t, 10, len);
		return true;
	case UDESC_CONFIG:
	case UDESC_OTHER_SPEED_CONFIGURATION:
		if (idx != 0)
			return false;
		n = cvusbd_build_config(sc,
		    (val >> 8) == UDESC_CONFIG ? sc->sc_hs : !sc->sc_hs, val >> 8);
		cvusbd_ep0_send(sc, sc->sc_cfg, n, len);
		return true;
	case UDESC_STRING:
		if (idx == 0) {
			t[0] = 4; t[1] = UDESC_STRING; t[2] = 0x09; t[3] = 0x04;
			cvusbd_ep0_send(sc, t, 4, len);
			return true;
		}
		if (idx >= __arraycount(strings))
			return false;
		n = MIN(strlen(strings[idx]), 31);
		t[0] = 2 + 2 * n;
		t[1] = UDESC_STRING;
		for (i = 0; i < n; i++) {
			t[2 + 2 * i] = strings[idx][i];
			t[3 + 2 * i] = 0;
		}
		cvusbd_ep0_send(sc, t, t[0], len);
		return true;
	default:
		return false;
	}
}

/* Returns false to stall. */
static bool
cvusbd_class_request(struct cvusbd_softc *sc, u_int bm, u_int req,
    u_int val, u_int idx, u_int len)
{
	const bool rndis = sc->sc_rndis && idx == 0;
	const bool acm = sc->sc_acm && idx == cvusbd_acm_if(sc);
	uint8_t *t = sc->sc_ep0_tmp;

	if (!rndis && !acm)
		return false;

	/* control write with a data stage */
	if (bm == UT_WRITE_CLASS_INTERFACE && len > 0 &&
	    len <= sizeof(sc->sc_ep0_out) &&
	    ((rndis && req == 0x00) || (acm && req == UCDC_SET_LINE_CODING))) {
		sc->sc_ep0_out_acm = acm;
		sc->sc_ep0_out_want = len;
		sc->sc_ep0_out_have = 0;
		cvusbd_ep0_arm_data(sc);
		return true;
	}

	if (rndis) {
		if (bm != UT_READ_CLASS_INTERFACE || req != 0x01)
			return false;
		if (sc->sc_rndis_resp_pending) {
			sc->sc_rndis_resp_pending = false;
			cvusbd_ep0_send(sc, sc->sc_rndis_resp,
			    sc->sc_rndis_resp_len, len);
		} else {
			t[0] = 0;
			cvusbd_ep0_send(sc, t, 1, len);
		}
	} else if (bm == UT_READ_CLASS_INTERFACE && req == UCDC_GET_LINE_CODING) {
		cvusbd_ep0_send(sc, sc->sc_linecoding,
		    sizeof(sc->sc_linecoding), len);
	} else if (bm == UT_WRITE_CLASS_INTERFACE &&
	    req == UCDC_SET_CONTROL_LINE_STATE) {
		sc->sc_dtr = (val & 1) != 0;
		sc->sc_modem_changed = true;
		softint_schedule(sc->sc_si);
		cvusbd_ep0_ack(sc);
	} else if (bm == UT_WRITE_CLASS_INTERFACE && req == UCDC_SEND_BREAK) {
		cvusbd_ep0_ack(sc);
	} else
		return false;
	cvusbd_ep0_arm(sc);
	return true;
}

static void
cvusbd_setup(struct cvusbd_softc *sc, uint32_t w0, uint32_t w1)
{
	const u_int bm = w0 & 0xff, req = (w0 >> 8) & 0xff;
	const u_int val = w0 >> 16, idx = w1 & 0xffff, len = w1 >> 16;
	uint8_t *t = sc->sc_ep0_tmp;
	bool ok = true;

	cvusbd_in_abort(sc, 0);
	sc->sc_ep0_rem = 0;
	sc->sc_ep0_zlp = false;
	sc->sc_ep0_out_want = 0;

	DPRINTF(sc, "SETUP %02x %02x val %#x idx %#x len %u\n",
	    bm, req, val, idx, len);

	if ((bm & 0x60) == 0x20) {
		if (cvusbd_class_request(sc, bm, req, val, idx, len))
			return;		/* ep0 OUT already armed */
		ok = false;
	} else if ((bm & 0x60) != 0) {
		ok = false;
	} else switch (req) {
	case UR_GET_STATUS:
		t[0] = t[1] = 0;
		if ((bm & 0x1f) == 2 && (idx & 0x0f) != 0 &&
		    (idx & 0x0f) <= USBD_EP_MAX) {
			const bus_size_t reg = (idx & 0x80) ?
			    DIEPCTL(idx & 0x0f) : DOEPCTL(idx & 0x0f);
			t[0] = (RD4(sc, reg) & DXEPCTL_STALL) != 0;
		}
		cvusbd_ep0_send(sc, t, 2, len);
		break;
	case UR_CLEAR_FEATURE:
	case UR_SET_FEATURE:
		if (bm == UT_WRITE_ENDPOINT && val == UF_ENDPOINT_HALT)
			ok = cvusbd_ep_halt(sc, idx, req == UR_SET_FEATURE);
		if (ok)
			cvusbd_ep0_ack(sc);
		break;
	case UR_SET_ADDRESS:
		WR4(sc, DCFG, (RD4(sc, DCFG) & ~DCFG_DEVADDR_MASK) |
		    __SHIFTIN(val & 0x7f, DCFG_DEVADDR_MASK));
		cvusbd_ep0_ack(sc);
		break;
	case UR_GET_DESCRIPTOR:
		ok = cvusbd_get_descriptor(sc, val, len);
		break;
	case UR_GET_CONFIG:
		t[0] = sc->sc_config;
		cvusbd_ep0_send(sc, t, 1, len);
		break;
	case UR_SET_CONFIG:
		if ((val & 0xff) > 1) {
			ok = false;
			break;
		}
		cvusbd_deactivate(sc);
		sc->sc_config = val & 0xff;
		if (sc->sc_config != 0)
			cvusbd_activate(sc);
		DPRINTF(sc, "configuration %u\n", sc->sc_config);
		cvusbd_ep0_ack(sc);
		break;
	case UR_GET_INTERFACE:
		t[0] = 0;
		cvusbd_ep0_send(sc, t, 1, len);
		break;
	case UR_SET_INTERFACE:
		cvusbd_ep0_ack(sc);
		break;
	default:
		ok = false;
		break;
	}

	if (!ok) {
		WR4(sc, DIEPCTL(0),
		    RD4(sc, DIEPCTL(0)) | DXEPCTL_STALL);
		WR4(sc, DOEPCTL(0),
		    RD4(sc, DOEPCTL(0)) | DXEPCTL_STALL);
	}
	cvusbd_ep0_arm(sc);
}

/* ---- interrupt ---------------------------------------------------------- */

/* n bytes of an ep0 control write have arrived in p */
static void
cvusbd_ep0_out_data(struct cvusbd_softc *sc, const uint8_t *p, u_int n)
{

	sc->sc_ep0_out_last = n;
	n = MIN(n, sizeof(sc->sc_ep0_out) - sc->sc_ep0_out_have);
	memcpy(sc->sc_ep0_out + sc->sc_ep0_out_have, p, n);
	sc->sc_ep0_out_have += n;
}

/* an ep0 OUT transfer is complete */
static void
cvusbd_ep0_out_done(struct cvusbd_softc *sc)
{

	if (sc->sc_ep0_out_want == 0) {
		cvusbd_ep0_arm(sc);	/* status stage done */
	} else if (sc->sc_ep0_out_have < sc->sc_ep0_out_want &&
	    sc->sc_ep0_out_last == USBD_EP0_MPS) {
		cvusbd_ep0_arm_data(sc);
	} else {
		sc->sc_ep0_out_want = 0;
		if (!sc->sc_ep0_out_acm)
			cvusbd_rndis_command(sc, sc->sc_ep0_out,
			    sc->sc_ep0_out_have);
		else if (sc->sc_ep0_out_have >= sizeof(sc->sc_linecoding))
			memcpy(sc->sc_linecoding, sc->sc_ep0_out,
			    sizeof(sc->sc_linecoding));
		cvusbd_ep0_ack(sc);
		cvusbd_ep0_arm(sc);
	}
}

/* PIO only: empty the receive FIFO. */
static void
cvusbd_rx_drain(struct cvusbd_softc *sc)
{
	uint32_t sts, bcnt, pktsts, ep, i, w;
	struct cvusbd_pipe *pp;
	uint8_t tmp[64], *dst;
	u_int room;

	while (RD4(sc, GINTSTS) & GINTSTS_RXFLVL) {
		sts = RD4(sc, GRXSTSP);
		ep = __SHIFTOUT(sts, GRXSTS_EPNUM_MASK);
		bcnt = __SHIFTOUT(sts, GRXSTS_BYTECNT_MASK);
		pktsts = __SHIFTOUT(sts, GRXSTS_PKTSTS_MASK);

		switch (pktsts) {
		case GRXSTS_PKTSTS_SETUPRX:
			sc->sc_setup[0] = RD4(sc, EPFIFO(0));
			sc->sc_setup[1] = RD4(sc, EPFIFO(0));
			/*
			 * Act now.  SETUP_DONE was not seen before the
			 * host gave up (cause unknown).
			 */
			WR4(sc, DOEPINT(0), DXEPINT_SETUP_RCVD);
			cvusbd_setup(sc, sc->sc_setup[0], sc->sc_setup[1]);
			break;
		case GRXSTS_PKTSTS_SETUPDONE:
			/* already handled; the core may need ep0 OUT again */
			if (sc->sc_ep0_out_want == 0)
				cvusbd_ep0_arm(sc);
			else if (sc->sc_ep0_out_have == 0)
				cvusbd_ep0_arm_data(sc);
			break;
		case GRXSTS_PKTSTS_OUTRX:
			pp = ep == USBD_EP_NET ? &sc->sc_net :
				ep == USBD_EP_SER ? &sc->sc_ser : NULL;
			if (pp != NULL) {
				dst = cvusbd_ptr(sc, pp->rxbuf) + pp->rxlen;
				room = pp->rxsize - pp->rxlen;
				/* only the last packet can be unaligned */
				if ((pp->rxlen & 3) != 0 ||
				    roundup(bcnt, 4) > room)
					room = 0;
				else
					pp->rxlen += bcnt;
			} else {
				dst = tmp;
				room = sizeof(tmp);
			}
			for (i = 0; i < bcnt; i += 4) {
				w = RD4(sc, EPFIFO(0));
				if (i + 4 <= room)
					le32enc(dst + i, w);
			}
			if (ep == 0 && sc->sc_ep0_out_want != 0)
				cvusbd_ep0_out_data(sc, tmp,
				    MIN(bcnt, sizeof(tmp)));
			break;
		case GRXSTS_PKTSTS_OUTDONE:
			if (ep == 0)
				cvusbd_ep0_out_done(sc);
			break;		/* bulk: on XFERCOMPL */
		default:
			break;
		}
	}
}

/* a bulk OUT transfer is complete */
static void
cvusbd_out_done(struct cvusbd_softc *sc, struct cvusbd_pipe *pp)
{
	const u_int left = __SHIFTOUT(RD4(sc, DOEPTSIZ(pp->ep)),
	    DXEPTSIZ_XFERSIZE_MASK);
	const u_int len = !cvusbd_dma ? pp->rxlen :
		left <= pp->rxsize ? pp->rxsize - left : 0;
	const uint8_t *p = cvusbd_ptr(sc, pp->rxbuf);
	u_int i;

	cvusbd_sync(sc, pp->rxbuf, pp->rxsize, BUS_DMASYNC_POSTREAD);
	if (pp == &sc->sc_net) {
		cvusbd_rndis_rx(sc, len);
		cvusbd_out_arm(sc, pp);
		return;
	}
	/* the ring has room: we only arm when a full packet fits */
	for (i = 0; i < len; i++)
		sc->sc_ring[sc->sc_ring_head++ % USBD_TTYRING] = p[i];
	if (USBD_TTYRING - (sc->sc_ring_head - sc->sc_ring_tail) >=
	    sc->sc_mps)
		cvusbd_out_arm(sc, pp);
	else
		sc->sc_rx_stalled = true;	/* host sees NAK */
	softint_schedule(sc->sc_si);
}

/* DMA only: ep0 OUT interrupt */
static void
cvusbd_ep0_out_dma(struct cvusbd_softc *sc, uint32_t v)
{
	const uint32_t pktbits = DXEPINT_XFERCOMPL | DXEPINT_SETUP_RCVD;
	const bool pkt = (v & pktbits) == pktbits;
	u_int off, left;

	/*
	 * Act on the SETUP packet as soon as it is in memory: "setup
	 * phase done" may come with it, later, or (seen before) not
	 * before the host gives up.
	 */
	if (pkt || ((v & DXEPINT_SETUP) && !sc->sc_setup_early)) {
		sc->sc_setup_early = (v & DXEPINT_SETUP) == 0;
		/* DOEPDMA points just past the last SETUP packet */
		off = RD4(sc, DOEPDMA(0)) -
		    cvusbd_dmaaddr(sc, DMAOFF(setup));
		off = (off >= 8 && off <= 64) ? off - 8 : 0;
		cvusbd_sync(sc, DMAOFF(setup), 64, BUS_DMASYNC_POSTREAD);
		memcpy(sc->sc_setup, sc->sc_buf->setup + off, 8);
		cvusbd_setup(sc, le32toh(sc->sc_setup[0]),
		    le32toh(sc->sc_setup[1]));
		return;
	}
	if (v & DXEPINT_SETUP) {
		/* late "phase done" for a packet already handled */
		sc->sc_setup_early = false;
		if (sc->sc_ep0_out_want == 0)
			cvusbd_ep0_arm(sc);
		else if (sc->sc_ep0_out_have == 0)
			cvusbd_ep0_arm_data(sc);
		return;
	}
	if ((v & DXEPINT_XFERCOMPL) == 0)
		return;
	if (sc->sc_ep0_out_want != 0) {
		left = __SHIFTOUT(RD4(sc, DOEPTSIZ(0)),
		    DOEPTSIZ0_XFERSIZE_MASK);
		cvusbd_sync(sc, DMAOFF(ep0out), 64, BUS_DMASYNC_POSTREAD);
		cvusbd_ep0_out_data(sc, sc->sc_buf->ep0out,
		    left <= USBD_EP0_MPS ? USBD_EP0_MPS - left : 0);
	}
	cvusbd_ep0_out_done(sc);
}

static void
cvusbd_in_done(struct cvusbd_softc *sc, u_int ep)
{
	struct cvusbd_pipe *pp;

	if (ep == 0) {
		cvusbd_ep0_in_chunk(sc);
		return;
	}
	if (ep == USBD_EP_NETNOTIFY) {
		sc->sc_notify_busy = false;
		if (sc->sc_notify_again) {
			sc->sc_notify_again = false;
			cvusbd_rndis_notify(sc);
		}
		return;
	}
	if (ep != USBD_EP_NET && ep != USBD_EP_SER)
		return;
	pp = ep == USBD_EP_NET ? &sc->sc_net : &sc->sc_ser;
	if (pp->tx_off < pp->tx_len) {
		cvusbd_bulk_in_next(sc, pp);
		return;
	}
	pp->tx_busy = false;
	if (pp == &sc->sc_net) {
		callout_stop(&sc->sc_txco);
		if_schedule_deferred_start(&sc->sc_ec.ec_if);
	} else {
		sc->sc_txdone = true;
		softint_schedule(sc->sc_si);
	}
}

static void
cvusbd_bus_reset(struct cvusbd_softc *sc)
{
	u_int i;

	cvusbd_in_abort(sc, 0);
	cvusbd_deactivate(sc);
	cvusbd_rxflush(sc);
	for (i = 0; i < sc->sc_nep; i++)
		WR4(sc, DOEPCTL(i), DXEPCTL_SNAK);
	WR4(sc, DCFG, RD4(sc, DCFG) & ~DCFG_DEVADDR_MASK);
	WR4(sc, DOEPMSK, DXEPINT_SETUP | DXEPINT_XFERCOMPL |
	    DXEPINT_EPDISBLD | DXEPINT_AHBERR);
	WR4(sc, DIEPMSK, DXEPINT_XFERCOMPL | DXEPINT_TIMEOUT |
	    DXEPINT_EPDISBLD | DXEPINT_AHBERR);
	sc->sc_ep0_rem = 0;
	sc->sc_ep0_zlp = false;
	sc->sc_ep0_out_want = 0;
	cvusbd_ep0_arm(sc);
}

#ifdef CVUSBD_DEBUG
/* one second after ENUMDONE: what became of the first SETUP? */
static void
cvusbd_dbg(void *arg)
{
	struct cvusbd_softc * const sc = arg;
	uint32_t w[2];

	mutex_spin_enter(&sc->sc_lock);
	cvusbd_sync(sc, DMAOFF(setup), 64, BUS_DMASYNC_POSTREAD);
	memcpy(w, sc->sc_buf->setup, sizeof(w));
	DPRINTF(sc, "gint %08x daint %08x/%08x ahb %08x\n",
	    RD4(sc, GINTSTS), RD4(sc, DAINT),
	    RD4(sc, DAINTMSK), RD4(sc, GAHBCFG));
	DPRINTF(sc, "ctl %08x int %08x siz %08x\n",
	    RD4(sc, DOEPCTL(0)), RD4(sc, DOEPINT(0)),
	    RD4(sc, DOEPTSIZ(0)));
	DPRINTF(sc, "dma %08x base %08x buf %08x %08x\n",
	    RD4(sc, DOEPDMA(0)), cvusbd_dmaaddr(sc, DMAOFF(setup)),
	    w[0], w[1]);
	mutex_spin_exit(&sc->sc_lock);
}
#endif

static int
cvusbd_intr(void *arg)
{
	struct cvusbd_softc * const sc = arg;
	uint32_t st, v, daint;
	u_int i;

	mutex_spin_enter(&sc->sc_lock);
	st = RD4(sc, GINTSTS) & RD4(sc, GINTMSK);
	if (st == 0) {
		mutex_spin_exit(&sc->sc_lock);
		return 0;
	}
	/* acknowledge first, so that events during handling are not lost */
	WR4(sc, GINTSTS, st & ~GINTSTS_RXFLVL);

	if (st & GINTSTS_USBRST)
		cvusbd_bus_reset(sc);
	if (st & GINTSTS_ENUMDONE) {
		v = __SHIFTOUT(RD4(sc, DSTS), DSTS_ENUMSPD_MASK);
		sc->sc_hs = (v == DSTS_ENUMSPD_HS);
		sc->sc_mps = sc->sc_hs ? 512 : 64;
		DPRINTF(sc, "%s speed\n", sc->sc_hs ? "high" : "full");
#ifdef CVUSBD_DMA_NOENUMARM
		/* ep0 OUT is still armed from the bus reset */
		if (!cvusbd_dma)
			cvusbd_ep0_arm(sc);
#else
		cvusbd_ep0_arm(sc);
#endif
#ifdef CVUSBD_DEBUG
		callout_schedule(&sc->sc_dbgco, hz);
#endif
	}
	if (st & GINTSTS_RXFLVL)
		cvusbd_rx_drain(sc);
	if (st & GINTSTS_OEPINT) {
		daint = RD4(sc, DAINT);
		for (i = 0; i < sc->sc_nep; i++) {
			if ((daint & __BIT(16 + i)) == 0)
				continue;
			v = RD4(sc, DOEPINT(i));
			WR4(sc, DOEPINT(i), v);
			if (v & DXEPINT_AHBERR)
				DPRINTF(sc, "ep%u OUT AHB error\n", i);
			if (i == 0) {
#ifdef CVUSBD_DEBUG
				DPRINTF(sc, "ep0 OUT int %08x dma %08x siz %08x\n", v,
				    RD4(sc, DOEPDMA(0)), RD4(sc, DOEPTSIZ(0)));
#endif
				if (cvusbd_dma)
					cvusbd_ep0_out_dma(sc, v);
				continue;
			}
			if ((v & DXEPINT_XFERCOMPL) && sc->sc_config != 0)
				cvusbd_out_done(sc, i == USBD_EP_NET ?
				    &sc->sc_net : &sc->sc_ser);
		}
	}
	if (st & GINTSTS_IEPINT) {
		daint = RD4(sc, DAINT);
		for (i = 0; i < sc->sc_nep; i++) {
			if ((daint & __BIT(i)) == 0)
				continue;
			v = RD4(sc, DIEPINT(i));
			WR4(sc, DIEPINT(i), v);
			if (v & (DXEPINT_TIMEOUT | DXEPINT_AHBERR))
				DPRINTF(sc, "ep%u IN int %#x\n", i, v);
			if (v & DXEPINT_XFERCOMPL)
				cvusbd_in_done(sc, i);
		}
	}
	mutex_spin_exit(&sc->sc_lock);
	return 1;
}

/* log output and everything that needs the tty layer */
static void
cvusbd_softint(void *arg)
{
	struct cvusbd_softc * const sc = arg;
	struct tty * const tp = sc->sc_tty;
	bool txdone, modem, dtr;
	int c;

	mutex_spin_enter(&sc->sc_lock);
#ifdef CVUSBD_DEBUG
	while (sc->sc_log_tail != sc->sc_log_head) {
		char line[sizeof(sc->sc_log[0])];

		strlcpy(line,
		    sc->sc_log[sc->sc_log_tail % __arraycount(sc->sc_log)],
		    sizeof(line));
		sc->sc_log_tail++;
		mutex_spin_exit(&sc->sc_lock);
		aprint_normal_dev(sc->sc_dev, "%s", line);
		mutex_spin_enter(&sc->sc_lock);
	}
#endif
	if (tp == NULL) {
		mutex_spin_exit(&sc->sc_lock);
		return;
	}
	txdone = sc->sc_txdone;
	modem = sc->sc_modem_changed;
	dtr = sc->sc_dtr;
	sc->sc_txdone = sc->sc_modem_changed = false;

	while (sc->sc_ring_tail != sc->sc_ring_head) {
		c = sc->sc_ring[sc->sc_ring_tail++ % USBD_TTYRING];
		mutex_spin_exit(&sc->sc_lock);
		if (ISSET(tp->t_state, TS_ISOPEN))
			(*tp->t_linesw->l_rint)(c, tp);
		mutex_spin_enter(&sc->sc_lock);
	}
	if (sc->sc_rx_stalled && sc->sc_config != 0) {
		sc->sc_rx_stalled = false;
		cvusbd_out_arm(sc, &sc->sc_ser);
	}
	mutex_spin_exit(&sc->sc_lock);

	if (modem && (ISSET(tp->t_state, TS_ISOPEN) || tp->t_wopen != 0))
		(*tp->t_linesw->l_modem)(tp, dtr);

	if (txdone || modem) {
		mutex_spin_enter(&tty_lock);
		if (txdone)
			CLR(tp->t_state, TS_BUSY);
		if (ISSET(tp->t_state, TS_ISOPEN))
			(*tp->t_linesw->l_start)(tp);
		mutex_spin_exit(&tty_lock);
	}
}

/* ---- autoconfiguration ------------------------------------------------- */

static bool
cvusbd_bootopt(const char *name)
{
	const char *args = fdt_get_bootargs();
	char val[8], *p;

	if (args == NULL || !optstr_get(args, name, val, sizeof(val)))
		return false;
	if ((p = strchr(val, ';')) != NULL)
		*p = '\0';
	return strcmp(val, "on") == 0;
}

static int
cvusbd_match(device_t parent, cfdata_t cf, void *aux)
{
	struct fdt_attach_args * const faa = aux;

	if (!cvusbd_bootopt("usbotg.rndis") && !cvusbd_bootopt("usbotg.tty"))
		return 0;
	return of_compatible_match(faa->faa_phandle, compat_data);
}

/* interrupts are running now: safe to show up on the bus */
static void
cvusbd_connect(device_t self)
{
	struct cvusbd_softc * const sc = device_private(self);

	WR4(sc, DCTL, RD4(sc, DCTL) & ~DCTL_SFTDISCON);
}

static void
cvusbd_attach(device_t parent, device_t self, void *aux)
{
	struct cvusbd_softc * const sc = device_private(self);
	struct fdt_attach_args * const faa = aux;
	const int phandle = faa->faa_phandle;
	char intrstr[128];
	bus_addr_t addr;
	bus_size_t size;
	uint32_t v;

	sc->sc_dev = self;
	sc->sc_bst = faa->faa_bst;
	sc->sc_rndis = cvusbd_bootopt("usbotg.rndis");
	sc->sc_acm = cvusbd_bootopt("usbotg.tty");
	sc->sc_dmat = faa->faa_dmat;
	sc->sc_net = (struct cvusbd_pipe){ .ep = USBD_EP_NET,
		.txbuf = DMAOFF(nettx), .rxbuf = DMAOFF(netrx) };
	sc->sc_ser = (struct cvusbd_pipe){ .ep = USBD_EP_SER,
		.txbuf = DMAOFF(sertx), .rxbuf = DMAOFF(serrx) };
	sc->sc_hs = true;
	sc->sc_mps = 512;
	mutex_init(&sc->sc_lock, MUTEX_DEFAULT, IPL_VM);
	callout_init(&sc->sc_txco, CALLOUT_MPSAFE);
	callout_setfunc(&sc->sc_txco, cvusbd_tx_timeout, sc);
#ifdef CVUSBD_DEBUG
	callout_init(&sc->sc_dbgco, CALLOUT_MPSAFE);
	callout_setfunc(&sc->sc_dbgco, cvusbd_dbg, sc);
#endif
	sc->sc_si = softint_establish(SOFTINT_SERIAL | SOFTINT_MPSAFE,
	    cvusbd_softint, sc);

	if (fdtbus_get_reg(phandle, 0, &addr, &size) != 0 ||
	    !fdtbus_intr_str(phandle, 0, intrstr, sizeof(intrstr)) ||
	    bus_space_map(sc->sc_bst, addr, size, 0, &sc->sc_bsh) != 0 ||
	    bus_space_map(sc->sc_bst, USBD_TOP_BASE, USBD_TOP_SIZE, 0,
	    &sc->sc_top) != 0) {
		aprint_error(": couldn't get resources\n");
		return;
	}

	aprint_naive("\n");
	aprint_normal(": CV181x USB 2.0 OTG, device mode (%s%s%s), %s\n",
	    sc->sc_rndis ? "RNDIS" : "",
	    sc->sc_rndis && sc->sc_acm ? " + " : "",
	    sc->sc_acm ? "ACM serial" : "", cvusbd_dma ? "DMA" : "PIO");

	if (cvusbd_dma_alloc(sc) != 0) {
		aprint_error_dev(self, "couldn't allocate buffers\n");
		return;
	}

	if (cvusbd_clocks(self, phandle) != 0)
		return;

	v = bus_space_read_4(sc->sc_bst, sc->sc_top, USBD_TOP_USBID);
	v = (v & ~USBD_TOP_USBID_MASK) | USBD_TOP_USBID_DEVICE;
	bus_space_write_4(sc->sc_bst, sc->sc_top, USBD_TOP_USBID, v);
	delay(10000);

	WR4(sc, GINTMSK, 0);
	WR4(sc, GAHBCFG, 0);

	sc->sc_snpsid = RD4(sc, GSNPSID);
	if ((sc->sc_snpsid & CVUSBD_SNPSID_MASK) != CVUSBD_SNPSID_OTG) {
		aprint_error_dev(self, "bad GSNPSID %#x\n", sc->sc_snpsid);
		return;
	}
	sc->sc_nep = __SHIFTOUT(RD4(sc, GHWCFG2), GHWCFG2_NUM_DEV_EP_MASK) + 1;
	aprint_normal_dev(self, "core %#x, %u endpoints, fifo %u words\n",
	    sc->sc_snpsid, sc->sc_nep,
	    (u_int)__SHIFTOUT(RD4(sc, GHWCFG3), GHWCFG3_DFIFO_DEPTH_MASK));

	if (cvusbd_core_reset(sc) != 0) {
		aprint_error_dev(self, "core reset timed out\n");
		return;
	}
	/* stay disconnected until everything is set up */
	WR4(sc, DCTL, RD4(sc, DCTL) | DCTL_SFTDISCON);

	v = RD4(sc, GUSBCFG);
	v &= ~(GUSBCFG_ULPI_UTMI_SEL | GUSBCFG_PHYSEL |
	    GUSBCFG_FORCEHOSTMODE | GUSBCFG_USBTRDTIM_MASK | GUSBCFG_PHYIF16 |
	    GUSBCFG_TOUTCAL_MASK | GUSBCFG_FORCEDEVMODE);
	v |= __SHIFTIN(7, GUSBCFG_TOUTCAL_MASK);
	v |= GUSBCFG_PHYIF16 | __SHIFTIN(5, GUSBCFG_USBTRDTIM_MASK) |
	    GUSBCFG_FORCEDEVMODE;
	WR4(sc, GUSBCFG, v);
	delay(50000);

	if (RD4(sc, GINTSTS) & GINTSTS_CURMODE_HOST)
		aprint_error_dev(self, "core is still in host mode!\n");

	v = RD4(sc, DCFG);
	v &= ~(DCFG_DEVSPD_MASK | DCFG_DEVADDR_MASK | DCFG_EPMISCNT_MASK);
	v |= __SHIFTIN(1, DCFG_EPMISCNT_MASK);
#ifdef CVUSBD_FORCE_FS
	v |= __SHIFTIN(DCFG_DEVSPD_FS, DCFG_DEVSPD_MASK);
#endif
	WR4(sc, DCFG, v);

	cvusbd_fifo_setup(sc);
	cvusbd_txflush(sc, 0x10);	/* all */
	cvusbd_rxflush(sc);

	WR4(sc, DIEPMSK, 0);
	WR4(sc, DOEPMSK, 0);
	WR4(sc, DAINTMSK, 0);
	WR4(sc, GINTSTS, 0xffffffff);

	if (sc->sc_rndis)
		cvusbd_if_attach(sc);
	if (sc->sc_acm)
		cvusbd_tty_attach(sc);

	sc->sc_ih = fdtbus_intr_establish_xname(phandle, 0, IPL_USB,
	    FDT_INTR_MPSAFE, cvusbd_intr, sc, device_xname(self));
	if (sc->sc_ih == NULL) {
		aprint_error_dev(self, "couldn't establish interrupt on %s\n",
		    intrstr);
		return;
	}
	aprint_normal_dev(self, "interrupting on %s\n", intrstr);

	/* with DMA the core empties the receive FIFO itself */
	WR4(sc, GINTMSK,
	    GINTSTS_USBRST | GINTSTS_ENUMDONE | GINTSTS_IEPINT |
	    GINTSTS_OEPINT | (cvusbd_dma ? 0 : GINTSTS_RXFLVL));
	WR4(sc, GAHBCFG, GAHBCFG_GLBL_INTR_EN | (cvusbd_dma ?
	    GAHBCFG_DMA_EN |
	    __SHIFTIN(GAHBCFG_HBSTLEN_INCR4, GAHBCFG_HBSTLEN_MASK) : 0));

	config_interrupts(self, cvusbd_connect);
}

CFATTACH_DECL_NEW(cv181x_usbd, sizeof(struct cvusbd_softc),
    cvusbd_match, cvusbd_attach, NULL, NULL);
