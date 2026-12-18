# `pl_vtty` — Out-of-Tree Linux Virtual Null-Modem TTY Pair (`GPL-2.0-only`)

**License:** GNU General Public License v2.0 only ([`LICENSE`](LICENSE), `SPDX-License-Identifier: GPL-2.0-only`, `MODULE_LICENSE("GPL")`). This directory is licensed separately from the rest of the MIT-licensed repository because Linux kernel modules call `EXPORT_SYMBOL_GPL` TTY interfaces.

## Purpose

A Linux pseudo-terminal (`/dev/ptmx` -> `/dev/pts/*`) cannot carry hardware modem-control lines (`RTS`, `CTS`, `DTR`, `DSR`, `DCD`, `RI`), `TIOCMIWAIT`, `TIOCGICOUNT`, or UART line-error flags (`TTY_FRAME`, `TTY_PARITY`, `TTY_OVERRUN`, `TTY_BREAK`). `pl_vtty` provides paired virtual TTY devices (`/dev/plvtty0` <-> `/dev/plvtty1`, up to 4 pairs via `pairs=N`) with:

- Null-modem cross-wiring: `DTR -> DSR + DCD`, `RTS -> CTS`.
- `TIOCMGET`, `TIOCMSET`, `TCSBRK`/`TCSBRKP` (`break_ctl`), `TIOCMIWAIT`, and `TIOCGICOUNT`.
- `PL_VTTY_IOC_TRANSACT` (`_IOWR('P', 0x01, struct pl_vtty_ioctl_frame)`) carrying `PLK1` v1.0 wire frames (validated with IEEE 802.3 CRC-32 after `copy_from_user`) for `PL_OP_PING`, `PL_OP_DEVICE_REMOVE` (hot-unplug hangup of peer), `PL_SERIAL_OP_GET_MODEM_LINES`, `PL_SERIAL_OP_SET_MODEM_LINES` (forced `RI`/`CTS`/`DSR`/`DCD` injection), and `PL_SERIAL_OP_INJECT_ERROR`.
- Wire constants are defined locally in [`pl_vtty_uapi.h`](pl_vtty_uapi.h) and verified for exact numeric equality with `PeripheralLink-Contract` headers by [`test_pl_vtty_uapi.c`](test_pl_vtty_uapi.c).

## Building & Safety

> Load `pl_vtty.ko` **only inside a disposable Linux VM** (e.g., KVM guest rig).

```bash
make -C /lib/modules/$(uname -r)/build M=$PWD modules
# Optional KUnit test module (on kernels with CONFIG_KUNIT=y):
make -C /lib/modules/$(uname -r)/build M=$PWD PL_VTTY_BUILD_KUNIT=1 modules
# Static check with sparse:
make -C /lib/modules/$(uname -r)/build M=$PWD C=2 CHECK=sparse modules
```
