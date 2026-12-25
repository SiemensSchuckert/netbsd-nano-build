/* $NetBSD$ */

/*
 * Clock provider for the Sophgo/Cvitek CV181x / SG200x (SG2002) clock
 * generator ("cvitek,cv181x-clk", reg = <0x3002000 0x1000>).
 *
 * Register offsets, gate bits, divider fields and parent tables below are
 * transcribed from the vendor Linux driver drivers/clk/cvitek/clk-cv181x.c
 * (sophgo/linux_5.10, sg200x-dev). Clock IDs match the vendor
 * dt-bindings/clock/cv181x-clock.h used by the vendor device tree.
 *
 * Scope: osc-derived tree needed by the UARTs (cam0_200, uart0-4,
 * apb_uart0-4, axi4) plus the G6 PLLs (mpll/tpll/fpll).
 * Add table entries as drivers need them.
 *
 * API usage follows
 * fixedfactorclock.c, dw_apb_uart.c and dev/clk/clk_backend.h.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/device.h>
#include <sys/endian.h>
#include <sys/kmem.h>
#include <sys/mutex.h>
#include <sys/bus.h>

#include <dev/clk/clk_backend.h>

#include <dev/fdt/fdtvar.h>

/* clkgen registers (offsets from 0x3002000) */
#define	REG_CLK_EN_0		0x000
#define	REG_CLK_EN_1		0x004
#define	REG_CLK_EN_2		0x008
#define	REG_CLK_BYP_0		0x030
#define	REG_DIV_CLK_CAM0_200	0x0a8
#define	REG_DIV_CLK_AXI4	0x0b8

/* G6 PLL control/status registers */
#define	REG_MPLL_CSR		0x908
#define	REG_TPLL_CSR		0x90c
#define	REG_FPLL_CSR		0x910

/* divider register: bit 3 = "use programmed divider, not initval" */
#define	DIV_EN_FACTOR		__BIT(3)
#define	DIV_SRC_SEL_MASK	0x3		/* 2-bit parent select */

/* PLL csr fields (vendor cv181x_pll_rate_calc) */
#define	PLL_PRE_DIV_SEL		__BITS(6,0)
#define	PLL_POST_DIV_SEL	__BITS(14,8)
#define	PLL_DIV_SEL		__BITS(23,17)

/* Clock IDs from vendor cv181x-clock.h */
#define	CV181X_CLK_MPLL		0
#define	CV181X_CLK_TPLL		1
#define	CV181X_CLK_FPLL		2
#define	CV181X_CLK_DISPPLL	5
#define	CV181X_CLK_CAM0_200	56
#define	CV181X_CLK_UART0	57
#define	CV181X_CLK_APB_UART0	58
#define	CV181X_CLK_UART1	59
#define	CV181X_CLK_APB_UART1	60
#define	CV181X_CLK_UART2	61
#define	CV181X_CLK_APB_UART2	62
#define	CV181X_CLK_UART3	63
#define	CV181X_CLK_APB_UART3	64
#define	CV181X_CLK_UART4	65
#define	CV181X_CLK_APB_UART4	66
#define	CV181X_CLK_AXI4		76

#define	CVC_OSC			0xffff	/* pseudo-ID: DT parent clock 0 */
#define	CVC_MAXPARENTS		4
#define	CVC_FALLBACK_OSC_HZ	25000000

#define	CVC_F_CRITICAL		__BIT(0)	/* never gate off */
#define	CVC_F_PLL_G6		__BIT(1)	/* rate from pll_reg */
#define	CVC_F_NORATE		__BIT(2)	/* rate 0 */

#define	REG_CLK_EN_3		0x00c
#define	REG_DIV_CLK_AXI6	0x0bc
#define	REG_DIV_CLK_I2C		0x104
#define	CV181X_CLK_I2C		114
#define	CV181X_CLK_AXI6		77
#define	CV181X_CLK_TEMPSEN	20

#define	REG_DIV_CLK_1M		0x0fc

#define	CV181X_CLK_AXI4_USB	71
#define	CV181X_CLK_APB_USB	72
#define	CV181X_CLK_125M_USB	73
#define	CV181X_CLK_33K_USB	74
#define	CV181X_CLK_12M_USB	75
#define	CV181X_CLK_1M		112

#define	CV181X_CLK_EFUSE	22
#define	CV181X_CLK_APB_EFUSE	23

struct cv181x_clkdef {
	u_int		id;
	const char	*name;
	u_int		flags;
	u_int		nparents;
	uint16_t	parents[CVC_MAXPARENTS];

	uint16_t	gate_reg;
	int8_t		gate_bit;	/* -1: no gate */

	uint16_t	div_reg;
	int8_t		div_shift;	/* -1: no divider */
	int8_t		div_width;
	int16_t		div_init;	/* vendor "initval" */

	uint16_t	byp_reg;
	int8_t		byp_bit;	/* -1: no bypass-to-osc bit */

	uint16_t	src_reg;
	int8_t		src_shift;	/* -1: no parent-select field */

	uint16_t	pll_reg;
};

#define	NOGATE		.gate_bit = -1
#define	NODIV		.div_shift = -1
#define	NOBYP		.byp_bit = -1
#define	NOSRC		.src_shift = -1

/* gate-only clock with a single parent */
#define	GATE1(_id, _name, _parent, _reg, _bit, _fl)			\
	{ .id = (_id), .name = (_name), .flags = (_fl),			\
	  .nparents = 1, .parents = { (_parent) },			\
	  .gate_reg = (_reg), .gate_bit = (_bit),			\
	  NODIV, NOBYP, NOSRC }

static const struct cv181x_clkdef cv181x_clkdefs[] = {
	/* G6 PLLs: osc * DIV_SEL / (PRE_DIV_SEL * POST_DIV_SEL) */
	{ .id = CV181X_CLK_MPLL, .name = "clk_mpll",
	  .flags = CVC_F_PLL_G6, .pll_reg = REG_MPLL_CSR,
	  .nparents = 1, .parents = { CVC_OSC },
	  NOGATE, NODIV, NOBYP, NOSRC },
	{ .id = CV181X_CLK_TPLL, .name = "clk_tpll",
	  .flags = CVC_F_PLL_G6, .pll_reg = REG_TPLL_CSR,
	  .nparents = 1, .parents = { CVC_OSC },
	  NOGATE, NODIV, NOBYP, NOSRC },
	{ .id = CV181X_CLK_FPLL, .name = "clk_fpll",
	  .flags = CVC_F_PLL_G6, .pll_reg = REG_FPLL_CSR,
	  .nparents = 1, .parents = { CVC_OSC },
	  NOGATE, NODIV, NOBYP, NOSRC },

	/* G2 (fractional) PLL: placeholder so it can be named as a parent */
	{ .id = CV181X_CLK_DISPPLL, .name = "clk_disppll",
	  .flags = CVC_F_NORATE,
	  .nparents = 1, .parents = { CVC_OSC },
	  NOGATE, NODIV, NOBYP, NOSRC },

	/*
	 * clk_cam0_200: parents {osc, osc, disppll}.
	 * bypass reg present, no CLK_SEL: parent index = bypassed ? 0 : src + 1.
	 * Divider reg 0x0a8 [19:16], initval 1; src select [9:8].
	 */
	{ .id = CV181X_CLK_CAM0_200, .name = "clk_cam0_200",
	  .flags = CVC_F_CRITICAL,
	  .nparents = 3,
	  .parents = { CVC_OSC, CVC_OSC, CV181X_CLK_DISPPLL },
	  .gate_reg = REG_CLK_EN_1, .gate_bit = 13,
	  .div_reg = REG_DIV_CLK_CAM0_200, .div_shift = 16, .div_width = 4,
	  .div_init = 1,
	  .byp_reg = REG_CLK_BYP_0, .byp_bit = 16,
	  .src_reg = REG_DIV_CLK_CAM0_200, .src_shift = 8 },

	/* clk_axi4: parents {osc, fpll, disppll}; div [19:16] initval 5 */
	{ .id = CV181X_CLK_AXI4, .name = "clk_axi4",
	  .flags = CVC_F_CRITICAL,
	  .nparents = 3,
	  .parents = { CVC_OSC, CV181X_CLK_FPLL, CV181X_CLK_DISPPLL },
	  .gate_reg = REG_CLK_EN_2, .gate_bit = 1,
	  .div_reg = REG_DIV_CLK_AXI4, .div_shift = 16, .div_width = 4,
	  .div_init = 5,
	  .byp_reg = REG_CLK_BYP_0, .byp_bit = 19,
	  .src_reg = REG_DIV_CLK_AXI4, .src_shift = 8 },

	/* clk_axi6: parents {osc, fpll}; div [19:16] initval 15 */
	{ .id = CV181X_CLK_AXI6, .name = "clk_axi6",
	  .flags = CVC_F_CRITICAL,
	  .nparents = 2, .parents = { CVC_OSC, CV181X_CLK_FPLL },
	  .gate_reg = REG_CLK_EN_2, .gate_bit = 2,
	  .div_reg = REG_DIV_CLK_AXI6, .div_shift = 16, .div_width = 4,
	  .div_init = 15,
	  .byp_reg = REG_CLK_BYP_0, .byp_bit = 20,
	  NOSRC },

	/* clk_i2c: parents {osc, axi6}; div [19:16] initval 1 */
	{ .id = CV181X_CLK_I2C, .name = "clk_i2c",
	  .nparents = 2, .parents = { CVC_OSC, CV181X_CLK_AXI6 },
	  .gate_reg = REG_CLK_EN_3, .gate_bit = 7,
	  .div_reg = REG_DIV_CLK_I2C, .div_shift = 16, .div_width = 4,
	  .div_init = 1,
	  .byp_reg = REG_CLK_BYP_0, .byp_bit = 31,
	  NOSRC },

	/* On-chip temperature sensor: gate only, parent osc */
	GATE1(CV181X_CLK_TEMPSEN, "clk_tempsen", CVC_OSC,
	    REG_CLK_EN_0, 9, 0),

	/* eFuse: the TRNG sits behind these; a register access with the
	 * gates off hangs the bus (vendor leaves them non-critical and
	 * Linux gates them off after boot) */
	GATE1(CV181X_CLK_EFUSE, "clk_efuse", CVC_OSC,
	    REG_CLK_EN_0, 11, CVC_F_CRITICAL),
	GATE1(CV181X_CLK_APB_EFUSE, "clk_apb_efuse", CVC_OSC,
	    REG_CLK_EN_0, 12, CVC_F_CRITICAL),

	/* UART functional clocks: gate only, parent clk_cam0_200 */
	GATE1(CV181X_CLK_UART0, "clk_uart0", CV181X_CLK_CAM0_200,
	    REG_CLK_EN_1, 14, CVC_F_CRITICAL),
	GATE1(CV181X_CLK_UART1, "clk_uart1", CV181X_CLK_CAM0_200,
	    REG_CLK_EN_1, 16, CVC_F_CRITICAL),
	GATE1(CV181X_CLK_UART2, "clk_uart2", CV181X_CLK_CAM0_200,
	    REG_CLK_EN_1, 18, CVC_F_CRITICAL),
	GATE1(CV181X_CLK_UART3, "clk_uart3", CV181X_CLK_CAM0_200,
	    REG_CLK_EN_1, 20, CVC_F_CRITICAL),
	GATE1(CV181X_CLK_UART4, "clk_uart4", CV181X_CLK_CAM0_200,
	    REG_CLK_EN_1, 22, CVC_F_CRITICAL),

	/* UART APB (register-access) clocks: gate only, parent clk_axi4 */
	GATE1(CV181X_CLK_APB_UART0, "clk_apb_uart0", CV181X_CLK_AXI4,
	    REG_CLK_EN_1, 15, CVC_F_CRITICAL),
	GATE1(CV181X_CLK_APB_UART1, "clk_apb_uart1", CV181X_CLK_AXI4,
	    REG_CLK_EN_1, 17, CVC_F_CRITICAL),
	GATE1(CV181X_CLK_APB_UART2, "clk_apb_uart2", CV181X_CLK_AXI4,
	    REG_CLK_EN_1, 19, CVC_F_CRITICAL),
	GATE1(CV181X_CLK_APB_UART3, "clk_apb_uart3", CV181X_CLK_AXI4,
	    REG_CLK_EN_1, 21, CVC_F_CRITICAL),
	GATE1(CV181X_CLK_APB_UART4, "clk_apb_uart4", CV181X_CLK_AXI4,
	    REG_CLK_EN_1, 23, CVC_F_CRITICAL),

	/* clk_1m: osc / 25 (div field [21:16], initval 25), gate EN_3 bit 5 */
	{ .id = CV181X_CLK_1M, .name = "clk_1m",
	  .flags = CVC_F_CRITICAL,
	  .nparents = 1, .parents = { CVC_OSC },
	  .gate_reg = REG_CLK_EN_3, .gate_bit = 5,
	  .div_reg = REG_DIV_CLK_1M, .div_shift = 16, .div_width = 6,
	  .div_init = 25,
	  NOBYP, NOSRC },
 
	/* USB AXI / APB register clocks: gate only, parent clk_axi4 */
	GATE1(CV181X_CLK_AXI4_USB, "clk_axi4_usb", CV181X_CLK_AXI4,
	    REG_CLK_EN_1, 28, 0),
	GATE1(CV181X_CLK_APB_USB, "clk_apb_usb", CV181X_CLK_AXI4,
	    REG_CLK_EN_1, 29, 0),
 
	/* PHY reference clocks.  parents {osc, fpll}; bypass bit set = osc.
	 * No divider and no source select, so "not bypassed" means fpll. */
	{ .id = CV181X_CLK_125M_USB, .name = "clk_125m_usb",
	  .nparents = 2, .parents = { CVC_OSC, CV181X_CLK_FPLL },
	  .gate_reg = REG_CLK_EN_1, .gate_bit = 30,
	  NODIV,
	  .byp_reg = REG_CLK_BYP_0, .byp_bit = 17,
	  NOSRC },
 
	GATE1(CV181X_CLK_33K_USB, "clk_33k_usb", CV181X_CLK_1M,
	    REG_CLK_EN_1, 31, 0),
 
	{ .id = CV181X_CLK_12M_USB, .name = "clk_12m_usb",
	  .nparents = 2, .parents = { CVC_OSC, CV181X_CLK_FPLL },
	  .gate_reg = REG_CLK_EN_2, .gate_bit = 0,
	  NODIV,
	  .byp_reg = REG_CLK_BYP_0, .byp_bit = 18,
	  NOSRC },
};

struct cv181x_clk {
	struct clk			base;
	const struct cv181x_clkdef	*def;
};

struct cv181x_clk_softc {
	device_t		sc_dev;
	int			sc_phandle;
	bus_space_tag_t		sc_bst;
	bus_space_handle_t	sc_bsh;
	kmutex_t		sc_lock;
	struct clk_domain	sc_clkdom;
	struct cv181x_clk	*sc_clks;
	struct clk		*sc_osc;
};

#define	RD4(sc, reg)		\
	bus_space_read_4((sc)->sc_bst, (sc)->sc_bsh, (reg))
#define	WR4(sc, reg, val)	\
	bus_space_write_4((sc)->sc_bst, (sc)->sc_bsh, (reg), (val))

static int	cv181x_clk_match(device_t, cfdata_t, void *);
static void	cv181x_clk_attach(device_t, device_t, void *);

static struct clk *cv181x_clk_decode(device_t, int, const void *, size_t);

static const struct fdtbus_clock_controller_func cv181x_clk_fdt_funcs = {
	.decode = cv181x_clk_decode
};

static struct clk *cv181x_clk_get(void *, const char *);
static void	cv181x_clk_put(void *, struct clk *);
static u_int	cv181x_clk_get_rate(void *, struct clk *);
static int	cv181x_clk_enable(void *, struct clk *);
static int	cv181x_clk_disable(void *, struct clk *);

static const struct clk_funcs cv181x_clk_funcs = {
	.get = cv181x_clk_get,
	.put = cv181x_clk_put,
	.get_rate = cv181x_clk_get_rate,
	.enable = cv181x_clk_enable,
	.disable = cv181x_clk_disable,
};

CFATTACH_DECL_NEW(cv181xclk, sizeof(struct cv181x_clk_softc),
    cv181x_clk_match, cv181x_clk_attach, NULL, NULL);

static const struct device_compatible_entry compat_data[] = {
	{ .compat = "cvitek,cv181x-clk" },
	DEVICE_COMPAT_EOL
};

static struct cv181x_clk *
cv181x_clk_by_id(struct cv181x_clk_softc *sc, u_int id)
{
	u_int i;

	for (i = 0; i < __arraycount(cv181x_clkdefs); i++)
		if (cv181x_clkdefs[i].id == id)
			return &sc->sc_clks[i];
	return NULL;
}

static u_int
cv181x_clk_osc_rate(struct cv181x_clk_softc *sc)
{
	u_int rate;

	/* Resolved lazily: the osc node may attach after us. */
	if (sc->sc_osc == NULL)
		sc->sc_osc = fdtbus_clock_get_index(sc->sc_phandle, 0);
	if (sc->sc_osc == NULL)
		return CVC_FALLBACK_OSC_HZ;	/* 25 MHz crystal */
	rate = clk_get_rate(sc->sc_osc);
	return rate != 0 ? rate : CVC_FALLBACK_OSC_HZ;
}

/*
 * Mirrors vendor cv181x_clk_mux_get_parent() for clocks without CLK_SEL:
 *   bypass reg present:  index = bypassed ? 0 : src_sel + 1
 *   no bypass reg:       index = src_sel
 * Returns the parent's ID (or CVC_OSC), or -1 if the index is out of range.
 */
static int
cv181x_clk_parent_id(struct cv181x_clk_softc *sc,
    const struct cv181x_clkdef *def, bool *bypassedp)
{
	u_int idx, src = 0;
	bool bypassed = false;

	if (def->byp_bit >= 0)
		bypassed = (RD4(sc, def->byp_reg) & __BIT(def->byp_bit)) != 0;
	if (def->src_shift >= 0)
		src = (RD4(sc, def->src_reg) >> def->src_shift) &
		    DIV_SRC_SEL_MASK;

	if (def->byp_bit >= 0)
		idx = bypassed ? 0 : src + 1;
	else
		idx = src;

	if (bypassedp != NULL)
		*bypassedp = bypassed;
	if (idx >= def->nparents)
		return -1;
	return def->parents[idx];
}

static u_int
cv181x_clk_rate_by_id(struct cv181x_clk_softc *sc, u_int id, u_int depth)
{
	const struct cv181x_clkdef *def;
	struct cv181x_clk *c;
	uint32_t reg;
	uint64_t prate64;
	u_int prate, val, pre, post, div;
	bool bypassed;
	int pid;

	if (id == CVC_OSC)
		return cv181x_clk_osc_rate(sc);
	if (depth > 8)
		return 0;
	c = cv181x_clk_by_id(sc, id);
	if (c == NULL)
		return 0;
	def = c->def;

	if (def->flags & CVC_F_NORATE)
		return 0;

	if (def->flags & CVC_F_PLL_G6) {
		prate64 = cv181x_clk_osc_rate(sc);
		reg = RD4(sc, def->pll_reg);
		pre = __SHIFTOUT(reg, PLL_PRE_DIV_SEL);
		post = __SHIFTOUT(reg, PLL_POST_DIV_SEL);
		div = __SHIFTOUT(reg, PLL_DIV_SEL);
		if (pre == 0 || post == 0)
			return 0;
		return (u_int)(prate64 * div / ((uint64_t)pre * post));
	}

	pid = cv181x_clk_parent_id(sc, def, &bypassed);
	if (pid < 0)
		return 0;
	prate = cv181x_clk_rate_by_id(sc, pid, depth + 1);

	if (bypassed || def->div_shift < 0)
		return prate;

	reg = RD4(sc, def->div_reg);
	if (def->div_init > 0 && (reg & DIV_EN_FACTOR) == 0)
		val = def->div_init;
	else
		val = (reg >> def->div_shift) & ((1U << def->div_width) - 1);

	/* ONE_BASED | ALLOW_ZERO: a zero field means "no division" */
	if (val == 0)
		return prate;
	return howmany(prate, val);
}

static void
cv181x_clk_set_gate(struct cv181x_clk_softc *sc,
    const struct cv181x_clkdef *def, bool on)
{
	uint32_t reg;

	if (def->gate_bit < 0)
		return;
	mutex_enter(&sc->sc_lock);
	reg = RD4(sc, def->gate_reg);
	if (on)
		reg |= __BIT(def->gate_bit);
	else
		reg &= ~__BIT(def->gate_bit);
	WR4(sc, def->gate_reg, reg);
	mutex_exit(&sc->sc_lock);
}

static int
cv181x_clk_enable_by_id(struct cv181x_clk_softc *sc, u_int id, u_int depth)
{
	struct cv181x_clk *c;
	int pid;

	if (id == CVC_OSC)
		return 0;
	if (depth > 8)
		return EINVAL;
	c = cv181x_clk_by_id(sc, id);
	if (c == NULL)
		return EINVAL;

	/* Enable the current parent first, as the Linux clk core does. */
	pid = cv181x_clk_parent_id(sc, c->def, NULL);
	if (pid >= 0 && cv181x_clk_enable_by_id(sc, pid, depth + 1) != 0)
		return EIO;

	cv181x_clk_set_gate(sc, c->def, true);
	return 0;
}

static int
cv181x_clk_match(device_t parent, cfdata_t cf, void *aux)
{
	const struct fdt_attach_args *faa = aux;

	return of_compatible_match(faa->faa_phandle, compat_data);
}

static void
cv181x_clk_attach(device_t parent, device_t self, void *aux)
{
	struct cv181x_clk_softc * const sc = device_private(self);
	const struct fdt_attach_args *faa = aux;
	const int phandle = faa->faa_phandle;
	bus_addr_t addr;
	bus_size_t size;
	u_int i;

	sc->sc_dev = self;
	sc->sc_phandle = phandle;
	sc->sc_bst = faa->faa_bst;

	if (fdtbus_get_reg(phandle, 0, &addr, &size) != 0) {
		aprint_error(": couldn't get registers\n");
		return;
	}
	if (bus_space_map(sc->sc_bst, addr, size, 0, &sc->sc_bsh) != 0) {
		aprint_error(": couldn't map registers\n");
		return;
	}

	mutex_init(&sc->sc_lock, MUTEX_DEFAULT, IPL_HIGH);

	sc->sc_clkdom.name = device_xname(self);
	sc->sc_clkdom.funcs = &cv181x_clk_funcs;
	sc->sc_clkdom.priv = sc;

	sc->sc_clks = kmem_zalloc(
	    sizeof(*sc->sc_clks) * __arraycount(cv181x_clkdefs), KM_SLEEP);
	for (i = 0; i < __arraycount(cv181x_clkdefs); i++) {
		sc->sc_clks[i].def = &cv181x_clkdefs[i];
		sc->sc_clks[i].base.domain = &sc->sc_clkdom;
		sc->sc_clks[i].base.name = cv181x_clkdefs[i].name;
		clk_attach(&sc->sc_clks[i].base);
	}

	aprint_naive("\n");
	aprint_normal(": CV181x clock controller (%zu clocks)\n",
	    __arraycount(cv181x_clkdefs));

	aprint_normal_dev(self, "uart0 %u Hz, apb_uart0 %u Hz, fpll %u Hz\n",
	    cv181x_clk_rate_by_id(sc, CV181X_CLK_UART0, 0),
	    cv181x_clk_rate_by_id(sc, CV181X_CLK_APB_UART0, 0),
	    cv181x_clk_rate_by_id(sc, CV181X_CLK_FPLL, 0));

	fdtbus_register_clock_controller(self, phandle,
	    &cv181x_clk_fdt_funcs);
}

static struct clk *
cv181x_clk_decode(device_t dev, int cc_phandle, const void *data, size_t len)
{
	struct cv181x_clk_softc * const sc = device_private(dev);
	struct cv181x_clk *c;

	/* #clock-cells = <1> */
	if (len != 4)
		return NULL;

	c = cv181x_clk_by_id(sc, be32dec(data));
	return c != NULL ? &c->base : NULL;
}

static struct clk *
cv181x_clk_get(void *priv, const char *name)
{
	struct cv181x_clk_softc * const sc = priv;
	u_int i;

	for (i = 0; i < __arraycount(cv181x_clkdefs); i++)
		if (strcmp(cv181x_clkdefs[i].name, name) == 0)
			return &sc->sc_clks[i].base;
	return NULL;
}

static void
cv181x_clk_put(void *priv, struct clk *clk)
{
}

static u_int
cv181x_clk_get_rate(void *priv, struct clk *clk)
{
	struct cv181x_clk_softc * const sc = priv;
	struct cv181x_clk * const c = (struct cv181x_clk *)clk;

	return cv181x_clk_rate_by_id(sc, c->def->id, 0);
}

static int
cv181x_clk_enable(void *priv, struct clk *clk)
{
	struct cv181x_clk_softc * const sc = priv;
	struct cv181x_clk * const c = (struct cv181x_clk *)clk;

	return cv181x_clk_enable_by_id(sc, c->def->id, 0);
}

static int
cv181x_clk_disable(void *priv, struct clk *clk)
{
	struct cv181x_clk_softc * const sc = priv;
	struct cv181x_clk * const c = (struct cv181x_clk *)clk;

	/*
	 * Vendor marks these CLK_IS_CRITICAL and relies on the bootloader
	 * state; gating them would take the SoC down.
	 */
	if (c->def->flags & CVC_F_CRITICAL)
		return 0;

	cv181x_clk_set_gate(sc, c->def, false);
	return 0;
}
