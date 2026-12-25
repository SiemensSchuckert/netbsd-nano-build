/* $NetBSD$ */

/*
 * Sophgo / Cvitek CV181x (SG2002, LicheeRV Nano) SD host controller.
 *
 * The controller is a Synopsys DWC MSHC (SDHCI 3.0 compatible) with a small
 * vendor PHY block at offset 0x200.  Register offsets and the DS/HS PHY
 * values come from the vendor Linux driver (sdhci-cv181x.c).
 *
 *  - ADMA2 DMA is optional (CV181X_SDHC_DMA, default on).  The vendor
 *    driver never lets an ADMA segment cross a 128 MB boundary
 *    (cvi_adma_write_desc), which sdhc(4) does not know about, so we hand
 *    sdhc(4)/sdmmc(4) a copy of the DMA tag whose dmamap_create forces a
 *    128 MB boundary.  Build with -DCV181X_SDHC_DMA=0 for PIO only.
 *  - Default-speed SD only (25 MHz: 375 MHz / 16 = 23.4375 MHz, the same
 *    clock Debian reports).
 *  - 3.3 V only, no UHS, no tuning.  U-Boot has already powered the SD
 *    power switch at 3.3 V and muxed the SDIO0 pads.
 *  - No card detect, treated as non-removable.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/device.h>
#include <sys/systm.h>

#include <dev/sdmmc/sdhcreg.h>
#include <dev/sdmmc/sdhcvar.h>
#include <dev/sdmmc/sdmmcvar.h>
#include <dev/sdmmc/sdmmcchip.h>

#include <dev/fdt/fdtvar.h>
#include <dev/fdt/fdt_boot.h>
#include <sys/optstr.h>

/* Vendor registers (CVI_CV181X_SDHCI_* in the Linux driver) */
#define	CV181X_MSHC_CTRL	0x200
#define	 CV181X_MSHC_CTRL_BIT1		__BIT(1)
#define	 CV181X_MSHC_CTRL_BIT8		__BIT(8)
#define	 CV181X_MSHC_CTRL_BIT9		__BIT(9)
#define	CV181X_PHY_TX_RX_DLY	0x240
#define	CV181X_PHY_DS_DLY	0x244
#define	CV181X_PHY_DLY_STS	0x248
#define	CV181X_PHY_CONFIG	0x24c

/* DS/HS values used by sdhci_cv181x_sd_voltage_restore() */
#define	CV181X_MSHC_CTRL_DSHS	(CV181X_MSHC_CTRL_BIT1 | CV181X_MSHC_CTRL_BIT8 | \
				 CV181X_MSHC_CTRL_BIT9)
#define	CV181X_PHY_TX_RX_DLY_DSHS	0x01000100
#define	CV181X_PHY_CONFIG_DSHS		0x00000001

/*
 * SoC glue the Linux driver does on power-on (sdhci_cv181x_sd_set_power):
 * 3.3 V power switch in the TOP block, SDIO0 pad function and pull-ups in
 * the pinmux block.  U-Boot normally leaves these set up, but do not rely
 * on it.
 */
#define	CV181X_TOP_BASE		0x03000000
#define	CV181X_PINMUX_BASE	0x03001000
#define	CV181X_BLK_SIZE		0x1000
#define	CV181X_TOP_SD_PWRSW_CTRL	0x1f4

#ifndef CV181X_SDHC_DMA
#define	CV181X_SDHC_DMA		1
#endif
#define	CV181X_DMA_BOUNDARY	(128 * 1024 * 1024)	/* ADMA must not cross */

/* "src-frequency" in the DT (375 MHz on SG2002) */
#define	CV181X_DEFAULT_SRC_HZ	375000000

struct cv181x_sdhc_softc {
	struct sdhc_softc	sc_base;
	struct sdhc_host	*sc_host[1];
	bus_space_tag_t		sc_bst;
	bus_space_handle_t	sc_bsh;
	bus_size_t		sc_bsz;
#if CV181X_SDHC_DMA
	struct riscv_bus_dma_tag	sc_dmat;	/* copy of parent tag */
#endif
};

#if CV181X_SDHC_DMA
/* Only one controller exists on the SoC; keep the parent method here. */
static int (*cv181x_parent_dmamap_create)(bus_dma_tag_t, bus_size_t, int,
    bus_size_t, bus_size_t, int, bus_dmamap_t *);

static int
cv181x_dmamap_create(bus_dma_tag_t t, bus_size_t size, int nsegments,
    bus_size_t maxsegsz, bus_size_t boundary, int flags, bus_dmamap_t *dmamp)
{

	if (boundary == 0 || boundary > CV181X_DMA_BOUNDARY)
		boundary = CV181X_DMA_BOUNDARY;
	return cv181x_parent_dmamap_create(t, size, nsegments, maxsegsz,
	    boundary, flags, dmamp);
}
#endif

static const struct device_compatible_entry compat_data[] = {
	{ .compat = "cvitek,cv181x-sd" },
	DEVICE_COMPAT_EOL
};

#define	CV_RD4(sc, r)		bus_space_read_4((sc)->sc_bst, (sc)->sc_bsh, (r))
#define	CV_WR4(sc, r, v)	bus_space_write_4((sc)->sc_bst, (sc)->sc_bsh, (r), (v))

/*
 * Put the vendor PHY into the default-speed / high-speed configuration.
 * The vendor driver redoes this after every controller reset, so we do it
 * before every clock change.  Only write registers that differ so a clock
 * change on a running bus does not glitch the PHY.
 */
static void
cv181x_sdhc_phy_dshs(struct cv181x_sdhc_softc *sc)
{
	uint32_t v;

	v = CV_RD4(sc, CV181X_MSHC_CTRL);
	if ((v & CV181X_MSHC_CTRL_DSHS) != CV181X_MSHC_CTRL_DSHS)
		CV_WR4(sc, CV181X_MSHC_CTRL, v | CV181X_MSHC_CTRL_DSHS);

	if (CV_RD4(sc, CV181X_PHY_TX_RX_DLY) != CV181X_PHY_TX_RX_DLY_DSHS)
		CV_WR4(sc, CV181X_PHY_TX_RX_DLY, CV181X_PHY_TX_RX_DLY_DSHS);

	if (CV_RD4(sc, CV181X_PHY_CONFIG) != CV181X_PHY_CONFIG_DSHS)
		CV_WR4(sc, CV181X_PHY_CONFIG, CV181X_PHY_CONFIG_DSHS);
}

static void
cv181x_sdhc_hwinit(struct cv181x_sdhc_softc *sc, bus_space_tag_t bst,
    device_t self)
{
	bus_space_handle_t top, pin;
	uint32_t v;
	u_int i;
	uint8_t b;

	if (bus_space_map(bst, CV181X_TOP_BASE, CV181X_BLK_SIZE, 0, &top) != 0 ||
	    bus_space_map(bst, CV181X_PINMUX_BASE, CV181X_BLK_SIZE, 0,
	    &pin) != 0) {
		aprint_error_dev(self, "couldn't map TOP/pinmux, skipping\n");
		return;
	}

	aprint_normal_dev(self,
	    "before: pwrsw %#x pad(clk %#x cmd %#x d0 %#x cd %#x pwren %#x)\n",
	    bus_space_read_4(bst, top, CV181X_TOP_SD_PWRSW_CTRL),
	    bus_space_read_1(bst, pin, 0x1c), bus_space_read_1(bst, pin, 0x20),
	    bus_space_read_1(bst, pin, 0x24), bus_space_read_1(bst, pin, 0x34),
	    bus_space_read_1(bst, pin, 0x38));

	/* 3.3 V: reg_pwrsw_auto=1, disc=0, vsel=0 (3.3V), en=1 */
	v = bus_space_read_4(bst, top, CV181X_TOP_SD_PWRSW_CTRL);
	bus_space_write_4(bst, top, CV181X_TOP_SD_PWRSW_CTRL,
	    0x9 | (v & 0xfffffff0));
	delay(1000);

	/* Pad function: 0 = SDIO0, 3 = GPIO.  CD is a GPIO in the DT. */
	bus_space_write_1(bst, pin, 0x34, 0x3);
	/*
	 * Do not touch SD0_PWR_EN (0x38): on the LicheeRV Nano it is the
	 * user LED (GPIOA14) and already muxed as GPIO.
	 */
	//bus_space_write_1(bst, pin, 0x38, 0x0);
	for (i = 0x1c; i <= 0x30; i += 4)	/* CLK CMD D0 D1 D2 D3 */
		bus_space_write_1(bst, pin, i, 0x0);

	/* Pulls: bit 2 = pull-up, bit 3 = pull-down */
#define	PAD_PU(o)	do { b = bus_space_read_1(bst, pin, (o)); \
	bus_space_write_1(bst, pin, (o), (b | __BIT(2)) & ~__BIT(3)); } while (0)
#define	PAD_PD(o)	do { b = bus_space_read_1(bst, pin, (o)); \
	bus_space_write_1(bst, pin, (o), (b | __BIT(3)) & ~__BIT(2)); } while (0)
	PAD_PU(0x900);			/* CD */
	// pull change on LED pad, no need
	//PAD_PD(0x904);			/* PWR_EN */
	PAD_PD(0xa00);			/* CLK */
	for (i = 0xa04; i <= 0xa14; i += 4)	/* CMD D0..D3 */
		PAD_PU(i);
#undef PAD_PU
#undef PAD_PD
	delay(5000);

	bus_space_unmap(bst, pin, CV181X_BLK_SIZE);
	bus_space_unmap(bst, top, CV181X_BLK_SIZE);
}

static int
cv181x_sdhc_bus_clock(struct sdhc_softc *sdhc, int freq)
{
	struct cv181x_sdhc_softc * const sc = device_private(sdhc->sc_dev);

	static u_int nprint;

	if (freq != SDMMC_SDCLK_OFF) {
		cv181x_sdhc_phy_dshs(sc);
		if (nprint++ < 3)
			aprint_normal_dev(sdhc->sc_dev,
			    "bus clock %d kHz, present state %#x\n", freq,
			    CV_RD4(sc, SDHC_PRESENT_STATE));
	}

	return 0;
}

/*
 * The LicheeRV Nano slot has no usable write-protect switch (the vendor
 * driver sets SDHCI_QUIRK_INVERTED_WRITE_PROTECT), so never report the
 * card as write protected.  Returns non-zero if write protected.
 */
static int
cv181x_sdhc_write_protect(struct sdhc_softc *sdhc)
{

	return 0;
}

static int
cv181x_sdhc_match(device_t parent, cfdata_t cf, void *aux)
{
	struct fdt_attach_args * const faa = aux;

	return of_compatible_match(faa->faa_phandle, compat_data);
}

/* High speed is off unless the boot arguments contain cv181x.sdhs=1 */
static bool
cv181x_sdhc_want_hs(void)
{
	const char *args = fdt_get_bootargs();
	unsigned long v;

	return args != NULL &&
	    optstr_get_number(args, "cv181x.sdhs", &v) && v == 1;
}

static void
cv181x_sdhc_attach(device_t parent, device_t self, void *aux)
{
	struct cv181x_sdhc_softc * const sc = device_private(self);
	struct fdt_attach_args * const faa = aux;
	const int phandle = faa->faa_phandle;
	char intrstr[128];
	bus_addr_t addr;
	bus_size_t size;
	uint32_t src_hz, caps;
	void *ih;
	int error;

	if (fdtbus_get_reg(phandle, 0, &addr, &size) != 0) {
		aprint_error(": couldn't get registers\n");
		return;
	}

	if (!fdtbus_intr_str(phandle, 0, intrstr, sizeof(intrstr))) {
		aprint_error(": couldn't decode interrupt\n");
		return;
	}

	/*
	 * There is no "clocks" property: the Linux driver takes the base
	 * clock from the vendor "src-frequency" property, and the SDHCI
	 * capability base-clock field is wrong on this IP
	 * (SDHCI_QUIRK_CAP_CLOCK_BASE_BROKEN).
	 */
	if (of_getprop_uint32(phandle, "src-frequency", &src_hz) != 0 ||
	    src_hz == 0)
		src_hz = CV181X_DEFAULT_SRC_HZ;

	sc->sc_bst = faa->faa_bst;

	if (bus_space_map(sc->sc_bst, addr, size, 0, &sc->sc_bsh) != 0) {
		aprint_error(": couldn't map registers\n");
		return;
	}
	sc->sc_bsz = size;

	sc->sc_base.sc_dev = self;
	sc->sc_base.sc_host = sc->sc_host;
#if CV181X_SDHC_DMA
	sc->sc_dmat = *faa->faa_dmat;
	cv181x_parent_dmamap_create = faa->faa_dmat->_dmamap_create;
	sc->sc_dmat._dmamap_create = cv181x_dmamap_create;
	sc->sc_dmat._tag_needs_free = 0;
	sc->sc_base.sc_dmat = &sc->sc_dmat;
#else
	sc->sc_base.sc_dmat = faa->faa_dmat;
#endif

	/*
	 * Use the capabilities as read, except that we advertise no UHS
	 * modes (no 1.8 V on this board, and tuning is not implemented).
	 */
	caps = CV_RD4(sc, SDHC_CAPABILITIES);
	if (!cv181x_sdhc_want_hs())
		caps &= ~SDHC_HIGH_SPEED_SUPP;
	sc->sc_base.sc_caps = caps;
	sc->sc_base.sc_caps2 = 0;

	sc->sc_base.sc_flags =
#if CV181X_SDHC_DMA
	    SDHC_FLAG_USE_DMA |
#endif
	    SDHC_FLAG_HOSTCAPS |
	    SDHC_FLAG_NO_CLKBASE |
	    SDHC_FLAG_NON_REMOVABLE |
	    SDHC_FLAG_NO_1_8_V |
	    SDHC_FLAG_NO_PWR0;	/* don't power-cycle the bus on a
	     * voltage re-check; that hangs the
	     * command path on this IP */

	sc->sc_base.sc_clkbase = src_hz / 1000;		/* kHz */

	sc->sc_base.sc_vendor_bus_clock = cv181x_sdhc_bus_clock;
	sc->sc_base.sc_vendor_write_protect = cv181x_sdhc_write_protect;

	aprint_naive("\n");
	aprint_normal(": Sophgo CV181x SD host controller\n");
	aprint_verbose_dev(self,
	    "vendor regs: mshc_ctrl %#x tx_rx_dly %#x phy_config %#x\n",
	    CV_RD4(sc, CV181X_MSHC_CTRL), CV_RD4(sc, CV181X_PHY_TX_RX_DLY),
	    CV_RD4(sc, CV181X_PHY_CONFIG));

	ih = fdtbus_intr_establish_xname(phandle, 0, IPL_SDMMC, 0,
	    sdhc_intr, &sc->sc_base, device_xname(self));
	if (ih == NULL) {
		aprint_error_dev(self, "couldn't establish interrupt on %s\n",
		    intrstr);
		return;
	}
	aprint_normal_dev(self, "interrupting on %s\n", intrstr);

	/* sdhc_host_found() resets the controller; the bus_clock hook
	 * re-applies the PHY setup before the SD clock is started. */
	cv181x_sdhc_hwinit(sc, sc->sc_bst, self);
	cv181x_sdhc_phy_dshs(sc);

	error = sdhc_host_found(&sc->sc_base, sc->sc_bst, sc->sc_bsh,
	    sc->sc_bsz);
	if (error != 0) {
		aprint_error_dev(self, "couldn't initialize host, error = %d\n",
		    error);
		return;
	}
}

CFATTACH_DECL_NEW(cv181x_sdhc_fdt, sizeof(struct cv181x_sdhc_softc),
    cv181x_sdhc_match, cv181x_sdhc_attach, NULL, NULL);
