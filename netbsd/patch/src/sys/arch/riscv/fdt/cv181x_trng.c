/* $NetBSD$ */

/*
 * Sophgo CV18xx / SG200x (CV1800B, CV181x, SG2002) TRNG.
 *
 * Register layout from the SG2002 TRM;
 *
 *   ISTAT bit 0  ZEROIZED   set when ZEROIZE completes (inferred)
 *   ISTAT bit 2  NOISE_RDY  set after GEN_NOISE
 *   ISTAT bit 3  ALARM      command illegal in the current state; the
 *                           core falls back to its reset state
 *   ISTAT bit 4  DONE
 *
 * The DRBG cannot be reseeded in place (GEN_NOISE while instantiated
 * raises the alarm).  So every 128-bit block is produced as
 *
 *   ZEROIZE -> GEN_NOISE -> CREATE_STATE -> GEN_RANDOM -> RAND0..RAND3
 *   -> ZEROIZE
 *
 * The block sits behind the efuse clock gates (clk_efuse, clk_apb_efuse);
 * with them off, any register access hangs the bus and the watchdog
 * resets the board.  If the DT node has a "clocks" property, the driver
 * enables every listed clock before touching a register, and refuses to
 * attach if one of them can't be obtained.  Without a "clocks" property
 * it relies on the boot loader having left the gates on.
 *
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/device.h>
#include <sys/mutex.h>
#include <sys/rndsource.h>

#include <dev/fdt/fdtvar.h>

#ifndef CVTRNG_DEBUG
#define CVTRNG_DEBUG		0	/* set to 0 once it works */
#endif

/* Registers */
#define CVTRNG_CTRL		0x000
#define  CVTRNG_CTRL_CMD	__BITS(3,0)
#define  CVTRNG_CMD_NOP		0x0
#define  CVTRNG_CMD_GEN_NOISE	0x1
#define  CVTRNG_CMD_CREATE_STATE 0x3
#define  CVTRNG_CMD_GEN_RANDOM	0x6
#define  CVTRNG_CMD_ZEROIZE	0xf	/* not in the TRM excerpt */
#define CVTRNG_STAT		0x00c
#define  CVTRNG_STAT_BUSY	__BIT(31)
#define CVTRNG_ISTAT		0x014
#define  CVTRNG_ISTAT_ZEROIZED	__BIT(0)
#define  CVTRNG_ISTAT_NOISE_RDY	__BIT(2)
#define  CVTRNG_ISTAT_ALARM	__BIT(3)
#define  CVTRNG_ISTAT_DONE	__BIT(4)
#define  CVTRNG_ISTAT_W1C	(CVTRNG_ISTAT_ZEROIZED |		\
				 CVTRNG_ISTAT_NOISE_RDY |		\
				 CVTRNG_ISTAT_ALARM |			\
				 CVTRNG_ISTAT_DONE)
#define CVTRNG_ALARMS		0x018	/* alarm flags, write 1 to clear */
#define CVTRNG_RAND(n)		(0x024 + 4 * (n))	/* n = 0..3 */

#define CVTRNG_NWORDS		4
#define CVTRNG_CMD_TIMEOUT_US	5000	/* GEN_NOISE takes ~700 us */
#define CVTRNG_MAX_ERRORS	8

struct cvtrng_softc {
	device_t		sc_dev;
	bus_space_tag_t		sc_bst;
	bus_space_handle_t	sc_bsh;

	kmutex_t		sc_lock;
	krndsource_t		sc_rndsource;
	uint32_t		sc_prev[CVTRNG_NWORDS];
	unsigned		sc_nerrors;
	bool			sc_dead;
};

#define RD4(sc, reg)							\
	bus_space_read_4((sc)->sc_bst, (sc)->sc_bsh, (reg))
#define WR4(sc, reg, val)						\
	bus_space_write_4((sc)->sc_bst, (sc)->sc_bsh, (reg), (val))

static int
cvtrng_wait_idle(struct cvtrng_softc *sc)
{
	unsigned i;

	for (i = 0; i < CVTRNG_CMD_TIMEOUT_US; i++) {
		if ((RD4(sc, CVTRNG_STAT) & CVTRNG_STAT_BUSY) == 0)
			return 0;
		delay(1);
	}
	return ETIMEDOUT;
}

/*
 * Run one command and wait for completion bit "okbit" (DONE for most
 * commands, ZEROIZED for ZEROIZE) or for an alarm.
 */
static int
cvtrng_cmd(struct cvtrng_softc *sc, uint32_t cmd, uint32_t okbit)
{
	uint32_t istat = 0;
	unsigned i;

	KASSERT(mutex_owned(&sc->sc_lock));

	if (cvtrng_wait_idle(sc) != 0)
		return ETIMEDOUT;

	/*
	 * A core in alarm state ignores commands, and ZEROIZE with an
	 * alarm still pending can hang the bus, so clear the alarms
	 * first when zeroizing (this is how U-Boot's driver does it).
	 */
	if (cmd == CVTRNG_CMD_ZEROIZE)
		WR4(sc, CVTRNG_ALARMS, ~0U);

	/* Clear stale status (write 1 to clear), then issue the command. */
	WR4(sc, CVTRNG_ISTAT, CVTRNG_ISTAT_W1C);
	WR4(sc, CVTRNG_CTRL, __SHIFTIN(cmd, CVTRNG_CTRL_CMD));

	for (i = 0; i < CVTRNG_CMD_TIMEOUT_US; i++) {
		istat = RD4(sc, CVTRNG_ISTAT);
		if (istat & (okbit | CVTRNG_ISTAT_ALARM))
			break;
		delay(1);
	}
#if CVTRNG_DEBUG
	device_printf(sc->sc_dev, "cmd %#x: ISTAT=%#x STAT=%#x after %u us\n",
	    cmd, istat, RD4(sc, CVTRNG_STAT), i);
#endif
	WR4(sc, CVTRNG_ISTAT, CVTRNG_ISTAT_W1C);

	if (istat & CVTRNG_ISTAT_ALARM)
		return EIO;
	if ((istat & okbit) == 0)
		return ETIMEDOUT;
	if (RD4(sc, CVTRNG_ALARMS) != 0) {
		device_printf(sc->sc_dev, "alarm %#x after command %#x\n",
		    RD4(sc, CVTRNG_ALARMS), cmd);
		return EIO;
	}
	return 0;
}

/*
 * Produce one 128-bit block from a fresh noise seed.  *credit is set to
 * the number of bits of entropy that may be credited for it.
 */
static int
cvtrng_block(struct cvtrng_softc *sc, uint32_t data[CVTRNG_NWORDS],
    unsigned *credit)
{
	int error, i;

	*credit = 0;
	if (sc->sc_dead)
		return ENXIO;

	if ((error = cvtrng_cmd(sc, CVTRNG_CMD_ZEROIZE,
	    CVTRNG_ISTAT_ZEROIZED)) != 0)
		return error;
	if ((error = cvtrng_cmd(sc, CVTRNG_CMD_GEN_NOISE,
	    CVTRNG_ISTAT_DONE)) != 0)
		return error;
	if ((error = cvtrng_cmd(sc, CVTRNG_CMD_CREATE_STATE,
	    CVTRNG_ISTAT_DONE)) != 0)
		return error;
	if ((error = cvtrng_cmd(sc, CVTRNG_CMD_GEN_RANDOM,
	    CVTRNG_ISTAT_DONE)) != 0)
		return error;

	for (i = 0; i < CVTRNG_NWORDS; i++)
		data[i] = RD4(sc, CVTRNG_RAND(i));

	/* Leave no DRBG state behind in the hardware. */
	if (cvtrng_cmd(sc, CVTRNG_CMD_ZEROIZE, CVTRNG_ISTAT_ZEROIZED) != 0)
		sc->sc_nerrors++;

	/* Sanity: never credit a repeat of the previous block. */
	if (memcmp(data, sc->sc_prev, sizeof(sc->sc_prev)) != 0)
		*credit = CVTRNG_NWORDS * 32;
	memcpy(sc->sc_prev, data, sizeof(sc->sc_prev));

	return 0;
}

static void
cvtrng_get(size_t bytes_wanted, void *arg)
{
	struct cvtrng_softc * const sc = arg;
	uint32_t data[CVTRNG_NWORDS];
	unsigned credit;

	mutex_enter(&sc->sc_lock);
	while (bytes_wanted) {
		if (cvtrng_block(sc, data, &credit) != 0) {
			if (++sc->sc_nerrors >= CVTRNG_MAX_ERRORS)
				sc->sc_dead = true;
			break;
		}
		rnd_add_data_sync(&sc->sc_rndsource, data, sizeof(data),
		    credit);
		bytes_wanted -= MIN(bytes_wanted, sizeof(data));
	}
	mutex_exit(&sc->sc_lock);

	explicit_memset(data, 0, sizeof(data));
}

/* Compat string(s) */
static const struct device_compatible_entry compat_data[] = {
	{ .compat = "sophgo,cv1800b-trng" },
	{ .compat = "nanokvm,cv181x-trng" },	/* U-Boot's node name */
	DEVICE_COMPAT_EOL
};

static int
cvtrng_match(device_t parent, cfdata_t cf, void *aux)
{
	struct fdt_attach_args * const faa = aux;

	return of_compatible_match(faa->faa_phandle, compat_data);
}

static void
cvtrng_attach(device_t parent, device_t self, void *aux)
{
	struct cvtrng_softc * const sc = device_private(self);
	struct fdt_attach_args * const faa = aux;
	const int phandle = faa->faa_phandle;
	bus_addr_t addr;
	bus_size_t size;
	int error;

	if (fdtbus_get_reg(phandle, 0, &addr, &size) != 0) {
		aprint_error(": couldn't get registers\n");
		return;
	}

	sc->sc_dev = self;
	sc->sc_bst = faa->faa_bst;

	/*
	 * Clocks first: the registers hang the bus while the efuse gates
	 * are off.  bus_space_map() itself doesn't touch the device.
	 */
	if (of_hasprop(phandle, "clocks")) {
		struct clk *clk;
		u_int i;

		for (i = 0; (clk = fdtbus_clock_get_index(phandle, i)) != NULL;
		    i++) {
			if (clk_enable(clk) != 0) {
				aprint_error(": couldn't enable clock %u\n", i);
				return;
			}
		}
		if (i == 0) {
			/* Clock controller not attached yet: stay safe. */
			aprint_error(": clocks not available, not attaching\n");
			return;
		}
	} else {
		aprint_verbose(": no clocks property, assuming gates are on");
	}

	error = bus_space_map(sc->sc_bst, addr, size, 0, &sc->sc_bsh);
	if (error) {
		aprint_error(": couldn't map %#" PRIxBUSADDR ": %d\n",
		    addr, error);
		return;
	}

	mutex_init(&sc->sc_lock, MUTEX_DEFAULT, IPL_VM);

	aprint_naive("\n");
	aprint_normal(": CV18xx TRNG\n");

	rndsource_setcb(&sc->sc_rndsource, cvtrng_get, sc);
	rnd_attach_source(&sc->sc_rndsource, device_xname(self), RND_TYPE_RNG,
	    RND_FLAG_COLLECT_VALUE | RND_FLAG_HASCB);

	/* Prime the pool now: 32 bytes = the 256 bits entropy(7) wants. */
	cvtrng_get(32, sc);
	if (sc->sc_nerrors)
		aprint_error_dev(self, "command failures during priming (%u)\n",
		    sc->sc_nerrors);
}

CFATTACH_DECL_NEW(cv18xx_trng, sizeof(struct cvtrng_softc),
    cvtrng_match, cvtrng_attach, NULL, NULL);
