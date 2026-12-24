#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Count how many passes of the repeated two-way test lost no datagram (TWO_WAY_PASSES in run_windows_two_guest_udp.sh)."""
import json
import sys
from pathlib import Path

DATAGRAMS = 1000
SWAPPED_PAIRS = 20


def sent_at_the_same_time(a: dict, b: dict) -> bool:
    """Whether the two guests' send times overlap. PowerShell writes seven decimals, which compare as text."""
    return max(a["tx"]["send_start_utc"], b["tx"]["send_start_utc"]) < min(a["tx"]["send_end_utc"], b["tx"]["send_end_utc"])


def direction(sender: dict, receiver: dict, bridge: dict, way: str) -> tuple[bool, str]:
    """Return whether one direction ("a_to_b" or "b_to_a") arrived complete and in the order of the bridge, and what to print."""
    missing = receiver["rx"]["missing_seqs"] or []
    if missing:
        if bridge[f"data_udp_seen_{way}"] == 0:
            return False, f"lost {len(missing)}: nothing reached the bridge"
        before_bridge = bridge["data_udp_missing_at_bridge" + ("_b_to_a" if way == "b_to_a" else "")]
        return False, f"lost {len(missing)}: {missing} (missing at the bridge already: {before_bridge})"
    if receiver["rx"]["received_count"] != DATAGRAMS:
        return False, f"received {receiver['rx']['received_count']} datagrams"
    if receiver["rx"]["sorted_framed_sha256"] != sender["tx"]["framed_sha256"]:
        return False, "contents differ"
    swapped = bridge[f"swapped_pairs_{way}"]
    if len(swapped) != SWAPPED_PAIRS or (receiver["rx"]["observed_swapped_pairs"] or []) != swapped:
        return False, f"order differs from the bridge's {len(swapped)} swaps"
    return True, "complete"


def report(results: Path, expected: int) -> int:
    guests = {role: json.loads((results / f"guest{role}" / "summary.json").read_text(encoding="utf-8-sig")) for role in "AB"}
    for role, guest in guests.items():
        assert guest["status"] == "pass" and guest["mode"] == "two_way_repeat", guest
        assert guest["verifier_active"] is True and guest["minidump_count"] == 0, (role, guest)
    complete = lost = not_measured = 0
    for n in range(1, expected + 1):
        a, b = (guests[role]["passes"][n - 1] for role in "AB")
        assert a["pass"] == n and b["pass"] == n
        if a["error"] or b["error"]:
            not_measured += 1
            print(f"TWO_WAY_PASS {n} not completed: A={a['error']} B={b['error']}")
            continue
        if not sent_at_the_same_time(a["result"], b["result"]):
            not_measured += 1
            print(f"TWO_WAY_PASS {n} not completed: the guests did not send at the same time")
            continue
        bridge = json.loads((results / f"bridge-two_way_{n}.json").read_text(encoding="utf-8"))
        ok_ab, text_ab = direction(a["result"], b["result"], bridge, "a_to_b")
        ok_ba, text_ba = direction(b["result"], a["result"], bridge, "b_to_a")
        complete += ok_ab and ok_ba
        lost += len(b["result"]["rx"]["missing_seqs"] or []) + len(a["result"]["rx"]["missing_seqs"] or [])
        print(f"TWO_WAY_PASS {n} A->B {text_ab}; B->A {text_ba}")
    sent = 2 * DATAGRAMS * (expected - not_measured)
    print(f"TWO_WAY_REPEAT passes={expected} complete={complete} not_completed={not_measured} lost_datagrams={lost} of {sent}")
    return 1 if not_measured else 0


def self_test() -> None:
    import tempfile

    pairs = [[20 * n, 20 * n + 1] for n in range(1, SWAPPED_PAIRS + 1)]
    def guest(missing, start="2026-12-24T20:30:00.0000000Z", end="2026-12-24T20:30:05.0000000Z"):
        return {"tx": {"framed_sha256": "x", "send_start_utc": start, "send_end_utc": end}, "rx": {"missing_seqs": missing, "received_count": DATAGRAMS - len(missing),
                "sorted_framed_sha256": "x", "observed_swapped_pairs": pairs}}
    def bridge(missing=(), swaps=pairs, seen=DATAGRAMS):
        return {"swapped_pairs_a_to_b": swaps, "swapped_pairs_b_to_a": pairs, "data_udp_seen_a_to_b": seen, "data_udp_seen_b_to_a": DATAGRAMS,
                "data_udp_missing_at_bridge": list(missing), "data_udp_missing_at_bridge_b_to_a": []}
    assert direction(guest([]), guest([]), bridge(), "a_to_b") == (True, "complete")
    assert not direction(guest([]), guest([486]), bridge([486]), "a_to_b")[0]
    assert "nothing reached" in direction(guest([]), guest(list(range(DATAGRAMS))), bridge(seen=0), "a_to_b")[1]
    no_swaps = guest([])
    no_swaps["rx"]["observed_swapped_pairs"] = []
    assert not direction(guest([]), no_swaps, bridge(swaps=[]), "a_to_b")[0]
    assert sent_at_the_same_time(guest([]), guest([]))
    assert not sent_at_the_same_time(guest([]), guest([], "2026-12-24T20:30:05.0000000Z", "2026-12-24T20:30:09.0000000Z"))
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        def write(b_missing, error=None):
            for role in "AB":
                (root / f"guest{role}").mkdir(exist_ok=True)
                passes = [{"pass": 1, "error": None, "result": guest([])},
                          {"pass": 2, "error": error, "result": None if error else guest(b_missing if role == "B" else [])}]
                (root / f"guest{role}" / "summary.json").write_text(json.dumps(
                    {"status": "pass", "mode": "two_way_repeat", "verifier_active": True, "minidump_count": 0, "passes": passes}))
            for n in (1, 2):
                (root / f"bridge-two_way_{n}.json").write_text(json.dumps(bridge(b_missing)))
        write([])
        assert report(root, 2) == 0
        write([486])
        assert report(root, 2) == 0
        write([], error="timed out")
        assert report(root, 2) == 1
    print("TWO_WAY_REPEAT_REPORT_SELF_TEST_OK")


if __name__ == "__main__":
    if sys.argv[1:] == ["--self-test"]:
        self_test()
    else:
        sys.exit(report(Path(sys.argv[1]), int(sys.argv[2])))
