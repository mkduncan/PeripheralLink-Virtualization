#!/usr/bin/env python3
"""
Two-port L2 Ethernet frame switch for bridging two Windows Server 2025 Eval
guests running pl_vnet + packaged PeripheralLink SDK pl-cli.exe.

Wire framing on each port:
  uint32_be frame_length (14..1518) + raw Ethernet frame bytes

Preserves all Ethernet frames verbatim (including real ARP 0x0806 Request/Reply).
Optionally plants deterministic loss (--loss-pct 5 drops seq % 20 == 7 on A->B
IPv4/UDP frames matching --udp-port) and writes exact dropped sequence numbers
to --drop-log <json>.

Stdlib-only and Python 3.9+ compatible.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import signal
import socket
import struct
import sys
import tempfile
import threading
import time
from pathlib import Path

FRAME_HDR = struct.Struct(">I")
MAX_FRAME_BYTES = 1518
MIN_FRAME_BYTES = 14
UDP_MAGIC = 0x504C  # 'PL'
TOTAL_DATAGRAMS = 1000


def encode_datagram_payload(seq: int) -> bytes:
    """
    Canonical 1,000-datagram payload encoder (seq 0..999):
      seq=0 -> 1 byte  ([0])
      seq=1 -> 2 bytes ([1, 1])
      seq=2 -> 3 bytes ([2, 2, 2])
      seq=3..999 -> 4..1472 bytes starting with >HH (0x504C, seq), seq=999 has len 1472.
    Every sequence number is uniquely recoverable from payload bytes alone.
    """
    if seq < 0 or seq >= TOTAL_DATAGRAMS:
        raise ValueError(f"seq out of range 0..{TOTAL_DATAGRAMS - 1}: {seq}")
    if seq == 0:
        return b"\x00"
    if seq == 1:
        return b"\x01\x01"
    if seq == 2:
        return b"\x02\x02\x02"
    target_len = 4 + ((seq - 3) * (1472 - 4)) // (TOTAL_DATAGRAMS - 4)
    if seq == TOTAL_DATAGRAMS - 1:
        target_len = 1472
    hdr = struct.pack(">HH", UDP_MAGIC, seq)
    pad_len = target_len - 4
    if pad_len <= 0:
        return hdr
    pad = bytes(((seq * 31 + i * 17 + 7) & 0xFF) for i in range(pad_len))
    return hdr + pad


def decode_datagram_seq(payload: bytes) -> int | None:
    n = len(payload)
    if n == 1 and payload == b"\x00":
        return 0
    if n == 2 and payload == b"\x01\x01":
        return 1
    if n == 3 and payload == b"\x02\x02\x02":
        return 2
    if n >= 4:
        magic, seq = struct.unpack_from(">HH", payload, 0)
        if magic == UDP_MAGIC and 3 <= seq < TOTAL_DATAGRAMS:
            return seq
    return None


def _parse_udp_info(frame: bytes) -> tuple[int, bytes] | None:
    if len(frame) < 14 + 20 + 8:
        return None
    ethertype = (frame[12] << 8) | frame[13]
    if ethertype != 0x0800:
        return None
    ip = frame[14:]
    if (ip[0] >> 4) != 4:
        return None
    ihl = (ip[0] & 0x0F) * 4
    if ihl < 20 or ip[9] != 17 or len(ip) < ihl + 8:
        return None
    udp = ip[ihl:]
    dst_port = (udp[2] << 8) | udp[3]
    udp_len = (udp[4] << 8) | udp[5]
    if udp_len < 8 or len(udp) < udp_len:
        return None
    return dst_port, udp[8:udp_len]


def _parse_arp_op(frame: bytes) -> int | None:
    if len(frame) < 14 + 28:
        return None
    if frame[12] == 0x08 and frame[13] == 0x06:
        return (frame[14 + 6] << 8) | frame[14 + 7]
    return None


def recv_exact(sock: socket.socket, n: int, stop_ev: threading.Event | None = None) -> bytes | None:
    buf = bytearray()
    while len(buf) < n:
        if stop_ev is not None and stop_ev.is_set():
            return None
        try:
            chunk = sock.recv(n - len(buf))
        except socket.timeout:
            continue
        if not chunk:
            return None
        buf.extend(chunk)
    return bytes(buf)


def send_frame(sock: socket.socket, frame: bytes) -> None:
    sock.sendall(FRAME_HDR.pack(len(frame)) + frame)


def recv_frame(sock: socket.socket, stop_ev: threading.Event | None = None) -> bytes | None:
    hdr = recv_exact(sock, FRAME_HDR.size, stop_ev)
    if hdr is None:
        return None
    (flen,) = FRAME_HDR.unpack(hdr)
    if flen < MIN_FRAME_BYTES or flen > MAX_FRAME_BYTES:
        raise ValueError(f"invalid Ethernet frame length: {flen}")
    return recv_exact(sock, flen, stop_ev)


def parse_swap_starts(raw: str) -> frozenset[int]:
    if not raw or not raw.strip():
        return frozenset()
    vals: set[int] = set()
    for tok in raw.split(","):
        tok = tok.strip()
        if not tok:
            continue
        s = int(tok, 10)
        if s < 0 or s >= TOTAL_DATAGRAMS - 1:
            raise ValueError(f"swap start seq out of range 0..{TOTAL_DATAGRAMS - 2}: {s}")
        if s in vals:
            raise ValueError(f"duplicate swap start seq: {s}")
        vals.add(s)
    for s in vals:
        if (s + 1) in vals:
            raise ValueError(f"overlapping adjacent swap starts: {s} and {s + 1}")
    return frozenset(vals)


def find_inversions(seqs: list[int]) -> list[list[int]]:
    invs: list[list[int]] = []
    n = len(seqs)
    for i in range(n):
        si = seqs[i]
        for j in range(i + 1, n):
            sj = seqs[j]
            if si > sj:
                invs.append([sj, si])
    invs.sort()
    return invs


def _framed_sha256_bytes(items: list[bytes]) -> str:
    h = hashlib.sha256()
    for p in items:
        h.update(struct.pack(">I", len(p)))
        h.update(p)
    return h.hexdigest()


class L2Bridge:
    def __init__(
        self,
        loss_pct: int = 0,
        udp_port: int = 19101,
        udp_port_ba: int = 19201,
        reorder_pairs_ab: frozenset[int] = frozenset(),
        reorder_pairs_ba: frozenset[int] = frozenset(),
        drop_log_path: Path | None = None,
        measure_trials: bool = False,
        trial_log_dir: Path | None = None,
        trial_mark_port: int = 19105,
    ) -> None:
        self.loss_pct = loss_pct
        self.udp_port = udp_port
        self.udp_port_ba = udp_port_ba
        self.reorder_pairs_ab = reorder_pairs_ab
        self.reorder_pairs_ba = reorder_pairs_ba
        self.drop_log_path = drop_log_path
        self.measure_trials = measure_trials
        self.trial_log_dir = trial_log_dir
        self.trial_mark_port = trial_mark_port
        self.lock = threading.Lock()
        self._seen_data_seqs_ab: set[int] = set()
        self._seen_data_seqs_ba: set[int] = set()
        self._t0: float | None = None
        self._last_data_t: dict[str, float | None] = {"a_to_b": None, "b_to_a": None}
        self._last_data_seq: dict[str, int | None] = {"a_to_b": None, "b_to_a": None}
        self._max_interarrival_ms: dict[str, float] = {"a_to_b": 0.0, "b_to_a": 0.0}
        self._gap_events: dict[str, list[dict]] = {"a_to_b": [], "b_to_a": []}
        self._arp_events: list[dict] = []
        self._trial_arp_requests = 0
        self._trial_arp_replies = 0
        self._trial_frames_a_to_b = 0
        self._trial_frames_b_to_a = 0
        self._trial_seen_data_seqs_ab: set[int] = set()
        self._completed_trials: set[int] = set()
        self.trial_records: list[dict] = []
        self.stats: dict = {
            "loss_pct": loss_pct,
            "udp_port": udp_port,
            "udp_port_ba": udp_port_ba,
            "frames_a_to_b": 0,
            "frames_b_to_a": 0,
            "arp_requests": 0,
            "arp_replies": 0,
            "udp_frames_a_to_b": 0,
            "udp_frames_b_to_a": 0,
            "dropped_seqs": [],
            "swapped_pairs_a_to_b": [],
            "swapped_pairs_b_to_a": [],
        }

    def _finalize_trial_locked(self, trial_num: int) -> None:
        if trial_num < 1 or trial_num in self._completed_trials:
            return
        self._completed_trials.add(trial_num)
        seen = self._trial_seen_data_seqs_ab
        rec = {
            "trial": trial_num,
            "arp_requests": self._trial_arp_requests,
            "arp_replies": self._trial_arp_replies,
            "frames_a_to_b": self._trial_frames_a_to_b,
            "frames_b_to_a": self._trial_frames_b_to_a,
            "data_udp_seen_a_to_b": len(seen),
            "data_udp_missing_at_bridge": (
                sorted(set(range(TOTAL_DATAGRAMS)) - seen) if seen else []
            ),
        }
        self.trial_records.append(rec)
        if self.trial_log_dir is not None:
            self.trial_log_dir.mkdir(parents=True, exist_ok=True)
            tpath = self.trial_log_dir / f"trial-{trial_num:03d}.json"
            tpath.write_text(json.dumps(rec, indent=2) + "\n", encoding="utf-8")
        self._trial_arp_requests = 0
        self._trial_arp_replies = 0
        self._trial_frames_a_to_b = 0
        self._trial_frames_b_to_a = 0
        self._trial_seen_data_seqs_ab = set()

    def _record_frame_meta(self, direction: str, frame: bytes) -> tuple[int | None, int | None]:
        now = time.monotonic()
        arp_op = _parse_arp_op(frame)
        if arp_op == 1:
            with self.lock:
                self.stats["arp_requests"] += 1
                if self.measure_trials:
                    self._trial_arp_requests += 1
                if len(self._arp_events) < 64:
                    t_rel = round((now - self._t0) * 1000.0, 1) if self._t0 is not None else 0.0
                    self._arp_events.append({"dir": direction, "op": 1, "t_rel_ms": t_rel})
        elif arp_op == 2:
            with self.lock:
                self.stats["arp_replies"] += 1
                if self.measure_trials:
                    self._trial_arp_replies += 1
                if len(self._arp_events) < 64:
                    t_rel = round((now - self._t0) * 1000.0, 1) if self._t0 is not None else 0.0
                    self._arp_events.append({"dir": direction, "op": 2, "t_rel_ms": t_rel})

        uinfo = _parse_udp_info(frame)
        if uinfo is None:
            return None, None
        dst_port, payload = uinfo
        udp_stat = "udp_frames_a_to_b" if direction == "a_to_b" else "udp_frames_b_to_a"
        with self.lock:
            self.stats[udp_stat] += 1
        if self.measure_trials and dst_port == self.trial_mark_port:
            try:
                txt = payload.decode("ascii").strip()
            except UnicodeDecodeError:
                txt = ""
            if txt.startswith("TRIAL_END:"):
                num_s = txt.split(":", 1)[1].strip()
                if num_s.isdigit():
                    with self.lock:
                        self._finalize_trial_locked(int(num_s))
            return dst_port, None
        target_port = self.udp_port if direction == "a_to_b" else self.udp_port_ba
        if dst_port != target_port:
            return dst_port, None
        seq = decode_datagram_seq(payload)
        if seq is not None:
            swap_starts = self.reorder_pairs_ab if direction == "a_to_b" else self.reorder_pairs_ba
            with self.lock:
                t_rel = round((now - self._t0) * 1000.0, 1) if self._t0 is not None else 0.0
                prev_t = self._last_data_t[direction]
                dt_ms = round((now - prev_t) * 1000.0, 1) if prev_t is not None else 0.0
                if prev_t is not None and dt_ms > self._max_interarrival_ms[direction]:
                    self._max_interarrival_ms[direction] = dt_ms
                prev_seq = self._last_data_seq[direction]
                if (
                    prev_seq is not None
                    and seq > prev_seq + 1
                    and not ((prev_seq + 1) in swap_starts and seq == prev_seq + 2)
                    and len(self._gap_events[direction]) < 64
                ):
                    self._gap_events[direction].append(
                        {
                            "prev_seq": prev_seq,
                            "seq": seq,
                            "missing_count": seq - prev_seq - 1,
                            "dt_ms": dt_ms,
                            "t_rel_ms": t_rel,
                        }
                    )
                self._last_data_t[direction] = now
                if prev_seq is None or seq > prev_seq:
                    self._last_data_seq[direction] = seq
                if direction == "a_to_b":
                    self._seen_data_seqs_ab.add(seq)
                    if self.measure_trials:
                        self._trial_seen_data_seqs_ab.add(seq)
                else:
                    self._seen_data_seqs_ba.add(seq)
        return dst_port, seq

    def _send_counted(self, dst: socket.socket, frame: bytes, stat_key: str) -> bool:
        try:
            send_frame(dst, frame)
        except OSError:
            return False
        with self.lock:
            self.stats[stat_key] += 1
            if self.measure_trials:
                if stat_key == "frames_a_to_b":
                    self._trial_frames_a_to_b += 1
                else:
                    self._trial_frames_b_to_a += 1
        return True

    def _pump(self, src: socket.socket, dst: socket.socket, direction: str, stop_ev: threading.Event) -> None:
        stat_key = "frames_a_to_b" if direction == "a_to_b" else "frames_b_to_a"
        swap_starts = self.reorder_pairs_ab if direction == "a_to_b" else self.reorder_pairs_ba
        swap_log_key = "swapped_pairs_a_to_b" if direction == "a_to_b" else "swapped_pairs_b_to_a"
        held: tuple[int, bytes] | None = None
        src.settimeout(0.2)
        try:
            while not stop_ev.is_set():
                try:
                    frame = recv_frame(src, stop_ev)
                except (OSError, ValueError):
                    break
                if frame is None:
                    break
                _, data_seq = self._record_frame_meta(direction, frame)
                # Non-data frames (ARP, control UDP, other ports) bypass held slot immediately
                if data_seq is None:
                    if not self._send_counted(dst, frame, stat_key):
                        break
                    continue

                # Apply deterministic loss before buffering or pairing for reordering
                if direction == "a_to_b" and self.loss_pct == 5 and (data_seq % 20 == 7):
                    with self.lock:
                        self.stats["dropped_seqs"].append(data_seq)
                    if held is not None and data_seq == held[0] + 1:
                        _, h_frame = held
                        held = None
                        if not self._send_counted(dst, h_frame, stat_key):
                            break
                    continue

                if held is not None:
                    h_seq, h_frame = held
                    held = None
                    if data_seq == h_seq + 1:
                        if not self._send_counted(dst, frame, stat_key):
                            break
                        if not self._send_counted(dst, h_frame, stat_key):
                            break
                        with self.lock:
                            self.stats[swap_log_key].append([h_seq, data_seq])
                        continue
                    if not self._send_counted(dst, h_frame, stat_key):
                        break
                    # Fall through to handle current data_seq normally

                if data_seq in swap_starts:
                    held = (data_seq, frame)
                    continue
                if not self._send_counted(dst, frame, stat_key):
                    break
        finally:
            if held is not None:
                self._send_counted(dst, held[1], stat_key)
            stop_ev.set()

    def bridge_sockets(self, sock_a: socket.socket, sock_b: socket.socket, stop_ev: threading.Event) -> dict:
        with self.lock:
            self._t0 = time.monotonic()
        ta = threading.Thread(target=self._pump, args=(sock_a, sock_b, "a_to_b", stop_ev), daemon=True)
        tb = threading.Thread(target=self._pump, args=(sock_b, sock_a, "b_to_a", stop_ev), daemon=True)
        ta.start()
        tb.start()
        ta.join()
        tb.join()
        with self.lock:
            snap = dict(self.stats)
            snap["dropped_seqs"] = sorted(self.stats["dropped_seqs"])
            snap["dropped_count"] = len(snap["dropped_seqs"])
            snap["swapped_pairs_a_to_b"] = sorted(self.stats["swapped_pairs_a_to_b"])
            snap["swapped_pairs_b_to_a"] = sorted(self.stats["swapped_pairs_b_to_a"])
            snap["data_udp_seen_a_to_b"] = len(self._seen_data_seqs_ab)
            snap["data_udp_seen_b_to_a"] = len(self._seen_data_seqs_ba)
            snap["data_udp_missing_at_bridge"] = (
                sorted(set(range(TOTAL_DATAGRAMS)) - self._seen_data_seqs_ab)
                if self._seen_data_seqs_ab
                else []
            )
            snap["data_udp_missing_at_bridge_b_to_a"] = (
                sorted(set(range(TOTAL_DATAGRAMS)) - self._seen_data_seqs_ba)
                if self._seen_data_seqs_ba
                else []
            )
            snap["gap_events_a_to_b"] = list(self._gap_events["a_to_b"])
            snap["gap_events_b_to_a"] = list(self._gap_events["b_to_a"])
            snap["max_interarrival_ms_a_to_b"] = self._max_interarrival_ms["a_to_b"]
            snap["max_interarrival_ms_b_to_a"] = self._max_interarrival_ms["b_to_a"]
            snap["arp_events"] = list(self._arp_events)
            if self.measure_trials:
                snap["trials_recorded"] = len(self.trial_records)
                snap["trials"] = list(self.trial_records)
        if self.drop_log_path is not None:
            self.drop_log_path.parent.mkdir(parents=True, exist_ok=True)
            self.drop_log_path.write_text(json.dumps(snap, indent=2) + "\n", encoding="utf-8")
        return snap


def _build_eth_ipv4_udp(src_mac: bytes, dst_mac: bytes, src_ip: bytes, dst_ip: bytes, src_port: int, dst_port: int, payload: bytes) -> bytes:
    eth = dst_mac + src_mac + b"\x08\x00"
    udp_len = 8 + len(payload)
    ip_len = 20 + udp_len
    ip = struct.pack(">BBHHHBBH4s4s", 0x45, 0, ip_len, 0, 0, 64, 17, 0, src_ip, dst_ip)
    udp = struct.pack(">HHHH", src_port, dst_port, udp_len, 0)
    return eth + ip + udp + payload


def _build_arp_frame(src_mac: bytes, dst_mac: bytes, op: int, sha: bytes, spa: bytes, tha: bytes, tpa: bytes) -> bytes:
    eth = dst_mac + src_mac + b"\x08\x06"
    arp = struct.pack(">HHBBH6s4s6s4s", 1, 0x0800, 6, 4, op, sha, spa, tha, tpa)
    return eth + arp


def _run_bridge_scenario(loss_pct: int, drop_log: Path) -> tuple[dict, str, str, list[int]]:
    mac_a = bytes.fromhex("02504c000001")
    mac_b = bytes.fromhex("02504c000002")
    ip_a = socket.inet_aton("192.0.2.2")
    ip_b = socket.inet_aton("192.0.2.3")
    bcast = b"\xff\xff\xff\xff\xff\xff"
    port = 19101

    srv_a = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv_b = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv_a.bind(("127.0.0.1", 0))
    srv_b.bind(("127.0.0.1", 0))
    srv_a.listen(1)
    srv_b.listen(1)
    pa = srv_a.getsockname()[1]
    pb = srv_b.getsockname()[1]

    stop_ev = threading.Event()
    bridge = L2Bridge(loss_pct=loss_pct, udp_port=port, drop_log_path=drop_log)
    result_box: list[dict] = []

    def _run_switch() -> None:
        ca, _ = srv_a.accept()
        cb, _ = srv_b.accept()
        try:
            result_box.append(bridge.bridge_sockets(ca, cb, stop_ev))
        finally:
            ca.close()
            cb.close()
            srv_a.close()
            srv_b.close()

    sw_thr = threading.Thread(target=_run_switch, daemon=True)
    sw_thr.start()

    ca = socket.create_connection(("127.0.0.1", pa), timeout=5.0)
    cb = socket.create_connection(("127.0.0.1", pb), timeout=5.0)
    cb.settimeout(3.0)
    ca.settimeout(3.0)

    received_seqs: set[int] = set()
    rx_hasher = hashlib.sha256()
    tx_hasher = hashlib.sha256()
    arp_req = _build_arp_frame(mac_a, bcast, 1, mac_a, ip_a, b"\x00" * 6, ip_b)
    arp_rep = _build_arp_frame(mac_b, mac_a, 2, mac_b, ip_b, mac_a, ip_a)
    rx_done = threading.Event()

    def _rx_worker() -> None:
        got_arp = recv_frame(cb)
        assert got_arp == arp_req, "ARP request modified in transit"
        send_frame(cb, arp_rep)
        while not rx_done.is_set():
            try:
                f = recv_frame(cb)
            except socket.timeout:
                continue
            except OSError:
                break
            if f is None:
                break
            uinfo = _parse_udp_info(f)
            assert uinfo is not None
            _, pay = uinfo
            seq = decode_datagram_seq(pay)
            assert seq is not None, f"Failed to decode seq from len={len(pay)}"
            received_seqs.add(seq)
            rx_hasher.update(struct.pack(">HH", seq, len(pay)) + pay)

    rthr = threading.Thread(target=_rx_worker, daemon=True)
    rthr.start()

    send_frame(ca, arp_req)
    got_rep = recv_frame(ca)
    assert got_rep == arp_rep, "ARP reply modified in transit"

    for seq in range(TOTAL_DATAGRAMS):
        pay = encode_datagram_payload(seq)
        assert decode_datagram_seq(pay) == seq
        tx_hasher.update(struct.pack(">HH", seq, len(pay)) + pay)
        send_frame(ca, _build_eth_ipv4_udp(mac_a, mac_b, ip_a, ip_b, 40000, port, pay))

    expected_rx = TOTAL_DATAGRAMS - (50 if loss_pct == 5 else 0)
    deadline = time.monotonic() + 5.0
    while len(received_seqs) < expected_rx and time.monotonic() < deadline:
        time.sleep(0.01)
    rx_done.set()
    stop_ev.set()
    ca.close()
    cb.close()
    rthr.join(timeout=3.0)
    sw_thr.join(timeout=3.0)

    gaps = sorted(set(range(TOTAL_DATAGRAMS)) - received_seqs)
    return result_box[0], tx_hasher.hexdigest(), rx_hasher.hexdigest(), gaps


def _run_split_frame_and_disconnect_checks(tmp: Path) -> None:
    # 1. Verify argparse help formatting does not raise ValueError (e.g. Python 3.14)
    help_text = _build_parser().format_help()
    assert "--loss-pct" in help_text

    # 2. Split-frame timeout test: send header + 10 bytes, sleep >0.2s timeout, send rest
    sa = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sb = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sa.bind(("127.0.0.1", 0))
    sb.bind(("127.0.0.1", 0))
    sa.listen(1)
    sb.listen(1)
    pa, pb = sa.getsockname()[1], sb.getsockname()[1]

    drop_log = tmp / "disconnect.json"
    stop_ev = threading.Event()
    bridge = L2Bridge(loss_pct=0, udp_port=19101, drop_log_path=drop_log)
    t_start: list[float] = []
    t_end: list[float] = []

    def _run_switch() -> None:
        ca, _ = sa.accept()
        cb, _ = sb.accept()
        try:
            bridge.bridge_sockets(ca, cb, stop_ev)
        finally:
            t_end.append(time.monotonic())
            ca.close()
            cb.close()
            sa.close()
            sb.close()

    sw = threading.Thread(target=_run_switch, daemon=True)
    sw.start()

    ca = socket.create_connection(("127.0.0.1", pa), timeout=5.0)
    cb = socket.create_connection(("127.0.0.1", pb), timeout=5.0)
    cb.settimeout(3.0)
    try:
        frame60 = bytes.fromhex("02504c00000202504c0000010800") + bytes((i & 0xFF) for i in range(46))
        assert len(frame60) == 60
        raw = FRAME_HDR.pack(len(frame60)) + frame60
        ca.sendall(raw[:14])
        time.sleep(0.32)
        ca.sendall(raw[14:])
        got = recv_frame(cb)
        assert got == frame60, f"split frame corrupted: got len={len(got) if got else None}"

        # 3. Single-peer disconnect: close only peer A while peer B stays open & idle
        t_start.append(time.monotonic())
        ca.close()
        sw.join(timeout=2.0)
        assert not sw.is_alive(), "bridge_sockets() hung after single-peer disconnect"
        assert (t_end[0] - t_start[0]) < 2.0
        assert drop_log.is_file(), "drop_log not written after single-peer disconnect"
        disk = json.loads(drop_log.read_text(encoding="utf-8"))
        assert disk["frames_a_to_b"] == 1, disk
    finally:
        try:
            ca.close()
        except OSError:
            pass
        cb.close()


def _build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description="Two-port L2 Ethernet switch for pl_vnet guest bridging.")
    ap.add_argument("--sock-a", help="Unix domain socket path for guest A")
    ap.add_argument("--sock-b", help="Unix domain socket path for guest B")
    ap.add_argument("--tcp-port-a", type=int, help="Loopback TCP listen port on 127.0.0.1 for guest A")
    ap.add_argument("--tcp-port-b", type=int, help="Loopback TCP listen port on 127.0.0.1 for guest B")
    ap.add_argument("--loss-pct", type=int, default=0, choices=(0, 5), help="Deterministic planted A->B UDP loss percent")
    ap.add_argument("--udp-port", type=int, default=19101, help="Target A->B UDP destination port for loss/reorder accounting")
    ap.add_argument("--udp-port-ba", type=int, default=19201, help="Target B->A UDP destination port for reorder accounting")
    ap.add_argument("--reorder-pairs-ab", default="", help="Comma-separated adjacent swap start seqs for A->B (swaps s and s+1)")
    ap.add_argument("--reorder-pairs-ba", default="", help="Comma-separated adjacent swap start seqs for B->A (swaps s and s+1)")
    ap.add_argument("--sessions", type=int, default=1, help="Number of sequential accept/bridge/close sessions (TCP mode)")
    ap.add_argument("--measure-trials", action="store_true", help="Delimit multiple trials over one persistent connection via UDP TRIAL_END:<n> on port 19105")
    ap.add_argument("--session-log-dir", help="Optional directory to write trial-001.json.. logs in multi-session or --measure-trials mode")
    ap.add_argument("--drop-log", help="Write JSON drop/reorder log and bridge stats (or aggregate summary) to this path")
    ap.add_argument("--self-test", action="store_true", help="Run loopback L2 bridge self-test")
    return ap


def _run_tcp_cli_scenario(loss_pct: int, drop_log: Path) -> tuple[dict, str, str, list[int]]:
    import subprocess

    def _free_port() -> int:
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            s.bind(("127.0.0.1", 0))
            return int(s.getsockname()[1])

    pa = _free_port()
    pb = _free_port()
    while pb == pa:
        pb = _free_port()

    proc = subprocess.Popen(
        [
            sys.executable,
            __file__,
            "--tcp-port-a", str(pa),
            "--tcp-port-b", str(pb),
            "--loss-pct", str(loss_pct),
            "--udp-port", "19101",
            "--drop-log", str(drop_log),
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )

    def _connect_retry(port: int) -> socket.socket:
        deadline = time.monotonic() + 5.0
        last_err: Exception | None = None
        while time.monotonic() < deadline:
            try:
                return socket.create_connection(("127.0.0.1", port), timeout=1.0)
            except OSError as exc:
                last_err = exc
                time.sleep(0.05)
        raise RuntimeError(f"failed to connect to tcp port {port}: {last_err}")

    try:
        # Connect B before A intentionally to prove concurrent accept never deadlocks
        cb = _connect_retry(pb)
        ca = _connect_retry(pa)
        cb.settimeout(3.0)
        ca.settimeout(3.0)

        mac_a = bytes.fromhex("02504c000001")
        mac_b = bytes.fromhex("02504c000002")
        ip_a = socket.inet_aton("192.0.2.2")
        ip_b = socket.inet_aton("192.0.2.3")
        bcast = b"\xff\xff\xff\xff\xff\xff"
        port = 19101
        arp_req = _build_arp_frame(mac_a, bcast, 1, mac_a, ip_a, b"\x00" * 6, ip_b)
        arp_rep = _build_arp_frame(mac_b, mac_a, 2, mac_b, ip_b, mac_a, ip_a)
        received_seqs: set[int] = set()
        rx_hasher = hashlib.sha256()
        tx_hasher = hashlib.sha256()
        rx_done = threading.Event()

        def _rx_worker() -> None:
            got_arp = recv_frame(cb)
            assert got_arp == arp_req
            send_frame(cb, arp_rep)
            while not rx_done.is_set():
                try:
                    f = recv_frame(cb)
                except socket.timeout:
                    continue
                except OSError:
                    break
                if f is None:
                    break
                uinfo = _parse_udp_info(f)
                assert uinfo is not None
                _, pay = uinfo
                seq = decode_datagram_seq(pay)
                assert seq is not None
                received_seqs.add(seq)
                rx_hasher.update(struct.pack(">HH", seq, len(pay)) + pay)

        rthr = threading.Thread(target=_rx_worker, daemon=True)
        rthr.start()
        send_frame(ca, arp_req)
        assert recv_frame(ca) == arp_rep
        for seq in range(TOTAL_DATAGRAMS):
            pay = encode_datagram_payload(seq)
            tx_hasher.update(struct.pack(">HH", seq, len(pay)) + pay)
            send_frame(ca, _build_eth_ipv4_udp(mac_a, mac_b, ip_a, ip_b, 40000, port, pay))

        expected_rx = TOTAL_DATAGRAMS - (50 if loss_pct == 5 else 0)
        deadline = time.monotonic() + 8.0
        while len(received_seqs) < expected_rx and time.monotonic() < deadline:
            time.sleep(0.01)
        rx_done.set()
        ca.close()
        cb.close()
        rthr.join(timeout=3.0)
        stdout, stderr = proc.communicate(timeout=5.0)
        assert proc.returncode == 0, f"TCP bridge exit={proc.returncode} stderr={stderr}"
        stats = json.loads(stdout)
        gaps = sorted(set(range(TOTAL_DATAGRAMS)) - received_seqs)
        return stats, tx_hasher.hexdigest(), rx_hasher.hexdigest(), gaps
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=5.0)


def _accept_pair_concurrent(
    sa: socket.socket,
    sb: socket.socket,
    shutdown_ev: threading.Event | None = None,
) -> tuple[socket.socket, socket.socket] | tuple[None, None]:
    res: dict[str, socket.socket] = {}
    errs: list[Exception] = []

    def _acc(key: str, srv: socket.socket) -> None:
        srv.settimeout(0.5)
        try:
            while shutdown_ev is None or not shutdown_ev.is_set():
                try:
                    conn, _ = srv.accept()
                except socket.timeout:
                    continue
                if srv.family == socket.AF_INET:
                    conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                res[key] = conn
                return
        except Exception as exc:  # pragma: no cover - surfaced below
            errs.append(exc)

    ta = threading.Thread(target=_acc, args=("a", sa), daemon=True)
    tb = threading.Thread(target=_acc, args=("b", sb), daemon=True)
    ta.start()
    tb.start()
    ta.join()
    tb.join()
    if errs:
        for c in res.values():
            try:
                c.close()
            except OSError:
                pass
        raise errs[0]
    if "a" not in res or "b" not in res:
        for c in res.values():
            try:
                c.close()
            except OSError:
                pass
        return None, None
    return res["a"], res["b"]


def _run_bidi_reorder_scenario(drop_log: Path) -> None:
    mac_a = bytes.fromhex("02504c000001")
    mac_b = bytes.fromhex("02504c000002")
    ip_a = socket.inet_aton("192.0.2.2")
    ip_b = socket.inet_aton("192.0.2.3")
    port_ab = 19101
    port_ba = 19201
    swaps_ab = parse_swap_starts(",".join(str(x) for x in range(20, 800, 40)))
    swaps_ba = parse_swap_starts(",".join(str(x) for x in range(30, 800, 40)))
    assert len(swaps_ab) == 20 and len(swaps_ba) == 20

    # Verify overlapping adjacent pairs are rejected
    try:
        parse_swap_starts("10,11")
        raise AssertionError("Expected overlapping swap starts to fail")
    except ValueError:
        pass

    sa = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sb = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sa.bind(("127.0.0.1", 0))
    sb.bind(("127.0.0.1", 0))
    sa.listen(1)
    sb.listen(1)
    pa, pb = sa.getsockname()[1], sb.getsockname()[1]

    stop_ev = threading.Event()
    bridge = L2Bridge(
        loss_pct=0,
        udp_port=port_ab,
        udp_port_ba=port_ba,
        reorder_pairs_ab=swaps_ab,
        reorder_pairs_ba=swaps_ba,
        drop_log_path=drop_log,
    )
    res_box: list[dict] = []

    def _sw() -> None:
        ca, cb = _accept_pair_concurrent(sa, sb)
        assert ca is not None and cb is not None
        try:
            res_box.append(bridge.bridge_sockets(ca, cb, stop_ev))
        finally:
            ca.close()
            cb.close()
            sa.close()
            sb.close()

    sw_thr = threading.Thread(target=_sw, daemon=True)
    sw_thr.start()

    ca = socket.create_connection(("127.0.0.1", pa), timeout=5.0)
    cb = socket.create_connection(("127.0.0.1", pb), timeout=5.0)
    ca.settimeout(3.0)
    cb.settimeout(3.0)

    payloads = [encode_datagram_payload(s) for s in range(TOTAL_DATAGRAMS)]
    tx_framed_sha = _framed_sha256_bytes(payloads)

    rx_a_seqs: list[int] = []
    rx_a_pays: list[bytes] = []
    rx_b_seqs: list[int] = []
    rx_b_pays: list[bytes] = []
    done_a = threading.Event()
    done_b = threading.Event()

    def _rx(sock: socket.socket, out_seqs: list[int], out_pays: list[bytes], done_ev: threading.Event) -> None:
        while not done_ev.is_set():
            try:
                f = recv_frame(sock)
            except socket.timeout:
                continue
            except OSError:
                break
            if f is None:
                break
            u = _parse_udp_info(f)
            assert u is not None
            _, p = u
            seq = decode_datagram_seq(p)
            assert seq is not None
            out_seqs.append(seq)
            out_pays.append(p)

    def _tx(sock: socket.socket, smac: bytes, dmac: bytes, sip: bytes, dip: bytes, sport: int, dport: int) -> None:
        for seq in range(TOTAL_DATAGRAMS):
            send_frame(sock, _build_eth_ipv4_udp(smac, dmac, sip, dip, sport, dport, payloads[seq]))

    ra = threading.Thread(target=_rx, args=(ca, rx_a_seqs, rx_a_pays, done_a), daemon=True)
    rb = threading.Thread(target=_rx, args=(cb, rx_b_seqs, rx_b_pays, done_b), daemon=True)
    ta = threading.Thread(target=_tx, args=(ca, mac_a, mac_b, ip_a, ip_b, 19102, port_ab), daemon=True)
    tb = threading.Thread(target=_tx, args=(cb, mac_b, mac_a, ip_b, ip_a, 19202, port_ba), daemon=True)
    ra.start()
    rb.start()
    ta.start()
    tb.start()
    ta.join(timeout=10.0)
    tb.join(timeout=10.0)
    dl = time.monotonic() + 8.0
    while (len(rx_a_seqs) < TOTAL_DATAGRAMS or len(rx_b_seqs) < TOTAL_DATAGRAMS) and time.monotonic() < dl:
        time.sleep(0.01)
    done_a.set()
    done_b.set()
    stop_ev.set()
    ca.close()
    cb.close()
    ra.join(timeout=3.0)
    rb.join(timeout=3.0)
    sw_thr.join(timeout=3.0)

    stats = res_box[0]
    assert len(rx_a_seqs) == TOTAL_DATAGRAMS and len(rx_b_seqs) == TOTAL_DATAGRAMS, (len(rx_a_seqs), len(rx_b_seqs))
    assert stats["data_udp_seen_a_to_b"] == TOTAL_DATAGRAMS
    assert stats["data_udp_seen_b_to_a"] == TOTAL_DATAGRAMS
    assert _framed_sha256_bytes(rx_b_pays) != tx_framed_sha
    assert _framed_sha256_bytes(rx_a_pays) != tx_framed_sha
    b_sorted = [p for _, p in sorted(zip(rx_b_seqs, rx_b_pays))]
    a_sorted = [p for _, p in sorted(zip(rx_a_seqs, rx_a_pays))]
    assert _framed_sha256_bytes(b_sorted) == tx_framed_sha
    assert _framed_sha256_bytes(a_sorted) == tx_framed_sha
    invs_b = find_inversions(rx_b_seqs)
    invs_a = find_inversions(rx_a_seqs)
    assert invs_b == stats["swapped_pairs_a_to_b"] and len(invs_b) == 20, (invs_b, stats["swapped_pairs_a_to_b"])
    assert invs_a == stats["swapped_pairs_b_to_a"] and len(invs_a) == 20, (invs_a, stats["swapped_pairs_b_to_a"])
    # Planted mismatch check: removing one logged pair must fail equality
    assert invs_b != stats["swapped_pairs_a_to_b"][:-1]


def _run_tcp_multisession_cli_test(tmp: Path) -> None:
    import subprocess

    def _free_port() -> int:
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            s.bind(("127.0.0.1", 0))
            return int(s.getsockname()[1])

    pa = _free_port()
    pb = _free_port()
    while pb == pa:
        pb = _free_port()
    sess_dir = tmp / "multi_sessions"
    agg_log = tmp / "multi_agg.json"
    proc = subprocess.Popen(
        [
            sys.executable,
            __file__,
            "--tcp-port-a", str(pa),
            "--tcp-port-b", str(pb),
            "--sessions", "3",
            "--session-log-dir", str(sess_dir),
            "--drop-log", str(agg_log),
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        mac_a = bytes.fromhex("02504c000001")
        mac_b = bytes.fromhex("02504c000002")
        ip_a = socket.inet_aton("192.0.2.2")
        ip_b = socket.inet_aton("192.0.2.3")
        for idx in range(1, 4):
            deadline = time.monotonic() + 5.0
            ca = cb = None
            while time.monotonic() < deadline:
                try:
                    ca = socket.create_connection(("127.0.0.1", pa), timeout=1.0)
                    cb = socket.create_connection(("127.0.0.1", pb), timeout=1.0)
                    break
                except OSError:
                    if ca is not None:
                        ca.close()
                        ca = None
                    time.sleep(0.05)
            assert ca is not None and cb is not None, f"session {idx} connect failed"
            cb.settimeout(3.0)
            frame = _build_eth_ipv4_udp(mac_a, mac_b, ip_a, ip_b, 40000, 19101, encode_datagram_payload(idx))
            send_frame(ca, frame)
            got = recv_frame(cb)
            assert got == frame, f"session {idx} frame mismatch"
            ca.close()
            cb.close()
        stdout, stderr = proc.communicate(timeout=5.0)
        assert proc.returncode == 0, f"multisession exit={proc.returncode} stderr={stderr}"
        agg = json.loads(stdout)
        assert agg["sessions_requested"] == 3 and agg["sessions_completed"] == 3, agg
        for idx in range(1, 4):
            tf = sess_dir / f"trial-{idx:03d}.json"
            assert tf.is_file(), f"missing {tf}"
            td = json.loads(tf.read_text(encoding="utf-8"))
            assert td["frames_a_to_b"] == 1 and td["data_udp_seen_a_to_b"] == 1, td
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=5.0)


def _run_measure_trials_scenario(tmp_dir: Path) -> None:
    mac_a = bytes.fromhex("02504c000001")
    mac_b = bytes.fromhex("02504c000002")
    ip_a = socket.inet_aton("192.0.2.2")
    ip_b = socket.inet_aton("192.0.2.3")
    bcast = b"\xff\xff\xff\xff\xff\xff"
    trial_dir = tmp_dir / "measure_trials"
    sa, ba = socket.socketpair()
    sb, bb = socket.socketpair()
    stop_ev = threading.Event()
    bridge = L2Bridge(
        loss_pct=0,
        udp_port=19101,
        measure_trials=True,
        trial_log_dir=trial_dir,
        trial_mark_port=19105,
        drop_log_path=tmp_dir / "measure_summary.json",
    )
    bt = threading.Thread(target=bridge.bridge_sockets, args=(ba, bb, stop_ev), daemon=True)
    bt.start()
    try:
        for t in (1, 2):
            send_frame(sa, _build_arp_frame(mac_a, bcast, 1, mac_a, ip_a, b"\x00" * 6, ip_b))
            assert recv_frame(sb) is not None
            send_frame(sb, _build_arp_frame(mac_b, mac_a, 2, mac_b, ip_b, mac_a, ip_a))
            assert recv_frame(sa) is not None
            for seq in range(TOTAL_DATAGRAMS):
                send_frame(sa, _build_eth_ipv4_udp(mac_a, mac_b, ip_a, ip_b, 19102, 19101, encode_datagram_payload(seq)))
                assert recv_frame(sb) is not None
            marker = _build_eth_ipv4_udp(mac_b, mac_a, ip_b, ip_a, 19103, 19105, f"TRIAL_END:{t}".encode("ascii"))
            send_frame(sb, marker)
            assert recv_frame(sa) is not None
            # Duplicate TRIAL_END must be ignored and forwarded without resetting next trial
            send_frame(sb, marker)
            assert recv_frame(sa) is not None
    finally:
        sa.close()
        sb.close()
        bt.join(timeout=5.0)
        ba.close()
        bb.close()
    agg = json.loads((tmp_dir / "measure_summary.json").read_text(encoding="utf-8"))
    assert agg["trials_recorded"] == 2 and len(agg["trials"]) == 2, agg
    for t in (1, 2):
        rec = json.loads((trial_dir / f"trial-{t:03d}.json").read_text(encoding="utf-8"))
        assert rec["trial"] == t, rec
        assert rec["data_udp_seen_a_to_b"] == TOTAL_DATAGRAMS, rec
        assert rec["data_udp_missing_at_bridge"] == [], rec
        assert rec["arp_requests"] == 1 and rec["arp_replies"] == 1, rec


def _run_shutdown_signal_test(tmp_dir: Path) -> None:
    # 1. All OSes: setting stop_ev interrupts an idle active session promptly and writes drop_log
    sa = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sb = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sa.bind(("127.0.0.1", 0))
    sb.bind(("127.0.0.1", 0))
    sa.listen(1)
    sb.listen(1)
    pa, pb = sa.getsockname()[1], sb.getsockname()[1]
    stop_log = tmp_dir / "shutdown_stop.json"
    stop_ev = threading.Event()
    bridge = L2Bridge(loss_pct=0, udp_port=19101, drop_log_path=stop_log)

    def _sw() -> None:
        ca_s, cb_s = _accept_pair_concurrent(sa, sb)
        assert ca_s is not None and cb_s is not None
        try:
            bridge.bridge_sockets(ca_s, cb_s, stop_ev)
        finally:
            ca_s.close()
            cb_s.close()
            sa.close()
            sb.close()

    sw = threading.Thread(target=_sw, daemon=True)
    sw.start()
    ca = socket.create_connection(("127.0.0.1", pa), timeout=5.0)
    cb = socket.create_connection(("127.0.0.1", pb), timeout=5.0)
    try:
        time.sleep(0.1)
        t0 = time.monotonic()
        stop_ev.set()
        sw.join(timeout=2.0)
        assert not sw.is_alive(), "bridge_sockets() hung after stop_ev.set()"
        assert (time.monotonic() - t0) < 2.0
        assert stop_log.is_file(), "drop_log not written on stop_ev.set()"
        assert isinstance(json.loads(stop_log.read_text(encoding="utf-8")), dict)
    finally:
        ca.close()
        cb.close()

    # 2. POSIX: real SIGTERM interrupts an idle CLI session promptly and writes drop_log
    if os.name == "posix":
        import subprocess

        def _free_port() -> int:
            with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
                s.bind(("127.0.0.1", 0))
                return int(s.getsockname()[1])

        p_a = _free_port()
        p_b = _free_port()
        while p_b == p_a:
            p_b = _free_port()
        sig_log = tmp_dir / "sigterm_idle.json"
        proc = subprocess.Popen(
            [
                sys.executable,
                __file__,
                "--tcp-port-a", str(p_a),
                "--tcp-port-b", str(p_b),
                "--drop-log", str(sig_log),
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        c_a = c_b = None
        try:
            def _conn(port: int) -> socket.socket:
                dl = time.monotonic() + 5.0
                last: Exception | None = None
                while time.monotonic() < dl:
                    try:
                        return socket.create_connection(("127.0.0.1", port), timeout=1.0)
                    except OSError as exc:
                        last = exc
                        time.sleep(0.05)
                raise RuntimeError(f"failed connecting port {port}: {last}")

            c_a = _conn(p_a)
            c_b = _conn(p_b)
            time.sleep(0.15)
            proc.send_signal(signal.SIGTERM)
            _out, err = proc.communicate(timeout=3.0)
            assert proc.returncode == 0, f"SIGTERM exit={proc.returncode} stderr={err}"
            assert sig_log.is_file(), "drop_log not written on SIGTERM"
            assert isinstance(json.loads(sig_log.read_text(encoding="utf-8")), dict)
        finally:
            if c_a is not None:
                c_a.close()
            if c_b is not None:
                c_b.close()
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5.0)


def _run_loss_reorder_precedence_test(tmp_dir: Path) -> None:
    mac_a = bytes.fromhex("02504c000001")
    mac_b = bytes.fromhex("02504c000002")
    ip_a = socket.inet_aton("192.0.2.2")
    ip_b = socket.inet_aton("192.0.2.3")
    for label, swaps in (("swap6", frozenset({6, 20})), ("swap7", frozenset({7, 20}))):
        sa, ba = socket.socketpair()
        sb, bb = socket.socketpair()
        stop_ev = threading.Event()
        log_path = tmp_dir / f"loss_reorder_{label}.json"
        bridge = L2Bridge(loss_pct=5, udp_port=19101, reorder_pairs_ab=swaps, drop_log_path=log_path)
        bt = threading.Thread(target=bridge.bridge_sockets, args=(ba, bb, stop_ev), daemon=True)
        bt.start()
        recv_seqs: list[int] = []
        done_rx = threading.Event()

        def _rx() -> None:
            sb.settimeout(0.2)
            while not done_rx.is_set():
                try:
                    f = recv_frame(sb)
                except socket.timeout:
                    continue
                except OSError:
                    break
                if f is None:
                    break
                uinfo = _parse_udp_info(f)
                if uinfo is not None:
                    sq = decode_datagram_seq(uinfo[1])
                    if sq is not None:
                        recv_seqs.append(sq)

        rt = threading.Thread(target=_rx, daemon=True)
        rt.start()
        try:
            for seq in range(26):
                send_frame(sa, _build_eth_ipv4_udp(mac_a, mac_b, ip_a, ip_b, 19102, 19101, encode_datagram_payload(seq)))
            dl = time.monotonic() + 3.0
            while len(recv_seqs) < 25 and time.monotonic() < dl:
                time.sleep(0.01)
        finally:
            done_rx.set()
            sa.close()
            sb.close()
            rt.join(timeout=3.0)
            bt.join(timeout=5.0)
            ba.close()
            bb.close()
        snap = json.loads(log_path.read_text(encoding="utf-8"))
        assert 7 not in recv_seqs, f"{label}: seq 7 leaked through: {recv_seqs}"
        assert 6 in recv_seqs, f"{label}: seq 6 missing: {recv_seqs}"
        assert len(recv_seqs) == 25, f"{label}: expected 25 datagrams, got {len(recv_seqs)}: {recv_seqs}"
        assert snap["dropped_seqs"] == [7], f"{label}: dropped_seqs={snap['dropped_seqs']}"
        assert snap["swapped_pairs_a_to_b"] == [[20, 21]], f"{label}: swaps={snap['swapped_pairs_a_to_b']}"


def _run_gap_diag_scenario(tmp_dir: Path) -> None:
    mac_a = bytes.fromhex("02504c000001")
    mac_b = bytes.fromhex("02504c000002")
    ip_a = socket.inet_aton("192.0.2.2")
    ip_b = socket.inet_aton("192.0.2.3")
    bcast = b"\xff\xff\xff\xff\xff\xff"
    omitted = {50, 51, 52}
    sa, ba = socket.socketpair()
    sb, bb = socket.socketpair()
    stop_ev = threading.Event()
    bridge = L2Bridge(loss_pct=0, udp_port=19101, drop_log_path=tmp_dir / "gap_diag.json")
    bt = threading.Thread(target=bridge.bridge_sockets, args=(ba, bb, stop_ev), daemon=True)
    bt.start()
    try:
        send_frame(sa, _build_arp_frame(mac_a, bcast, 1, mac_a, ip_a, b"\x00" * 6, ip_b))
        assert recv_frame(sb) is not None
        send_frame(sb, _build_arp_frame(mac_b, mac_a, 2, mac_b, ip_b, mac_a, ip_a))
        assert recv_frame(sa) is not None
        for seq in range(TOTAL_DATAGRAMS):
            if seq in omitted:
                continue
            send_frame(sa, _build_eth_ipv4_udp(mac_a, mac_b, ip_a, ip_b, 19102, 19101, encode_datagram_payload(seq)))
            assert recv_frame(sb) is not None
    finally:
        sa.close()
        sb.close()
        bt.join(timeout=5.0)
        ba.close()
        bb.close()
    snap = json.loads((tmp_dir / "gap_diag.json").read_text(encoding="utf-8"))
    assert snap["data_udp_missing_at_bridge"] == [50, 51, 52], snap["data_udp_missing_at_bridge"]
    gaps = snap["gap_events_a_to_b"]
    assert any(g["prev_seq"] == 49 and g["seq"] == 53 and g["missing_count"] == 3 for g in gaps), gaps
    assert snap["max_interarrival_ms_a_to_b"] >= 0.0, snap
    assert len(snap["arp_events"]) >= 2, snap["arp_events"]


def run_self_test() -> int:
    # Verify payload lengths strictly span 1..1472 bytes and every seq round-trips
    lengths = [len(encode_datagram_payload(s)) for s in range(TOTAL_DATAGRAMS)]
    assert min(lengths) == 1 and max(lengths) == 1472
    assert lengths[0] == 1 and lengths[1] == 2 and lengths[2] == 3 and lengths[-1] == 1472
    assert all(decode_datagram_seq(encode_datagram_payload(s)) == s for s in range(TOTAL_DATAGRAMS))

    with tempfile.TemporaryDirectory(prefix="pl_vnet_l2_") as td:
        tmp = Path(td)
        clean_stats, tx_sha, rx_sha, clean_gaps = _run_bridge_scenario(0, tmp / "clean.json")
        assert clean_stats["arp_requests"] == 1 and clean_stats["arp_replies"] == 1, clean_stats
        assert clean_stats["udp_frames_a_to_b"] == TOTAL_DATAGRAMS, clean_stats
        assert clean_stats["data_udp_seen_a_to_b"] == TOTAL_DATAGRAMS, clean_stats
        assert clean_stats["data_udp_missing_at_bridge"] == [], clean_stats
        assert clean_stats["dropped_count"] == 0 and not clean_gaps, (clean_stats, clean_gaps)
        assert tx_sha == rx_sha, f"digest mismatch clean: {tx_sha} != {rx_sha}"

        loss_log = tmp / "loss5.json"
        loss_stats, _, _, loss_gaps = _run_bridge_scenario(5, loss_log)
        disk_log = json.loads(loss_log.read_text(encoding="utf-8"))
        assert loss_stats["arp_requests"] == 1 and loss_stats["arp_replies"] == 1, loss_stats
        assert loss_stats["data_udp_seen_a_to_b"] == TOTAL_DATAGRAMS, loss_stats
        assert loss_stats["data_udp_missing_at_bridge"] == [], loss_stats
        assert loss_stats["dropped_count"] == 50, loss_stats
        assert disk_log["dropped_seqs"] == loss_stats["dropped_seqs"]
        assert loss_gaps == disk_log["dropped_seqs"], f"gaps != drop_log: {loss_gaps} vs {disk_log['dropped_seqs']}"

        _run_split_frame_and_disconnect_checks(tmp)

        tcp_clean_stats, tcp_tx_sha, tcp_rx_sha, tcp_clean_gaps = _run_tcp_cli_scenario(0, tmp / "tcp_clean.json")
        assert tcp_clean_stats["arp_requests"] == 1 and tcp_clean_stats["arp_replies"] == 1, tcp_clean_stats
        assert tcp_clean_stats["dropped_count"] == 0 and not tcp_clean_gaps, (tcp_clean_stats, tcp_clean_gaps)
        assert tcp_tx_sha == tcp_rx_sha

        tcp_loss_log = tmp / "tcp_loss5.json"
        tcp_loss_stats, _, _, tcp_loss_gaps = _run_tcp_cli_scenario(5, tcp_loss_log)
        tcp_disk_log = json.loads(tcp_loss_log.read_text(encoding="utf-8"))
        assert tcp_loss_stats["dropped_count"] == 50, tcp_loss_stats
        assert tcp_loss_gaps == tcp_disk_log["dropped_seqs"]

        _run_bidi_reorder_scenario(tmp / "bidi_reorder.json")
        _run_tcp_multisession_cli_test(tmp)
        _run_measure_trials_scenario(tmp)
        _run_gap_diag_scenario(tmp)
        _run_loss_reorder_precedence_test(tmp)
        _run_shutdown_signal_test(tmp)

    print(
        f"VNET_L2_BRIDGE_SELF_TEST_OK clean_datagrams={TOTAL_DATAGRAMS} "
        f"len_range=1..1472 sha256_match=true loss5_dropped={len(loss_gaps)} "
        "gaps_equal_drop_log=true split_frame_ok=true single_disconnect_ok=true tcp_cli_ok=true "
        "bidi_reorder_ab=20 bidi_reorder_ba=20 multisession=3 measure_trials=2 gap_diag_ok=true loss_reorder_ok=true shutdown_signal_ok=true"
    )
    return 0


def main() -> int:
    ap = _build_parser()
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()

    if args.sessions < 1:
        ap.error("--sessions must be >= 1")
    try:
        swaps_ab = parse_swap_starts(args.reorder_pairs_ab)
        swaps_ba = parse_swap_starts(args.reorder_pairs_ba)
    except ValueError as exc:
        ap.error(str(exc))

    use_unix = bool(args.sock_a or args.sock_b)
    use_tcp = (args.tcp_port_a is not None) or (args.tcp_port_b is not None)
    if use_unix and use_tcp:
        ap.error("--sock-a/--sock-b and --tcp-port-a/--tcp-port-b are mutually exclusive")
    if args.sessions > 1 and not use_tcp:
        ap.error("--sessions > 1 requires TCP mode (--tcp-port-a/--tcp-port-b)")
    if args.measure_trials:
        if args.sessions != 1:
            ap.error("--measure-trials requires --sessions 1 (one persistent TCP connection)")
        if not args.session_log_dir:
            ap.error("--measure-trials requires --session-log-dir")
    if use_tcp:
        if args.tcp_port_a is None or args.tcp_port_b is None:
            ap.error("Both --tcp-port-a and --tcp-port-b are required in TCP mode")
        if not (1 <= args.tcp_port_a <= 65535 and 1 <= args.tcp_port_b <= 65535) or args.tcp_port_a == args.tcp_port_b:
            ap.error("--tcp-port-a and --tcp-port-b must be distinct ports in 1..65535")
    elif not args.sock_a or not args.sock_b:
        ap.error("Specify --sock-a/--sock-b, --tcp-port-a/--tcp-port-b, or --self-test")
    elif not hasattr(socket, "AF_UNIX"):
        print("ERROR: Unix domain socket mode requires POSIX/Linux", file=sys.stderr)
        return 2

    shutdown_ev = threading.Event()
    active_stop: list[threading.Event | None] = [None]

    def _on_sig(_signum, _frame) -> None:
        shutdown_ev.set()
        ev = active_stop[0]
        if ev is not None:
            ev.set()

    for sig_name in ("SIGTERM", "SIGINT"):
        sig = getattr(signal, sig_name, None)
        if sig is not None:
            try:
                signal.signal(sig, _on_sig)
            except (OSError, ValueError):
                pass

    sa = sb = ca = cb = None
    try:
        if use_tcp:
            sa = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            sb = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            sa.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            sb.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            sa.bind(("127.0.0.1", args.tcp_port_a))
            sb.bind(("127.0.0.1", args.tcp_port_b))
            sa.listen(1)
            sb.listen(1)
        else:
            for sp in (args.sock_a, args.sock_b):
                if os.path.exists(sp):
                    os.unlink(sp)
            sa = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            sb = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            sa.bind(args.sock_a)
            sb.bind(args.sock_b)
            sa.listen(1)
            sb.listen(1)

        if args.sessions == 1:
            ca, cb = _accept_pair_concurrent(sa, sb, shutdown_ev)
            if ca is None or cb is None:
                return 0
            if use_tcp:
                for s in (ca, cb):
                    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            stop_ev = threading.Event()
            bridge = L2Bridge(
                loss_pct=args.loss_pct,
                udp_port=args.udp_port,
                udp_port_ba=args.udp_port_ba,
                reorder_pairs_ab=swaps_ab,
                reorder_pairs_ba=swaps_ba,
                drop_log_path=Path(args.drop_log) if args.drop_log else None,
                measure_trials=args.measure_trials,
                trial_log_dir=Path(args.session_log_dir) if args.session_log_dir else None,
            )
            active_stop[0] = stop_ev
            if shutdown_ev.is_set():
                stop_ev.set()
            try:
                stats = bridge.bridge_sockets(ca, cb, stop_ev)
            finally:
                active_stop[0] = None
            print(json.dumps(stats, indent=2))
        else:
            sess_dir = Path(args.session_log_dir) if args.session_log_dir else None
            trials: list[dict] = []
            for sess_idx in range(1, args.sessions + 1):
                if shutdown_ev.is_set():
                    break
                ca, cb = _accept_pair_concurrent(sa, sb, shutdown_ev)
                if ca is None or cb is None:
                    break
                if use_tcp:
                    for s in (ca, cb):
                        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                try:
                    tlog = (sess_dir / f"trial-{sess_idx:03d}.json") if sess_dir else None
                    stop_ev = threading.Event()
                    bridge = L2Bridge(
                        loss_pct=args.loss_pct,
                        udp_port=args.udp_port,
                        udp_port_ba=args.udp_port_ba,
                        reorder_pairs_ab=swaps_ab,
                        reorder_pairs_ba=swaps_ba,
                        drop_log_path=tlog,
                    )
                    active_stop[0] = stop_ev
                    if shutdown_ev.is_set():
                        stop_ev.set()
                    try:
                        snap = bridge.bridge_sockets(ca, cb, stop_ev)
                    finally:
                        active_stop[0] = None
                    snap["trial"] = sess_idx
                    trials.append(snap)
                finally:
                    for s in (ca, cb):
                        try:
                            s.close()
                        except OSError:
                            pass
                    ca = cb = None
            agg = {
                "sessions_requested": args.sessions,
                "sessions_completed": len(trials),
                "trials": trials,
            }
            if args.drop_log:
                dlp = Path(args.drop_log)
                dlp.parent.mkdir(parents=True, exist_ok=True)
                dlp.write_text(json.dumps(agg, indent=2) + "\n", encoding="utf-8")
            print(json.dumps(agg, indent=2))
    finally:
        for s in (ca, cb, sa, sb):
            if s is not None:
                try:
                    s.close()
                except OSError:
                    pass
        if not use_tcp:
            for sp in (args.sock_a, args.sock_b):
                try:
                    if sp and os.path.exists(sp):
                        os.unlink(sp)
                except OSError:
                    pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
