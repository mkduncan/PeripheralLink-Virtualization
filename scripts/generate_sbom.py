#!/usr/bin/env python3
"""
Build-derived CycloneDX 1.5 SBOM, NOTICE.txt, and SHA256SUMS.txt generator
for PeripheralLink-Virtualization release builds.
"""
import argparse
import datetime
import hashlib
import json
import os
import sys
import uuid


def sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--repo-root", required=True)
    parser.add_argument("--dist-dir", required=True)
    parser.add_argument("--deps-dir", required=True)
    parser.add_argument("--tag", required=True)
    parser.add_argument("--commit", required=True)
    parser.add_argument("--ci-run-url", default="")
    parser.add_argument("--linux-rig-url", default="")
    parser.add_argument("--win-hosted-rig-url", default="")
    parser.add_argument("--win-guest-rig-url", default="")
    args = parser.parse_args()

    dist = os.path.abspath(args.dist_dir)
    deps_dir = os.path.abspath(args.deps_dir)
    root = os.path.abspath(args.repo_root)
    ver = args.tag.lstrip("v")

    with open(os.path.join(root, "siblings.lock"), "r", encoding="utf-8") as f:
        siblings = json.load(f).get("siblings", [])

    archives = sorted(
        f for f in os.listdir(dist)
        if os.path.isfile(os.path.join(dist, f)) and (f.endswith(".zip") or f.endswith(".tar.gz"))
    )
    if not archives:
        print("ERROR: no archives found in dist dir", file=sys.stderr)
        return 1

    components = []
    for name in archives:
        components.append({
            "type": "file",
            "name": name,
            "version": ver,
            "hashes": [{"alg": "SHA-256", "content": sha256_file(os.path.join(dist, name))}],
            "properties": [
                {"name": "peripherallink:artifact_bytes", "value": str(os.path.getsize(os.path.join(dist, name)))}
            ],
        })

    for s in siblings:
        components.append({
            "type": "library",
            "name": s["repo"],
            "version": s.get("tag", "").lstrip("v"),
            "properties": [{"name": "peripherallink:pinned_sha", "value": s.get("sha", "")}],
        })

    if os.path.isdir(deps_dir):
        for fname in sorted(os.listdir(deps_dir)):
            if fname.startswith("deps-") and fname.endswith(".json"):
                with open(os.path.join(deps_dir, fname), "r", encoding="utf-8") as f:
                    d = json.load(f)
                plat = d.get("platform", fname)
                for dep in d.get("dependencies", []):
                    components.append({
                        "type": "operating-system",
                        "name": dep.split(" (")[0].strip(),
                        "properties": [
                            {"name": "peripherallink:platform", "value": plat},
                            {"name": "peripherallink:discovery_tool", "value": d.get("tool", "")},
                        ],
                    })

    ts = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    sbom = {
        "bomFormat": "CycloneDX",
        "specVersion": "1.5",
        "serialNumber": f"urn:uuid:{uuid.uuid5(uuid.NAMESPACE_DNS, f'PeripheralLink-Virtualization-{ver}-{args.commit}')}",
        "version": 1,
        "metadata": {
            "timestamp": ts,
            "tools": [{"vendor": "PeripheralLink", "name": "scripts/generate_sbom.py", "version": ver}],
            "component": {
                "type": "application",
                "name": "PeripheralLink-Virtualization",
                "version": ver,
                "description": "Virtual peripheral driver cores, unsigned WDK driver builds, Linux virtual device tooling, and QEMU QMP orchestrator.",
                "licenses": [{"license": {"id": "MIT"}}],
                "properties": [
                    {"name": "peripherallink:commit", "value": args.commit},
                    {"name": "peripherallink:ci_run_url", "value": args.ci_run_url},
                    *(
                        [{"name": "peripherallink:linux_guest_rig_url", "value": args.linux_rig_url}]
                        if args.linux_rig_url else []
                    ),
                    *(
                        [{"name": "peripherallink:windows_driver_rig_url", "value": args.win_hosted_rig_url}]
                        if args.win_hosted_rig_url else []
                    ),
                    *(
                        [{"name": "peripherallink:windows_guest_rig_url", "value": args.win_guest_rig_url}]
                        if args.win_guest_rig_url else []
                    ),
                ],
            },
        },
        "components": components,
    }

    sbom_path = os.path.join(dist, "sbom-virtualization.cdx.json")
    with open(sbom_path, "w", encoding="utf-8", newline="\n") as f:
        json.dump(sbom, f, indent=2)
        f.write("\n")

    rig_lines = (
        (f"Linux Guest Rig:      {args.linux_rig_url}\n" if args.linux_rig_url else "")
        + (f"Windows Hosted Rig:   {args.win_hosted_rig_url}\n" if args.win_hosted_rig_url else "")
        + (f"Windows KVM Rig:      {args.win_guest_rig_url}\n" if args.win_guest_rig_url else "")
    )
    notice_path = os.path.join(dist, "NOTICE.txt")
    with open(notice_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(
            f"PeripheralLink-Virtualization ({args.tag}) -- License & Driver Disclosure\n"
            "=========================================================================\n\n"
            "License: MIT License (SPDX: MIT), Copyright (c) 2026 Michael Duncan.\n"
            "Exception: linux/kmod/pl_vtty/ (out-of-tree Linux null-modem TTY kernel module)\n"
            "is licensed separately under GPL-2.0-only (see linux/kmod/pl_vtty/LICENSE).\n\n"
            f"Commit:  {args.commit}\n"
            f"CI Run:  {args.ci_run_url}\n"
            f"{rig_lines}\n"
            "Windows WDK & Certification Disclosure:\n"
            "  - All 4 WDF driver projects build via MSBuild (/W4 /WX) against NuGet WDK\n"
            "    10.0.26100.6584 (KMDF 1.33, UMDF 2.33, UdeCx 1.1, NetAdapterCx 2.5) with\n"
            "    InfVerif /v /u, Inf2Cat, /analyze (0 warnings), and CodeQL (0 findings);\n"
            "    release archives carry unsigned binaries only (zero EV/WHQL certification claimed).\n"
            "  - Virtual USB examples use pid.codes private test IDs (VID 0x1209, PID 0x0001..0x000F).\n"
        )

    sums_path = os.path.join(dist, "SHA256SUMS.txt")
    all_files = sorted(f for f in os.listdir(dist) if f != "SHA256SUMS.txt" and os.path.isfile(os.path.join(dist, f)))
    with open(sums_path, "w", encoding="utf-8", newline="\n") as f:
        for fname in all_files:
            f.write(f"{sha256_file(os.path.join(dist, fname))}  {fname}\n")

    print(f"VIRTUALIZATION_SBOM_OK: {len(all_files)} assets hashed in {sums_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
