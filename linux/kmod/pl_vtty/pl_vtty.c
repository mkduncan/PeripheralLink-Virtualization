// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 Michael Duncan
 *
 * PeripheralLink Virtual Null-Modem TTY Pair Driver (pl_vtty).
 *
 * Exposes paired TTY devices (/dev/plvtty0 <-> /dev/plvtty1, up to 4 pairs)
 * carrying cross-wired modem-control lines (DTR -> DSR + DCD, RTS -> CTS),
 * break signaling, TIOCMIWAIT, TIOCGICOUNT, and Contract PLK1 IOCTL
 * bindings (PL_VTTY_IOC_TRANSACT) for error injection (framing, parity,
 * overrun, break) and synthetic RI/modem-line injection.
 */

#include <linux/errno.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/sched/signal.h>
#include <linux/serial.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/termios.h>
#include <linux/tty.h>
#include <linux/tty_driver.h>
#include <linux/tty_flip.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include "pl_vtty_uapi.h"
#include "pl_vtty_wire.h"

#define PL_VTTY_MAX_PAIRS	4u
#define PL_VTTY_WRITE_ROOM	4096u

static unsigned int pairs = 1u;
module_param(pairs, uint, 0444);
MODULE_PARM_DESC(pairs, "Number of null-modem TTY pairs (1..4, default 1)");

struct pl_vtty_pair;

struct pl_vtty_end {
	struct tty_port port;
	struct pl_vtty_pair *pair;
	struct pl_vtty_end *peer;
	unsigned int index;
	unsigned int out_lines;
	unsigned int forced_in;
	unsigned int open_count;
	bool unplugged;
	bool break_on;
	struct serial_icounter_struct icount;
	wait_queue_head_t msr_wait;
	u32 event_seq;
};

struct pl_vtty_pair {
	spinlock_t lock; /* protects both ends' state and modem lines */
	struct pl_vtty_end *end[2];
};

static struct tty_driver *pl_vtty_driver;
static struct pl_vtty_pair *pl_vtty_pairs;
static unsigned int pl_vtty_num_pairs;

static unsigned int pl_vtty_read_tiocm_locked(const struct pl_vtty_end *ep)
{
	unsigned int out = ep->out_lines & (TIOCM_DTR | TIOCM_RTS);
	unsigned int in = pl_vtty_crosswire_inputs(ep->peer->out_lines,
						   ep->forced_in);

	return out | in;
}

static void pl_vtty_update_icount_locked(struct pl_vtty_end *ep,
					 unsigned int old_in,
					 unsigned int new_in)
{
	unsigned int diff = old_in ^ new_in;

	if (!diff)
		return;
	if (diff & TIOCM_CTS)
		ep->icount.cts++;
	if (diff & TIOCM_DSR)
		ep->icount.dsr++;
	if (diff & TIOCM_RNG)
		ep->icount.rng++;
	if (diff & TIOCM_CAR)
		ep->icount.dcd++;
	wake_up_interruptible(&ep->msr_wait);
}

static u32 pl_vtty_tiocm_to_contract(unsigned int tiocm, bool break_on)
{
	u32 mask = 0;

	if (tiocm & TIOCM_DTR)
		mask |= PL_VTTY_MODEM_DTR;
	if (tiocm & TIOCM_RTS)
		mask |= PL_VTTY_MODEM_RTS;
	if (tiocm & TIOCM_CTS)
		mask |= PL_VTTY_MODEM_CTS;
	if (tiocm & TIOCM_DSR)
		mask |= PL_VTTY_MODEM_DSR;
	if (tiocm & TIOCM_CAR)
		mask |= PL_VTTY_MODEM_DCD;
	if (tiocm & TIOCM_RNG)
		mask |= PL_VTTY_MODEM_RI;
	if (break_on)
		mask |= PL_VTTY_MODEM_BREAK;
	return mask;
}

static int pl_vtty_open(struct tty_struct *tty, struct file *filp)
{
	unsigned int idx = tty->index;
	struct pl_vtty_pair *pair;
	struct pl_vtty_end *ep;
	unsigned long flags;
	unsigned int old_peer_in;
	unsigned int new_peer_in;

	if (idx >= pl_vtty_num_pairs * 2u)
		return -ENODEV;

	pair = &pl_vtty_pairs[idx / 2u];
	ep = pair->end[idx % 2u];
	tty->driver_data = ep;

	spin_lock_irqsave(&pair->lock, flags);
	if (ep->unplugged) {
		spin_unlock_irqrestore(&pair->lock, flags);
		return -ENODEV;
	}
	tty_port_tty_set(&ep->port, tty);
	if (ep->open_count == 0u) {
		old_peer_in = pl_vtty_crosswire_inputs(ep->out_lines,
						       ep->peer->forced_in);
		ep->out_lines |= TIOCM_DTR | TIOCM_RTS;
		new_peer_in = pl_vtty_crosswire_inputs(ep->out_lines,
						       ep->peer->forced_in);
		pl_vtty_update_icount_locked(ep->peer, old_peer_in,
					     new_peer_in);
	}
	ep->open_count++;
	spin_unlock_irqrestore(&pair->lock, flags);
	return 0;
}

static void pl_vtty_close(struct tty_struct *tty, struct file *filp)
{
	struct pl_vtty_end *ep = tty->driver_data;
	unsigned long flags;
	unsigned int old_peer_in;
	unsigned int new_peer_in;

	if (!ep)
		return;

	spin_lock_irqsave(&ep->pair->lock, flags);
	if (ep->open_count > 0u)
		ep->open_count--;
	if (ep->open_count == 0u) {
		old_peer_in = pl_vtty_crosswire_inputs(ep->out_lines,
						       ep->peer->forced_in);
		ep->out_lines &= ~(TIOCM_DTR | TIOCM_RTS);
		ep->break_on = false;
		new_peer_in = pl_vtty_crosswire_inputs(ep->out_lines,
						       ep->peer->forced_in);
		pl_vtty_update_icount_locked(ep->peer, old_peer_in,
					     new_peer_in);
		tty_port_tty_set(&ep->port, NULL);
	}
	spin_unlock_irqrestore(&ep->pair->lock, flags);
}

static void pl_vtty_hangup(struct tty_struct *tty)
{
	struct pl_vtty_end *ep = tty->driver_data;
	unsigned long flags;

	if (!ep)
		return;

	spin_lock_irqsave(&ep->pair->lock, flags);
	ep->open_count = 0u;
	ep->out_lines = 0u;
	ep->break_on = false;
	tty_port_tty_set(&ep->port, NULL);
	wake_up_interruptible(&ep->msr_wait);
	spin_unlock_irqrestore(&ep->pair->lock, flags);
}

static ssize_t pl_vtty_write(struct tty_struct *tty, const u8 *buf,
			     size_t count)
{
	struct pl_vtty_end *ep = tty->driver_data;
	struct pl_vtty_end *peer;
	unsigned long flags;
	size_t n = (size_t)count;
	size_t pushed = 0;

	if (!ep)
		return -ENODEV;
	if (n == 0)
		return 0;
	if (n > PL_VTTY_WRITE_ROOM)
		n = PL_VTTY_WRITE_ROOM;

	peer = ep->peer;
	spin_lock_irqsave(&ep->pair->lock, flags);
	if (ep->unplugged || peer->unplugged) {
		spin_unlock_irqrestore(&ep->pair->lock, flags);
		return -EIO;
	}
	if (peer->open_count > 0u) {
		pushed = tty_insert_flip_string(&peer->port, buf, n);
		if (pushed > 0)
			tty_flip_buffer_push(&peer->port);
		ep->icount.tx += (int)pushed;
		peer->icount.rx += (int)pushed;
	} else {
		pushed = n;
	}
	spin_unlock_irqrestore(&ep->pair->lock, flags);
	return pushed;
}

static unsigned int pl_vtty_write_room(struct tty_struct *tty)
{
	return PL_VTTY_WRITE_ROOM;
}

static unsigned int pl_vtty_chars_in_buffer(struct tty_struct *tty)
{
	return 0u;
}

static void pl_vtty_set_termios(struct tty_struct *tty,
				const struct ktermios *old)
{
	/* Accept requested line coding without hardware restrictions. */
}

static int pl_vtty_tiocmget(struct tty_struct *tty)
{
	struct pl_vtty_end *ep = tty->driver_data;
	unsigned long flags;
	int val;

	if (!ep)
		return -ENODEV;
	spin_lock_irqsave(&ep->pair->lock, flags);
	if (ep->unplugged) {
		spin_unlock_irqrestore(&ep->pair->lock, flags);
		return -ENODEV;
	}
	val = (int)pl_vtty_read_tiocm_locked(ep);
	spin_unlock_irqrestore(&ep->pair->lock, flags);
	return val;
}

static int pl_vtty_tiocmset(struct tty_struct *tty, unsigned int set,
			    unsigned int clear)
{
	struct pl_vtty_end *ep = tty->driver_data;
	unsigned long flags;
	unsigned int old_peer_in;
	unsigned int new_peer_in;

	if (!ep)
		return -ENODEV;
	spin_lock_irqsave(&ep->pair->lock, flags);
	if (ep->unplugged) {
		spin_unlock_irqrestore(&ep->pair->lock, flags);
		return -ENODEV;
	}
	old_peer_in = pl_vtty_crosswire_inputs(ep->out_lines,
					       ep->peer->forced_in);
	ep->out_lines |= set & (TIOCM_DTR | TIOCM_RTS);
	ep->out_lines &= ~(clear & (TIOCM_DTR | TIOCM_RTS));
	new_peer_in = pl_vtty_crosswire_inputs(ep->out_lines,
					       ep->peer->forced_in);
	pl_vtty_update_icount_locked(ep->peer, old_peer_in, new_peer_in);
	spin_unlock_irqrestore(&ep->pair->lock, flags);
	return 0;
}

static int pl_vtty_break_ctl(struct tty_struct *tty, int state)
{
	struct pl_vtty_end *ep = tty->driver_data;
	struct pl_vtty_end *peer;
	unsigned long flags;
	bool active = (state != 0);

	if (!ep)
		return -ENODEV;
	peer = ep->peer;
	spin_lock_irqsave(&ep->pair->lock, flags);
	if (ep->unplugged) {
		spin_unlock_irqrestore(&ep->pair->lock, flags);
		return -ENODEV;
	}
	ep->break_on = active;
	if (active) {
		peer->icount.brk++;
		if (peer->open_count > 0u) {
			tty_insert_flip_char(&peer->port, 0, TTY_BREAK);
			tty_flip_buffer_push(&peer->port);
		}
		wake_up_interruptible(&peer->msr_wait);
	}
	spin_unlock_irqrestore(&ep->pair->lock, flags);
	return 0;
}

static int pl_vtty_get_icount(struct tty_struct *tty,
			      struct serial_icounter_struct *icount)
{
	struct pl_vtty_end *ep = tty->driver_data;
	unsigned long flags;

	if (!ep)
		return -ENODEV;
	spin_lock_irqsave(&ep->pair->lock, flags);
	*icount = ep->icount;
	spin_unlock_irqrestore(&ep->pair->lock, flags);
	return 0;
}

static int pl_vtty_wait_msr(struct pl_vtty_end *ep, unsigned long mask)
{
	struct serial_icounter_struct prev;
	struct serial_icounter_struct cur;
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&ep->pair->lock, flags);
	prev = ep->icount;
	spin_unlock_irqrestore(&ep->pair->lock, flags);

	for (;;) {
		bool unplugged = false;

		ret = wait_event_interruptible(ep->msr_wait, ({
			bool changed;

			spin_lock_irqsave(&ep->pair->lock, flags);
			cur = ep->icount;
			unplugged = ep->unplugged;
			changed = unplugged ||
				  ((mask & TIOCM_RNG) && cur.rng != prev.rng) ||
				  ((mask & TIOCM_DSR) && cur.dsr != prev.dsr) ||
				  ((mask & TIOCM_CAR) && cur.dcd != prev.dcd) ||
				  ((mask & TIOCM_CTS) && cur.cts != prev.cts);
			spin_unlock_irqrestore(&ep->pair->lock, flags);
			changed;
		}));
		if (ret)
			return -ERESTARTSYS;
		if (unplugged)
			return -ENODEV;
		return 0;
	}
}

static int pl_vtty_handle_transact(struct pl_vtty_end *ep,
				   void __user *uarg)
{
	struct pl_vtty_ioctl_frame *fr;
	struct pl_vtty_hdr req;
	struct pl_vtty_hdr resp;
	const u8 *payload = NULL;
	size_t plen = 0;
	u8 reply[PL_VTTY_MAX_PAYLOAD_BYTES];
	size_t rlen = 0;
	size_t written = 0;
	struct tty_struct *hangup_tty = NULL;
	unsigned long flags;
	int st;
	int ret = 0;

	fr = kzalloc(sizeof(*fr), GFP_KERNEL);
	if (!fr)
		return -ENOMEM;

	if (copy_from_user(fr, uarg, sizeof(*fr))) {
		ret = -EFAULT;
		goto out_free;
	}
	if (fr->in_len > PL_VTTY_MAX_FRAME_BYTES) {
		ret = -EINVAL;
		goto out_free;
	}

	st = pl_vtty_decode_frame(fr->data, fr->in_len, &req, &payload, &plen);
	if (st != PL_VTTY_STATUS_OK) {
		ret = -EINVAL;
		goto out_free;
	}

	memset(&resp, 0, sizeof(resp));
	resp.ver_major = PL_VTTY_CONTRACT_VER_MAJOR;
	resp.ver_minor = PL_VTTY_CONTRACT_VER_MINOR;
	resp.flags = PL_VTTY_CFLAG_RESPONSE;
	resp.family_id = req.family_id;
	resp.op_code = req.op_code;
	resp.request_id = req.request_id;
	resp.session_id = req.session_id;
	resp.device_id = req.device_id;
	resp.status = PL_VTTY_STATUS_UNSUPPORTED;

	spin_lock_irqsave(&ep->pair->lock, flags);
	resp.event_seq = ++ep->event_seq;
	if (req.family_id == PL_VTTY_FAMILY_CONTROL) {
		if (req.op_code == PL_VTTY_OP_PING) {
			if (plen > 0 && payload)
				memcpy(reply, payload, plen);
			rlen = plen;
			resp.status = PL_VTTY_STATUS_OK;
		} else if (req.op_code == PL_VTTY_OP_DEVICE_REMOVE) {
			ep->peer->unplugged = true;
			wake_up_interruptible(&ep->peer->msr_wait);
			hangup_tty = tty_port_tty_get(&ep->peer->port);
			resp.status = PL_VTTY_STATUS_OK;
		}
	} else if (req.family_id == PL_VTTY_FAMILY_SERIAL) {
		if (req.op_code == PL_VTTY_SER_GET_MODEM_LINES) {
			unsigned int tiocm = pl_vtty_read_tiocm_locked(ep);
			u32 lines = pl_vtty_tiocm_to_contract(tiocm,
							      ep->break_on);

			pl_vtty_put_le32(lines, reply);
			pl_vtty_put_le32(0u, reply + 4);
			rlen = 8;
			resp.status = PL_VTTY_STATUS_OK;
		} else if (req.op_code == PL_VTTY_SER_SET_MODEM_LINES) {
			if (plen < 4 || !payload) {
				resp.status = PL_VTTY_STATUS_BUF_TOO_SMALL;
			} else {
				u32 mask = pl_vtty_get_le32(payload);
				unsigned int old_in;
				unsigned int new_in;
				unsigned int forced = 0;

				if (mask & PL_VTTY_MODEM_CTS)
					forced |= TIOCM_CTS;
				if (mask & PL_VTTY_MODEM_DSR)
					forced |= TIOCM_DSR;
				if (mask & PL_VTTY_MODEM_DCD)
					forced |= TIOCM_CAR;
				if (mask & PL_VTTY_MODEM_RI)
					forced |= TIOCM_RNG;
				old_in = pl_vtty_crosswire_inputs(ep->out_lines,
								  ep->peer->forced_in);
				ep->peer->forced_in = forced;
				new_in = pl_vtty_crosswire_inputs(ep->out_lines,
								  ep->peer->forced_in);
				pl_vtty_update_icount_locked(ep->peer, old_in,
							     new_in);
				resp.status = PL_VTTY_STATUS_OK;
			}
		} else if (req.op_code == PL_VTTY_SER_INJECT_ERROR) {
			if (plen < 4 || !payload) {
				resp.status = PL_VTTY_STATUS_BUF_TOO_SMALL;
			} else {
				u32 emask = pl_vtty_get_le32(payload);
				struct pl_vtty_end *peer = ep->peer;
				bool injected = false;

				if (emask & PL_VTTY_SERERR_FRAMING) {
					peer->icount.frame++;
					if (peer->open_count > 0u) {
						tty_insert_flip_char(&peer->port, 0, TTY_FRAME);
						injected = true;
					}
				}
				if (emask & PL_VTTY_SERERR_PARITY) {
					peer->icount.parity++;
					if (peer->open_count > 0u) {
						tty_insert_flip_char(&peer->port, 0, TTY_PARITY);
						injected = true;
					}
				}
				if (emask & PL_VTTY_SERERR_OVERRUN) {
					peer->icount.overrun++;
					if (peer->open_count > 0u) {
						tty_insert_flip_char(&peer->port, 0, TTY_OVERRUN);
						injected = true;
					}
				}
				if (emask & PL_VTTY_SERERR_BREAK) {
					peer->icount.brk++;
					if (peer->open_count > 0u) {
						tty_insert_flip_char(&peer->port, 0, TTY_BREAK);
						injected = true;
					}
				}
				if (injected)
					tty_flip_buffer_push(&peer->port);
				resp.status = PL_VTTY_STATUS_OK;
			}
		}
	}
	spin_unlock_irqrestore(&ep->pair->lock, flags);

	if (hangup_tty) {
		tty_vhangup(hangup_tty);
		tty_kref_put(hangup_tty);
	}

	st = pl_vtty_encode_frame(&resp, rlen ? reply : NULL, rlen,
				  fr->data, sizeof(fr->data), &written);
	if (st != PL_VTTY_STATUS_OK) {
		ret = -EMSGSIZE;
		goto out_free;
	}
	fr->out_len = (u32)written;
	if (copy_to_user(uarg, fr, sizeof(*fr)))
		ret = -EFAULT;

out_free:
	kfree(fr);
	return ret;
}

static int pl_vtty_ioctl(struct tty_struct *tty, unsigned int cmd,
			 unsigned long arg)
{
	struct pl_vtty_end *ep = tty->driver_data;

	if (!ep)
		return -ENODEV;

	switch (cmd) {
	case TIOCMIWAIT:
		return pl_vtty_wait_msr(ep, arg);
	case PL_VTTY_IOC_TRANSACT:
		return pl_vtty_handle_transact(ep, (void __user *)arg);
	default:
		return -ENOIOCTLCMD;
	}
}

static const struct tty_port_operations pl_vtty_port_ops = {};

static const struct tty_operations pl_vtty_ops = {
	.open = pl_vtty_open,
	.close = pl_vtty_close,
	.hangup = pl_vtty_hangup,
	.write = pl_vtty_write,
	.write_room = pl_vtty_write_room,
	.chars_in_buffer = pl_vtty_chars_in_buffer,
	.set_termios = pl_vtty_set_termios,
	.tiocmget = pl_vtty_tiocmget,
	.tiocmset = pl_vtty_tiocmset,
	.break_ctl = pl_vtty_break_ctl,
	.get_icount = pl_vtty_get_icount,
	.ioctl = pl_vtty_ioctl,
};

static int __init pl_vtty_init(void)
{
	struct tty_driver *drv;
	unsigned int total;
	unsigned int i;
	int ret;

	if (pairs == 0u || pairs > PL_VTTY_MAX_PAIRS)
		return -EINVAL;

	pl_vtty_num_pairs = pairs;
	total = pl_vtty_num_pairs * 2u;

	pl_vtty_pairs = kcalloc(pl_vtty_num_pairs, sizeof(*pl_vtty_pairs),
				GFP_KERNEL);
	if (!pl_vtty_pairs)
		return -ENOMEM;

	drv = tty_alloc_driver(total, TTY_DRIVER_REAL_RAW |
			       TTY_DRIVER_DYNAMIC_DEV);
	if (IS_ERR(drv)) {
		ret = PTR_ERR(drv);
		goto err_free_pairs;
	}

	drv->owner = THIS_MODULE;
	drv->driver_name = "pl_vtty";
	drv->name = "plvtty";
	drv->type = TTY_DRIVER_TYPE_SERIAL;
	drv->subtype = SERIAL_TYPE_NORMAL;
	drv->flags = TTY_DRIVER_REAL_RAW | TTY_DRIVER_DYNAMIC_DEV;
	drv->init_termios = tty_std_termios;
	drv->init_termios.c_cflag = B115200 | CS8 | CREAD | HUPCL | CLOCAL;
	drv->init_termios.c_iflag = 0;
	drv->init_termios.c_oflag = 0;
	drv->init_termios.c_lflag = 0;
	tty_set_operations(drv, &pl_vtty_ops);

	for (i = 0; i < pl_vtty_num_pairs; ++i) {
		struct pl_vtty_pair *p = &pl_vtty_pairs[i];

		spin_lock_init(&p->lock);
		p->end[0] = kzalloc(sizeof(*p->end[0]), GFP_KERNEL);
		p->end[1] = kzalloc(sizeof(*p->end[1]), GFP_KERNEL);
		if (!p->end[0] || !p->end[1]) {
			kfree(p->end[0]);
			kfree(p->end[1]);
			p->end[0] = NULL;
			p->end[1] = NULL;
			ret = -ENOMEM;
			goto err_destroy_ports;
		}
		p->end[0]->pair = p;
		p->end[0]->peer = p->end[1];
		p->end[0]->index = i * 2u;
		init_waitqueue_head(&p->end[0]->msr_wait);
		tty_port_init(&p->end[0]->port);
		p->end[0]->port.ops = &pl_vtty_port_ops;
		tty_port_link_device(&p->end[0]->port, drv, i * 2u);

		p->end[1]->pair = p;
		p->end[1]->peer = p->end[0];
		p->end[1]->index = i * 2u + 1u;
		init_waitqueue_head(&p->end[1]->msr_wait);
		tty_port_init(&p->end[1]->port);
		p->end[1]->port.ops = &pl_vtty_port_ops;
		tty_port_link_device(&p->end[1]->port, drv, i * 2u + 1u);
	}

	ret = tty_register_driver(drv);
	if (ret)
		goto err_destroy_ports;

	for (i = 0; i < total; ++i) {
		struct pl_vtty_end *ep = pl_vtty_pairs[i / 2u].end[i % 2u];
		struct device *dev;

		dev = tty_port_register_device(&ep->port, drv, i, NULL);
		if (IS_ERR(dev)) {
			ret = PTR_ERR(dev);
			while (i > 0) {
				--i;
				tty_unregister_device(drv, i);
			}
			goto err_unreg_driver;
		}
	}

	pl_vtty_driver = drv;
	return 0;

err_unreg_driver:
	tty_unregister_driver(drv);
err_destroy_ports:
	for (i = 0; i < total; ++i) {
		struct pl_vtty_end *ep = pl_vtty_pairs[i / 2u].end[i % 2u];

		if (ep) {
			tty_port_destroy(&ep->port);
			kfree(ep);
		}
	}
	tty_driver_kref_put(drv);
err_free_pairs:
	kfree(pl_vtty_pairs);
	pl_vtty_pairs = NULL;
	pl_vtty_num_pairs = 0u;
	return ret;
}

static void __exit pl_vtty_exit(void)
{
	unsigned int total = pl_vtty_num_pairs * 2u;
	unsigned int i;

	for (i = 0; i < total; ++i) {
		struct pl_vtty_end *ep = pl_vtty_pairs[i / 2u].end[i % 2u];
		struct tty_struct *tty;
		unsigned long flags;

		spin_lock_irqsave(&ep->pair->lock, flags);
		ep->unplugged = true;
		wake_up_interruptible(&ep->msr_wait);
		tty = tty_port_tty_get(&ep->port);
		spin_unlock_irqrestore(&ep->pair->lock, flags);

		if (tty) {
			tty_vhangup(tty);
			tty_kref_put(tty);
		}
		tty_unregister_device(pl_vtty_driver, i);
	}

	tty_unregister_driver(pl_vtty_driver);
	for (i = 0; i < total; ++i) {
		struct pl_vtty_end *ep = pl_vtty_pairs[i / 2u].end[i % 2u];

		tty_port_destroy(&ep->port);
		kfree(ep);
	}
	tty_driver_kref_put(pl_vtty_driver);
	kfree(pl_vtty_pairs);
	pl_vtty_driver = NULL;
	pl_vtty_pairs = NULL;
	pl_vtty_num_pairs = 0u;
}

module_init(pl_vtty_init);
module_exit(pl_vtty_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Michael Duncan");
MODULE_DESCRIPTION("PeripheralLink virtual null-modem TTY pair driver");
