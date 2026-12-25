/*
 * modmem: mmap(2) access to any physical address, for Linux-style
 * devmem tools.  Replaces the mmap side of /dev/mem, which on
 * NetBSD/riscv 11 maps the wrong address.
 */

#include <sys/cdefs.h>

#ifndef __riscv
#error "modmem relies on NetBSD/riscv device pager behaviour"
#endif

#include <sys/param.h>
#include <sys/conf.h>
#include <sys/kauth.h>
#include <sys/lwp.h>
#include <sys/module.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

MODULE(MODULE_CLASS_MISC, modmem, NULL);

/* Sv39/48/57 PTEs hold physical addresses of up to 56 bits. */
#define	MODMEM_PA_LIMIT		(1ULL << 56)

static dev_type_open(modmem_open);
static dev_type_mmap(modmem_mmap);

static const struct cdevsw modmem_cdevsw = {
	.d_open = modmem_open,
	.d_close = nullclose,
	.d_read = noread,
	.d_write = nowrite,
	.d_ioctl = noioctl,
	.d_stop = nostop,
	.d_tty = notty,
	.d_poll = nopoll,
	.d_mmap = modmem_mmap,
	.d_kqfilter = nokqfilter,
	.d_discard = nodiscard,
	.d_flag = D_OTHER | D_MPSAFE
};

static int modmem_major = -1;
static struct sysctllog *modmem_sysctllog;

static int
modmem_open(dev_t dev, int flags, int fmt, struct lwp *l)
{

	if (minor(dev) != 0)
		return ENXIO;

	/* Root only, and denied when securelevel > 0. */
	return kauth_authorize_machdep(l->l_cred,
	    KAUTH_MACHDEP_UNMANAGEDMEM, NULL, NULL, NULL, NULL);
}

static paddr_t
modmem_mmap(dev_t dev, off_t off, int prot)
{

	if (off < 0 || (uint64_t)off >= MODMEM_PA_LIMIT)
		return (paddr_t)-1;

	/*
	 * The device pager uses our return value as
	 * pmap_phys_address(value).  The NetBSD 11 riscv kernel defines
	 * that as the identity, so return the byte address itself.  If
	 * the kernel is ever fixed to expect a page number, this must
	 * become atop(off).  Modules cannot see the macro, so it cannot
	 * be tested for here.
	 */
	return (paddr_t)off;
}

static int
modmem_modcmd(modcmd_t cmd, void *arg)
{
	devmajor_t bmajor = -1, cmajor = -1;
	int error;

	switch (cmd) {
	case MODULE_CMD_INIT:
		error = devsw_attach("modmem", NULL, &bmajor,
		    &modmem_cdevsw, &cmajor);
		if (error)
			return error;
		modmem_major = cmajor;

		/* Lets the load script find the dynamic major number. */
		error = sysctl_createv(&modmem_sysctllog, 0, NULL, NULL,
		    CTLFLAG_READONLY, CTLTYPE_INT, "modmem_major",
		    SYSCTL_DESCR("modmem character device major"),
		    NULL, 0, &modmem_major, 0,
		    CTL_HW, CTL_CREATE, CTL_EOL);
		if (error) {
			devsw_detach(NULL, &modmem_cdevsw);
			return error;
		}
		printf("modmem: character major %d\n", modmem_major);
		return 0;

	case MODULE_CMD_FINI:
		sysctl_teardown(&modmem_sysctllog);
		devsw_detach(NULL, &modmem_cdevsw);
		return 0;

	default:
		return ENOTTY;
	}
}
