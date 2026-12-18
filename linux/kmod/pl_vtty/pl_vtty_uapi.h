/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
/*
 * Copyright (c) 2026 Michael Duncan
 *
 * PeripheralLink Virtual Null-Modem TTY (pl_vtty) UAPI header.
 * Wire constants mirror PeripheralLink-Contract PLK1 v1.0 numbers and are
 * verified for exact numeric equality by test_pl_vtty_uapi.c in CI.
 */

#ifndef _PL_VTTY_UAPI_H
#define _PL_VTTY_UAPI_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define PL_VTTY_IOCTL_MAGIC		'P'
#define PL_VTTY_IOCTL_NR_TRANSACT	0x01u

#define PL_VTTY_CONTRACT_MAGIC		0x504C4B31u
#define PL_VTTY_CONTRACT_VER_MAJOR	1u
#define PL_VTTY_CONTRACT_VER_MINOR	0u
#define PL_VTTY_CONTRACT_HDR_SIZE	64u
#define PL_VTTY_CONTRACT_MAX_DEADLINE	300000u

#define PL_VTTY_CFLAG_RESPONSE		0x0001u
#define PL_VTTY_CFLAG_VALID_MASK	0x000Fu

#define PL_VTTY_FAMILY_CONTROL		0x0000u
#define PL_VTTY_FAMILY_SERIAL		0x0001u

#define PL_VTTY_OP_PING			0x0002u
#define PL_VTTY_OP_DEVICE_REMOVE	0x0005u

#define PL_VTTY_SER_SET_MODEM_LINES	0x0003u
#define PL_VTTY_SER_GET_MODEM_LINES	0x0004u
#define PL_VTTY_SER_INJECT_ERROR	0x0007u

#define PL_VTTY_MODEM_DTR		0x0001u
#define PL_VTTY_MODEM_RTS		0x0002u
#define PL_VTTY_MODEM_CTS		0x0004u
#define PL_VTTY_MODEM_DSR		0x0008u
#define PL_VTTY_MODEM_DCD		0x0010u
#define PL_VTTY_MODEM_RI		0x0020u
#define PL_VTTY_MODEM_BREAK		0x0040u

#define PL_VTTY_SERERR_FRAMING		0x0001u
#define PL_VTTY_SERERR_PARITY		0x0002u
#define PL_VTTY_SERERR_OVERRUN		0x0004u
#define PL_VTTY_SERERR_BREAK		0x0008u

#define PL_VTTY_STATUS_OK		0
#define PL_VTTY_STATUS_INVALID_ARG	(-1)
#define PL_VTTY_STATUS_BUF_TOO_SMALL	(-2)
#define PL_VTTY_STATUS_BAD_MAGIC	(-3)
#define PL_VTTY_STATUS_BAD_CHECKSUM	(-4)
#define PL_VTTY_STATUS_UNSUPPORTED	(-5)
#define PL_VTTY_STATUS_VER_MISMATCH	(-8)
#define PL_VTTY_STATUS_OVERFLOW		(-15)

#define PL_VTTY_MAX_FRAME_BYTES		256u
#define PL_VTTY_MAX_PAYLOAD_BYTES	\
	(PL_VTTY_MAX_FRAME_BYTES - PL_VTTY_CONTRACT_HDR_SIZE)

struct pl_vtty_ioctl_frame {
	__u32 in_len;
	__u32 out_len;
	__u8 data[PL_VTTY_MAX_FRAME_BYTES];
};

#define PL_VTTY_IOC_TRANSACT	\
	_IOWR(PL_VTTY_IOCTL_MAGIC, PL_VTTY_IOCTL_NR_TRANSACT, \
	      struct pl_vtty_ioctl_frame)

#endif /* _PL_VTTY_UAPI_H */
