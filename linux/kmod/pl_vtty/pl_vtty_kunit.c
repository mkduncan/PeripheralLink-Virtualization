// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 Michael Duncan
 *
 * KUnit tests for pl_vtty PLK1 wire validation and null-modem signal mapping.
 */

#include <kunit/test.h>
#include <linux/module.h>
#include <linux/termios.h>

#include "pl_vtty_wire.h"

static void pl_vtty_test_crc32(struct kunit *test)
{
	static const u8 vec[] = "123456789";

	KUNIT_EXPECT_EQ(test, pl_vtty_crc32_ieee(vec, 9), 0xCBF43926u);
	KUNIT_EXPECT_EQ(test, pl_vtty_crc32_ieee(NULL, 4), 0u);
}

static void pl_vtty_test_frame_roundtrip_and_reject(struct kunit *test)
{
	static const u8 msg[] = "vtty-ping";
	struct pl_vtty_hdr in = {};
	struct pl_vtty_hdr out = {};
	u8 buf[PL_VTTY_MAX_FRAME_BYTES];
	const u8 *pay = NULL;
	size_t plen = 0;
	size_t written = 0;

	in.family_id = PL_VTTY_FAMILY_CONTROL;
	in.op_code = PL_VTTY_OP_PING;
	in.request_id = 42;
	in.session_id = 7;

	KUNIT_ASSERT_EQ(test,
			pl_vtty_encode_frame(&in, msg, 9, buf, sizeof(buf),
					     &written),
			PL_VTTY_STATUS_OK);
	KUNIT_ASSERT_EQ(test, written, PL_VTTY_CONTRACT_HDR_SIZE + 9u);
	KUNIT_ASSERT_EQ(test,
			pl_vtty_decode_frame(buf, written, &out, &pay, &plen),
			PL_VTTY_STATUS_OK);
	KUNIT_EXPECT_EQ(test, out.request_id, 42ull);
	KUNIT_EXPECT_EQ(test, plen, (size_t)9);
	KUNIT_EXPECT_MEMEQ(test, pay, msg, 9);

	/* Corrupt CRC */
	buf[60] ^= 0x01u;
	KUNIT_EXPECT_EQ(test,
			pl_vtty_decode_frame(buf, written, &out, &pay, &plen),
			PL_VTTY_STATUS_BAD_CHECKSUM);
	buf[60] ^= 0x01u;

	/* Corrupt magic */
	buf[0] ^= 0xFFu;
	KUNIT_EXPECT_EQ(test,
			pl_vtty_decode_frame(buf, written, &out, &pay, &plen),
			PL_VTTY_STATUS_BAD_MAGIC);
	buf[0] ^= 0xFFu;

	/* Truncated buffer */
	KUNIT_EXPECT_EQ(test,
			pl_vtty_decode_frame(buf, written - 1, &out, &pay,
					     &plen),
			PL_VTTY_STATUS_OVERFLOW);

	/* Short header */
	KUNIT_EXPECT_EQ(test,
			pl_vtty_decode_frame(buf, 16, &out, &pay, &plen),
			PL_VTTY_STATUS_BUF_TOO_SMALL);
}

static void pl_vtty_test_crosswire(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, pl_vtty_crosswire_inputs(0, 0), 0u);
	KUNIT_EXPECT_EQ(test, pl_vtty_crosswire_inputs(TIOCM_DTR, 0),
			(unsigned int)(TIOCM_DSR | TIOCM_CAR));
	KUNIT_EXPECT_EQ(test, pl_vtty_crosswire_inputs(TIOCM_RTS, 0),
			(unsigned int)TIOCM_CTS);
	KUNIT_EXPECT_EQ(test,
			pl_vtty_crosswire_inputs(TIOCM_DTR | TIOCM_RTS,
						 TIOCM_RNG | TIOCM_DTR),
			(unsigned int)(TIOCM_DSR | TIOCM_CAR | TIOCM_CTS |
				       TIOCM_RNG));
}

static struct kunit_case pl_vtty_test_cases[] = {
	KUNIT_CASE(pl_vtty_test_crc32),
	KUNIT_CASE(pl_vtty_test_frame_roundtrip_and_reject),
	KUNIT_CASE(pl_vtty_test_crosswire),
	{}
};

static struct kunit_suite pl_vtty_test_suite = {
	.name = "pl_vtty",
	.test_cases = pl_vtty_test_cases,
};

kunit_test_suite(pl_vtty_test_suite);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Michael Duncan");
MODULE_DESCRIPTION("KUnit tests for pl_vtty");
