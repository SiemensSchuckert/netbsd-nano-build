/* $NetBSD$ */

/*
 * CV181x USB: what the shared DWC2 header does not provide.
 */

#ifndef _CV181X_USBDREG_H_
#define _CV181X_USBDREG_H_

/* DWC2 core registers; the header uses the Linux type name */
#define	u32	uint32_t
#include <external/bsd/dwc2/dist/dwc2_hw.h>
#undef	u32

#define	 GRSTCTL_CSFTRST_DONE	__BIT(29)	/* 4.20a and later */

#define	CVUSBD_SNPSID_MASK	0xffff0000
#define	CVUSBD_SNPSID_OTG	0x4f540000	/* "OT" + revision */
#define	CVUSBD_SNPSID_4_20A	0x4f54420a

/* ---- SoC top block: USB ID (role) override --------------------------- */
#define	USBD_TOP_BASE		0x03000000
#define	USBD_TOP_SIZE		0x1000
#define	USBD_TOP_USBID		0x048
#define	 USBD_TOP_USBID_MASK	0x000000c0
#define	 USBD_TOP_USBID_DEVICE	0x000000c0

#endif /* _CV181X_USBDREG_H_ */
