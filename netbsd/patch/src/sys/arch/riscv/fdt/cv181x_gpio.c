/* $NetBSD$ */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/device.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/kmem.h>
#include <sys/mutex.h>
#include <sys/gpio.h>

#include <dev/fdt/fdtvar.h>

#define	DWAPB_SWPORT_DR(p)	(0x00 + (p) * 0x0c)
#define	DWAPB_SWPORT_DDR(p)	(0x04 + (p) * 0x0c)
#define	DWAPB_EXT_PORT(p)	(0x50 + (p) * 0x04)

#define	DWAPB_MAX_PORTS		4
#define	DWAPB_MAX_PINS		32

struct dwapb_port {
	int		p_phandle;
	u_int		p_idx;
	u_int		p_npins;
};

struct dwapb_gpio_softc {
	device_t		sc_dev;
	bus_space_tag_t		sc_bst;
	bus_space_handle_t	sc_bsh;
	kmutex_t		sc_lock;	/* DR/DDR read-modify-write */
	struct dwapb_port	sc_port[DWAPB_MAX_PORTS];
	u_int			sc_nports;
};

struct dwapb_gpio_pin {
	struct dwapb_gpio_softc	*pin_sc;
	u_int			pin_port;	/* register bank index */
	u_int			pin_no;
	bool			pin_actlo;
};

#define	RD4(sc, r)	bus_space_read_4((sc)->sc_bst, (sc)->sc_bsh, (r))
#define	WR4(sc, r, v)	bus_space_write_4((sc)->sc_bst, (sc)->sc_bsh, (r), (v))

static int	dwapb_gpio_match(device_t, cfdata_t, void *);
static void	dwapb_gpio_attach(device_t, device_t, void *);

static void *	dwapb_gpio_acquire(device_t, const void *, size_t, int);
static void	dwapb_gpio_release(device_t, void *);
static int	dwapb_gpio_read(device_t, void *, bool);
static void	dwapb_gpio_write(device_t, void *, int, bool);

static struct fdtbus_gpio_controller_func dwapb_gpio_funcs = {
	.acquire = dwapb_gpio_acquire,
	.release = dwapb_gpio_release,
	.read = dwapb_gpio_read,
	.write = dwapb_gpio_write,
};

CFATTACH_DECL_NEW(dwapbgpio_fdt, sizeof(struct dwapb_gpio_softc),
    dwapb_gpio_match, dwapb_gpio_attach, NULL, NULL);

static const struct device_compatible_entry compat_data[] = {
	{ .compat = "snps,dw-apb-gpio" },
	DEVICE_COMPAT_EOL
};

static int
dwapb_gpio_match(device_t parent, cfdata_t cf, void *aux)
{
	struct fdt_attach_args * const faa = aux;

	return of_compatible_match(faa->faa_phandle, compat_data);
}

static void
dwapb_gpio_attach(device_t parent, device_t self, void *aux)
{
	struct dwapb_gpio_softc * const sc = device_private(self);
	struct fdt_attach_args * const faa = aux;
	const int phandle = faa->faa_phandle;
	bus_addr_t addr;
	bus_size_t size;
	u_int idx, npins;
	int child, error;

	if (fdtbus_get_reg(phandle, 0, &addr, &size) != 0) {
	aprint_error(": couldn't get registers\n");
	return;
	}

	sc->sc_dev = self;
	sc->sc_bst = faa->faa_bst;
	error = bus_space_map(sc->sc_bst, addr, size, 0, &sc->sc_bsh);
	if (error) {
	aprint_error(": couldn't map %#" PRIx64 ": %d\n",
	    (uint64_t)addr, error);
	return;
	}
	mutex_init(&sc->sc_lock, MUTEX_DEFAULT, IPL_VM);

	/* One child node per port; <&porta ...> references the child. */
	for (child = OF_child(phandle); child; child = OF_peer(child)) {
	if (OF_getproplen(child, "gpio-controller") < 0)
		continue;
	if (sc->sc_nports >= DWAPB_MAX_PORTS)
		break;
	if (of_getprop_uint32(child, "reg", &idx) != 0 ||
	    idx >= DWAPB_MAX_PORTS)
		continue;
	if (of_getprop_uint32(child, "ngpios", &npins) != 0 ||
	    npins > DWAPB_MAX_PINS)
		npins = DWAPB_MAX_PINS;

	sc->sc_port[sc->sc_nports].p_phandle = child;
	sc->sc_port[sc->sc_nports].p_idx = idx;
	sc->sc_port[sc->sc_nports].p_npins = npins;
	sc->sc_nports++;

	fdtbus_register_gpio_controller(self, child,
	    &dwapb_gpio_funcs);
	}

	aprint_naive("\n");
	aprint_normal(": DesignWare APB GPIO (%u port%s)\n",
	    sc->sc_nports, sc->sc_nports == 1 ? "" : "s");
}

static void *
dwapb_gpio_acquire(device_t dev, const void *data, size_t len, int flags)
{
	struct dwapb_gpio_softc * const sc = device_private(dev);
	struct dwapb_gpio_pin *pin;
	const u_int *gpio = data;
	u_int i, no;
	uint32_t ddr;

	if (len != 12)
	return NULL;

	const int phandle = fdtbus_get_phandle_from_native(be32toh(gpio[0]));
	no = be32toh(gpio[1]);
	const bool actlo = be32toh(gpio[2]) & 1;	/* GPIO_ACTIVE_LOW */

	for (i = 0; i < sc->sc_nports; i++)
	if (sc->sc_port[i].p_phandle == phandle)
		break;
	if (i == sc->sc_nports || no >= sc->sc_port[i].p_npins)
	return NULL;

	pin = kmem_zalloc(sizeof(*pin), KM_SLEEP);
	pin->pin_sc = sc;
	pin->pin_port = sc->sc_port[i].p_idx;
	pin->pin_no = no;
	pin->pin_actlo = actlo;

	mutex_enter(&sc->sc_lock);
	ddr = RD4(sc, DWAPB_SWPORT_DDR(pin->pin_port));
	if (flags & GPIO_PIN_OUTPUT)
	ddr |= __BIT(no);
	else if (flags & GPIO_PIN_INPUT)
	ddr &= ~__BIT(no);
	WR4(sc, DWAPB_SWPORT_DDR(pin->pin_port), ddr);
	mutex_exit(&sc->sc_lock);

	return pin;
}

static void
dwapb_gpio_release(device_t dev, void *priv)
{
	struct dwapb_gpio_pin * const pin = priv;
	struct dwapb_gpio_softc * const sc = pin->pin_sc;
	uint32_t ddr;

	mutex_enter(&sc->sc_lock);
	ddr = RD4(sc, DWAPB_SWPORT_DDR(pin->pin_port));
	WR4(sc, DWAPB_SWPORT_DDR(pin->pin_port), ddr & ~__BIT(pin->pin_no));
	mutex_exit(&sc->sc_lock);

	kmem_free(pin, sizeof(*pin));
}

static int
dwapb_gpio_read(device_t dev, void *priv, bool raw)
{
	struct dwapb_gpio_pin * const pin = priv;
	struct dwapb_gpio_softc * const sc = pin->pin_sc;
	int val;

	val = (RD4(sc, DWAPB_EXT_PORT(pin->pin_port)) >> pin->pin_no) & 1;
	if (!raw && pin->pin_actlo)
	val = !val;

	return val;
}

static void
dwapb_gpio_write(device_t dev, void *priv, int val, bool raw)
{
	struct dwapb_gpio_pin * const pin = priv;
	struct dwapb_gpio_softc * const sc = pin->pin_sc;
	uint32_t dr;

	if (!raw && pin->pin_actlo)
	val = !val;

	mutex_enter(&sc->sc_lock);
	dr = RD4(sc, DWAPB_SWPORT_DR(pin->pin_port));
	if (val)
	dr |= __BIT(pin->pin_no);
	else
	dr &= ~__BIT(pin->pin_no);
	WR4(sc, DWAPB_SWPORT_DR(pin->pin_port), dr);
	mutex_exit(&sc->sc_lock);
}
