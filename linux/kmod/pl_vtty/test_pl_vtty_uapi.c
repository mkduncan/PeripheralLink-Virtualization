/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Verifies that pl_vtty_uapi.h local constants match the canonical
 * PeripheralLink-Contract header numbers exactly.
 */

#include <stdio.h>

#include "pl_contract/pl_contract_defs.h"
#include "pl_contract/pl_contract_ioctl.h"
#include "pl_contract/pl_contract_status.h"
#include "pl_vtty_uapi.h"

_Static_assert(PL_VTTY_IOCTL_MAGIC == PL_LINUX_IOCTL_MAGIC, "ioctl magic");
_Static_assert(PL_VTTY_IOCTL_NR_TRANSACT == PL_LINUX_IOCTL_NR_TRANSACT, "ioctl nr");
_Static_assert(PL_VTTY_CONTRACT_MAGIC == PL_CONTRACT_MAGIC, "magic");
_Static_assert(PL_VTTY_CONTRACT_VER_MAJOR == PL_CONTRACT_VERSION_MAJOR, "ver major");
_Static_assert(PL_VTTY_CONTRACT_VER_MINOR == PL_CONTRACT_VERSION_MINOR, "ver minor");
_Static_assert(PL_VTTY_CONTRACT_HDR_SIZE == PL_CONTRACT_HEADER_SIZE, "hdr size");
_Static_assert(PL_VTTY_CONTRACT_MAX_DEADLINE == PL_CONTRACT_MAX_DEADLINE_MS, "deadline");
_Static_assert(PL_VTTY_CFLAG_RESPONSE == PL_CFLAG_RESPONSE, "flag response");
_Static_assert(PL_VTTY_CFLAG_VALID_MASK == PL_CFLAG_VALID_MASK, "flag valid");
_Static_assert(PL_VTTY_FAMILY_CONTROL == PL_FAMILY_CONTROL, "family control");
_Static_assert(PL_VTTY_FAMILY_SERIAL == PL_FAMILY_SERIAL, "family serial");
_Static_assert(PL_VTTY_OP_PING == PL_OP_PING, "op ping");
_Static_assert(PL_VTTY_OP_DEVICE_REMOVE == PL_OP_DEVICE_REMOVE, "op remove");
_Static_assert(PL_VTTY_SER_SET_MODEM_LINES == PL_SERIAL_OP_SET_MODEM_LINES, "set modem");
_Static_assert(PL_VTTY_SER_GET_MODEM_LINES == PL_SERIAL_OP_GET_MODEM_LINES, "get modem");
_Static_assert(PL_VTTY_SER_INJECT_ERROR == PL_SERIAL_OP_INJECT_ERROR, "inject err");
_Static_assert(PL_VTTY_MODEM_DTR == PL_MODEM_DTR, "DTR");
_Static_assert(PL_VTTY_MODEM_RTS == PL_MODEM_RTS, "RTS");
_Static_assert(PL_VTTY_MODEM_CTS == PL_MODEM_CTS, "CTS");
_Static_assert(PL_VTTY_MODEM_DSR == PL_MODEM_DSR, "DSR");
_Static_assert(PL_VTTY_MODEM_DCD == PL_MODEM_DCD, "DCD");
_Static_assert(PL_VTTY_MODEM_RI == PL_MODEM_RI, "RI");
_Static_assert(PL_VTTY_MODEM_BREAK == PL_MODEM_BREAK, "BREAK");
_Static_assert(PL_VTTY_SERERR_FRAMING == PL_SERERR_FRAMING, "FRAMING");
_Static_assert(PL_VTTY_SERERR_PARITY == PL_SERERR_PARITY, "PARITY");
_Static_assert(PL_VTTY_SERERR_OVERRUN == PL_SERERR_OVERRUN, "OVERRUN");
_Static_assert(PL_VTTY_SERERR_BREAK == PL_SERERR_BREAK, "ERR_BREAK");
_Static_assert(PL_VTTY_STATUS_OK == PL_CSTATUS_OK, "OK");
_Static_assert(PL_VTTY_STATUS_INVALID_ARG == PL_CSTATUS_INVALID_ARG, "INVALID_ARG");
_Static_assert(PL_VTTY_STATUS_BUF_TOO_SMALL == PL_CSTATUS_BUFFER_TOO_SMALL, "BUF_TOO_SMALL");
_Static_assert(PL_VTTY_STATUS_BAD_MAGIC == PL_CSTATUS_BAD_MAGIC, "BAD_MAGIC");
_Static_assert(PL_VTTY_STATUS_OVERFLOW == PL_CSTATUS_OVERFLOW, "OVERFLOW");
_Static_assert(PL_VTTY_STATUS_BAD_CHECKSUM == PL_CSTATUS_BAD_CHECKSUM, "BAD_CHECKSUM");
_Static_assert(PL_VTTY_STATUS_UNSUPPORTED == PL_CSTATUS_UNSUPPORTED_OP, "UNSUPPORTED");
_Static_assert(PL_VTTY_STATUS_VER_MISMATCH == PL_CSTATUS_VERSION_MISMATCH, "VER_MISMATCH");

int main(void)
{
	printf("pl_vtty_uapi_parity: ALL 35 static assertions matched PeripheralLink-Contract.\n");
	return 0;
}
