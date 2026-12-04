#!/usr/bin/env python3
"""Native multi-OS end-to-end tests for opensvr and openlnk.

Uses Python 3 standard library only.
- POSIX (Linux & macOS):
  * Test A: Named-pipe (--pipe <-> --peer-pipe) + Virtual FAT16 (--dir) E2E
  * Test B: Virtual PTY (--port <-> --port) serial termios E2E
  * Test C: Read-only (--read-only) enforcement E2E
- Windows (win32):
  * --version and --self-test verification for opensvr.exe and openlnk.exe
"""

from __future__ import annotations

import argparse
import errno
import os
import select
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

CMD_TIMEOUT_S = 20
PROC_STOP_TIMEOUT_S = 5
FIFO_WAIT_TIMEOUT_S = 5.0


def resolve_binaries(build_dir: Path) -> tuple[Path, Path]:
    """Resolve opensvr and openlnk binary paths for the current platform."""
    if sys.platform == "win32":
        candidates = [
            (build_dir / "Release" / "opensvr.exe", build_dir / "Release" / "openlnk.exe"),
            (build_dir / "opensvr.exe", build_dir / "openlnk.exe"),
        ]
    else:
        candidates = [
            (build_dir / "opensvr", build_dir / "openlnk"),
        ]

    for svr, lnk in candidates:
        if svr.is_file() and lnk.is_file():
            return svr, lnk

    searched = ", ".join(f"({s}, {l})" for s, l in candidates)
    raise FileNotFoundError(f"Could not find opensvr/openlnk binaries in {build_dir}; checked: {searched}")


def run_checked(
    cmd: list[str],
    *,
    timeout: float = CMD_TIMEOUT_S,
    expect_zero: bool = True,
) -> subprocess.CompletedProcess[str]:
    """Run a command with bounded timeout and clear failure diagnostics."""
    proc = subprocess.run(
        cmd,
        capture_output=True,
        text=True,
        timeout=timeout,
    )
    if expect_zero and proc.returncode != 0:
        raise AssertionError(
            f"Command failed (rc={proc.returncode}): {' '.join(cmd)}\n"
            f"--- stdout ---\n{proc.stdout}\n"
            f"--- stderr ---\n{proc.stderr}"
        )
    if not expect_zero and proc.returncode == 0:
        raise AssertionError(
            f"Command unexpectedly succeeded (rc=0): {' '.join(cmd)}\n"
            f"--- stdout ---\n{proc.stdout}\n"
            f"--- stderr ---\n{proc.stderr}"
        )
    return proc


def stop_server(proc: subprocess.Popen[str]) -> None:
    """Terminate an opensvr subprocess cleanly with kill() fallback and close streams."""
    try:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=PROC_STOP_TIMEOUT_S)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=PROC_STOP_TIMEOUT_S)
    finally:
        for stream in (proc.stdout, proc.stderr):
            if stream is not None:
                try:
                    stream.close()
                except OSError:
                    pass


def wait_for_fifos(pipe_prefix: Path, proc: subprocess.Popen[str], timeout_s: float = FIFO_WAIT_TIMEOUT_S) -> None:
    """Wait until <prefix>.in and <prefix>.out FIFOs exist, or fail fast if server exits."""
    fifo_in = Path(f"{pipe_prefix}.in")
    fifo_out = Path(f"{pipe_prefix}.out")
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            stdout, stderr = proc.communicate()
            raise AssertionError(
                f"opensvr exited prematurely (rc={proc.returncode}) while waiting for FIFOs\n"
                f"--- stdout ---\n{stdout}\n--- stderr ---\n{stderr}"
            )
        if fifo_in.exists() and fifo_out.exists():
            return
        time.sleep(0.05)
    raise TimeoutError(f"Timed out waiting for FIFOs {fifo_in} and {fifo_out}")


def create_share_fixture(share_dir: Path) -> tuple[bytes, bytes]:
    """Populate a temporary directory for Virtual FAT16 sharing."""
    share_dir.mkdir(parents=True, exist_ok=True)
    subdir = share_dir / "SUBDIR"
    subdir.mkdir(exist_ok=True)

    hello_bytes = b"Hello from OpenLNK Native E2E test!\r\n"
    (share_dir / "HELLO.TXT").write_bytes(hello_bytes)

    # 12 KiB deterministic pattern (>8192 B to exercise multi-fragment transfers)
    nested_size = 12 * 1024
    nested_bytes = bytes((i * 37 + (i >> 8) * 13) & 0xFF for i in range(nested_size))
    (subdir / "NESTED.BIN").write_bytes(nested_bytes)

    return hello_bytes, nested_bytes


def test_posix_named_pipe(opensvr: Path, openlnk: Path, tmp_path: Path, hello_bytes: bytes, nested_bytes: bytes) -> None:
    """Test A: Named Pipe (--pipe <-> --peer-pipe) + Virtual FAT16 (--dir)."""
    print("[Test A] Named Pipe + Virtual FAT16 --dir...")
    pipe_prefix = tmp_path / "pipe"
    share_dir = tmp_path / "share"

    svr = subprocess.Popen(
        [str(opensvr), "--pipe", str(pipe_prefix), "--dir", str(share_dir), "--label", "E2ETEST", "--baud", "115200"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        wait_for_fifos(pipe_prefix, svr)

        res_info = run_checked([str(openlnk), "--peer-pipe", str(pipe_prefix), "info"])
        if "E2ETEST" not in res_info.stdout:
            raise AssertionError(f"Expected 'E2ETEST' in info stdout, got:\n{res_info.stdout}")

        res_ls_root = run_checked([str(openlnk), "--peer-pipe", str(pipe_prefix), "ls"])
        for expected in ("HELLO.TXT", "SUBDIR"):
            if expected not in res_ls_root.stdout:
                raise AssertionError(f"Expected '{expected}' in root ls stdout, got:\n{res_ls_root.stdout}")

        res_ls_sub = run_checked([str(openlnk), "--peer-pipe", str(pipe_prefix), "ls", "SUBDIR"])
        if "NESTED.BIN" not in res_ls_sub.stdout:
            raise AssertionError(f"Expected 'NESTED.BIN' in SUBDIR ls stdout, got:\n{res_ls_sub.stdout}")

        hello_out = tmp_path / "hello_out.txt"
        run_checked([str(openlnk), "--peer-pipe", str(pipe_prefix), "get", "HELLO.TXT", "-o", str(hello_out)])
        actual_hello = hello_out.read_bytes()
        if actual_hello != hello_bytes:
            raise AssertionError(f"HELLO.TXT mismatch: expected {len(hello_bytes)} B, got {len(actual_hello)} B")

        nested_out = tmp_path / "nested_out.bin"
        run_checked([str(openlnk), "--peer-pipe", str(pipe_prefix), "get", "SUBDIR/NESTED.BIN", "-o", str(nested_out)])
        actual_nested = nested_out.read_bytes()
        if actual_nested != nested_bytes:
            raise AssertionError(
                f"SUBDIR/NESTED.BIN mismatch: expected {len(nested_bytes)} B, got {len(actual_nested)} B"
            )

        boot_img = tmp_path / "boot.img"
        run_checked([str(openlnk), "--peer-pipe", str(pipe_prefix), "dump", "-o", str(boot_img), "--count", "1"])
        boot_bytes = boot_img.read_bytes()
        if len(boot_bytes) != 512 or boot_bytes[-2:] != b"\x55\xAA":
            raise AssertionError(
                f"Boot sector invalid: len={len(boot_bytes)}, tail={boot_bytes[-2:].hex() if len(boot_bytes) >= 2 else ''}"
            )
    finally:
        stop_server(svr)

    print("[Test A] PASSED")


def test_posix_pty_serial(opensvr: Path, openlnk: Path, tmp_path: Path, hello_bytes: bytes) -> None:
    """Test B: Virtual PTY (--port <-> --port) Serial termios E2E."""
    import pty  # POSIX-only

    print("[Test B] Virtual PTY Serial termios E2E...")
    share_dir = tmp_path / "share"
    m1, s1 = pty.openpty()
    m2, s2 = pty.openpty()
    os.set_blocking(m1, False)
    os.set_blocking(m2, False)
    stop_event = threading.Event()
    svr: subprocess.Popen[str] | None = None

    def _bridge() -> None:
        fds = [m1, m2]
        while not stop_event.is_set():
            try:
                readable, _, _ = select.select(fds, [], [], 0.05)
            except (OSError, ValueError):
                break
            for fd in readable:
                other = m2 if fd == m1 else m1
                try:
                    data = os.read(fd, 4096)
                except OSError as exc:
                    if exc.errno in (errno.EIO, errno.EBADF, errno.EAGAIN):
                        continue
                    return
                if not data:
                    continue
                view = memoryview(data)
                while view and not stop_event.is_set():
                    try:
                        written = os.write(other, view)
                        view = view[written:]
                    except OSError as exc:
                        if exc.errno in (errno.EAGAIN, errno.EWOULDBLOCK):
                            time.sleep(0.002)
                            continue
                        if exc.errno in (errno.EIO, errno.EBADF):
                            return
                        return

    bridge_thread = threading.Thread(target=_bridge, daemon=True)
    bridge_thread.start()

    try:
        tty_svr = os.ttyname(s1)
        tty_lnk = os.ttyname(s2)

        svr = subprocess.Popen(
            [str(opensvr), "--port", tty_svr, "--dir", str(share_dir), "--label", "PTYTEST", "--baud", "115200"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )

        # Wait briefly for opensvr to open and configure the PTY
        time.sleep(0.3)
        if svr.poll() is not None:
            stdout, stderr = svr.communicate()
            raise AssertionError(
                f"opensvr exited prematurely on PTY (rc={svr.returncode})\n"
                f"--- stdout ---\n{stdout}\n--- stderr ---\n{stderr}"
            )

        pty_hello = tmp_path / "pty_hello.txt"
        run_checked(
            [str(openlnk), "--port", tty_lnk, "--baud", "115200", "get", "HELLO.TXT", "-o", str(pty_hello)]
        )
        actual = pty_hello.read_bytes()
        if actual != hello_bytes:
            raise AssertionError(f"PTY HELLO.TXT mismatch: expected {len(hello_bytes)} B, got {len(actual)} B")
    finally:
        stop_event.set()
        if svr is not None:
            stop_server(svr)
        bridge_thread.join(timeout=2.0)
        for fd in (m1, s1, m2, s2):
            try:
                os.close(fd)
            except OSError:
                pass

    print("[Test B] PASSED")


def test_posix_read_only(opensvr: Path, openlnk: Path, tmp_path: Path) -> None:
    """Test C: Read-Only (--read-only) Enforcement."""
    print("[Test C] Read-Only (--read-only) Enforcement...")
    ro_pipe = tmp_path / "ro_pipe"
    share_dir = tmp_path / "share"
    zero_bin = tmp_path / "zero512.bin"
    zero_bin.write_bytes(b"\x00" * 512)

    svr = subprocess.Popen(
        [str(opensvr), "--pipe", str(ro_pipe), "--dir", str(share_dir), "--read-only"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        wait_for_fifos(ro_pipe, svr)
        run_checked(
            [str(openlnk), "--peer-pipe", str(ro_pipe), "write-sector", "--lba", "0", "--in", str(zero_bin)],
            expect_zero=False,
        )
    finally:
        stop_server(svr)

    print("[Test C] PASSED")


def run_posix_tests(opensvr: Path, openlnk: Path) -> None:
    with tempfile.TemporaryDirectory(prefix="openlnk_e2e_") as tmp_dir:
        tmp_path = Path(tmp_dir)
        hello_bytes, nested_bytes = create_share_fixture(tmp_path / "share")
        test_posix_named_pipe(opensvr, openlnk, tmp_path, hello_bytes, nested_bytes)
        test_posix_pty_serial(opensvr, openlnk, tmp_path, hello_bytes)
        test_posix_read_only(opensvr, openlnk, tmp_path)


def run_windows_tests(opensvr: Path, openlnk: Path) -> None:
    print("[Windows] Running --version and --self-test checks...")
    run_checked([str(opensvr), "--version"])
    run_checked([str(openlnk), "--version"])

    res_svr = run_checked([str(opensvr), "--self-test"])
    if "opensvr self-test PASSED" not in res_svr.stdout:
        raise AssertionError(f"Expected 'opensvr self-test PASSED', got:\n{res_svr.stdout}")

    res_lnk = run_checked([str(openlnk), "--self-test"])
    if "openlnk self-test PASSED" not in res_lnk.stdout:
        raise AssertionError(f"Expected 'openlnk self-test PASSED', got:\n{res_lnk.stdout}")

    print("[Windows] PASSED")


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Native multi-OS E2E tests for opensvr and openlnk.")
    parser.add_argument(
        "--build-dir",
        type=Path,
        default=Path("cleanroom/build"),
        help="Path to CMake build directory (default: cleanroom/build)",
    )
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    opensvr, openlnk = resolve_binaries(args.build_dir)
    print(f"Using opensvr={opensvr}, openlnk={openlnk} (platform={sys.platform})")

    if sys.platform == "win32":
        run_windows_tests(opensvr, openlnk)
    else:
        run_posix_tests(opensvr, openlnk)

    print("All native E2E tests PASSED.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
