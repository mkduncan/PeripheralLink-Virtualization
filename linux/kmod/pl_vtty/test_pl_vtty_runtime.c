/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * In-guest runtime verification for pl_vtty.ko (loaded with pairs=2).
 * Exercises bidirectional data, DTR->DSR+DCD / RTS->CTS cross-wiring,
 * TIOCMIWAIT, break signaling, TIOCGICOUNT, PLK1 PL_VTTY_IOC_TRANSACT
 * (PING, RI/modem override, error injection, bad-CRC rejection),
 * concurrent stress, and hot-unplug hangup on pair 1 (/dev/plvtty2,/dev/plvtty3).
 */

#define _DEFAULT_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/serial.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include "pl_contract/pl_contract_wire.h"
#include "pl_vtty_uapi.h"

#define CHECK(c) do { \
	if (!(c)) { \
		fprintf(stderr, "FAIL %s:%d: %s (errno=%d)\n", \
			__FILE__, __LINE__, #c, errno); \
		exit(1); \
	} \
} while (0)

static int open_raw(const char *path)
{
	struct termios tio;
	int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);

	CHECK(fd >= 0);
	CHECK(tcgetattr(fd, &tio) == 0);
	cfmakeraw(&tio);
	tio.c_cflag |= CLOCAL | CREAD;
	CHECK(cfsetispeed(&tio, B115200) == 0);
	CHECK(cfsetospeed(&tio, B115200) == 0);
	CHECK(tcsetattr(fd, TCSANOW, &tio) == 0);
	return fd;
}

static int do_transact(int fd, uint16_t fam, uint16_t op, uint64_t rid,
		       const uint8_t *pay, size_t plen,
		       PlContractHeader *resp, uint8_t *rpay, size_t *rplen)
{
	struct pl_vtty_ioctl_frame fr;
	PlContractHeader req;
	size_t written = 0;
	const uint8_t *outp = NULL;
	size_t outl = 0;

	memset(&fr, 0, sizeof(fr));
	pl_contract_header_init(&req, fam, op, rid, 1u, 1u);
	CHECK(pl_contract_encode_frame(&req, pay, plen, fr.data,
				       sizeof(fr.data), &written) == PL_CSTATUS_OK);
	fr.in_len = (uint32_t)written;
	if (ioctl(fd, PL_VTTY_IOC_TRANSACT, &fr) != 0)
		return -1;
	CHECK(pl_contract_validate_frame(fr.data, fr.out_len, resp,
					 &outp, &outl) == PL_CSTATUS_OK);
	if (rpay && rplen) {
		CHECK(outl <= *rplen);
		if (outl > 0)
			memcpy(rpay, outp, outl);
		*rplen = outl;
	}
	return 0;
}

struct wait_arg {
	int fd;
	int rc;
};

static void *wait_cts_thread(void *p)
{
	struct wait_arg *wa = (struct wait_arg *)p;

	wa->rc = ioctl(wa->fd, TIOCMIWAIT, TIOCM_CTS);
	return NULL;
}

static void *stress_writer(void *p)
{
	int fd = *(int *)p;
	const char msg[] = "STRESS";
	int i;

	for (i = 0; i < 400; ++i) {
		int bits = (i & 1) ? TIOCM_RTS : 0;
		ssize_t n = write(fd, msg, 6);

		(void)n;
		(void)ioctl(fd, TIOCMSET, &bits);
	}
	return NULL;
}

int main(void)
{
	int fd0, fd1, fd2, fd3;
	int bits = 0;
	int m = 0;
	char buf[64];
	ssize_t n;
	struct serial_icounter_struct ic0, ic1;
	struct wait_arg wa;
	pthread_t th, s1, s2;
	PlContractHeader resp;
	uint8_t rpay[64];
	size_t rplen;
	uint8_t arg4[4];
	struct pl_vtty_ioctl_frame bad;
	const uint8_t ping[] = "pl-vtty-ok";
	int i;

	fd0 = open_raw("/dev/plvtty0");
	fd1 = open_raw("/dev/plvtty1");

	/* 1. Bidirectional data */
	CHECK(write(fd0, "HELLO", 5) == 5);
	for (i = 0; i < 50; ++i) {
		n = read(fd1, buf, sizeof(buf));
		if (n > 0)
			break;
		usleep(10000);
	}
	CHECK(n == 5 && memcmp(buf, "HELLO", 5) == 0);

	CHECK(write(fd1, "WORLD", 5) == 5);
	for (i = 0; i < 50; ++i) {
		n = read(fd0, buf, sizeof(buf));
		if (n > 0)
			break;
		usleep(10000);
	}
	CHECK(n == 5 && memcmp(buf, "WORLD", 5) == 0);

	/* 2. Null-modem cross-wiring: DTR->DSR+DCD, RTS->CTS */
	bits = 0;
	CHECK(ioctl(fd0, TIOCMSET, &bits) == 0);
	CHECK(ioctl(fd1, TIOCMGET, &m) == 0);
	CHECK((m & (TIOCM_CTS | TIOCM_DSR | TIOCM_CAR | TIOCM_RNG)) == 0);

	bits = TIOCM_DTR;
	CHECK(ioctl(fd0, TIOCMBIS, &bits) == 0);
	CHECK(ioctl(fd1, TIOCMGET, &m) == 0);
	CHECK((m & TIOCM_DSR) && (m & TIOCM_CAR) && !(m & TIOCM_CTS));

	/* 3. TIOCMIWAIT wakes on RTS -> CTS edge */
	wa.fd = fd1;
	wa.rc = -99;
	CHECK(pthread_create(&th, NULL, wait_cts_thread, &wa) == 0);
	usleep(50000);
	bits = TIOCM_RTS;
	CHECK(ioctl(fd0, TIOCMBIS, &bits) == 0);
	CHECK(pthread_join(th, NULL) == 0);
	CHECK(wa.rc == 0);
	CHECK(ioctl(fd1, TIOCMGET, &m) == 0);
	CHECK((m & TIOCM_CTS) != 0);

	/* 4. Break signaling */
	CHECK(ioctl(fd1, TIOCGICOUNT, &ic0) == 0);
	CHECK(ioctl(fd0, TCSBRK, 0) == 0);
	CHECK(ioctl(fd1, TIOCGICOUNT, &ic1) == 0);
	CHECK(ic1.brk > ic0.brk);

	/* 5. PLK1 IOCTL: PING, SET/GET_MODEM_LINES (RI), INJECT_ERROR, bad CRC */
	rplen = sizeof(rpay);
	CHECK(do_transact(fd0, PL_FAMILY_CONTROL, PL_OP_PING, 1u,
			  ping, 10u, &resp, rpay, &rplen) == 0);
	CHECK(resp.status == PL_CSTATUS_OK && rplen == 10u &&
	      memcmp(rpay, ping, 10u) == 0);

	pl_le32_write(arg4, PL_MODEM_RI);
	rplen = sizeof(rpay);
	CHECK(do_transact(fd0, PL_FAMILY_SERIAL, PL_SERIAL_OP_SET_MODEM_LINES,
			  2u, arg4, 4u, &resp, rpay, &rplen) == 0);
	CHECK(resp.status == PL_CSTATUS_OK);
	CHECK(ioctl(fd1, TIOCMGET, &m) == 0);
	CHECK((m & TIOCM_RNG) != 0);

	rplen = sizeof(rpay);
	CHECK(do_transact(fd1, PL_FAMILY_SERIAL, PL_SERIAL_OP_GET_MODEM_LINES,
			  3u, NULL, 0u, &resp, rpay, &rplen) == 0);
	CHECK(resp.status == PL_CSTATUS_OK && rplen == 8u &&
	      (pl_le32_read(rpay) & PL_MODEM_RI) != 0);

	CHECK(ioctl(fd1, TIOCGICOUNT, &ic0) == 0);
	pl_le32_write(arg4, PL_SERERR_FRAMING | PL_SERERR_PARITY |
			    PL_SERERR_OVERRUN | PL_SERERR_BREAK);
	rplen = sizeof(rpay);
	CHECK(do_transact(fd0, PL_FAMILY_SERIAL, PL_SERIAL_OP_INJECT_ERROR,
			  4u, arg4, 4u, &resp, rpay, &rplen) == 0);
	CHECK(resp.status == PL_CSTATUS_OK);
	CHECK(ioctl(fd1, TIOCGICOUNT, &ic1) == 0);
	CHECK(ic1.frame == ic0.frame + 1 && ic1.parity == ic0.parity + 1 &&
	      ic1.overrun == ic0.overrun + 1 && ic1.brk == ic0.brk + 1);

	memset(&bad, 0xAA, sizeof(bad));
	bad.in_len = 64u;
	CHECK(ioctl(fd0, PL_VTTY_IOC_TRANSACT, &bad) == -1 && errno == EINVAL);

	/* 6. Concurrent stress */
	CHECK(pthread_create(&s1, NULL, stress_writer, &fd0) == 0);
	CHECK(pthread_create(&s2, NULL, stress_writer, &fd1) == 0);
	CHECK(pthread_join(s1, NULL) == 0);
	CHECK(pthread_join(s2, NULL) == 0);
	tcflush(fd0, TCIOFLUSH);
	tcflush(fd1, TCIOFLUSH);

	close(fd0);
	close(fd1);

	/* 7. Hot-unplug on pair 1 (/dev/plvtty2 -> hangup /dev/plvtty3) */
	fd2 = open_raw("/dev/plvtty2");
	fd3 = open_raw("/dev/plvtty3");
	rplen = sizeof(rpay);
	CHECK(do_transact(fd2, PL_FAMILY_CONTROL, PL_OP_DEVICE_REMOVE,
			  5u, NULL, 0u, &resp, rpay, &rplen) == 0);
	CHECK(resp.status == PL_CSTATUS_OK);
	CHECK(ioctl(fd3, TIOCMGET, &m) == -1 && (errno == EIO || errno == ENODEV));
	close(fd2);
	close(fd3);
	CHECK(open("/dev/plvtty3", O_RDWR | O_NOCTTY | O_NONBLOCK) == -1 &&
	      errno == ENODEV);

	printf("PL_VTTY_RUNTIME_OK: data, DTR/DSR/DCD, RTS/CTS, TIOCMIWAIT, break, RI, errors, bad-CRC, stress, hot-unplug passed.\n");
	return 0;
}
