#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Fail when the README names another version as the latest release than CMakeLists.txt builds."""
import re
import sys
from pathlib import Path


def problem(cmake: str, readme: str) -> str | None:
    version = re.search(r"^project\(\S+ VERSION (\d+\.\d+\.\d+)", cmake, re.M).group(1)
    line = re.search(r"^Latest release: \[`v([\d.]+)`\]\(\S+/releases/tag/v([\d.]+)\)", readme, re.M)
    if not line:
        return "README.md has no line 'Latest release: [`vX.Y.Z`](.../releases/tag/vX.Y.Z)'"
    if line.groups() != (version, version):
        return f"README.md names {line.groups()} as the latest release, but CMakeLists.txt builds {version}"
    return None


def main() -> int:
    good = "project(X VERSION 1.2.3 LANGUAGES C)"
    assert problem(good, "Latest release: [`v1.2.3`](https://x/releases/tag/v1.2.3), a preview") is None
    assert problem(good, "Latest release: [`v1.2.2`](https://x/releases/tag/v1.2.2), a preview")
    assert problem(good, "Latest release: [`v1.2.3`](https://x/releases/tag/v1.2.2), a preview")
    assert problem(good, "no version")
    root = Path(__file__).resolve().parent.parent
    found = problem((root / "CMakeLists.txt").read_text(encoding="utf-8"), (root / "README.md").read_text(encoding="utf-8"))
    print(found or "README_VERSION_OK")
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
