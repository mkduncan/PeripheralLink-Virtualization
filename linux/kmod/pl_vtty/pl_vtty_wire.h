/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2026 Michael Duncan
 *
 * Pure PLK1 wire framing and null-modem signal mapping helpers for pl_vtty.
 */

#ifndef _PL_VTTY_WIRE_H
#define _PL_VTTY_WIRE_H

#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/termios.h>
#include <linux/types.h>

#include "pl_vtty_uapi.h"

static inline u16 pl_vtty_get_le16(const u8 *p)
{
	return (u16)p[0] | ((u16)p[1] << 8);
}

static inline u32 pl_vtty_get_le32(const u8 *p)
{
	return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) |
	       ((u32)p[3] << 24);
}

static inline u64 pl_vtty_get_le64(const u8 *p)
{
	return (u64)pl_vtty_get_le32(p) |
	       ((u64)pl_vtty_get_le32(p + 4) << 32);
}

static inline void pl_vtty_put_le16(u16 v, u8 *p)
{
	p[0] = (u8)(v & 0xFFu);
	p[1] = (u8)((v >> 8) & 0xFFu);
}

static inline void pl_vtty_put_le32(u32 v, u8 *p)
{
	p[0] = (u8)(v & 0xFFu);
	p[1] = (u8)((v >> 8) & 0xFFu);
	p[2] = (u8)((v >> 16) & 0xFFu);
	p[3] = (u8)((v >> 24) & 0xFFu);
}

static inline void pl_vtty_put_le64(u64 v, u8 *p)
{
	pl_vtty_put_le32((u32)(v & 0xFFFFFFFFu), p);
	pl_vtty_put_le32((u32)(v >> 32), p + 4);
}

struct pl_vtty_hdr {
	u16 ver_major;
	u16 ver_minor;
	u16 flags;
	u16 family_id;
	u16 op_code;
	u64 request_id;
	u64 session_id;
	u64 device_id;
	u32 generation;
	u32 event_seq;
	u32 deadline_ms;
	s32 status;
	u32 payload_len;
};

static inline u32 pl_vtty_crc32_ieee(const u8 *data, size_t len)
{
	static const u32 tbl[16] = {
		0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
		0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
		0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
		0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
	};
	u32 crc = 0xFFFFFFFFu;
	size_t i;

	if (!data)
		return 0u;
	for (i = 0; i < len; ++i) {
		crc ^= (u32)data[i];
		crc = (crc >> 4) ^ tbl[crc & 0x0Fu];
		crc = (crc >> 4) ^ tbl[crc & 0x0Fu];
	}
	return crc ^ 0xFFFFFFFFu;
}

static inline int pl_vtty_decode_frame(const u8 *buf, size_t len,
				       struct pl_vtty_hdr *hdr,
				       const u8 **payload,
				       size_t *payload_len)
{
	u32 magic;
	u32 expected_crc;
	u32 actual_crc;
	u16 hdr_size;
	u32 plen;

	if (!buf || !hdr || !payload || !payload_len)
		return PL_VTTY_STATUS_INVALID_ARG;
	if (len < PL_VTTY_CONTRACT_HDR_SIZE)
		return PL_VTTY_STATUS_BUF_TOO_SMALL;

	magic = pl_vtty_get_le32(buf);
	if (magic != PL_VTTY_CONTRACT_MAGIC)
		return PL_VTTY_STATUS_BAD_MAGIC;

	expected_crc = pl_vtty_get_le32(buf + 60);
	actual_crc = pl_vtty_crc32_ieee(buf, 60);
	if (expected_crc != actual_crc)
		return PL_VTTY_STATUS_BAD_CHECKSUM;

	hdr->ver_major = pl_vtty_get_le16(buf + 4);
	hdr->ver_minor = pl_vtty_get_le16(buf + 6);
	if (hdr->ver_major != PL_VTTY_CONTRACT_VER_MAJOR)
		return PL_VTTY_STATUS_VER_MISMATCH;

	hdr_size = pl_vtty_get_le16(buf + 8);
	if (hdr_size != PL_VTTY_CONTRACT_HDR_SIZE)
		return PL_VTTY_STATUS_INVALID_ARG;

	hdr->flags = pl_vtty_get_le16(buf + 10);
	if (hdr->flags & (u16)~PL_VTTY_CFLAG_VALID_MASK)
		return PL_VTTY_STATUS_INVALID_ARG;

	hdr->family_id = pl_vtty_get_le16(buf + 12);
	hdr->op_code = pl_vtty_get_le16(buf + 14);
	hdr->request_id = pl_vtty_get_le64(buf + 16);
	hdr->session_id = pl_vtty_get_le64(buf + 24);
	hdr->device_id = pl_vtty_get_le64(buf + 32);
	hdr->generation = pl_vtty_get_le32(buf + 40);
	hdr->event_seq = pl_vtty_get_le32(buf + 44);
	hdr->deadline_ms = pl_vtty_get_le32(buf + 48);
	if (hdr->deadline_ms > PL_VTTY_CONTRACT_MAX_DEADLINE)
		return PL_VTTY_STATUS_INVALID_ARG;

	hdr->status = (s32)pl_vtty_get_le32(buf + 52);
	plen = pl_vtty_get_le32(buf + 56);
	if (plen > PL_VTTY_MAX_PAYLOAD_BYTES || plen > len - hdr_size)
		return PL_VTTY_STATUS_OVERFLOW;

	hdr->payload_len = plen;
	*payload = (plen > 0) ? (buf + hdr_size) : NULL;
	*payload_len = plen;
	return PL_VTTY_STATUS_OK;
}

static inline int pl_vtty_encode_frame(const struct pl_vtty_hdr *hdr,
				       const u8 *payload, size_t payload_len,
				       u8 *out, size_t out_cap,
				       size_t *out_written)
{
	u32 crc;

	if (!hdr || !out || !out_written)
		return PL_VTTY_STATUS_INVALID_ARG;
	if (payload_len > PL_VTTY_MAX_PAYLOAD_BYTES)
		return PL_VTTY_STATUS_OVERFLOW;
	if (out_cap < PL_VTTY_CONTRACT_HDR_SIZE + payload_len)
		return PL_VTTY_STATUS_BUF_TOO_SMALL;
	if (payload_len > 0 && !payload)
		return PL_VTTY_STATUS_INVALID_ARG;

	pl_vtty_put_le32(PL_VTTY_CONTRACT_MAGIC, out);
	pl_vtty_put_le16(PL_VTTY_CONTRACT_VER_MAJOR, out + 4);
	pl_vtty_put_le16(PL_VTTY_CONTRACT_VER_MINOR, out + 6);
	pl_vtty_put_le16(PL_VTTY_CONTRACT_HDR_SIZE, out + 8);
	pl_vtty_put_le16(hdr->flags & PL_VTTY_CFLAG_VALID_MASK, out + 10);
	pl_vtty_put_le16(hdr->family_id, out + 12);
	pl_vtty_put_le16(hdr->op_code, out + 14);
	pl_vtty_put_le64(hdr->request_id, out + 16);
	pl_vtty_put_le64(hdr->session_id, out + 24);
	pl_vtty_put_le64(hdr->device_id, out + 32);
	pl_vtty_put_le32(hdr->generation, out + 40);
	pl_vtty_put_le32(hdr->event_seq, out + 44);
	pl_vtty_put_le32(hdr->deadline_ms, out + 48);
	pl_vtty_put_le32((u32)hdr->status, out + 52);
	pl_vtty_put_le32((u32)payload_len, out + 56);
	crc = pl_vtty_crc32_ieee(out, 60);
	pl_vtty_put_le32(crc, out + 60);

	if (payload_len > 0)
		memcpy(out + PL_VTTY_CONTRACT_HDR_SIZE, payload, payload_len);

	*out_written = PL_VTTY_CONTRACT_HDR_SIZE + payload_len;
	return PL_VTTY_STATUS_OK;
}

static inline unsigned int pl_vtty_crosswire_inputs(unsigned int peer_out,
						    unsigned int forced_in)
{
	unsigned int in = 0;

	if (peer_out & TIOCM_DTR)
		in |= TIOCM_DSR | TIOCM_CAR;
	if (peer_out & TIOCM_RTS)
		in |= TIOCM_CTS;
	in |= forced_in & (TIOCM_CTS | TIOCM_DSR | TIOCM_CAR | TIOCM_RNG);
	return in;
}

#endif /* _PL_VTTY_WIRE_H */
