#!/usr/bin/env python3
"""
Verify an unpacked PeripheralLink-Virtualization release archive by running the
packaged binaries directly from a clean extraction directory (never from the
build tree):
  - `bin/pl_qemu_cli` (or `.exe`) against an independent loopback TCP mock QMP
    server (`qmp-status` and `quit`).
  - `bin/pl_pty_bridge` on `linux-x64` over a real kernel PTY (`/dev/pts/*`).
  - All 12 unsigned Windows WDF driver files under `drivers/x64/` on `windows-x64`.
"""
from __future__ import annotations

import argparse
import json
import os
import select
import shutil
import socket
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
import zipfile
from pathlib import Path

REQUIRED_DOCS = (
    "LICENSE",
    "CHANGELOG.md",
    "siblings.lock",
)

WINDOWS_DRIVERS = (
    "drivers/x64/pl_vhid/pl_vhid.cat",
    "drivers/x64/pl_vhid/pl_vhid.inf",
    "drivers/x64/pl_vhid/pl_vhid.sys",
    "drivers/x64/pl_vnet/pl_vnet.cat",
    "drivers/x64/pl_vnet/pl_vnet.inf",
    "drivers/x64/pl_vnet/pl_vnet.sys",
    "drivers/x64/pl_vserial/pl_vserial.cat",
    "drivers/x64/pl_vserial/pl_vserial.dll",
    "drivers/x64/pl_vserial/pl_vserial.inf",
    "drivers/x64/pl_vusb/pl_vusb.cat",
    "drivers/x64/pl_vusb/pl_vusb.inf",
    "drivers/x64/pl_vusb/pl_vusb.sys",
)


def _safe_extract(archive_path: Path, dest: Path) -> None:
    dest_resolved = dest.resolve()
    name = archive_path.name.lower()
    if name.endswith(".zip"):
        with zipfile.ZipFile(archive_path, "r") as zf:
            for info in zf.infolist():
                norm = info.filename.replace("\\", "/")
                if norm.startswith("/") or ".." in Path(norm).parts:
                    raise ValueError(f"Unsafe zip member path: {info.filename!r}")
                target = (dest_resolved / norm).resolve()
                if dest_resolved not in target.parents and target != dest_resolved:
                    raise ValueError(f"Zip member escapes extraction dir: {info.filename!r}")
            zf.extractall(dest_resolved)
    elif name.endswith(".tar.gz") or name.endswith(".tgz"):
        with tarfile.open(archive_path, "r:gz") as tf:
            for member in tf.getmembers():
                norm = member.name.replace("\\", "/")
                if norm.startswith("/") or ".." in Path(norm).parts:
                    raise ValueError(f"Unsafe tar member path: {member.name!r}")
                target = (dest_resolved / norm).resolve()
                if dest_resolved not in target.parents and target != dest_resolved:
                    raise ValueError(f"Tar member escapes extraction dir: {member.name!r}")
            tf.extractall(dest_resolved)
    else:
        raise ValueError(f"Unsupported archive format: {archive_path}")


class _MockQmpServer:
    def __init__(self) -> None:
        self.observed: list[str] = []
        self._lock = threading.Lock()
        self._stop = threading.Event()
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._sock.bind(("127.0.0.1", 0))
        self._sock.listen(4)
        self._sock.settimeout(0.2)
        self.port = int(self._sock.getsockname()[1])
        self._thread = threading.Thread(target=self._serve, daemon=True)

    def start(self) -> None:
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        try:
            self._sock.close()
        except OSError:
            pass
        self._thread.join(timeout=3.0)

    def snapshot_observed(self) -> list[str]:
        with self._lock:
            return list(self.observed)

    def _handle_client(self, conn: socket.socket) -> None:
        conn.settimeout(0.2)
        greeting = {
            "QMP": {
                "version": {
                    "qemu": {"major": 8, "minor": 2, "micro": 2},
                    "package": "pkg-verify",
                },
                "capabilities": [],
            }
        }
        try:
            conn.sendall((json.dumps(greeting) + "\r\n").encode("utf-8"))
        except OSError:
            return

        buf = bytearray()
        while not self._stop.is_set():
            try:
                chunk = conn.recv(4096)
            except socket.timeout:
                continue
            except OSError:
                break
            if not chunk:
                break
            buf.extend(chunk)
            while b"\n" in buf:
                idx = buf.index(b"\n")
                raw = bytes(buf[:idx]).strip()
                del buf[: idx + 1]
                if not raw:
                    continue
                try:
                    msg = json.loads(raw.decode("utf-8"))
                except (UnicodeDecodeError, json.JSONDecodeError):
                    conn.sendall(b'{"error":{"class":"GenericError","desc":"bad json"}}\r\n')
                    continue
                cmd = msg.get("execute", "")
                with self._lock:
                    self.observed.append(cmd)
                if cmd == "qmp_capabilities":
                    conn.sendall(b'{"return":{}}\r\n')
                elif cmd == "query-status":
                    conn.sendall(b'{"return":{"running":true,"singlestep":false,"status":"running"}}\r\n')
                elif cmd == "quit":
                    conn.sendall(b'{"return":{}}\r\n')
                    return
                else:
                    conn.sendall(b'{"error":{"class":"CommandNotFound","desc":"unexpected cmd"}}\r\n')

    def _serve(self) -> None:
        while not self._stop.is_set():
            try:
                conn, _ = self._sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            try:
                self._handle_client(conn)
            finally:
                try:
                    conn.close()
                except OSError:
                    pass


def _verify_pty_bridge(bridge_path: Path) -> None:
    import signal
    import termios

    proc = subprocess.Popen(
        [str(bridge_path), "10000"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    slave_path = ""
    try:
        assert proc.stdout is not None
        deadline = time.monotonic() + 5.0
        while time.monotonic() < deadline:
            r, _, _ = select.select([proc.stdout], [], [], 0.1)
            if r:
                line = proc.stdout.readline()
                if not line:
                    break
                if line.startswith("PTY_SLAVE="):
                    slave_path = line.split("=", 1)[1].strip()
                    break
            elif proc.poll() is not None:
                break
        if not slave_path:
            raise AssertionError(f"pl_pty_bridge did not emit PTY_SLAVE= (rc={proc.poll()})")

        fd = os.open(slave_path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        try:
            attrs = termios.tcgetattr(fd)
            attrs[3] &= ~(termios.ECHO | termios.ICANON | termios.ISIG)
            attrs[0] &= ~(termios.ICRNL | termios.IXON | termios.IXOFF)
            attrs[1] &= ~termios.OPOST
            termios.tcsetattr(fd, termios.TCSANOW, attrs)

            def exchange(cmd: str) -> str:
                os.write(fd, (cmd + "\r\n").encode("utf-8"))
                out = bytearray()
                end = time.monotonic() + 2.0
                while time.monotonic() < end:
                    r, _, _ = select.select([fd], [], [], 0.1)
                    if not r:
                        continue
                    chunk = os.read(fd, 512)
                    if not chunk:
                        continue
                    out.extend(chunk)
                    if b"\n" in out:
                        return out.decode("utf-8", errors="replace")
                raise AssertionError(f"Timeout waiting for PTY reply to {cmd!r}")

            r_id = exchange("@ID?")
            if "PL-REF-LP1" not in r_id or "PROTO=PLDL-1" not in r_id:
                raise AssertionError(f"Unexpected @ID? reply from pl_pty_bridge: {r_id!r}")
            r_set = exchange("@SET media.darkness=27")
            if "OK media.darkness=27" not in r_set:
                raise AssertionError(f"Unexpected @SET reply from pl_pty_bridge: {r_set!r}")
            r_get = exchange("@GET media.darkness")
            if "media.darkness=27" not in r_get:
                raise AssertionError(f"Unexpected @GET reply from pl_pty_bridge: {r_get!r}")
        finally:
            os.close(fd)

        proc.send_signal(signal.SIGTERM)
        rc = proc.wait(timeout=3.0)
        if rc != 0:
            raise AssertionError(f"pl_pty_bridge exited {rc} after SIGTERM (expected 0)")
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=3.0)


def verify_archive(archive_path: Path, platform: str) -> None:
    if platform not in ("linux-x64", "windows-x64"):
        raise ValueError(f"Unsupported platform: {platform}")
    if not archive_path.is_file():
        raise FileNotFoundError(f"Archive not found: {archive_path}")

    with tempfile.TemporaryDirectory(prefix=f"pl_pkg_lab_{platform}_") as td:
        extract_dir = Path(td)
        _safe_extract(archive_path, extract_dir)

        for req in REQUIRED_DOCS:
            p = extract_dir / req
            if not p.is_file() or p.stat().st_size == 0:
                raise AssertionError(f"Missing or empty required file: {req}")

        qemu_rel = "bin/pl_qemu_cli.exe" if platform == "windows-x64" else "bin/pl_qemu_cli"
        qemu_cli = extract_dir / qemu_rel
        if not qemu_cli.is_file() or qemu_cli.stat().st_size == 0:
            raise AssertionError(f"Missing or empty packaged binary: {qemu_rel}")

        drivers_flag = "skipped"
        if platform == "windows-x64":
            for drel in WINDOWS_DRIVERS:
                dp = extract_dir / drel
                if not dp.is_file() or dp.stat().st_size == 0:
                    raise AssertionError(f"Missing or empty unsigned driver file: {drel}")
            drivers_flag = "true"

        srv = _MockQmpServer()
        srv.start()
        try:
            r_st = subprocess.run(
                [str(qemu_cli), "qmp-status", "--qmp-tcp", f"127.0.0.1:{srv.port}"],
                text=True,
                capture_output=True,
                timeout=15,
            )
            if r_st.returncode != 0:
                raise AssertionError(f"pl_qemu_cli qmp-status failed rc={r_st.returncode}: {r_st.stdout} {r_st.stderr}")
            j_st = json.loads(r_st.stdout)
            if j_st.get("running") is not True or j_st.get("status") != "running":
                raise AssertionError(f"Unexpected qmp-status JSON: {j_st}")
            obs = srv.snapshot_observed()
            if "qmp_capabilities" not in obs or "query-status" not in obs:
                raise AssertionError(f"Mock QMP server missed expected commands: {obs}")

            r_q = subprocess.run(
                [str(qemu_cli), "quit", "--qmp-tcp", f"127.0.0.1:{srv.port}"],
                text=True,
                capture_output=True,
                timeout=15,
            )
            if r_q.returncode != 0:
                raise AssertionError(f"pl_qemu_cli quit failed rc={r_q.returncode}: {r_q.stdout} {r_q.stderr}")
            j_q = json.loads(r_q.stdout)
            if j_q.get("ok") is not True:
                raise AssertionError(f"Unexpected quit JSON: {j_q}")
            obs = srv.snapshot_observed()
            if "quit" not in obs:
                raise AssertionError(f"Mock QMP server did not observe quit: {obs}")
        finally:
            srv.stop()

        pty_flag = "skipped"
        if platform == "linux-x64":
            pty_bridge = extract_dir / "bin/pl_pty_bridge"
            if not pty_bridge.is_file() or pty_bridge.stat().st_size == 0:
                raise AssertionError("Missing or empty packaged binary: bin/pl_pty_bridge")
            _verify_pty_bridge(pty_bridge)
            pty_flag = "true"

    print(
        f"PACKAGED_LAB_VERIFY_OK platform={platform} qemu_cli_ok=true "
        f"pty_bridge_ok={pty_flag} drivers_ok={drivers_flag}"
    )


def _write_synthetic_archive(stage: Path, out_path: Path, platform: str) -> None:
    if platform == "windows-x64":
        with zipfile.ZipFile(out_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
            for item in stage.rglob("*"):
                if item.is_file():
                    zf.write(item, item.relative_to(stage).as_posix())
    else:
        with tarfile.open(out_path, "w:gz") as tf:
            for item in stage.rglob("*"):
                if item.is_file():
                    tf.add(item, arcname=item.relative_to(stage).as_posix())


def _expect_fail(fn, desc: str) -> None:
    try:
        fn()
    except Exception:
        return
    raise AssertionError(f"Expected self-test failure for: {desc}")


def run_self_test(platform: str, qemu_cli: Path, pty_bridge: Path | None) -> None:
    if not qemu_cli.is_file():
        raise FileNotFoundError(f"pl_qemu_cli not found: {qemu_cli}")
    if platform == "linux-x64" and (pty_bridge is None or not pty_bridge.is_file()):
        raise FileNotFoundError(f"pl_pty_bridge required for linux-x64 self-test: {pty_bridge}")

    ext = ".zip" if platform == "windows-x64" else ".tar.gz"
    qemu_rel = "bin/pl_qemu_cli.exe" if platform == "windows-x64" else "bin/pl_qemu_cli"

    with tempfile.TemporaryDirectory(prefix="pl_pkg_lab_selftest_") as td:
        root = Path(td)

        def make_archive(name: str, omit: str = "", corrupt: str = "") -> Path:
            st = root / name
            for rel in REQUIRED_DOCS:
                fp = st / rel
                fp.parent.mkdir(parents=True, exist_ok=True)
                fp.write_text(f"fixture {rel}\n", encoding="utf-8", newline="\n")
            if omit != "qemu":
                qp = st / qemu_rel
                qp.parent.mkdir(parents=True, exist_ok=True)
                if corrupt == "qemu":
                    qp.write_bytes(b"CORRUPT_BINARY")
                else:
                    shutil.copy2(qemu_cli, qp)
            if platform == "linux-x64" and omit != "pty":
                pp = st / "bin/pl_pty_bridge"
                pp.parent.mkdir(parents=True, exist_ok=True)
                if corrupt == "pty":
                    pp.write_bytes(b"CORRUPT_BINARY")
                else:
                    assert pty_bridge is not None
                    shutil.copy2(pty_bridge, pp)
            if platform == "windows-x64":
                for drel in WINDOWS_DRIVERS:
                    if omit == "vusb_sys" and drel.endswith("pl_vusb.sys"):
                        continue
                    dp = st / drel
                    dp.parent.mkdir(parents=True, exist_ok=True)
                    dp.write_bytes(b"fixture-driver")
            arch = root / f"{name}{ext}"
            _write_synthetic_archive(st, arch, platform)
            return arch

        verify_archive(make_archive("clean"), platform)
        _expect_fail(lambda: verify_archive(make_archive("no_qemu", omit="qemu"), platform), "missing pl_qemu_cli")
        _expect_fail(lambda: verify_archive(make_archive("bad_qemu", corrupt="qemu"), platform), "corrupt pl_qemu_cli")
        if platform == "linux-x64":
            _expect_fail(lambda: verify_archive(make_archive("no_pty", omit="pty"), platform), "missing pl_pty_bridge")
            _expect_fail(lambda: verify_archive(make_archive("bad_pty", corrupt="pty"), platform), "corrupt pl_pty_bridge")
        else:
            _expect_fail(lambda: verify_archive(make_archive("no_vusb", omit="vusb_sys"), platform), "missing pl_vusb.sys")

    print(
        f"PACKAGED_LAB_SELF_TEST_OK platform={platform} "
        "clean=pass missing_qemu=fail corrupt_qemu=fail extra_faults=fail"
    )


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--archive", help="Path to .tar.gz or .zip release archive")
    ap.add_argument("--platform", required=True, choices=["linux-x64", "windows-x64"])
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--qemu-cli", help="Path to built pl_qemu_cli (for --self-test)")
    ap.add_argument("--pty-bridge", help="Path to built pl_pty_bridge (for linux-x64 --self-test)")
    args = ap.parse_args()

    if args.self_test:
        if not args.qemu_cli:
            ap.error("--self-test requires --qemu-cli")
        run_self_test(args.platform, Path(args.qemu_cli), Path(args.pty_bridge) if args.pty_bridge else None)
    else:
        if not args.archive:
            ap.error("--archive is required unless --self-test is set")
        verify_archive(Path(args.archive), args.platform)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
