/* $NetBSD$ */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/device.h>
#include <sys/systm.h>

#include <dev/fdt/fdtvar.h>

#define	RTC_CTRL0_UNLOCKKEY	0x004
#define	RTC_CTRL0		0x008
#define	RTC_UNLOCK_KEY		0xAB18
#define	RTC_CTRL0_BASE_VAL	0xFFFF0800

/* second block at +0x1000 */
#define	RTC_BASE		0x1000
#define	RTC_SEL_32K		(RTC_BASE + 0x03C)
#define	RTC_EN_SHDN_REQ		(RTC_BASE + 0x0C0)
#define	RTC_EN_WARM_RST_REQ	(RTC_BASE + 0x0CC)
#define	RSM_STATE		(RTC_BASE + 0x0D4)
#define	 ST_ON			3

struct cvirestart_softc {
	device_t		sc_dev;
	bus_space_tag_t		sc_bst;
	bus_space_handle_t	sc_bsh;
};

static const struct device_compatible_entry compat_data[] = {
	{ .compat = "cvitek,restart" },
	DEVICE_COMPAT_EOL
};

#define	RD4(sc, o)	bus_space_read_4((sc)->sc_bst, (sc)->sc_bsh, (o))
#define	WR4(sc, o, v)	bus_space_write_4((sc)->sc_bst, (sc)->sc_bsh, (o), (v))

/* Bounded poll: never hang forever in the reboot path. */
static bool
cvirestart_wait(struct cvirestart_softc *sc, bus_size_t off, uint32_t val)
{
	for (int i = 0; i < 100000; i++) {
		if (RD4(sc, off) == val)
			return true;
		delay(10);
	}
	return false;
}

static void
cvirestart_request(device_t dev, bus_size_t reqreg, uint32_t ctrlbit,
    bool wait_on)
{
	struct cvirestart_softc * const sc = device_private(dev);

	WR4(sc, RTC_SEL_32K, 1);
	WR4(sc, RTC_CTRL0_UNLOCKKEY, RTC_UNLOCK_KEY);
	WR4(sc, reqreg, 1);
	(void)cvirestart_wait(sc, reqreg, 1);
	if (wait_on)
		(void)cvirestart_wait(sc, RSM_STATE, ST_ON);
	WR4(sc, RTC_CTRL0, RTC_CTRL0_BASE_VAL | ctrlbit);

	delay(1000000);		/* should not get here */
}

static void
cvirestart_reset(device_t dev)
{
	cvirestart_request(dev, RTC_EN_WARM_RST_REQ, __BIT(4), true);
}

static void
cvirestart_poweroff(device_t dev)
{
	cvirestart_request(dev, RTC_EN_SHDN_REQ, __BIT(0), false);
}

static const struct fdtbus_power_controller_func cvirestart_funcs = {
	.reset = cvirestart_reset,
	.poweroff = cvirestart_poweroff,
};

static int
cvirestart_match(device_t parent, cfdata_t cf, void *aux)
{
	struct fdt_attach_args * const faa = aux;

	return of_compatible_match(faa->faa_phandle, compat_data);
}

static void
cvirestart_attach(device_t parent, device_t self, void *aux)
{
	struct cvirestart_softc * const sc = device_private(self);
	struct fdt_attach_args * const faa = aux;
	const int phandle = faa->faa_phandle;
	bus_addr_t addr;
	bus_size_t size;

	sc->sc_dev = self;
	sc->sc_bst = faa->faa_bst;

	if (fdtbus_get_reg(phandle, 0, &addr, &size) != 0) {
		aprint_error(": couldn't get registers\n");
		return;
	}
	if (bus_space_map(sc->sc_bst, addr, size, 0, &sc->sc_bsh) != 0) {
		aprint_error(": couldn't map registers\n");
		return;
	}

	aprint_naive("\n");
	aprint_normal(": CV18xx restart controller\n");

	fdtbus_register_power_controller(self, phandle, &cvirestart_funcs);
}

CFATTACH_DECL_NEW(cvirestart, sizeof(struct cvirestart_softc),
    cvirestart_match, cvirestart_attach, NULL, NULL);
