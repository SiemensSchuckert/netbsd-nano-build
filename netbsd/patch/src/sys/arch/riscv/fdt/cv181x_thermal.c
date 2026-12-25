/* $NetBSD$ */

/*
 * CVITEK CV181x / SOPHGO SG2002 on-chip temperature sensor.
 *
 * Register usage follows the vendor Linux 5.10 cv181x_thermal.c.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/device.h>
#include <sys/systm.h>

#include <dev/clk/clk.h>
#include <dev/sysmon/sysmonvar.h>

#include <dev/fdt/fdtvar.h>

#define	TEMPSEN_CTRL		0x04
#define	 CTRL_EN		__BIT(0)
#define	 CTRL_SEL		__BITS(7,4)
#define	TEMPSEN_SET		0x0c
#define	 SET_CHOPSEL		__BITS(5,4)
#define	 SET_ACCSEL		__BITS(7,6)
#define	 SET_CYC_CLKDIV		__BITS(15,8)
#define	TEMPSEN_INTR_CLR	0x14
#define	TEMPSEN_INTR_RAW	0x1c
#define	TEMPSEN_CH0_RESULT	0x20
#define	 RESULT_VALUE		__BITS(12,0)
#define	 RESULT_CLR_MAX		__BIT(31)
#define	TEMPSEN_DDR_CTRL	0x30
#define	 DDR_OUT_EN		__BIT(0)
#define	TEMPSEN_DDR_TH		0x34
#define	 DDR_HI_TH		__BITS(12,0)
#define	 DDR_LO_TH		__BITS(28,16)
#define	TEMPSEN_AUTO_CYCLE	0x64
#define	 AUTO_CYCLE		__BITS(23,0)

struct cvtemp_softc {
	device_t		sc_dev;
	bus_space_tag_t		sc_bst;
	bus_space_handle_t	sc_bsh;
	struct sysmon_envsys	*sc_sme;
	envsys_data_t		sc_sensor;
};

#define	RD4(sc, reg)		\
	bus_space_read_4((sc)->sc_bst, (sc)->sc_bsh, (reg))
#define	WR4(sc, reg, val)	\
	bus_space_write_4((sc)->sc_bst, (sc)->sc_bsh, (reg), (val))

static const struct device_compatible_entry compat_data[] = {
	{ .compat = "cvitek,cv181x-thermal" },
	DEVICE_COMPAT_EOL
};

static void
cvtemp_clrset(struct cvtemp_softc *sc, bus_size_t reg, uint32_t clr,
    uint32_t set)
{
	WR4(sc, reg, (RD4(sc, reg) & ~clr) | set);
}

static void
cvtemp_init(struct cvtemp_softc *sc)
{
	/* Clear pending interrupt status and the recorded maximum. */
	WR4(sc, TEMPSEN_INTR_CLR, RD4(sc, TEMPSEN_INTR_RAW));
	cvtemp_clrset(sc, TEMPSEN_CH0_RESULT, 0, RESULT_CLR_MAX);

	/* Chop period 1024T, accumulation 2048T, 25MHz / 50 = 0.5MHz. */
	cvtemp_clrset(sc, TEMPSEN_SET,
	    SET_CHOPSEL | SET_ACCSEL | SET_CYC_CLKDIV,
	    __SHIFTIN(3, SET_CHOPSEL) | __SHIFTIN(2, SET_ACCSEL) |
	    __SHIFTIN(0x31, SET_CYC_CLKDIV));
	cvtemp_clrset(sc, TEMPSEN_AUTO_CYCLE, AUTO_CYCLE,
	    __SHIFTIN(0x100000, AUTO_CYCLE));

	/* DDR refresh rate control: high 85C, low 75C. */
	cvtemp_clrset(sc, TEMPSEN_DDR_TH, DDR_HI_TH | DDR_LO_TH,
	    __SHIFTIN(0x400, DDR_HI_TH) | __SHIFTIN(0x3e4, DDR_LO_TH));
	cvtemp_clrset(sc, TEMPSEN_DDR_CTRL, 0, DDR_OUT_EN);

	/* Enable channel 0 in automatic mode. */
	cvtemp_clrset(sc, TEMPSEN_CTRL, CTRL_SEL,
	    __SHIFTIN(1, CTRL_SEL) | CTRL_EN);
}

static void
cvtemp_refresh(struct sysmon_envsys *sme, envsys_data_t *edata)
{
	struct cvtemp_softc * const sc = sme->sme_cookie;
	const uint32_t raw =
	    __SHIFTOUT(RD4(sc, TEMPSEN_CH0_RESULT), RESULT_VALUE);

	if (raw == 0) {
		/* No conversion has completed yet. */
		edata->state = ENVSYS_SINVALID;
		return;
	}

	/* Same formula as Linux, in millidegrees Celsius. */
	const int64_t mc = (int64_t)raw * 716000 / 2048 - 273000;

	/* envsys wants microkelvin. */
	edata->value_cur = mc * 1000 + 273150000;
	edata->state = ENVSYS_SVALID;
}

static int
cvtemp_match(device_t parent, cfdata_t cf, void *aux)
{
	struct fdt_attach_args * const faa = aux;

	return of_compatible_match(faa->faa_phandle, compat_data);
}

static void
cvtemp_attach(device_t parent, device_t self, void *aux)
{
	struct cvtemp_softc * const sc = device_private(self);
	struct fdt_attach_args * const faa = aux;
	const int phandle = faa->faa_phandle;
	struct clk *clk;
	bus_addr_t addr;
	bus_size_t size;

	sc->sc_dev = self;
	sc->sc_bst = faa->faa_bst;

	if (fdtbus_get_reg(phandle, 0, &addr, &size) != 0) {
		aprint_error(": couldn't get registers\n");
		return;
	}
	clk = fdtbus_clock_get(phandle, "clk_tempsen");
	if (clk == NULL || clk_enable(clk) != 0) {
		aprint_error(": couldn't enable clock\n");
		return;
	}
	if (bus_space_map(sc->sc_bst, addr, size, 0, &sc->sc_bsh) != 0) {
		aprint_error(": couldn't map registers\n");
		return;
	}

	aprint_naive("\n");
	aprint_normal(": CV181x temperature sensor\n");

	cvtemp_init(sc);

	sc->sc_sme = sysmon_envsys_create();
	sc->sc_sme->sme_name = device_xname(self);
	sc->sc_sme->sme_cookie = sc;
	sc->sc_sme->sme_refresh = cvtemp_refresh;

	sc->sc_sensor.units = ENVSYS_STEMP;
	sc->sc_sensor.state = ENVSYS_SINVALID;
	strlcpy(sc->sc_sensor.desc, "SoC temperature",
	    sizeof(sc->sc_sensor.desc));

	if (sysmon_envsys_sensor_attach(sc->sc_sme, &sc->sc_sensor) != 0 ||
	    sysmon_envsys_register(sc->sc_sme) != 0) {
		aprint_error_dev(self, "couldn't register with sysmon\n");
		sysmon_envsys_destroy(sc->sc_sme);
		sc->sc_sme = NULL;
	}
}

CFATTACH_DECL_NEW(cv181x_thermal, sizeof(struct cvtemp_softc),
    cvtemp_match, cvtemp_attach, NULL, NULL);
