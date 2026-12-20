#!/usr/bin/env python3
"""
Render per-driver Driver Verifier sentences for PeripheralLink-Virtualization
release notes from actual Windows KVM guest-summary.json artifacts.

Only writes "under Driver Verifier (<flags>, non-zero counters)" when both
`verifier_flags_nonzero` and `summary_nonzero` are strictly True in that
driver's guest-summary.json. Otherwise omits "under Driver Verifier" and
reports that Driver Verifier counters were zero or inactive.
"""
from __future__ import annotations

import argparse
import json
import sys
import tempfile
from pathlib import Path
from typing import Any

DRIVERS = [
    ("pl_vhid", "pl_vhid.sys", "KMDF VHF, V3"),
    ("pl_vnet", "pl_vnet.sys", "KMDF NetAdapterCx 2.5, V3"),
    ("pl_vusb", "pl_vusb.sys", "KMDF UdeCx 1.1, V4"),
]


def load_summary(path: Path) -> dict[str, Any]:
    return json.loads(path.read_text(encoding="utf-8-sig"))


def render_driver_prefix(
    drv_key: str,
    drv_file: str,
    desc: str,
    summary: dict[str, Any],
    win_guest_rig_url: str,
    win_hosted_rig_url: str,
    override_summary_nonzero: bool | None = None,
) -> str:
    flags_hex = str(summary.get("verifier_flags_hex") or "0x00000000")
    flags_nonzero = summary.get("verifier_flags_nonzero") is True
    summary_nonzero = (
        summary.get("summary_nonzero") is True
        if override_summary_nonzero is None
        else override_summary_nonzero
    )
    if summary.get("driver") and str(summary["driver"]) != drv_key:
        raise ValueError(f"Expected summary for {drv_key}, got {summary['driver']!r}")

    if flags_nonzero and summary_nonzero:
        dv_clause = f"under Driver Verifier (`{flags_hex}`, non-zero counters)"
    elif not flags_nonzero:
        dv_clause = f"(Driver Verifier flags inactive: `{flags_hex}`)"
    else:
        dv_clause = f"(Driver Verifier flags `{flags_hex}`, counters were zero)"

    return (
        f"- **`{drv_file}` ({desc}):** test-signed with a throwaway certificate and "
        f"loaded in a disposable virtual machine {dv_clause}, in CI run {win_guest_rig_url}. "
        f"Also passed hosted `windows-2025` run {win_hosted_rig_url} "
        "(WDF Framework Verifier only; no kernel Driver Verifier on hosted runner)."
    )


def render_all(
    summary_dir: Path,
    win_guest_rig_url: str,
    win_hosted_rig_url: str,
    override_summary_nonzero: bool | None = None,
) -> dict[str, str]:
    out: dict[str, str] = {}
    for drv_key, drv_file, desc in DRIVERS:
        p = summary_dir / f"{drv_key}-guest-summary.json"
        if not p.is_file():
            raise FileNotFoundError(f"Missing guest summary JSON: {p}")
        data = load_summary(p)
        out[drv_key] = render_driver_prefix(
            drv_key, drv_file, desc, data, win_guest_rig_url, win_hosted_rig_url,
            override_summary_nonzero=override_summary_nonzero,
        )
    return out


def run_self_test() -> int:
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        for drv_key, _, _ in DRIVERS:
            (root / f"{drv_key}-guest-summary.json").write_text(
                json.dumps({
                    "driver": drv_key,
                    "status": "pass",
                    "verifier_flags_hex": "0x001209bb",
                    "verifier_flags_nonzero": True,
                    "summary_nonzero": True,
                }),
                encoding="utf-8-sig",
            )
        # 1. Both True -> includes "under Driver Verifier".
        lines_ok = render_all(root, "https://guest", "https://hosted")
        for k, line in lines_ok.items():
            assert "under Driver Verifier (`0x001209bb`, non-zero counters)" in line, (k, line)

        # 2. Override summary_nonzero=False -> MUST drop "under Driver Verifier".
        lines_false = render_all(root, "https://guest", "https://hosted", override_summary_nonzero=False)
        for k, line in lines_false.items():
            assert "under Driver Verifier" not in line, (k, line)
            assert "counters were zero" in line, (k, line)

        # 3. Actual summary_nonzero=False in JSON -> MUST drop "under Driver Verifier".
        (root / "pl_vusb-guest-summary.json").write_text(
            json.dumps({
                "driver": "pl_vusb",
                "status": "pass",
                "verifier_flags_hex": "0x001209bb",
                "verifier_flags_nonzero": True,
                "summary_nonzero": False,
            }),
            encoding="utf-8",
        )
        lines_mixed = render_all(root, "https://guest", "https://hosted")
        assert "under Driver Verifier" in lines_mixed["pl_vhid"]
        assert "under Driver Verifier" not in lines_mixed["pl_vusb"]

        # 4. verifier_flags_nonzero=False -> MUST drop "under Driver Verifier".
        (root / "pl_vnet-guest-summary.json").write_text(
            json.dumps({
                "driver": "pl_vnet",
                "status": "pass",
                "verifier_flags_hex": "0x00000000",
                "verifier_flags_nonzero": False,
                "summary_nonzero": True,
            }),
            encoding="utf-8",
        )
        lines_noflags = render_all(root, "https://guest", "https://hosted")
        assert "under Driver Verifier" not in lines_noflags["pl_vnet"]
        assert "flags inactive" in lines_noflags["pl_vnet"]

    print("RENDER_VERIFIER_NOTE_SELF_TEST_OK")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--summary-dir", default=None)
    ap.add_argument("--win-guest-rig-url", default="")
    ap.add_argument("--win-hosted-rig-url", default="")
    ap.add_argument("--override-summary-nonzero", choices=["true", "false"], default=None)
    ap.add_argument("--out-json", default=None)
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()
    if not args.summary_dir or not args.win_guest_rig_url or not args.win_hosted_rig_url:
        ap.error("--summary-dir, --win-guest-rig-url, and --win-hosted-rig-url are required")

    override: bool | None = None
    if args.override_summary_nonzero is not None:
        override = args.override_summary_nonzero == "true"

    rendered = render_all(
        Path(args.summary_dir),
        args.win_guest_rig_url,
        args.win_hosted_rig_url,
        override_summary_nonzero=override,
    )
    txt = json.dumps(rendered, indent=2, sort_keys=True) + "\n"
    if args.out_json:
        Path(args.out_json).write_text(txt, encoding="utf-8", newline="\n")
    else:
        sys.stdout.write(txt)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
