/* $NetBSD$ */

/*
 * FDT glue for the Ethernet MAC in the Sophgo/Cvitek CV181x / SG2002
 * ("cvitek,ethernet", reg = <0x4070000 0x10000>).
 *
 * The Linux log on this board reports "dwmac1000" (bm-dwmac) and the core
 * version register at +0x20 reads 0x1037, i.e. a classic Synopsys GMAC, so
 * the generic dwc_gmac(4) core driver is used.  This file only does the SoC
 * specific part, modelled on arch/arm/amlogic/meson_dwmac.c.
 *
 * Assumptions:
 *   - internal RMII PHY is out of reset and powered
 *   - clk_500m_eth0 / clk_axi4_eth0 gates (CLK_EN_0 bits 25/26) are on
 *   - no SoC-side RMII mux/syscon programming is needed
 *
 * Link handling:
 *   dwc_gmac(4) only enables the MAC transmitter/receiver from its MII
 *   statchg callback, and it has no periodic mii_tick().  It relies on the
 *   MAC link-change interrupt, which is not expected to fire in plain RMII
 *   mode.  So this glue runs a 1 Hz mii_tick() callout to make sure link
 *   changes are noticed and statchg is called.
 *
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/callout.h>
#include <sys/device.h>
#include <sys/intr.h>
#include <sys/mutex.h>
#include <sys/systm.h>
#include <sys/rndsource.h>

#include <net/if.h>
#include <net/if_ether.h>
#include <net/if_media.h>

#include <dev/mii/miivar.h>

#include <dev/ic/dwc_gmac_reg.h>
#include <dev/ic/dwc_gmac_var.h>

#include <dev/fdt/fdtvar.h>

/* The internal PHY answers at MDIO address 0 ("stmmac-0:00" in Linux). */
#define	CV181X_DWMAC_PHY_ADDR	0

/*
 * sc_core MUST stay the first member: dwc_gmac.c calls device_private()
 * on this device (e.g. in the MII read/write callbacks) and expects a
 * struct dwc_gmac_softc at the start of the private area.
 */
struct cv181x_dwmac_softc {
	struct dwc_gmac_softc	sc_core;
	callout_t		sc_tick;
};

static const struct device_compatible_entry compat_data[] = {
	{ .compat = "cvitek,ethernet" },
	DEVICE_COMPAT_EOL
};

static int
cv181x_dwmac_intr(void *arg)
{
	struct dwc_gmac_softc * const sc = arg;

	return dwc_gmac_intr(sc);
}

/*
 * 1 Hz link poll.  Takes sc_intr_lock like dwc_gmac_intr() does around
 * mii_pollstat(), since statchg does a read-modify-write of MAC_CONF.
 * mii_tick() is a no-op while the interface is down.
 */
static void
cv181x_dwmac_tick(void *arg)
{
	struct cv181x_dwmac_softc * const csc = arg;
	struct dwc_gmac_softc * const sc = &csc->sc_core;

	mutex_enter(sc->sc_intr_lock);
	if (!sc->sc_stopping)
		mii_tick(&sc->sc_mii);
	mutex_exit(sc->sc_intr_lock);

	callout_schedule(&csc->sc_tick, hz);
}

static int
cv181x_dwmac_match(device_t parent, cfdata_t cf, void *aux)
{
	struct fdt_attach_args * const faa = aux;

	return of_compatible_match(faa->faa_phandle, compat_data);
}

static void
cv181x_dwmac_attach(device_t parent, device_t self, void *aux)
{
	struct cv181x_dwmac_softc * const csc = device_private(self);
	struct dwc_gmac_softc * const sc = &csc->sc_core;
	struct fdt_attach_args * const faa = aux;
	const int phandle = faa->faa_phandle;
	struct clk *clk_csr, *clk_ptp;
	const char *phy_mode;
	char intrstr[128];
	bus_addr_t addr;
	bus_size_t size;
	u_int miiclk_rate;
	int miiclk, phandle_phy, phy = CV181X_DWMAC_PHY_ADDR;

	if (fdtbus_get_reg(phandle, 0, &addr, &size) != 0) {
		aprint_error(": couldn't get registers\n");
		return;
	}

	sc->sc_dev = self;
	sc->sc_bst = faa->faa_bst;
	if (bus_space_map(sc->sc_bst, addr, size, 0, &sc->sc_bsh) != 0) {
		aprint_error(": couldn't map registers\n");
		return;
	}
	sc->sc_dmat = faa->faa_dmat;

	if (!fdtbus_intr_str(phandle, 0, intrstr, sizeof(intrstr))) {
		aprint_error(": failed to decode interrupt\n");
		return;
	}

	/* clock-names = "stmmaceth", "ptp_ref"; both are fixed-clock nodes */
	clk_csr = fdtbus_clock_get(phandle, "stmmaceth");
	if (clk_csr == NULL)
		clk_csr = fdtbus_clock_get_index(phandle, 0);
	clk_ptp = fdtbus_clock_get(phandle, "ptp_ref");
	if (clk_csr == NULL) {
		aprint_error(": couldn't get CSR clock\n");
		return;
	}

	/* RMII is the only mode seen on this board; just report others. */
	phy_mode = fdtbus_get_string(phandle, "phy-mode");
	if (phy_mode != NULL && strcmp(phy_mode, "rmii") != 0)
		aprint_error_dev(self, "phy-mode '%s' untested\n", phy_mode);

	/* Optional explicit PHY address, as meson_dwmac does. */
	phandle_phy = fdtbus_get_phandle(phandle, "phy-handle");
	if (phandle_phy > 0)
		of_getprop_uint32(phandle_phy, "reg", &phy);

	/*
	 * Fixed clocks may not implement enable(); the clocks are already
	 * running, so a failure here is reported but not fatal.
	 */
	if (clk_enable(clk_csr) != 0)
		aprint_verbose_dev(self, "CSR clock enable failed\n");
	if (clk_ptp != NULL && clk_enable(clk_ptp) != 0)
		aprint_verbose_dev(self, "PTP clock enable failed\n");

	aprint_naive("\n");
	aprint_normal(": Ethernet Controller\n");

	if (fdtbus_intr_establish_xname(phandle, 0, IPL_NET,
	    FDT_INTR_MPSAFE, cv181x_dwmac_intr, sc,
	    device_xname(sc->sc_dev)) == NULL) {
		aprint_error_dev(self,
		    "failed to establish interrupt on %s\n", intrstr);
		return;
	}
	aprint_normal_dev(self, "interrupting on %s\n", intrstr);

	/* MDC divider from the CSR clock (same ladder as meson_dwmac). */
	miiclk_rate = clk_get_rate(clk_csr);
	aprint_normal_dev(self, "CSR clock %u Hz, PHY %d\n", miiclk_rate, phy);
	if (miiclk_rate > 250 * 1000 * 1000)
		miiclk = GMAC_MII_CLK_250_300M_DIV124;
	else if (miiclk_rate > 150 * 1000 * 1000)
		miiclk = GMAC_MII_CLK_150_250M_DIV102;
	else if (miiclk_rate > 100 * 1000 * 1000)
		miiclk = GMAC_MII_CLK_100_150M_DIV62;
	else if (miiclk_rate > 60 * 1000 * 1000)
		miiclk = GMAC_MII_CLK_60_100M_DIV42;
	else if (miiclk_rate > 35 * 1000 * 1000)
		miiclk = GMAC_MII_CLK_35_60M_DIV26;
	else
		miiclk = GMAC_MII_CLK_25_35M_DIV16;

	uint8_t mac[ETHER_ADDR_LEN];
	if (OF_getprop(phandle, "local-mac-address", mac, sizeof(mac)) == sizeof(mac))
	prop_dictionary_set_data(device_properties(self), "mac-address",
	    mac, sizeof(mac));

	if (dwc_gmac_attach(sc, phy, miiclk) != 0) {
		aprint_error_dev(self, "dwc_gmac_attach failed\n");
		return;
	}

	/* Poll link once a second; see the "Link handling" note at the top. */
	callout_init(&csc->sc_tick, CALLOUT_MPSAFE);
	callout_setfunc(&csc->sc_tick, cv181x_dwmac_tick, csc);
	callout_schedule(&csc->sc_tick, hz);
}

CFATTACH_DECL_NEW(cv181x_dwmac, sizeof(struct cv181x_dwmac_softc),
    cv181x_dwmac_match, cv181x_dwmac_attach, NULL, NULL);
