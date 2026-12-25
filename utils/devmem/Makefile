S?=	/usr/src/sys

KMOD=	modmem
SRCS=	modmem.c

# The riscv module loader handles neither linker-relaxation alignment
# relocations nor GOT relocations.
CFLAGS+=	-mno-relax -fno-pic

CLEANFILES+=	devmem

.include <bsd.kmodule.mk>

realall: devmem

devmem: devmem.c
	${CC} -O2 -Wall -o ${.TARGET} ${.ALLSRC}
