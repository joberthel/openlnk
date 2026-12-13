#!/usr/bin/env python3
"""Native multi-OS end-to-end tests for opensvr and openlnk.

Uses Python 3 standard library only.
- POSIX (Linux & macOS):
  * Test A: Named-pipe (--pipe <-> --peer-pipe) + Virtual FAT16 (--dir) E2E
  * Test B: Virtual PTY (--port <-> --port) serial termios E2E
  * Test C: Read-only (--read-only) enforcement E2E
  * Test D: FAT write (--dir RW: mkdir -> put -> ls -> get -> rm) E2E
  * Test E: --rcopy bootstrap + Burst-mode FXB transfer against mock DOS peer E2E
  * Test F: error format on stderr and exit codes over a working pipe connection
  * Test G: -q/-v, stdout carries data only, color only when requested
  * Test M: opensvr start summary, session lines, clean stop on SIGINT/SIGTERM, lost serial port
- Windows (win32):
  * --version and --self-test verification for opensvr.exe and openlnk.exe
  * Error format and exit codes that need no connection (usage errors, missing port)
"""

from __future__ import annotations

import argparse
import errno
import os
import random
import re
import select
import signal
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


def _crc16_genibus(data: bytes) -> int:
    """Compute CRC-16/GENIBUS (poly 0x1021, init 0xFFFF, xorout 0xFFFF)."""
    crc = 0xFFFF
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc ^ 0xFFFF


def test_posix_fat_write(opensvr: Path, openlnk: Path, tmp_path: Path) -> None:
    """Test D: FAT Write E2E (mkdir -> put -> ls -> get -> rm)."""
    print("[Test D] FAT Write E2E (mkdir -> put -> ls -> get -> rm)...")
    write_pipe = tmp_path / "write_pipe"
    share_dir = tmp_path / "write_share"
    share_dir.mkdir(exist_ok=True)

    upload_src = tmp_path / "upload_src.bin"
    upload_bytes = bytes(((i * 53 + (i >> 5) * 19) ^ 0x5A) & 0xFF for i in range(5000))
    upload_src.write_bytes(upload_bytes)

    svr = subprocess.Popen(
        [str(opensvr), "--pipe", str(write_pipe), "--dir", str(share_dir), "--label", "WRTEST", "--baud", "115200"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        wait_for_fifos(write_pipe, svr)

        run_checked([str(openlnk), "--peer-pipe", str(write_pipe), "mkdir", "E2EDIR"])
        run_checked([str(openlnk), "--peer-pipe", str(write_pipe), "put", str(upload_src), "E2EDIR/UPLOAD.BIN"])

        res_ls = run_checked([str(openlnk), "--peer-pipe", str(write_pipe), "ls", "E2EDIR"])
        if "UPLOAD.BIN" not in res_ls.stdout:
            raise AssertionError(f"Expected 'UPLOAD.BIN' in E2EDIR ls stdout, got:\n{res_ls.stdout}")

        up_back = tmp_path / "up_back.bin"
        run_checked([str(openlnk), "--peer-pipe", str(write_pipe), "get", "E2EDIR/UPLOAD.BIN", "-o", str(up_back)])
        actual_back = up_back.read_bytes()
        if actual_back != upload_bytes:
            raise AssertionError(
                f"E2EDIR/UPLOAD.BIN roundtrip mismatch: expected {len(upload_bytes)} B, got {len(actual_back)} B"
            )

        host_uploaded = share_dir / "E2EDIR" / "UPLOAD.BIN"
        if not host_uploaded.is_file():
            raise AssertionError(f"Expected uploaded file on host at {host_uploaded}")
        if host_uploaded.read_bytes() != upload_bytes:
            raise AssertionError(f"Host file {host_uploaded} contents do not match uploaded bytes")

        run_checked([str(openlnk), "--peer-pipe", str(write_pipe), "rm", "E2EDIR/UPLOAD.BIN"])
        run_checked([str(openlnk), "--peer-pipe", str(write_pipe), "rm", "E2EDIR"])

        if host_uploaded.exists():
            raise AssertionError(f"Expected {host_uploaded} to be removed after rm")
        if (share_dir / "E2EDIR").exists():
            raise AssertionError(f"Expected {share_dir / 'E2EDIR'} to be removed after rm")
    finally:
        stop_server(svr)

    print("[Test D] PASSED")


def test_posix_rcopy(opensvr: Path, tmp_path: Path) -> None:
    """Test E: --rcopy E2E against Python Mock DOS Peer."""
    print("[Test E] --rcopy E2E against Mock DOS Peer...")
    rcopy_pipe = tmp_path / "rcopy_pipe"
    # Named FXB.COM so builds with an embedded receiver treat it as the explicit override.
    fake_fxb = tmp_path / "FXB.COM"
    rcopy_src = tmp_path / "RCOPYTST.TXT"

    # 256-byte fake FXB.COM with NO 0x1A (Ctrl-Z) bytes
    fake_fxb_bytes = bytes((0x90 if (i & 0xFF) == 0x1A else (i & 0xFF)) for i in range(256))
    assert 0x1A not in fake_fxb_bytes
    fake_fxb.write_bytes(fake_fxb_bytes)

    # > 2048 B sample payload to exercise multi-chunk FXB_DATA transfer
    rcopy_payload = (b"OpenLNK /RCOPY E2E payload line 0123456789ABCDEF!\r\n" * 64)
    rcopy_src.write_bytes(rcopy_payload)

    peer_errors: list[BaseException] = []
    reconstructed_files: dict[str, bytes] = {}

    svr = subprocess.Popen(
        [str(opensvr), "--pipe", str(rcopy_pipe), "--rcopy", str(fake_fxb), str(rcopy_src)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        env=dict(os.environ, OPENLNK_PROGRESS="always"),
    )

    def _mock_dos_peer() -> None:
        fd_in = -1
        fd_out = -1
        rx_buf = bytearray()
        deadline = time.monotonic() + CMD_TIMEOUT_S

        def _fill_buf(min_bytes: int = 1) -> None:
            while len(rx_buf) < min_bytes:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError("Mock DOS peer timed out waiting for bytes from opensvr")
                readable, _, _ = select.select([fd_in], [], [], min(0.05, remaining))
                if not readable:
                    continue
                try:
                    chunk = os.read(fd_in, 4096)
                except OSError as exc:
                    if exc.errno in (errno.EAGAIN, errno.EWOULDBLOCK):
                        continue
                    raise
                if chunk:
                    rx_buf.extend(chunk)

        def _read_exact(n: int) -> bytes:
            _fill_buf(n)
            out = bytes(rx_buf[:n])
            del rx_buf[:n]
            return out

        def _read_until(marker: bytes) -> bytes:
            while True:
                idx = rx_buf.find(marker)
                if idx != -1:
                    end = idx + len(marker)
                    out = bytes(rx_buf[:end])
                    del rx_buf[:end]
                    return out
                _fill_buf(len(rx_buf) + 1)

        def _write_all(data: bytes) -> None:
            view = memoryview(data)
            while view:
                if time.monotonic() > deadline:
                    raise TimeoutError("Mock DOS peer timed out writing to opensvr")
                try:
                    written = os.write(fd_out, view)
                    view = view[written:]
                except OSError as exc:
                    if exc.errno in (errno.EAGAIN, errno.EWOULDBLOCK):
                        time.sleep(0.002)
                        continue
                    raise

        def _type_echo(expected: bytes) -> None:
            # COMMAND.COM on CTTY COM1 echoes each byte; opensvr must wait for
            # the echo before typing the next one (real DOS drops it otherwise).
            for i, want in enumerate(expected):
                got = _read_exact(1)[0]
                if got != want:
                    raise AssertionError(f"Typed {expected!r}: byte {i} was {got:#04x}, expected {want:#04x}")
                if rx_buf:
                    raise AssertionError(f"opensvr typed ahead of the echo while sending {expected!r}")
                _write_all(bytes([got]))

        try:
            wait_for_fifos(rcopy_pipe, svr)
            fd_in = os.open(f"{rcopy_pipe}.in", os.O_RDWR | os.O_NONBLOCK)
            fd_out = os.open(f"{rcopy_pipe}.out", os.O_RDWR | os.O_NONBLOCK)

            # Phase 1: COMMAND.COM bootstrap
            _read_until(b"\x03")
            _write_all(b"^C\r\n\r\nC:\\>")

            _type_echo(b"echo Loading bootstrap > CON\r")
            _write_all(b"\r\n\r\nC:\\>")

            _type_echo(b"COPY COM1: FXB.COM\r")
            _write_all(b"\r\n")

            copied = _read_until(b"\x1A")
            if copied[:-1] != fake_fxb_bytes:
                raise AssertionError(
                    f"FXB.COM stream mismatch: expected {len(fake_fxb_bytes)} B, got {len(copied) - 1} B"
                )
            _write_all(b"        1 file(s) copied\r\n\r\nC:\\>")

            # opensvr reads the upload back to verify it before starting it
            _type_echo(b"COPY /B FXB.COM COM1\r")
            _write_all(b"\r\n" + copied[:-1] + b"        1 file(s) copied\r\n\r\nC:\\>")

            _read_until(b"\x03")
            _write_all(b"^C\r\n\r\nC:\\>")
            _type_echo(b"fxb\r")
            _write_all(b"\r\n")

            # Phase 2: FXB.COM Burst-mode CRC-16/GENIBUS receiver
            current_name: str | None = None
            current_data = bytearray()
            while True:
                hdr = _read_exact(1)[0]
                _write_all(bytes([(~hdr) & 0xFB]))

                if hdr & 0x80:
                    len_raw = _read_exact(1)
                    payload_len = len_raw[0]
                else:
                    len_raw = _read_exact(2)
                    payload_len = int.from_bytes(len_raw, "little")

                payload = _read_exact(payload_len)
                crc_be = _read_exact(2)
                expected_crc = _crc16_genibus(len_raw + payload)
                actual_crc = int.from_bytes(crc_be, "big")
                if actual_crc != expected_crc:
                    raise AssertionError(
                        f"FXB CRC mismatch: got 0x{actual_crc:04X}, expected 0x{expected_crc:04X}"
                    )
                _write_all(bytes([hdr]))

                op = payload[0]
                if op == 0x05:  # FXB_PING
                    continue
                if op == 0x01:  # FXB_OPEN
                    current_name = payload[170:183].split(b"\x00", 1)[0].decode("ascii")
                    current_data = bytearray()
                elif op == 0x02:  # FXB_DATA
                    chunk_len = int.from_bytes(payload[183:185], "little")
                    current_data.extend(payload[185 : 185 + chunk_len])
                elif op == 0x03:  # FXB_CLOSE
                    if current_name is None:
                        raise AssertionError("Received FXB_CLOSE without FXB_OPEN")
                    reconstructed_files[current_name] = bytes(current_data)
                    current_name = None
                elif op == 0x04:  # FXB_DONE
                    break
                else:
                    raise AssertionError(f"Unexpected FXB opcode: 0x{op:02X}")

            # Phase 3: Restore console via CTTY CON
            _write_all(b"\r\nC:\\>")
            _read_until(b"\x03")
            _write_all(b"^C\r\n\r\nC:\\>")
            _type_echo(b"ctty con\r")
            _write_all(b"\r\n")
        except BaseException as exc:
            peer_errors.append(exc)
        finally:
            for fd in (fd_in, fd_out):
                if fd >= 0:
                    try:
                        os.close(fd)
                    except OSError:
                        pass

    peer_thread = threading.Thread(target=_mock_dos_peer, daemon=True)
    peer_thread.start()

    try:
        stdout, stderr = svr.communicate(timeout=CMD_TIMEOUT_S)
    except subprocess.TimeoutExpired:
        stop_server(svr)
        peer_thread.join(timeout=2.0)
        if peer_errors:
            raise AssertionError(f"Mock DOS peer failed: {peer_errors[0]!r}")
        raise AssertionError("opensvr --rcopy timed out")

    peer_thread.join(timeout=2.0)
    if peer_errors:
        raise AssertionError(f"Mock DOS peer failed: {peer_errors[0]!r}")
    if svr.returncode != 0:
        raise AssertionError(
            f"opensvr --rcopy failed (rc={svr.returncode})\n--- stdout ---\n{stdout}\n--- stderr ---\n{stderr}"
        )

    # (text mode turned the carriage returns into newlines; Test H checks the raw bytes)
    if "RCOPYTST.TXT  [" not in stderr or "100%" not in stderr:
        raise AssertionError(f"--rcopy must show a progress line ending at 100%:\n{stderr!r}")

    actual_rcopy = reconstructed_files.get("RCOPYTST.TXT")
    if actual_rcopy != rcopy_payload:
        raise AssertionError(
            f"RCOPYTST.TXT mismatch: got {len(actual_rcopy) if actual_rcopy is not None else 'missing'}, "
            f"expected {len(rcopy_payload)} B (keys={list(reconstructed_files.keys())})"
        )

    print("[Test E] PASSED")


def run_cli(cmd: list[str], *, input_text: str | None = None) -> subprocess.CompletedProcess[str]:
    """Run a command and return the result whatever its exit status is."""
    return subprocess.run(cmd, capture_output=True, text=True, timeout=CMD_TIMEOUT_S, input=input_text)


def expect_failure(
    what: str,
    proc: subprocess.CompletedProcess[str],
    code: int,
    prog: str,
    first_line: str,
    *,
    hint: str | None = None,
) -> None:
    """Assert exit code, empty stdout, and `<prog>: error: ...` (+ optional hint) on stderr."""
    problems = []
    if proc.returncode != code:
        problems.append(f"exit code {proc.returncode}, expected {code}")
    if proc.stdout != "":
        problems.append("stdout is not empty")
    # Progress/status lines may precede the error, so locate the error line.
    lines = proc.stderr.splitlines()
    err_idx = next((n for n, line in enumerate(lines) if line.startswith(f"{prog}: error: {first_line}")), None)
    if err_idx is None:
        problems.append(f"no stderr line starting with '{prog}: error: {first_line}'")
        err_idx = len(lines)
    if hint is None:
        if any(line.startswith(f"{prog}: hint:") for line in lines):
            problems.append("unexpected hint line")
    elif not any(line.startswith(f"{prog}: hint:") and hint in line for line in lines[err_idx + 1:]):
        problems.append(f"missing '{prog}: hint: ...{hint}...' line after the error")
    if problems:
        raise AssertionError(
            f"{what}: {'; '.join(problems)}\n--- stdout ---\n{proc.stdout}\n--- stderr ---\n{proc.stderr}"
        )


HELP_JARGON = ("clean-room", "libopenlnk", "zero-alloc", "Phase A", "Echo-Paced", "BPB", "0x8100")
HELP_SECTIONS = ("Usage:", "Options:", "Examples:", "Advanced options", "Exit status:")
# Every option the parsers accept (besides the shared -q/-v/--color, which are checked too).
OPENLNK_OPTIONS = (
    "--port", "--unit", "--baud", "--force-echo", "-o", "--out", "-f", "--force", "-r", "--recursive", "--in", "--lba", "--start", "--count",
    "--verify", "--pipe", "--peer-pipe", "--burst", "--pace-us", "--retries", "--self-test",
    "-q", "--quiet", "-v", "--verbose", "--color", "-h", "--help", "--version",
)
OPENSVR_OPTIONS = (
    "--port", "--dir", "--image", "--drive", "--label", "--read-only", "--lpt1", "--lpt2", "--lpt3",
    "--baud", "--idle-timeout", "--rcopy", "--pipe", "--burst", "--pace-us", "--self-test",
    "-q", "--quiet", "-v", "--verbose", "--color", "-h", "--help", "--version",
)
OPENLNK_COMMANDS = ("info", "ls", "cat", "get", "put", "mkdir", "rm", "dump", "write-sector", "shell", "help")


def check_cli_invocation_and_help(opensvr: Path, openlnk: Path) -> None:
    """Slice 1.1: no-argument usage, --help, per-command help and --version (no peer needed)."""
    import re

    for prog, exe, options in (("openlnk", openlnk, OPENLNK_OPTIONS), ("opensvr", opensvr, OPENSVR_OPTIONS)):
        # No arguments: short usage on stderr, exit 2, nothing on stdout.
        res = run_cli([str(exe)])
        lines = res.stderr.splitlines()
        if res.returncode != 2 or res.stdout != "" or not (2 <= len(lines) <= 4) \
                or not lines[0].startswith(f"usage: {prog}") or f"run '{prog} --help'" not in res.stderr:
            raise AssertionError(f"{prog} without arguments: rc={res.returncode}\n{res.stdout}\n{res.stderr}")

        # Full help: stdout, exit 0, all sections, no jargon, short lines, every option.
        for flag in ("--help", "-h"):
            res = run_cli([str(exe), flag])
            if res.returncode != 0 or res.stderr != "":
                raise AssertionError(f"{prog} {flag}: rc={res.returncode}\n{res.stderr}")
        text = res.stdout
        for section in HELP_SECTIONS:
            if section not in text:
                raise AssertionError(f"{prog} --help lacks section '{section}':\n{text}")
        if prog == "openlnk" and "Commands" not in text:
            raise AssertionError(f"openlnk --help lacks the command list:\n{text}")
        for word in HELP_JARGON:
            if word.lower() in text.lower():
                raise AssertionError(f"{prog} --help contains jargon '{word}':\n{text}")
        for line in text.splitlines():
            if len(line) >= 80:
                raise AssertionError(f"{prog} --help line too long ({len(line)}): {line}")
        for opt in options:
            if not re.search(r"(^|[\s,])" + re.escape(opt) + r"([\s,<=]|$)", text, re.M):
                raise AssertionError(f"{prog} --help does not mention {opt}:\n{text}")
        if text.index("Advanced options") > text.index("Exit status:"):
            raise AssertionError(f"{prog} --help: Advanced options must come before Exit status")
        advanced = text[text.index("Advanced options"):text.index("Exit status:")]
        for opt in ("--pipe", "--burst", "--pace-us", "--self-test"):
            if opt not in advanced:
                raise AssertionError(f"{prog} --help: {opt} belongs to the Advanced options:\n{advanced}")

        # --version: "<prog> X.Y.Z" optionally followed by "(<git rev>[-dirty])".
        res = run_cli([str(exe), "--version"])
        if res.returncode != 0 or res.stderr != "" or \
                not re.fullmatch(rf"{prog} \d+\.\d+\.\d+( \([0-9a-f]+(-dirty)?\))?\n", res.stdout):
            raise AssertionError(f"{prog} --version: rc={res.returncode}\n{res.stdout!r}\n{res.stderr}")

    # opensvr documents --rcopy without a mandatory FXB.COM argument (or says it is needed).
    res = run_cli([str(opensvr), "--help"])
    if "(FXB.COM) is built in" in res.stdout:  # build with an embedded receiver
        want = ("opensvr --port <device> --rcopy <file>...", "--rcopy OPENLNK.SYS OPENLNK.EXE")
        unwanted = ("<fxb.com>", "--rcopy FXB.COM")
    else:
        want = ("opensvr --port <device> --rcopy <fxb.com> <file>...", "--rcopy FXB.COM OPENLNK.SYS")
        unwanted = ("is built in",)
    for needle in want:
        if needle not in res.stdout:
            raise AssertionError(f"opensvr --help lacks '{needle}':\n{res.stdout}")
    for needle in unwanted:
        if needle in res.stdout:
            raise AssertionError(f"opensvr --help must not contain '{needle}' in this build:\n{res.stdout}")

    # Per-command help works without --port and never tries to connect.
    full = run_cli([str(openlnk), "--help"]).stdout
    for cmd in OPENLNK_COMMANDS:
        if not re.search(rf"^  {re.escape(cmd)}\s", full, re.M):
            raise AssertionError(f"openlnk --help does not list command '{cmd}'")
        outputs = []
        for argv in ([cmd, "--help"], ["help", cmd]):
            res = run_cli([str(openlnk)] + argv)
            if res.returncode != 0 or res.stderr != "" or "Usage:" not in res.stdout \
                    or cmd not in res.stdout:
                raise AssertionError(f"openlnk {' '.join(argv)}: rc={res.returncode}\n{res.stdout}\n{res.stderr}")
            for line in res.stdout.splitlines():
                if len(line) >= 80:
                    raise AssertionError(f"openlnk {' '.join(argv)}: line too long ({len(line)}): {line}")
            outputs.append(res.stdout)
        if outputs[0] != outputs[1]:
            raise AssertionError(f"openlnk {cmd} --help and 'help {cmd}' differ")
    res = run_cli([str(openlnk), "get", "--help"])
    for needle in ("Usage: openlnk [options] get [-f] [-r] <remote-path>", "Examples:", "-o"):
        if needle not in res.stdout:
            raise AssertionError(f"openlnk get --help lacks '{needle}':\n{res.stdout}")
    res = run_cli([str(openlnk), "dir", "--help"])
    if res.returncode != 0 or "ls [-l] [folder]" not in res.stdout:
        raise AssertionError(f"openlnk dir --help (alias of ls): rc={res.returncode}\n{res.stdout}")
    res = run_cli([str(openlnk), "help"])
    if res.returncode != 0 or res.stdout != full:
        raise AssertionError(f"openlnk help should print the full help:\n{res.stdout}")

    # Unknown help topics are usage errors.
    res = run_cli([str(openlnk), "help", "foo"])
    expect_failure("openlnk help foo", res, 2, "openlnk", "unknown command 'foo'", hint="openlnk --help")
    res = run_cli([str(openlnk), "foo", "--help"])
    expect_failure("openlnk foo --help", res, 2, "openlnk", "unknown command 'foo'", hint="openlnk --help")

    # Missing command arguments point to the command's own help.
    for cmd in ("get", "cat", "put", "mkdir", "rm", "dump", "write-sector"):
        res = run_cli([str(openlnk), cmd])
        expect_failure(f"openlnk {cmd} without arguments", res, 2, "openlnk", f"{cmd} needs",
                       hint=f"run 'openlnk {cmd} --help'")


def check_cli_errors_without_connection(opensvr: Path, openlnk: Path, tmp_path: Path) -> None:
    """Error format and exit codes that do not need a peer."""
    missing_port = "COM98" if sys.platform == "win32" else str(tmp_path / "no_such_port")
    check_cli_invocation_and_help(opensvr, openlnk)

    # Usage errors: exit 2, stderr only, no full help dump.
    for prog, exe in (("openlnk", openlnk), ("opensvr", opensvr)):
        res = run_cli([str(exe), "--foo"])
        expect_failure(f"{prog} unknown option", res, 2, prog, "unknown option '--foo'",
                       hint=f"run '{prog} --help' for usage")
        if len(res.stderr.splitlines()) != 2:
            raise AssertionError(f"{prog}: usage error must not dump the help text:\n{res.stderr}")
        res = run_cli([str(exe), "--port"])
        expect_failure(f"{prog} option without value", res, 2, prog, "option '--port' needs a value",
                       hint=f"run '{prog} --help' for usage")
    res = run_cli([str(openlnk), "--port", missing_port, "get"])
    expect_failure("openlnk get without path", res, 2, "openlnk", "get needs a remote path",
                   hint="openlnk get --help")
    res = run_cli([str(openlnk), "--port", missing_port, "frobnicate"])
    expect_failure("openlnk unknown command", res, 2, "openlnk", "unknown command 'frobnicate'",
                   hint="openlnk --help")
    res = run_cli([str(openlnk), "--port", missing_port, "--baud", "7", "ls"])
    expect_failure("openlnk bad baud", res, 2, "openlnk", "unsupported baud rate 7", hint="use one of")
    res = run_cli([str(opensvr), "--port", missing_port])
    expect_failure("opensvr nothing to share", res, 2, "opensvr", "nothing to share",
                   hint="opensvr --help")

    # Port cannot be opened: exit 3 with a hint.
    res = run_cli([str(openlnk), "--port", missing_port, "ls"])
    expect_failure("openlnk missing port", res, 3, "openlnk", "no such serial port", hint="device name"
                   if sys.platform != "win32" else "port name")
    share = tmp_path / "share_exit_codes"
    share.mkdir(exist_ok=True)
    res = run_cli([str(opensvr), "--port", missing_port, "--dir", str(share)])
    if res.returncode != 3 or "opensvr: error: no such serial port" not in res.stderr:
        raise AssertionError(f"opensvr missing port: rc={res.returncode}\n{res.stderr}")

    # Missing share folder / image: exit 4.
    res = run_cli([str(opensvr), "--port", missing_port, "--dir", str(tmp_path / "no_such_dir")])
    expect_failure("opensvr missing folder", res, 4, "opensvr", "folder not found")
    res = run_cli([str(opensvr), "--port", missing_port, "--image", str(tmp_path / "no_such.img")])
    expect_failure("opensvr missing image", res, 4, "opensvr", "image file not found")

    # Shared output options (quiet/color): errors stay visible, bad values are usage errors.
    for prog, exe in (("openlnk", openlnk), ("opensvr", opensvr)):
        res = run_cli([str(exe), "-q", "--foo"])
        expect_failure(f"{prog} -q usage error", res, 2, prog, "unknown option '--foo'", hint="--help")
        res = run_cli([str(exe), "--color=sometimes", "--help"])
        expect_failure(f"{prog} bad --color", res, 2, prog, "invalid value 'sometimes' for --color",
                       hint="--help")
        res = run_cli([str(exe), "--help"])
        for word in ("--quiet", "--verbose", "NO_COLOR"):
            if word not in res.stdout:
                raise AssertionError(f"{prog} --help must mention {word}:\n{res.stdout}")

    # Help documents the exit codes; success is 0.
    for prog, exe in (("openlnk", openlnk), ("opensvr", opensvr)):
        res = run_cli([str(exe), "--help"])
        if res.returncode != 0 or "Exit status:" not in res.stdout or res.stderr != "":
            raise AssertionError(f"{prog} --help: rc={res.returncode}\n{res.stdout}\n{res.stderr}")
        res = run_cli([str(exe), "--version"])
        if res.returncode != 0 or res.stderr != "":
            raise AssertionError(f"{prog} --version: rc={res.returncode}\n{res.stderr}")


def test_cli_errors_and_exit_codes(opensvr: Path, openlnk: Path, tmp_path: Path) -> None:
    """Test F: one error format on stderr and fixed exit codes (0/1/2/3/4)."""
    print("[Test F] Error format and exit codes...")
    check_cli_errors_without_connection(opensvr, openlnk, tmp_path)

    pipe_prefix = tmp_path / "exit_pipe"
    share_dir = tmp_path / "exit_share"
    create_share_fixture(share_dir)
    svr = subprocess.Popen(
        [str(opensvr), "--pipe", str(pipe_prefix), "--dir", str(share_dir)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        wait_for_fifos(pipe_prefix, svr)
        lnk = [str(openlnk), "--peer-pipe", str(pipe_prefix)]

        # Success: 0, data on stdout, no error lines on stderr.
        res = run_cli(lnk + ["ls"])
        if res.returncode != 0 or "HELLO.TXT" not in res.stdout or "error:" in res.stderr:
            raise AssertionError(f"ls: rc={res.returncode}\n{res.stdout}\n{res.stderr}")
        res = run_cli(lnk + ["cat", "HELLO.TXT"])
        if res.returncode != 0 or "Hello from OpenLNK" not in res.stdout or "error:" in res.stderr:
            raise AssertionError(f"cat: rc={res.returncode}\n{res.stdout}\n{res.stderr}")

        # Remote file / directory not found: 4, stderr only.
        res = run_cli(lnk + ["get", "NOPE.TXT", "-o", str(tmp_path / "nope.out")])
        expect_failure("get missing remote file", res, 4, "openlnk", "file not found: NOPE.TXT")
        if (tmp_path / "nope.out").exists():
            raise AssertionError("failed get left a partial output file behind")
        res = run_cli(lnk + ["cat", "NOPE.TXT"])
        expect_failure("cat missing remote file", res, 4, "openlnk", "file not found: NOPE.TXT")
        res = run_cli(lnk + ["ls", "NODIR"])
        expect_failure("ls missing directory", res, 4, "openlnk", "directory not found: NODIR")
        res = run_cli(lnk + ["rm", "NOPE.TXT"])
        expect_failure("rm missing file", res, 4, "openlnk", "not found: NOPE.TXT")

        # Local file not found: 4.
        res = run_cli(lnk + ["put", str(tmp_path / "missing_local.bin"), "X.BIN"])
        expect_failure("put missing local file", res, 4, "openlnk", "local file not found")

        # Missing parent folder: 4 with a single error line (no extra "invalid path" error).
        for what, argv, text in (
            ("put into missing folder", ["put", str(share_dir / "HELLO.TXT"), "NODIR/X.TXT"], "parent directory not found"),
            ("mkdir in missing folder", ["mkdir", "NODIR/NEW"], "parent directory not found"),
            ("rm in missing folder", ["rm", "NODIR/X.TXT"], "parent directory not found"),
        ):
            res = run_cli(lnk + argv)
            expect_failure(what, res, 4, "openlnk", text)
            if sum(1 for line in res.stderr.splitlines() if line.startswith("openlnk: error:")) != 1:
                raise AssertionError(f"{what}: expected exactly one error line:\n{res.stderr}")

        # General failure: 1 (creating something that already exists).
        res = run_cli(lnk + ["mkdir", "SUBDIR"])
        expect_failure("mkdir existing", res, 1, "openlnk", "already exists: SUBDIR")

        # Usage errors are caught before connecting (fast, exit 2).
        res = run_cli(lnk + ["get"])
        expect_failure("get without path (connected setup)", res, 2, "openlnk", "get needs a remote path",
                       hint="openlnk get --help")

        # Shell help: `help` lists the commands, `help get` shows the per-command text.
        res = run_cli(lnk + ["shell"], input_text="help\nhelp get\nhelp nosuch\nquit\n")
        if res.returncode != 0:
            raise AssertionError(f"shell help exit code {res.returncode}\n{res.stdout}\n{res.stderr}")
        for needle in ("Commands:", "mkdir", "Usage: get [-f] [-r] <remote-path> [<local>]", "Examples:"):
            if needle not in res.stdout:
                raise AssertionError(f"shell help stdout lacks '{needle}':\n{res.stdout}")
        if "openlnk: error: unknown command 'nosuch'" not in res.stderr:
            raise AssertionError(f"shell 'help nosuch' did not report an error:\n{res.stderr}")

        # Shell: a failing command reports the error but the shell goes on; exit 0.
        res = run_cli(lnk + ["shell"], input_text="cat NOPE.TXT\nbogus\nls\nquit\n")
        if res.returncode != 0:
            raise AssertionError(f"shell exit code {res.returncode}\n{res.stdout}\n{res.stderr}")
        if "HELLO.TXT" not in res.stdout:
            raise AssertionError(f"shell did not continue after a failed command:\n{res.stdout}")
        for needle in ("openlnk: error: file not found: NOPE.TXT", "openlnk: error: unknown command 'bogus'"):
            if needle not in res.stderr:
                raise AssertionError(f"shell stderr lacks '{needle}':\n{res.stderr}")
    finally:
        stop_server(svr)

    # An idle shell whose server disappears must notice and exit with 3.
    lost_pipe = tmp_path / "lost_pipe"
    lost_share = tmp_path / "lost_share"
    create_share_fixture(lost_share)
    svr = subprocess.Popen(
        [str(opensvr), "--pipe", str(lost_pipe), "--dir", str(lost_share)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    shell = None
    try:
        wait_for_fifos(lost_pipe, svr)
        shell = subprocess.Popen(
            [str(openlnk), "--peer-pipe", str(lost_pipe), "shell"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        # Wait until the shell is connected and idle at its prompt.
        assert shell.stderr is not None
        deadline = time.monotonic() + CMD_TIMEOUT_S
        banner = ""
        while not banner.endswith("> "):
            if time.monotonic() > deadline or shell.poll() is not None:
                raise AssertionError(f"shell did not start (rc={shell.poll()}): {banner}")
            ready, _, _ = select.select([shell.stderr], [], [], 0.2)
            if ready:
                banner += os.read(shell.stderr.fileno(), 4096).decode(errors="replace")
        svr.kill()
        svr.wait(timeout=PROC_STOP_TIMEOUT_S)
        # Keep stdin open: closing it would end the shell normally (EOF) before it notices.
        try:
            shell.wait(timeout=CMD_TIMEOUT_S)
        except subprocess.TimeoutExpired:
            shell.kill()
            raise AssertionError("idle shell did not notice that the server went away")
        err = shell.stderr.read()
        if shell.returncode != 3 or "openlnk: error: connection lost" not in err:
            raise AssertionError(f"idle shell after server loss: rc={shell.returncode}\n{err}")
    finally:
        if shell is not None and shell.poll() is None:
            shell.kill()
            shell.wait(timeout=PROC_STOP_TIMEOUT_S)
        stop_server(svr)

    # Several commands in ONE write on a pipe that stays open must all run
    # (no stdio read-ahead hiding them from select()).
    for burst_name, burst_input, burst_needles in (
        ("burst", b"ls\ncat HELLO.TXT\n", ("SUBDIR", "Native E2E test")),
        ("single", b"ls\n", ("SUBDIR",)),  # output must be flushed before waiting for input
    ):
        burst_pipe = tmp_path / f"{burst_name}_pipe"
        burst_share = tmp_path / f"{burst_name}_share"
        create_share_fixture(burst_share)
        svr = subprocess.Popen(
            [str(opensvr), "--pipe", str(burst_pipe), "--dir", str(burst_share)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        shell = None
        try:
            wait_for_fifos(burst_pipe, svr)
            shell = subprocess.Popen(
                [str(openlnk), "--peer-pipe", str(burst_pipe), "shell"],
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            assert shell.stdin is not None and shell.stdout is not None
            os.write(shell.stdin.fileno(), burst_input)
            deadline = time.monotonic() + CMD_TIMEOUT_S
            out = ""
            while any(n not in out for n in burst_needles):
                if time.monotonic() > deadline or shell.poll() is not None:
                    raise AssertionError(f"batched shell commands did not all run:\n{out}")
                ready, _, _ = select.select([shell.stdout], [], [], 0.2)
                if ready:
                    chunk = os.read(shell.stdout.fileno(), 4096)
                    if not chunk:
                        raise AssertionError(f"shell closed stdout early:\n{out}")
                    out += chunk.decode(errors="replace")
            os.write(shell.stdin.fileno(), b"quit\n")
            try:
                shell.wait(timeout=CMD_TIMEOUT_S)
            except subprocess.TimeoutExpired:
                raise AssertionError("shell did not exit after 'quit'")
            if shell.returncode != 0:
                raise AssertionError(f"shell exit code {shell.returncode} after batched commands")
        finally:
            if shell is not None and shell.poll() is None:
                shell.kill()
                shell.wait(timeout=PROC_STOP_TIMEOUT_S)
            stop_server(svr)


    # Nobody answers on the pipe: exit 3 with a hint about the other computer.
    lonely = tmp_path / "lonely_pipe"
    res = run_cli([str(openlnk), "--peer-pipe", str(lonely), "--retries", "2", "info"])
    expect_failure("openlnk without server", res, 3, "openlnk", "no answer from the other computer",
                   hint="null-modem cable")

    print("[Test F] PASSED")


def run_cli_bytes(cmd: list[str]) -> subprocess.CompletedProcess[bytes]:
    """Run a command and capture stdout/stderr as raw bytes."""
    return subprocess.run(cmd, capture_output=True, timeout=CMD_TIMEOUT_S)


def require(cond: bool, what: str, proc: subprocess.CompletedProcess) -> None:
    if not cond:
        raise AssertionError(f"{what}\n--- stdout ---\n{proc.stdout!r}\n--- stderr ---\n{proc.stderr!r}")


def test_cli_quiet_output(opensvr: Path, openlnk: Path, tmp_path: Path) -> None:
    """Test G: -q/-v, stdout carries data only, color only when asked for."""
    print("[Test G] Quiet/verbose output, stdout vs stderr, color...")
    pipe_prefix = tmp_path / "quiet_pipe"
    share_dir = tmp_path / "quiet_share"
    hello_bytes, _ = create_share_fixture(share_dir)
    svr = subprocess.Popen(
        [str(opensvr), "--pipe", str(pipe_prefix), "--dir", str(share_dir), "-v"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    try:
        wait_for_fifos(pipe_prefix, svr)
        lnk = [str(openlnk), "--peer-pipe", str(pipe_prefix)]
        env_plain = {k: v for k, v in os.environ.items() if k != "NO_COLOR"}
        out_file = tmp_path / "quiet_get.out"

        # Default: cat output is byte-identical, no status text on stdout, no old-style prefix.
        res = run_cli_bytes(lnk + ["cat", "HELLO.TXT"])
        require(res.returncode == 0 and res.stdout == hello_bytes, "cat stdout must equal the file", res)
        require(b"[openlnk]" not in res.stderr and b"max_baud" not in res.stderr
                and b"Connecting" not in res.stderr and b"\x1b" not in res.stderr,
                "default cat stderr must be calm and plain", res)
        res = run_cli_bytes(lnk + ["get", "HELLO.TXT", "-o", "-"])
        require(res.returncode == 0 and res.stdout == hello_bytes, "get -o - stdout must equal the file", res)

        # Default ls: stdout has the listing, stderr nothing.
        res = run_cli(lnk + ["ls"])
        require(res.returncode == 0 and "HELLO.TXT" in res.stdout and res.stderr == "",
                "ls: listing on stdout, nothing on stderr", res)
        res = run_cli(lnk + ["info"])
        require(res.returncode == 0 and "Connected" in res.stdout and res.stderr == "",
                "info: output on stdout, nothing on stderr", res)

        # Default get to a file: stdout empty, one short result line on stderr.
        res = run_cli(lnk + ["get", "HELLO.TXT", "-o", str(out_file)])
        require(res.returncode == 0 and res.stdout == "" and out_file.read_bytes() == hello_bytes,
                "get -o file: stdout must be empty", res)
        lines = res.stderr.splitlines()
        require(len(lines) == 1 and lines[0].startswith("Downloaded HELLO.TXT (") and "bytes)" in lines[0],
                "get: exactly one result line on stderr", res)
        out_file.unlink()

        # -q: success is silent, also with --quiet; output data is unaffected.
        for flag in ("-q", "--quiet"):
            res = run_cli(lnk + [flag, "get", "HELLO.TXT", "-o", str(out_file)])
            require(res.returncode == 0 and res.stdout == "" and res.stderr == "",
                    f"{flag} get must be silent", res)
            out_file.unlink()
        res = run_cli(lnk + ["-q", "put", str(share_dir / "HELLO.TXT"), "COPY.TXT"])
        require(res.returncode == 0 and res.stdout == "" and res.stderr == "", "-q put must be silent", res)
        res = run_cli(lnk + ["-q", "mkdir", "QDIR"])
        require(res.returncode == 0 and res.stderr == "", "-q mkdir must be silent", res)
        res = run_cli(lnk + ["-q", "rm", "QDIR"])
        require(res.returncode == 0 and res.stderr == "", "-q rm must be silent", res)
        res = run_cli(lnk + ["-q", "rm", "COPY.TXT"])
        require(res.returncode == 0 and res.stderr == "", "-q rm file must be silent", res)
        res = run_cli_bytes(lnk + ["-q", "cat", "HELLO.TXT"])
        require(res.returncode == 0 and res.stdout == hello_bytes and res.stderr == b"",
                "-q cat still prints the data", res)
        res = run_cli(lnk + ["-q", "ls"])
        require(res.returncode == 0 and "HELLO.TXT" in res.stdout and res.stderr == "",
                "-q ls still prints the listing", res)

        # Errors stay visible with -q, with the usual exit code.
        res = run_cli(lnk + ["-q", "get", "NOPE.TXT", "-o", str(out_file)])
        expect_failure("-q get missing file", res, 4, "openlnk", "file not found: NOPE.TXT")
        res = run_cli([str(openlnk), "-q", "--foo"])
        expect_failure("-q usage error", res, 2, "openlnk", "unknown option '--foo'", hint="--help")

        # -v: connection line on stderr (plain wording), stdout still pure data.
        res = run_cli_bytes(lnk + ["-v", "cat", "HELLO.TXT"])
        require(res.returncode == 0 and res.stdout == hello_bytes
                and b"Connecting on " in res.stderr and b"baud" in res.stderr
                and b"max_baud" not in res.stderr, "-v shows the connecting line on stderr", res)
        res = run_cli(lnk + ["--verbose", "ls"])
        require(res.returncode == 0 and "Connecting on " in res.stderr and "Connecting" not in res.stdout,
                "--verbose shows the connecting line on stderr", res)
        res = run_cli(lnk + ["-vv", "info"])
        require(res.returncode == 0 and "Connecting on " in res.stderr, "-vv accepted", res)

        # Color: never without a TTY unless forced; NO_COLOR and --color=never win over auto only.
        res = run_cli(lnk + ["get", "NOPE.TXT", "-o", str(out_file)])
        require("\x1b" not in res.stderr, "no escape codes when stderr is not a terminal", res)
        res = subprocess.run(lnk + ["--color=always", "get", "NOPE.TXT", "-o", str(out_file)],
                             capture_output=True, text=True, timeout=CMD_TIMEOUT_S, env=env_plain)
        require("\x1b[" in res.stderr and "error:" in res.stderr and res.stdout == "",
                "--color=always colors the error label on stderr only", res)
        res = subprocess.run(lnk + ["--color", "never", "get", "NOPE.TXT", "-o", str(out_file)],
                             capture_output=True, text=True, timeout=CMD_TIMEOUT_S, env=env_plain)
        require("\x1b" not in res.stderr, "--color never gives plain text", res)
        env_nc = dict(env_plain, NO_COLOR="1")
        res = subprocess.run(lnk + ["--color=auto", "get", "NOPE.TXT", "-o", str(out_file)],
                             capture_output=True, text=True, timeout=CMD_TIMEOUT_S, env=env_nc)
        require("\x1b" not in res.stderr, "NO_COLOR keeps output plain", res)
        res = run_cli([str(openlnk), "--color=sometimes", "info"])
        expect_failure("bad --color value", res, 2, "openlnk", "invalid value 'sometimes' for --color",
                   hint="--help")
    finally:
        stop_server(svr)

    # opensvr: calm default start text, plain wording, no stdout noise.
    for prog, args in (("default", []), ("quiet", ["-q"]), ("verbose", ["-v"])):
        pfx = tmp_path / f"quiet_svr_{prog}"
        svr = subprocess.Popen(
            [str(opensvr), "--pipe", str(pfx), "--dir", str(share_dir)] + args,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        try:
            wait_for_fifos(pfx, svr)
            time.sleep(0.2)
            svr.terminate()
            out, err = svr.communicate(timeout=PROC_STOP_TIMEOUT_S)
        finally:
            stop_server(svr)
        if out != "" or "[opensvr]" in err or "86Box" in err or "Echo-Paced" in err or "\x1b" in err:
            raise AssertionError(f"opensvr ({prog}): unexpected output\n{out!r}\n{err!r}")
        if prog == "quiet" and err != "":
            raise AssertionError(f"opensvr -q must be silent while running:\n{err}")
        if prog == "default" and ("sharing 1 drive" not in err or "Waiting for the DOS PC" not in err):
            raise AssertionError(f"opensvr default start lines missing:\n{err}")
        if prog == "verbose" and "FAT16" not in err:
            raise AssertionError(f"opensvr -v must show share details:\n{err}")

    # opensvr --lpt1 - sends printer data to stdout, so status text must stay on stderr.
    pfx = tmp_path / "quiet_svr_lpt"
    svr = subprocess.Popen(
        [str(opensvr), "--pipe", str(pfx), "--dir", str(share_dir), "--lpt1", "-"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    try:
        wait_for_fifos(pfx, svr)
        time.sleep(0.2)
        svr.terminate()
        out, err = svr.communicate(timeout=PROC_STOP_TIMEOUT_S)
    finally:
        stop_server(svr)
    if out != "" or "LPT1" not in err:
        raise AssertionError(f"opensvr --lpt1 -: status must be on stderr only\n{out!r}\n{err!r}")

    # Piped shell: stdout holds exactly the file content (prompt and banner go to stderr).
    pfx = tmp_path / "quiet_shell_pipe"
    svr = subprocess.Popen(
        [str(opensvr), "--pipe", str(pfx), "--dir", str(share_dir)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    try:
        wait_for_fifos(pfx, svr)
        res = subprocess.run([str(openlnk), "--peer-pipe", str(pfx), "shell"], input=b"cat HELLO.TXT\nquit\n",
                             capture_output=True, timeout=CMD_TIMEOUT_S)
        require(res.returncode == 0 and res.stdout.rstrip(b"\n") == hello_bytes.rstrip(b"\n"),
                "piped shell: stdout must be exactly the file content", res)
    finally:
        stop_server(svr)
    print("[Test G] PASSED")


def progress_frames(stderr: bytes) -> list[str]:
    """Progress lines (text between carriage returns that show a percentage)."""
    return [f.decode("ascii", "replace").strip() for f in stderr.split(b"\r") if b"%" in f]


def test_cli_progress(opensvr: Path, openlnk: Path, tmp_path: Path) -> None:
    """Test H: progress line on stderr (forced with OPENLNK_PROGRESS=always), data on stdout unchanged."""
    print("[Test H] Progress display...")
    pipe_prefix = tmp_path / "progress_pipe"
    share_dir = tmp_path / "progress_share"
    hello_bytes, nested_bytes = create_share_fixture(share_dir)
    svr = subprocess.Popen(
        [str(opensvr), "--pipe", str(pipe_prefix), "--dir", str(share_dir)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    try:
        wait_for_fifos(pipe_prefix, svr)
        lnk = [str(openlnk), "--peer-pipe", str(pipe_prefix)]
        env_off = {k: v for k, v in os.environ.items() if k != "OPENLNK_PROGRESS"}
        env_on = dict(env_off, OPENLNK_PROGRESS="always")
        out_file = tmp_path / "progress_get.out"

        def run(args: list[str], env: dict[str, str]) -> subprocess.CompletedProcess[bytes]:
            return subprocess.run(args, capture_output=True, timeout=CMD_TIMEOUT_S, env=env)

        # Without the variable (no terminal): no carriage returns, same one-line result as before.
        res = run(lnk + ["get", "SUBDIR/NESTED.BIN", "-o", str(out_file)], env_off)
        require(res.returncode == 0 and b"\r" not in res.stderr and res.stderr.count(b"\n") == 1
                and res.stderr.startswith(b"Downloaded NESTED.BIN ("), "no progress without a terminal", res)
        out_file.unlink()

        # get to a file: progress frames end at 100%, the result line follows cleanly.
        res = run(lnk + ["get", "SUBDIR/NESTED.BIN", "-o", str(out_file)], env_on)
        frames = progress_frames(res.stderr)
        require(res.returncode == 0 and out_file.read_bytes() == nested_bytes and res.stdout == b"",
                "get with progress: file must be intact", res)
        require(b"\r" in res.stderr and frames and frames[-1].startswith("NESTED.BIN  [")
                and "100%" in frames[-1] and "12.0 KB / 12.0 KB" in frames[-1], "get: progress ends at 100%", res)
        require(res.stderr.endswith(b"\rDownloaded NESTED.BIN (12.0 KB) to " + str(out_file).encode() + b"\n"),
                "get: result line must follow the cleared progress line", res)
        require(all(len(f) <= 79 for f in frames), "progress line fits 80 columns", res)
        out_file.unlink()

        # cat / get -o -: stdout byte-exact while progress goes to stderr.
        for args in (["cat", "SUBDIR/NESTED.BIN"], ["get", "SUBDIR/NESTED.BIN", "-o", "-"]):
            res = run(lnk + args, env_on)
            frames = progress_frames(res.stderr)
            require(res.returncode == 0 and res.stdout == nested_bytes, f"{args[0]}: stdout must stay byte-exact", res)
            require(frames and "100%" in frames[-1], f"{args[0]}: progress on stderr ends at 100%", res)
        res = run(lnk + ["cat", "HELLO.TXT"], env_off)
        require(res.returncode == 0 and res.stdout == hello_bytes and b"\r" not in res.stderr,
                "cat without the variable: no progress", res)

        # put and dump.
        src = share_dir / "SUBDIR" / "NESTED.BIN"
        res = run(lnk + ["put", str(src), "UP.BIN"], env_on)
        frames = progress_frames(res.stderr)
        require(res.returncode == 0 and frames and frames[-1].startswith("UP.BIN  [") and "100%" in frames[-1]
                and res.stderr.rstrip().split(b"\r")[-1].startswith(b"Uploaded "), "put: progress ends at 100%", res)
        img = tmp_path / "progress_drive.img"
        res = run(lnk + ["dump", "-o", str(img), "--count", "256"], env_on)
        frames = progress_frames(res.stderr)
        require(res.returncode == 0 and frames and "100%" in frames[-1] and res.stderr.rstrip().split(b"\r")[-1].startswith(b"Saved drive "),
                "dump: progress ends at 100%", res)
        img.unlink()

        # Output file that is itself a terminal: no bar mixed into the data.
        if sys.platform != "win32":
            import pty
            m2, s2 = pty.openpty()
            try:
                res = subprocess.run(lnk + ["get", "HELLO.TXT", "-o", os.ttyname(s2)],
                                     capture_output=True, timeout=CMD_TIMEOUT_S, env=env_on)
                require(b"%" not in res.stderr, "no progress when the output file is a terminal", res)
            finally:
                os.close(s2)
                os.close(m2)

        # -q wins over the variable; errors stay and are not mixed with a bar.
        res = run(lnk + ["-q", "get", "SUBDIR/NESTED.BIN", "-o", str(out_file)], env_on)
        require(res.returncode == 0 and res.stderr == b"", "-q suppresses progress even when forced", res)
        out_file.unlink()
        res = run(lnk + ["get", "NOPE.BIN", "-o", str(out_file)], env_on)
        require(res.returncode == 4 and b"error: file not found: NOPE.BIN" in res.stderr and b"%" not in res.stderr,
                "failed get shows the error without a bar", res)

        # Piped shell: put/get show progress, cat stdout stays exact.
        res = subprocess.run(
            lnk + ["shell"], input=b"get SUBDIR/NESTED.BIN " + str(out_file).encode() + b"\ncat HELLO.TXT\nquit\n",
            capture_output=True, timeout=CMD_TIMEOUT_S, env=env_on)
        require(res.returncode == 0 and out_file.read_bytes() == nested_bytes and b"100%" in res.stderr
                and res.stdout.rstrip(b"\n") == hello_bytes.rstrip(b"\n"), "shell: progress for get, stdout exact for cat", res)

        # A real terminal on stderr draws without the variable (and honors -q).
        if sys.platform != "win32":
            import pty
            for flag, expect in (([], True), (["-q"], False)):
                master, slave = pty.openpty()
                data = b""
                try:
                    proc = subprocess.Popen(lnk + flag + ["get", "-f", "SUBDIR/NESTED.BIN", "-o", str(out_file)],
                                            stdout=subprocess.PIPE, stderr=slave, env=env_off)
                    deadline = time.monotonic() + CMD_TIMEOUT_S
                    while time.monotonic() < deadline:
                        if select.select([master], [], [], 0.05)[0]:
                            data += os.read(master, 4096)
                        elif proc.poll() is not None:
                            break
                    proc.wait(timeout=CMD_TIMEOUT_S)
                finally:
                    os.close(slave)
                    os.close(master)
                if proc.returncode != 0 or (expect and (b"\r" not in data or b"100%" not in data)) \
                        or (not expect and b"%" in data):
                    raise AssertionError(f"terminal progress {flag}: rc={proc.returncode} stderr={data!r}")
                out_file.unlink()
    finally:
        stop_server(svr)
    print("[Test H] PASSED")


def run_in(cmd: list[str], cwd: Path, *, input_text: str | None = None) -> subprocess.CompletedProcess[str]:
    """Run a command with the given working directory (text mode)."""
    return subprocess.run(cmd, capture_output=True, text=True, timeout=CMD_TIMEOUT_S, input=input_text, cwd=cwd)


def test_cli_get_put(opensvr: Path, openlnk: Path, tmp_path: Path) -> None:
    """Test I: get/put argument rules, identical on the command line and in the shell."""
    print("[Test I] Consistent get/put (command line and shell)...")
    pipe_prefix = tmp_path / "xfer_pipe"
    share_dir = tmp_path / "xfer_share"
    hello_bytes, nested_bytes = create_share_fixture(share_dir)
    (share_dir / "OTHER.TXT").write_bytes(b"other\r\n")
    (share_dir / "-DASH.TXT").write_bytes(b"dash")
    svr = subprocess.Popen(
        [str(opensvr), "--pipe", str(pipe_prefix), "--dir", str(share_dir)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    try:
        wait_for_fifos(pipe_prefix, svr)
        lnk = [str(openlnk), "--peer-pipe", str(pipe_prefix)]
        work = tmp_path / "xfer_work"
        work.mkdir()
        src = work / "src"
        src.mkdir()

        # --- get without a local name: file in the current folder, same name -----
        cwd = work / "c1"
        cwd.mkdir()
        res = run_in(lnk + ["get", "HELLO.TXT"], cwd)
        require(res.returncode == 0 and res.stdout == "" and (cwd / "HELLO.TXT").read_bytes() == hello_bytes,
                "get without local: file named after the remote file in cwd", res)
        require(res.stderr.startswith("Downloaded HELLO.TXT (") and "to HELLO.TXT" in res.stderr,
                "get without local: result line", res)
        require([p.name for p in cwd.iterdir()] == ["HELLO.TXT"], "get: no temporary file left behind", res)
        # Lower-case request, name as stored on the DOS side; nested path uses the last component.
        res = run_in(lnk + ["get", "subdir/nested.bin"], cwd)
        require(res.returncode == 0 and (cwd / "NESTED.BIN").read_bytes() == nested_bytes,
                "get subdir/nested.bin: stored (upper-case) name in cwd", res)

        # --- onto an existing file: refused without -f, replaced with -f ----------
        (cwd / "HELLO.TXT").write_bytes(b"precious")
        res = run_in(lnk + ["get", "HELLO.TXT"], cwd)
        expect_failure("get onto existing file", res, 1, "openlnk", "'HELLO.TXT' already exists",
                       hint="use -f to overwrite")
        require((cwd / "HELLO.TXT").read_bytes() == b"precious", "existing file must stay unchanged", res)
        res = run_in(lnk + ["get", "HELLO.TXT", "other.out"], cwd)
        require(res.returncode == 0, "get to explicit new name", res)
        res = run_in(lnk + ["get", "HELLO.TXT", "other.out"], cwd)
        expect_failure("get onto existing explicit file", res, 1, "openlnk", "'other.out' already exists",
                       hint="-f")
        res = run_in(lnk + ["get", "-f", "HELLO.TXT"], cwd)
        require(res.returncode == 0 and (cwd / "HELLO.TXT").read_bytes() == hello_bytes,
                "get -f replaces the file", res)
        res = run_in(lnk + ["get", "HELLO.TXT", "--force"], cwd)
        require(res.returncode == 0, "--force after the arguments", res)
        # A failed get with -f must not touch the existing file.
        (cwd / "HELLO.TXT").write_bytes(b"precious")
        res = run_in(lnk + ["get", "-f", "NOPE.TXT", "HELLO.TXT"], cwd)
        expect_failure("get -f of a missing remote file", res, 4, "openlnk", "file not found: NOPE.TXT")
        require((cwd / "HELLO.TXT").read_bytes() == b"precious", "failed get -f keeps the old file", res)

        # -f keeps the permissions of the replaced file; a symlink is replaced, not written through.
        (cwd / "HELLO.TXT").chmod(0o640)
        res = run_in(lnk + ["get", "-f", "HELLO.TXT"], cwd)
        require(res.returncode == 0 and ((cwd / "HELLO.TXT").stat().st_mode & 0o777) == 0o640,
                "get -f keeps the file mode", res)
        (cwd / "victim.txt").write_bytes(b"untouched")
        (cwd / "link.txt").symlink_to("victim.txt")
        res = run_in(lnk + ["get", "-f", "HELLO.TXT", "link.txt"], cwd)
        require(res.returncode == 0 and (cwd / "victim.txt").read_bytes() == b"untouched"
                and not (cwd / "link.txt").is_symlink() and (cwd / "link.txt").read_bytes() == hello_bytes,
                "get -f replaces a symlink instead of writing through it", res)
        (cwd / "link.txt").unlink()
        (cwd / "victim.txt").unlink()

        # --- missing remote: exit 4 and nothing created ---------------------------
        cwd2 = work / "c2"
        cwd2.mkdir()
        res = run_in(lnk + ["get", "NOPE.TXT"], cwd2)
        expect_failure("get missing remote", res, 4, "openlnk", "file not found: NOPE.TXT")
        require(list(cwd2.iterdir()) == [], "failed get created a file", res)
        res = run_in(lnk + ["get", "NOPE.TXT", "x.out"], cwd2)
        require(res.returncode == 4 and list(cwd2.iterdir()) == [], "failed get with a name created a file", res)

        # --- into a folder ----------------------------------------------------------
        (cwd2 / "dl").mkdir()
        res = run_in(lnk + ["get", "HELLO.TXT", "dl"], cwd2)
        require(res.returncode == 0 and (cwd2 / "dl" / "HELLO.TXT").read_bytes() == hello_bytes,
                "get into an existing folder", res)
        res = run_in(lnk + ["get", "OTHER.TXT", "dl/"], cwd2)
        require(res.returncode == 0 and (cwd2 / "dl" / "OTHER.TXT").read_bytes() == b"other\r\n",
                "get into folder/", res)
        res = run_in(lnk + ["get", "OTHER.TXT", "dl"], cwd2)
        expect_failure("get into folder over existing file", res, 1, "openlnk", "'", hint="-f")
        res = run_in(lnk + ["get", "OTHER.TXT", "nodir/"], cwd2)
        expect_failure("get into missing folder", res, 4, "openlnk", "folder not found: nodir/")
        res = run_in(lnk + ["get", "HELLO.TXT", "-o", "dl2/"], cwd2)
        require(res.returncode == 4 and not (cwd2 / "dl2").exists(), "-o into missing folder", res)
        res = run_in(lnk + ["get", "HELLO.TXT", "-o", "viaopt.txt"], cwd2)
        require(res.returncode == 0 and (cwd2 / "viaopt.txt").read_bytes() == hello_bytes, "-o still works", res)
        res = run_in(lnk + ["get", "--out", "viaopt2.txt", "HELLO.TXT"], cwd2)
        require(res.returncode == 0 and (cwd2 / "viaopt2.txt").read_bytes() == hello_bytes,
                "--out before the remote name", res)
        res = run_in(lnk + ["get", "HELLO.TXT", "a.txt", "-o", "b.txt"], cwd2)
        expect_failure("get with local twice", res, 2, "openlnk", "give the local name either", hint="get --help")

        # --- argument checks (exit 2, before connecting) ------------------------------
        res = run_in(lnk + ["get", "HELLO.TXT", ""], cwd2)
        expect_failure("get with empty local name", res, 2, "openlnk", "the local name is empty", hint="get --help")
        res = run_in(lnk + ["get", "HELLO.TXT", "-o", "a", "-o", "b"], cwd2)
        expect_failure("get -o twice", res, 2, "openlnk", "option '-o' given more than once", hint="--help")
        for cmd in (["-f", "ls"], ["info", "--force"], ["cat", "-f", "HELLO.TXT"]):
            res = run_in(lnk + cmd, cwd2)
            expect_failure(f"-f with {cmd}", res, 2, "openlnk", "option -f/--force only applies to get and put",
                           hint="--help")
        res = run_in(lnk + ["get", "--", "-DASH.TXT"], cwd2)
        require(res.returncode == 0 and (cwd2 / "-DASH.TXT").read_bytes() == b"dash",
                "get -- -DASH.TXT: '--' ends the options", res)
        res = run_in(lnk + ["get", "-DASH.TXT"], cwd2)
        expect_failure("get -DASH.TXT without --", res, 2, "openlnk", "unknown option '-DASH.TXT'", hint="--help")
        (cwd2 / "-DASH.TXT").unlink()

        # --- to stdout: '-' ---------------------------------------------------------
        for args in (["get", "SUBDIR/NESTED.BIN", "-"], ["get", "SUBDIR/NESTED.BIN", "-o", "-"],
                     ["cat", "SUBDIR/NESTED.BIN"]):
            before = sorted(p.name for p in cwd2.iterdir())
            res = run_cli_bytes_in(lnk + args, cwd2)
            require(res.returncode == 0 and res.stdout == nested_bytes and res.stderr == b""
                    and sorted(p.name for p in cwd2.iterdir()) == before,
                    f"{args}: stdout byte-exact, no file", res)

        # --- put without a remote name: upper-case 8.3 name in the root --------------
        (src / "notes.txt").write_bytes(b"my notes\r\n")
        res = run_in(lnk + ["put", str(src / "notes.txt")], work)
        require(res.returncode == 0 and (share_dir / "NOTES.TXT").read_bytes() == b"my notes\r\n",
                "put without remote: NOTES.TXT in the root", res)
        require(res.stderr.startswith("Uploaded ") and res.stderr.rstrip().endswith("to A:\\NOTES.TXT"),
                "put without remote: result line", res)
        res = run_in(lnk + ["cat", "NOTES.TXT"], work)
        require(res.stdout == "my notes\n", "put: file readable back", res)

        # --- put onto an existing remote file ------------------------------------------
        (src / "notes.txt").write_bytes(b"second version")
        res = run_in(lnk + ["put", str(src / "notes.txt")], work)
        expect_failure("put onto existing remote file", res, 1, "openlnk", "'NOTES.TXT' already exists",
                       hint="use -f to overwrite")
        require((share_dir / "NOTES.TXT").read_bytes() == b"my notes\r\n", "remote file unchanged", res)
        res = run_in(lnk + ["put", "-f", str(src / "notes.txt")], work)
        require(res.returncode == 0 and (share_dir / "NOTES.TXT").read_bytes() == b"second version",
                "put -f replaces the remote file", res)
        res = run_in(lnk + ["put", str(src / "notes.txt"), "NOTES.TXT", "--force"], work)
        require(res.returncode == 0, "put NAME --force", res)
        res = run_in(lnk + ["put", str(src / "notes.txt"), "NOTES.TXT"], work)
        expect_failure("put onto existing named remote", res, 1, "openlnk", "'NOTES.TXT' already exists",
                       hint="-f")

        # --- names that are not 8.3: exit 2, never mangled --------------------------------
        for bad in ("longfilename.txt", "two.dots.txt", "my file.txt", "x.long"):
            (src / bad).write_bytes(b"x")
            res = run_in(lnk + ["put", str(src / bad)], work)
            expect_failure(f"put {bad} without remote", res, 2, "openlnk", f"'{bad}' is not a valid DOS file name",
                           hint="give a remote name")
        require(sorted(p.name for p in share_dir.iterdir() if p.is_file())
                == ["-DASH.TXT", "HELLO.TXT", "NOTES.TXT", "OTHER.TXT"], "nothing mangled was uploaded", res)
        res = run_in(lnk + ["put", str(src / "longfilename.txt"), "LONGFILE.TXT"], work)
        require(res.returncode == 0 and (share_dir / "LONGFILE.TXT").read_bytes() == b"x",
                "put with explicit remote name", res)
        res = run_in(lnk + ["put", str(src / "nosuch.txt")], work)
        expect_failure("put missing local", res, 4, "openlnk", "local file not found")
        (work / "somedir").mkdir()
        res = run_in(lnk + ["put", "somedir"], work)
        expect_failure("put of a local folder", res, 2, "openlnk", "'somedir' is a folder", hint="use -r to upload a folder")
        res = run_in(lnk + ["put"], work)
        expect_failure("put without arguments", res, 2, "openlnk", "put needs a local file", hint="put --help")

        # --- put into a remote folder -----------------------------------------------------
        run_checked(lnk + ["mkdir", "UPDIR"])
        res = run_in(lnk + ["put", str(src / "notes.txt"), "UPDIR"], work)
        require(res.returncode == 0 and (share_dir / "UPDIR" / "NOTES.TXT").read_bytes() == b"second version",
                "put into an existing remote folder", res)
        require(res.stderr.rstrip().endswith("to A:\\UPDIR\\NOTES.TXT"), "put into folder: result line", res)
        res = run_in(lnk + ["put", str(src / "notes.txt"), "UPDIR"], work)
        expect_failure("put into folder over existing file", res, 1, "openlnk", "'UPDIR\\NOTES.TXT' already exists",
                       hint="-f")
        res = run_in(lnk + ["put", "-f", str(src / "notes.txt"), "UPDIR/"], work)
        require(res.returncode == 0, "put -f into folder/", res)
        (src / "other.dat").write_bytes(b"d")
        res = run_in(lnk + ["put", str(src / "other.dat"), "UPDIR\\"], work)
        require(res.returncode == 0 and (share_dir / "UPDIR" / "OTHER.DAT").is_file(), "put into UPDIR\\", res)
        res = run_in(lnk + ["put", str(src / "other.dat"), "NODIR/"], work)
        expect_failure("put into missing folder/", res, 4, "openlnk", "folder not found: NODIR/")
        res = run_in(lnk + ["put", str(src / "longfilename.txt"), "UPDIR"], work)
        expect_failure("put long name into folder", res, 2, "openlnk", "'longfilename.txt' is not a valid DOS file name",
                       hint="explicitly")
        # Legacy forms still work.
        res = run_in(lnk + ["put", "--in", str(src / "other.dat"), "LEGACY.DAT"], work)
        require(res.returncode == 0 and (share_dir / "LEGACY.DAT").is_file(), "legacy put --in", res)
        res = run_in(lnk + ["put", str(src / "other.dat"), "-o", "LEGACY2.DAT"], work)
        require(res.returncode == 0 and (share_dir / "LEGACY2.DAT").is_file(), "legacy put -o", res)

        # --- the same rules in the shell ---------------------------------------------------
        cwd3 = work / "c3"
        cwd3.mkdir()
        (cwd3 / "shell.txt").write_bytes(b"from the shell")
        script = (
            "get HELLO.TXT\n"                    # default name in cwd
            "get HELLO.TXT\n"                    # conflict
            "get -f HELLO.TXT\n"                 # forced
            "get HELLO.TXT copy.txt\n"
            "get HELLO.TXT dl/\n"                # folder missing
            "get NOPE.TXT\n"                     # missing remote
            "get\n"
            "put shell.txt\n"                    # SHELL.TXT in the root
            "put shell.txt\n"                    # conflict
            "put -f shell.txt\n"
            "put shell.txt UPDIR\n"              # into a folder
            "cd UPDIR\n"
            "put shell.txt SH2.TXT\n"            # relative to the current folder
            "put -f shell.txt\n"                 # current folder, default name
            "put shell.txt ..\n"                 # conflict with SHELL.TXT in the root? (folder '..' = root)
            "quit\n"
        )
        res = run_in(lnk + ["shell"], cwd3, input_text=script)
        require(res.returncode == 0, "shell exit code", res)
        err = res.stderr
        require((cwd3 / "HELLO.TXT").read_bytes() == hello_bytes and (cwd3 / "copy.txt").read_bytes() == hello_bytes,
                "shell get: default and explicit names", res)
        for needle in ("openlnk: error: 'HELLO.TXT' already exists", "openlnk: hint: use -f to overwrite",
                       "openlnk: error: file not found: NOPE.TXT", "openlnk: error: get needs a remote path",
                       "Uploaded shell.txt",
                       "openlnk: error: 'SHELL.TXT' already exists on the DOS PC"):
            require(needle in err, f"shell stderr lacks '{needle}'", res)
        require("openlnk: error: folder not found: dl/" in err, "shell get into a missing folder", res)
        require((share_dir / "SHELL.TXT").read_bytes() == b"from the shell", "shell put: root", res)
        require((share_dir / "UPDIR" / "SHELL.TXT").read_bytes() == b"from the shell"
                and (share_dir / "UPDIR" / "SH2.TXT").is_file(), "shell put: folder and current folder", res)
        require(not (cwd3 / "dl").exists() and sorted(p.name for p in cwd3.iterdir())
                == ["HELLO.TXT", "copy.txt", "shell.txt"], "shell get left stray files", res)
        require("type 'help get' for usage" in err, "shell usage hint", res)

        # Shell: 8.3 rule and '-' (stdout).
        (cwd3 / "waytoolongname.txt").write_bytes(b"x")
        res = run_in(lnk + ["shell"], cwd3, input_text="put waytoolongname.txt\nquit\n")
        require("openlnk: error: 'waytoolongname.txt' is not a valid DOS file name" in res.stderr
                and "openlnk: hint: give a remote name explicitly" in res.stderr,
                "shell put with a long name", res)
        res = run_cli_bytes_in(lnk + ["shell"], cwd3, input_bytes=b"get SUBDIR/NESTED.BIN -\nquit\n")
        require(nested_bytes in res.stdout, "shell get - writes the file to stdout", res)
        (cwd3 / "adir").mkdir()
        res = run_in(lnk + ["shell"], cwd3, input_text="put adir\nget -- -DASH.TXT\nget HELLO.TXT ''\nquit\n")
        require("openlnk: error: 'adir' is a folder" in res.stderr, "shell put of a folder", res)
        require((cwd3 / "-DASH.TXT").read_bytes() == b"dash", "shell get -- -DASH.TXT", res)
        help_res = run_in(lnk + ["shell"], cwd3, input_text="help put\nquit\n")
        require("Usage: put [-f] [-r] <local-path> [<remote>]" in help_res.stdout, "shell help put", help_res)
    finally:
        stop_server(svr)
    print("[Test I] PASSED")


# ---------------------------------------------------------------------------------------------
# Test J: get -r / put -r
# ---------------------------------------------------------------------------------------------

def tree_snapshot(root: Path, *, upper: bool = False) -> dict[str, bytes | None]:
    """{relative path: contents, or None for a folder} of a tree (names upper-cased on request)."""
    out: dict[str, bytes | None] = {}
    for p in sorted(root.rglob("*")):
        if ".openlnk-part" in p.name:
            raise AssertionError(f"temporary file left behind: {p}")
        rel = p.relative_to(root).as_posix()
        out[rel.upper() if upper else rel] = None if p.is_dir() else p.read_bytes()
    return out


def part_files(root: Path) -> list[str]:
    return [p.name for p in root.rglob("*") if ".openlnk-part" in p.name]


def start_share_server(opensvr: Path, pipe_prefix: Path, share_dir: Path, extra: list[str] | None = None) -> subprocess.Popen[str]:
    svr = subprocess.Popen(
        [str(opensvr), "--pipe", str(pipe_prefix), "--dir", str(share_dir)] + (extra or []),
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    wait_for_fifos(pipe_prefix, svr)
    return svr


def test_cli_tree_get(opensvr: Path, openlnk: Path, tmp_path: Path) -> None:
    """Test J1: get -r, command line and shell."""
    print("[Test J1] get -r (whole folders)...")
    pipe_prefix = tmp_path / "tget_pipe"
    share_dir = tmp_path / "tget_share"
    games = share_dir / "GAMES"
    (games / "DOOM" / "DATA").mkdir(parents=True)
    (games / "DOOM" / "EMPTY").mkdir()
    (games / "README.TXT").write_bytes(b"read me\r\n")
    binary = bytes((i * 131 + (i >> 7) * 17) & 0xFF for i in range(70000))
    (games / "DOOM" / "DOOM.EXE").write_bytes(binary)
    (games / "DOOM" / "DATA" / "LEVEL1.DAT").write_bytes(binary[::-1][:33333])
    (games / "DOOM" / "DATA" / "ZERO.TXT").write_bytes(b"")
    stamp = time.mktime((2001, 2, 3, 4, 6, 0, 0, 0, -1))
    os.utime(games / "README.TXT", (stamp, stamp))
    expected = tree_snapshot(games)
    require_text(len(expected) == 7, "fixture size")
    svr = start_share_server(opensvr, pipe_prefix, share_dir)
    try:
        lnk = [str(openlnk), "--peer-pipe", str(pipe_prefix)]
        work = tmp_path / "tget_work"
        work.mkdir()

        # Default target ./GAMES, byte-exact, result line, nothing on stdout.
        c1 = work / "c1"
        c1.mkdir()
        res = run_in(lnk + ["get", "-r", "GAMES"], c1)
        require(res.returncode == 0 and res.stdout == "", "get -r exit code and stdout", res)
        require(re.fullmatch(r"Downloaded GAMES \(4 files, 3 folders, [^)]+\) to \./GAMES\n", res.stderr) is not None,
                "get -r result line", res)
        require(tree_snapshot(c1 / "GAMES") == expected, "get -r tree differs from the source", res)
        require(abs((c1 / "GAMES" / "README.TXT").stat().st_mtime - stamp) <= 2, "get -r keeps the DOS date", res)
        (c1 / "single").mkdir()
        res = run_in(lnk + ["get", "GAMES/README.TXT"], c1 / "single")
        require(abs((c1 / "single" / "README.TXT").stat().st_mtime - stamp) <= 2, "plain get keeps the DOS date", res)

        # Everything exists: refused without -f, nothing touched; -f replaces.
        (c1 / "GAMES" / "README.TXT").write_bytes(b"mine")
        res = run_in(lnk + ["get", "-r", "GAMES"], c1)
        expect_failure("get -r onto existing files", res, 1, "openlnk", "4 files already exist in './GAMES'",
                       hint="use -f to overwrite")
        require("./GAMES/DOOM/DOOM.EXE" in res.stderr, "conflict list names the files", res)
        require((c1 / "GAMES" / "README.TXT").read_bytes() == b"mine", "conflict: file unchanged", res)
        res = run_in(lnk + ["get", "-r", "-f", "GAMES"], c1)
        require(res.returncode == 0 and tree_snapshot(c1 / "GAMES") == expected, "get -r -f replaces", res)

        # One conflict among new files: nothing at all is transferred before the check.
        c2 = work / "c2"
        (c2 / "GAMES").mkdir(parents=True)
        (c2 / "GAMES" / "README.TXT").write_bytes(b"mine")
        res = run_in(lnk + ["get", "-r", "GAMES"], c2)
        expect_failure("get -r one conflict", res, 1, "openlnk", "1 file already exists in './GAMES'",
                       hint="nothing has been downloaded")
        require(sorted(p.name for p in (c2 / "GAMES").iterdir()) == ["README.TXT"], "conflict: nothing transferred", res)
        # A file where a folder is needed: refused even with -f.
        (c2 / "GAMES" / "DOOM").write_bytes(b"i am a file")
        res = run_in(lnk + ["get", "-r", "-f", "GAMES"], c2)
        expect_failure("get -r file/folder mismatch", res, 1, "openlnk", "cannot download into './GAMES'")
        require("./GAMES/DOOM" in res.stderr and not (c2 / "GAMES" / "DATA").exists(), "mismatch listed", res)

        # Target rules: existing folder -> inside it; new name -> the folder itself; missing parent -> 4.
        c3 = work / "c3"
        (c3 / "dl").mkdir(parents=True)
        res = run_in(lnk + ["get", "-r", "GAMES", "dl"], c3)
        require(res.returncode == 0 and tree_snapshot(c3 / "dl" / "GAMES") == expected, "get -r into an existing folder", res)
        require("to dl/GAMES" in res.stderr, "result line names the target", res)
        res = run_in(lnk + ["get", "-r", "GAMES", "dl/"], c3)
        expect_failure("get -r into the same folder again", res, 1, "openlnk", "4 files already exist",
                       hint="use -f")
        res = run_in(lnk + ["get", "-r", "-o", "fresh", "GAMES/DOOM"], c3)
        require(res.returncode == 0 and tree_snapshot(c3 / "fresh") == {
            k[len("DOOM/"):]: v for k, v in expected.items() if k.startswith("DOOM/")
        }, "get -r to a new name makes it the root", res)
        res = run_in(lnk + ["get", "-r", "GAMES", "nodir/x"], c3)
        expect_failure("get -r missing parent", res, 4, "openlnk", "cannot create 'nodir/x'")
        res = run_in(lnk + ["get", "-r", "GAMES", "dl/GAMES/README.TXT"], c3)
        expect_failure("get -r onto a file", res, 1, "openlnk", "'dl/GAMES/README.TXT' exists and is not a folder")
        res = run_in(lnk + ["get", "-r", "GAMES", "-"], c3)
        expect_failure("get -r to stdout", res, 2, "openlnk", "a folder cannot be written to standard output")
        res = run_in(lnk + ["get", "-r", "NOSUCH"], c3)
        expect_failure("get -r missing folder", res, 4, "openlnk", "folder not found: NOSUCH")
        res = run_in(lnk + ["get", "-r", "/"], c3)
        expect_failure("get -r whole drive without target", res, 2, "openlnk", "give a local folder", hint="get -r")

        # A folder without -r; a file with -r is a plain get.
        res = run_in(lnk + ["get", "GAMES"], c3)
        expect_failure("get of a folder", res, 2, "openlnk", "'GAMES' is a folder", hint="use -r to download a folder")
        require(not (c3 / "GAMES").exists(), "get of a folder created something", res)
        c4 = work / "c4"
        c4.mkdir()
        res = run_in(lnk + ["get", "-r", "GAMES/README.TXT"], c4)
        require(res.returncode == 0 and (c4 / "README.TXT").read_bytes() == b"read me\r\n"
                and res.stderr.startswith("Downloaded README.TXT ("), "get -r of a file is a plain get", res)

        # Quiet, verbose and the progress label.
        c5 = work / "c5"
        c5.mkdir()
        res = run_in(lnk + ["-q", "get", "-r", "GAMES"], c5)
        require(res.returncode == 0 and res.stdout == "" and res.stderr == "", "get -r -q prints nothing", res)
        res = run_in(lnk + ["-q", "get", "-r", "GAMES"], c5)
        expect_failure("get -r -q still reports errors", res, 1, "openlnk", "4 files already exist", hint="use -f")
        c6 = work / "c6"
        c6.mkdir()
        res = run_in(lnk + ["-v", "get", "-r", "GAMES"], c6)
        require(res.returncode == 0 and all(f in res.stderr for f in
                ("./GAMES/README.TXT (", "./GAMES/DOOM/DOOM.EXE (", "./GAMES/DOOM/DATA/ZERO.TXT (0 B)")),
                "get -r -v lists every file", res)
        c7 = work / "c7"
        c7.mkdir()
        env = dict(os.environ, OPENLNK_PROGRESS="always")
        res = subprocess.run(lnk + ["get", "-r", "GAMES"], capture_output=True, text=True, cwd=c7, env=env,
                             timeout=CMD_TIMEOUT_S)
        require(res.returncode == 0 and "(4/4) " in res.stderr and "100%" in res.stderr,
                "get -r shows one bar with the file counter", res)

        # Shell.
        c8 = work / "c8"
        c8.mkdir()
        script = "get -r GAMES\nget -r GAMES\ncd GAMES\nget -r DOOM/DATA data\nget DOOM\nquit\n"
        res = run_in(lnk + ["shell"], c8, input_text=script)
        require(tree_snapshot(c8 / "GAMES") == expected, "shell get -r", res)
        require(tree_snapshot(c8 / "data") == {"LEVEL1.DAT": binary[::-1][:33333], "ZERO.TXT": b""}, "shell get -r with cwd", res)
        require("openlnk: error: 4 files already exist in './GAMES'" in res.stderr
                and "openlnk: hint: use -r to download a folder" in res.stderr, "shell messages", res)
        res = run_in(lnk + ["shell"], c8, input_text="help get\nquit\n")
        require("get [-f] [-r] <remote-path>" in res.stdout and "-r, --recursive" in res.stdout, "shell help get", res)
    finally:
        stop_server(svr)
    print("[Test J1] PASSED")


def test_cli_tree_put(opensvr: Path, openlnk: Path, tmp_path: Path) -> None:
    """Test J2: put -r, command line and shell."""
    print("[Test J2] put -r (whole folders)...")
    pipe_prefix = tmp_path / "tput_pipe"
    share_dir = tmp_path / "tput_share"
    share_dir.mkdir()
    (share_dir / "FILE.TXT").write_bytes(b"a file")
    svr = start_share_server(opensvr, pipe_prefix, share_dir)
    try:
        lnk = [str(openlnk), "--peer-pipe", str(pipe_prefix)]
        work = tmp_path / "tput_work"
        work.mkdir()
        binary = bytes((i * 71 + (i >> 5) * 29) & 0xFF for i in range(50001))
        game = work / "mygame"
        (game / "data" / "deep").mkdir(parents=True)
        (game / "empty").mkdir()
        (game / "run.bat").write_bytes(b"@echo off\r\n")
        (game / "data" / "lvl1.dat").write_bytes(binary)
        (game / "data" / "deep" / "x.bin").write_bytes(binary[::-1])
        (game / "data" / "zero.txt").write_bytes(b"")
        upper = tree_snapshot(game, upper=True)

        res = run_in(lnk + ["put", "-r", "mygame"], work)
        require(res.returncode == 0 and res.stdout == "", "put -r exit code and stdout", res)
        require(re.fullmatch(r"Uploaded mygame \(4 files, 3 folders, [^)]+\) to [A-Z]:\\MYGAME\n", res.stderr) is not None,
                "put -r result line", res)
        require(tree_snapshot(share_dir / "MYGAME") == upper, "put -r: remote tree differs", res)

        # Round trip.
        rt = work / "roundtrip"
        rt.mkdir()
        res = run_in(lnk + ["get", "-r", "MYGAME"], rt)
        require(res.returncode == 0 and tree_snapshot(rt / "MYGAME") == upper, "put -r then get -r round trip", res)

        # Existing files: refused (listing them), nothing uploaded; -f merges.
        (game / "new.txt").write_bytes(b"new")
        res = run_in(lnk + ["put", "-r", "mygame"], work)
        expect_failure("put -r onto existing files", res, 1, "openlnk", "4 files already exist on the DOS PC",
                       hint="nothing has been uploaded")
        require("MYGAME\\DATA\\LVL1.DAT" in res.stderr and not (share_dir / "MYGAME" / "NEW.TXT").exists(),
                "conflict list; nothing uploaded", res)
        res = run_in(lnk + ["put", "-r", "-f", "mygame"], work)
        require(res.returncode == 0 and (share_dir / "MYGAME" / "NEW.TXT").read_bytes() == b"new"
                and tree_snapshot(share_dir / "MYGAME") == tree_snapshot(game, upper=True), "put -r -f merges", res)

        # Targets: existing folder -> inside; new name -> the folder itself; a file -> error; missing -> 4.
        res = run_in(lnk + ["put", "-r", "mygame", "MYGAME/"], work)
        require(res.returncode == 0 and (share_dir / "MYGAME" / "MYGAME" / "RUN.BAT").is_file(), "put -r into a folder", res)
        res = run_in(lnk + ["put", "-r", "mygame", "NEWGAME"], work)
        require(res.returncode == 0 and tree_snapshot(share_dir / "NEWGAME") == tree_snapshot(game, upper=True)
                and "to " in res.stderr and "\\NEWGAME" in res.stderr, "put -r to a new name", res)
        res = run_in(lnk + ["put", "-r", "mygame", "FILE.TXT"], work)
        expect_failure("put -r onto a file", res, 1, "openlnk", "'FILE.TXT' is a file on the DOS PC")
        res = run_in(lnk + ["put", "-r", "mygame", "NODIR/"], work)
        expect_failure("put -r into a missing folder", res, 4, "openlnk", "folder not found: NODIR")
        res = run_in(lnk + ["put", "-r", "nosuchdir"], work)
        expect_failure("put -r missing local", res, 4, "openlnk", "local folder not found: nosuchdir")
        res = run_in(lnk + ["put", "-r", "mygame/run.bat", "PLAIN.BAT"], work)
        require(res.returncode == 0 and (share_dir / "PLAIN.BAT").read_bytes() == b"@echo off\r\n",
                "put -r of a file is a plain put", res)
        res = run_in(lnk + ["put", "mygame"], work)
        expect_failure("put of a folder without -r", res, 2, "openlnk", "'mygame' is a folder",
                       hint="use -r to upload a folder")

        # Names are never mangled: everything is checked first, all offenders are listed.
        before = sorted(p.name for p in share_dir.iterdir())
        bad = work / "badtree"
        (bad / "ok").mkdir(parents=True)
        (bad / "ok" / "fine.txt").write_bytes(b"x")
        (bad / "waytoolongname.txt").write_bytes(b"x")
        (bad / "My File.txt").write_bytes(b"x")
        (bad / "ok" / "a.b.c").write_bytes(b"x")
        res = run_in(lnk + ["put", "-r", "badtree"], work)
        expect_failure("put -r with invalid names", res, 2, "openlnk", "cannot upload 'badtree': 3 names cannot be used",
                       hint="nothing has been uploaded")
        require(all(n in res.stderr for n in ("badtree/waytoolongname.txt", "badtree/My File.txt", "badtree/ok/a.b.c")),
                "all invalid paths are listed", res)
        require(sorted(p.name for p in share_dir.iterdir()) == before, "invalid names: nothing uploaded", res)
        res = run_in(lnk + ["put", "-r", "badtree", "BAD"], work)
        require(res.returncode == 2 and not (share_dir / "BAD").exists(), "invalid names with a target", res)
        # Too long a DOS path.
        deep = work / "deeptree"
        node = deep
        for _ in range(8):
            node = node / "LEVELDIR"
            node.mkdir(parents=True)
        (node / "f.txt").write_bytes(b"x")
        res = run_in(lnk + ["put", "-r", "deeptree"], work)
        expect_failure("put -r path too long", res, 2, "openlnk", "cannot upload 'deeptree'",
                       hint="64 characters")
        require("DOS path would be" in res.stderr and "characters" in res.stderr
                and sorted(p.name for p in share_dir.iterdir()) == before, "long path message", res)
        # Two names that become the same.
        clash = work / "clashes"
        clash.mkdir()
        (clash / "probe").write_bytes(b"1")
        if (clash / "PROBE").exists():
            print("  (case-insensitive file system: skipping the name collision check)")
        else:
            (clash / "a.txt").write_bytes(b"1")
            (clash / "A.TXT").write_bytes(b"2")
            res = run_in(lnk + ["put", "-r", "clashes"], work)
            expect_failure("put -r name collision", res, 2, "openlnk", "cannot upload 'clashes': 1 name cannot",
                           hint="nothing has been uploaded")
            require("clashes/A.TXT" in res.stderr and "clashes/a.txt" in res.stderr and "both become A.TXT" in res.stderr
                    and sorted(p.name for p in share_dir.iterdir()) == before, "collision listed", res)

        # Symbolic links are skipped with a warning and never followed.
        links = work / "linktree"
        (links / "sub").mkdir(parents=True)
        (links / "real.txt").write_bytes(b"real")
        (links / "sub" / "in.txt").write_bytes(b"in")
        os.symlink("real.txt", links / "link.txt")
        os.symlink("..", links / "sub" / "loop")
        os.symlink(links / "sub", links / "dirlink")
        res = run_in(lnk + ["put", "-r", "linktree"], work)
        require(res.returncode == 0 and "openlnk: warning: skipped symbolic link: linktree/link.txt" in res.stderr
                and "linktree/sub/loop" in res.stderr and "linktree/dirlink" in res.stderr, "symlink warnings", res)
        require(tree_snapshot(share_dir / "LINKTREE") == {"REAL.TXT": b"real", "SUB": None, "SUB/IN.TXT": b"in"},
                "symlinks are not uploaded or followed", res)
        require("(2 files, 1 folder, " in res.stderr, "result line counts only what was uploaded", res)

        # Quiet / verbose / progress label.
        res = run_in(lnk + ["-q", "put", "-r", "-f", "mygame", "QUIET"], work)
        require(res.returncode == 0 and res.stdout == "" and res.stderr == "", "put -r -q prints nothing", res)
        res = run_in(lnk + ["-v", "put", "-r", "mygame", "VERB"], work)
        require(res.returncode == 0 and "DATA\\DEEP\\X.BIN (" in res.stderr and "VERB\\RUN.BAT (" in res.stderr,
                "put -r -v lists every file", res)
        env = dict(os.environ, OPENLNK_PROGRESS="always")
        res = subprocess.run(lnk + ["put", "-r", "mygame", "PROG"], capture_output=True, text=True, cwd=work, env=env,
                             timeout=CMD_TIMEOUT_S)
        require(res.returncode == 0 and "(5/5) " in res.stderr and "100%" in res.stderr,
                "put -r shows one bar with the file counter", res)

        # Shell: current folder as the default target, relative targets.
        (share_dir / "SHDIR").mkdir()
        script = "put -r mygame\ncd SHDIR\nput -r mygame\nput -r mygame inner\nput mygame\nquit\n"
        res = run_in(lnk + ["shell"], work, input_text=script)
        require(tree_snapshot(share_dir / "SHDIR" / "MYGAME") == tree_snapshot(game, upper=True)
                and tree_snapshot(share_dir / "SHDIR" / "INNER") == tree_snapshot(game, upper=True),
                "shell put -r: current folder and relative target", res)
        require("openlnk: error: 5 files already exist on the DOS PC" in res.stderr, "shell put -r conflict", res)
        require("openlnk: hint: use -r to upload a folder" in res.stderr, "shell put of a folder without -r", res)
    finally:
        stop_server(svr)
    print("[Test J2] PASSED")


def test_cli_tree_interrupt(opensvr: Path, openlnk: Path, tmp_path: Path) -> None:
    """Test J3: Ctrl-C and a lost connection in the middle of get -r leave no partial file."""
    print("[Test J3] get -r interrupted...")
    for mode in ("sigint", "link lost"):
        pipe_prefix = tmp_path / f"tint_pipe_{mode[:3]}"
        share_dir = tmp_path / f"tint_share_{mode[:3]}"
        big = share_dir / "BIG"
        big.mkdir(parents=True)
        rnd = random.Random(7)
        for n in range(3):
            (big / f"F{n}.BIN").write_bytes(rnd.randbytes(600 * 1024))
        svr = start_share_server(opensvr, pipe_prefix, share_dir)
        proc = None
        try:
            work = tmp_path / f"tint_work_{mode[:3]}"
            work.mkdir()
            proc = subprocess.Popen([str(openlnk), "--peer-pipe", str(pipe_prefix), "get", "-r", "BIG"], cwd=work,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            deadline = time.time() + 30
            while time.time() < deadline and proc.poll() is None and not part_files(work):
                time.sleep(0.005)
            if proc.poll() is not None:
                out, err = proc.communicate()
                print(f"  ({mode}: the transfer finished before it could be interrupted; skipping)")
                continue
            if mode == "sigint":
                proc.send_signal(signal.SIGINT)
            else:
                svr.kill()
            out, err = proc.communicate(timeout=60)
            expect = 1 if mode == "sigint" else 3
            problems = []
            if proc.returncode != expect:
                problems.append(f"exit code {proc.returncode}, expected {expect}")
            if "openlnk: error: " not in err or "openlnk: error: stopped at F" not in err:
                problems.append("missing 'stopped at' error")
            if mode == "sigint" and "interrupted" not in err:
                problems.append("missing 'interrupted'")
            if part_files(work):
                problems.append(f"partial files left: {part_files(work)}")
            if out != "":
                problems.append("stdout is not empty")
            if problems:
                raise AssertionError(f"get -r {mode}: {'; '.join(problems)}\n{err}")
        finally:
            if proc is not None and proc.poll() is None:
                proc.kill()
                proc.communicate()
            stop_server(svr)
    # put -r: Ctrl-C stops at the current file, which is not left half written on the DOS PC.
    pipe_prefix = tmp_path / "tint_pipe_put"
    share_dir = tmp_path / "tint_share_put"
    share_dir.mkdir()
    src = tmp_path / "tint_up"
    (src / "big").mkdir(parents=True)
    rnd = random.Random(9)
    for n in range(3):
        (src / "big" / f"f{n}.bin").write_bytes(rnd.randbytes(600 * 1024))
    svr = start_share_server(opensvr, pipe_prefix, share_dir)
    proc = None
    try:
        proc = subprocess.Popen([str(openlnk), "--peer-pipe", str(pipe_prefix), "put", "-r", "big"], cwd=src,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        deadline = time.time() + 30
        while time.time() < deadline and proc.poll() is None and not (share_dir / "BIG").exists():
            time.sleep(0.01)
        time.sleep(1.0)
        if proc.poll() is not None:
            proc.communicate()
            print("  (put -r finished before it could be interrupted; skipping)")
        else:
            proc.send_signal(signal.SIGINT)
            out, err = proc.communicate(timeout=60)
            require_text(proc.returncode == 1 and "openlnk: error: interrupted" in err
                         and "openlnk: error: stopped at F" in err and out == "",
                         f"put -r SIGINT: exit {proc.returncode}\n{err}")
            present = list((share_dir / "BIG").iterdir())
            require_text(len(present) < 3, "put -r SIGINT: the transfer was not interrupted")
            for f in present:
                require_text(f.read_bytes() == (src / "big" / f.name.lower()).read_bytes(),
                             f"put -r SIGINT: {f.name} on the share is not complete and identical")
            require_text("stays on the DOS PC" in err, "put -r SIGINT: no note about what remains")
    finally:
        if proc is not None and proc.poll() is None:
            proc.kill()
            proc.communicate()
        stop_server(svr)
    print("[Test J3] PASSED")



def make_fat12_tree_image(path: Path, entries: list[tuple[bytes, bytes]]) -> None:
    """A 1.44 MB FAT12 floppy with one folder TREE that holds the given (11-byte name, contents) files."""
    make_fat12_floppy(path)
    img = bytearray(path.read_bytes())

    def set_fat(n: int, val: int) -> None:
        for fat in (1, 10):
            off = fat * 512 + (n * 3) // 2
            raw = int.from_bytes(img[off:off + 2], "little")
            raw = (raw & 0x000F) | (val << 4) if n & 1 else (raw & 0xF000) | val
            img[off:off + 2] = raw.to_bytes(2, "little")

    def dirent(name: bytes, attr: int, cluster: int, size: int) -> bytes:
        assert len(name) == 11
        e = bytearray(32)
        e[0:11] = name
        e[11] = attr
        e[22:24] = ((12 << 11) | (30 << 5)).to_bytes(2, "little")
        e[24:26] = (((2001 - 1980) << 9) | (2 << 5) | 3).to_bytes(2, "little")
        e[26:28] = cluster.to_bytes(2, "little")
        e[28:32] = size.to_bytes(4, "little")
        return bytes(e)

    data_start = 33  # 1 reserved + 2 * 9 FAT + 14 root sectors
    img[19 * 512:19 * 512 + 32] = dirent(b"TREE       ", 0x10, 2, 0)
    set_fat(2, 0xFFF)
    folder = bytearray(dirent(b".          ", 0x10, 2, 0) + dirent(b"..         ", 0x10, 0, 0))
    for n, (name, content) in enumerate(entries):
        cl = 3 + n
        assert len(content) <= 512
        folder += dirent(name, 0x20, cl, len(content))
        img[(data_start + cl - 2) * 512:(data_start + cl - 2) * 512 + len(content)] = content
        set_fat(cl, 0xFFF)
    assert len(folder) <= 512
    img[data_start * 512:data_start * 512 + len(folder)] = folder
    path.write_bytes(bytes(img))


def test_cli_tree_raw_names(opensvr: Path, openlnk: Path, tmp_path: Path) -> None:
    """Test J4: get -r with names from a damaged or foreign disk (taken from the raw directory bytes)."""
    print("[Test J4] get -r with unusual names on the drive...")
    cases = {
        "evil": [(b"GOOD    TXT", b"good"), (b"../../PW.N ", b"pw"), (b"CON     TXT", b"con"),
                 (b"NUL     DAT", b"nul")],
        "same": [(b"FILE    TXT", b"one"), (b"file    TXT", b"two")],
        "oem": [(b"GOOD    TXT", b"good"), (b"M\x9aLL    TXT", b"muell")],
    }
    for case, entries in cases.items():
        image = tmp_path / f"raw_{case}.img"
        make_fat12_tree_image(image, entries)
        pfx = tmp_path / f"raw_pipe_{case}"
        svr = subprocess.Popen([str(opensvr), "--pipe", str(pfx), "--image", str(image)],
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            wait_for_fifos(pfx, svr)
            lnk = [str(openlnk), "--peer-pipe", str(pfx)]
            work = tmp_path / f"raw_work_{case}"
            work.mkdir()
            res = run_in(lnk + ["get", "-r", "TREE"], work)
            if case == "evil":
                expect_failure("get -r with unusable names", res, 2, "openlnk",
                               "cannot download 'TREE': 3 names cannot be used as file names",
                               hint="nothing has been downloaded")
                require("TREE/../../PW" in res.stderr and "TREE/CON.TXT" in res.stderr
                        and "TREE/NUL.DAT" in res.stderr and "GOOD.TXT" not in res.stderr, "offenders are listed", res)
                require(list(work.iterdir()) == [], "nothing was created", res)
                # Neither did anything get written next to the target.
                require(not (work.parent / "PW.N").exists() and not (work.parent.parent / "PW.N").exists(),
                        "nothing escaped the target folder", res)
            elif case == "same":
                expect_failure("get -r with names that become equal", res, 2, "openlnk", "cannot download 'TREE': 1 name cannot",
                               hint="nothing has been downloaded")
                require("become the same name here" in res.stderr and list(work.iterdir()) == [], "clash is reported", res)
            elif sys.platform == "win32":
                expect_failure("get -r with OEM bytes on Windows", res, 2, "openlnk", "cannot download 'TREE'")
            else:
                require(res.returncode == 0, "get -r with an OEM name", res)
                require(sorted(p.name for p in (work / "TREE").iterdir()) == ["GOOD.TXT", "MÜLL.TXT"],
                        "CP437 name is written as UTF-8", res)
                require((work / "TREE" / "MÜLL.TXT").read_bytes() == b"muell", "OEM-named file contents", res)
        finally:
            stop_server(svr)
    print("[Test J4] PASSED")


def test_cli_shell_interrupt(opensvr: Path, openlnk: Path, tmp_path: Path) -> None:
    """Test J5: Ctrl-C in the shell stops only the running command."""
    print("[Test J5] Ctrl-C inside the shell...")
    pipe_prefix = tmp_path / "shint_pipe"
    share_dir = tmp_path / "shint_share"
    big = share_dir / "BIG"
    big.mkdir(parents=True)
    rnd = random.Random(11)
    for n in range(3):
        (big / f"F{n}.BIN").write_bytes(rnd.randbytes(600 * 1024))
    (share_dir / "HELLO.TXT").write_bytes(b"hello")
    svr = start_share_server(opensvr, pipe_prefix, share_dir)
    proc = None
    try:
        work = tmp_path / "shint_work"
        work.mkdir()
        proc = subprocess.Popen([str(openlnk), "--peer-pipe", str(pipe_prefix), "shell"], cwd=work,
                                stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        assert proc.stdin is not None
        proc.stdin.write("get -r BIG\n")
        proc.stdin.flush()
        deadline = time.time() + 30
        while time.time() < deadline and proc.poll() is None and not part_files(work):
            time.sleep(0.005)
        if proc.poll() is not None:
            proc.communicate()
            print("  (the transfer finished before it could be interrupted; skipping)")
            return
        proc.send_signal(signal.SIGINT)
        time.sleep(1.0)
        if proc.poll() is not None:
            out, err = proc.communicate()
            raise AssertionError(f"the shell must survive Ctrl-C (exit {proc.returncode})\n{out}\n{err}")
        proc.stdin.write("ls\n")
        proc.stdin.flush()
        time.sleep(0.5)
        proc.send_signal(signal.SIGINT)  # at the prompt: only a hint
        time.sleep(0.5)
        if proc.poll() is not None:
            out, err = proc.communicate()
            raise AssertionError(f"the shell must survive Ctrl-C at the prompt (exit {proc.returncode})\n{out}\n{err}")
        proc.stdin.write("get HELLO.TXT\nquit\n")
        proc.stdin.flush()
        out, err = proc.communicate(timeout=60)
        require_text(proc.returncode == 0, f"shell exit code {proc.returncode}\n{err}")
        require_text("interrupted" in err and "stopped at" in err, f"no 'interrupted' message\n{err}")
        require_text("HELLO.TXT" in out and "BIG" in out, f"ls after Ctrl-C printed nothing\n{out}")
        require_text("type 'quit' to leave the shell" in err, f"no hint at the prompt\n{err}")
        require_text((work / "HELLO.TXT").read_bytes() == b"hello" and not part_files(work), "files after Ctrl-C")
    finally:
        if proc is not None and proc.poll() is None:
            proc.kill()
            proc.communicate()
        stop_server(svr)
    print("[Test J5] PASSED")



def test_cli_ls_info(opensvr: Path, openlnk: Path, tmp_path: Path) -> None:
    """Test J: readable ls and info (header/footer, folders first, sizes, -l, empty folder)."""
    print("[Test J] Readable ls and info...")
    pipe_prefix = tmp_path / "view_pipe"
    share_dir = tmp_path / "view_share"
    create_share_fixture(share_dir)
    (share_dir / "EMPTY").mkdir()
    (share_dir / "AFILE.DAT").write_bytes(b"x" * 2048)
    svr = subprocess.Popen(
        [str(opensvr), "--pipe", str(pipe_prefix), "--dir", str(share_dir), "--label", "E2ETEST"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    try:
        wait_for_fifos(pipe_prefix, svr)
        lnk = [str(openlnk), "--peer-pipe", str(pipe_prefix)]
        row = re.compile(r"^  (\S+)\s+(<DIR>|[\d.]+(?: [KMG]?B)?)\s+(\d{4}-\d\d-\d\d \d\d:\d\d)$")

        res = run_cli(lnk + ["ls"])
        require(res.returncode == 0 and res.stderr == "", "ls: stdout only, nothing on stderr", res)
        lines = res.stdout.splitlines()
        require(lines[0].startswith("A:\\") and "label E2ETEST" in lines[0], "ls header shows path and label", res)
        names = []
        for ln in lines[2:-2]:
            m = row.match(ln)
            require(m is not None, f"ls row format: {ln!r}", res)
            names.append(m.group(1))
        require(names == ["EMPTY", "SUBDIR", "AFILE.DAT", "HELLO.TXT"], f"folders first, then files by name: {names}", res)
        require(re.search(r"AFILE\.DAT +2\.0 KB  ", res.stdout) is not None, "human size 2.0 KB", res)
        require(re.search(r"HELLO\.TXT +37 B  ", res.stdout) is not None, "small size in bytes", res)
        require(lines[-1] == "2 files (2.0 KB), 2 folders", f"footer: {lines[-1]!r}", res)
        require("entry(ies)" not in res.stdout and "<DIR>" in res.stdout, "no old-style wording", res)
        require(not any(l.strip().startswith((".", "..")) for l in lines[2:-2]), "no . or .. entries", res)

        res = run_cli(lnk + ["ls", "-l"])
        require(res.returncode == 0 and res.stderr == "" and re.search(r"AFILE\.DAT +2048  ", res.stdout) is not None
                and re.search(r"HELLO\.TXT +37  ", res.stdout) is not None
                and res.stdout.rstrip().endswith("2 files (2085 bytes), 2 folders"), "ls -l shows exact bytes", res)
        res = run_cli(lnk + ["--bytes", "dir"])
        require(res.returncode == 0 and "2048" in res.stdout, "--bytes with dir alias", res)

        res = run_cli(lnk + ["ls", "SUBDIR"])
        require(res.returncode == 0 and res.stdout.startswith("A:\\SUBDIR") and "NESTED.BIN" in res.stdout
                and re.search(r"NESTED\.BIN +12\.0 KB  ", res.stdout) is not None
                and res.stdout.rstrip().endswith("1 file (12.0 KB), 0 folders"), "ls SUBDIR", res)

        res = run_cli(lnk + ["ls", "EMPTY"])
        require(res.returncode == 0 and res.stderr == "" and res.stdout.splitlines()[0].startswith("A:\\EMPTY")
                and res.stdout.rstrip().endswith("0 files, 0 folders"), "empty folder", res)

        res = run_cli(lnk + ["-v", "ls"])
        require(res.returncode == 0 and re.search(r"\bAFILE\.DAT\b", res.stdout) is not None, "-v ls still lists", res)

        res = run_cli(lnk + ["-l", "info"])
        require(res.returncode == 2 and "only applies to ls" in res.stderr, "-l is for ls only", res)

        # info: short summary without jargon
        res = run_cli(lnk + ["info"])
        require(res.returncode == 0 and res.stderr == "", "info: stdout only", res)
        require("BPB" not in res.stdout and "MID" not in res.stdout and "Details" not in res.stdout, "no jargon by default", res)
        require(res.stdout.startswith("Connected to the DOS PC on ") and "at 115200 baud" in res.stdout, "info first line", res)
        require(re.search(r"^  A:  \d+(\.\d+)? MB  FAT16  label E2ETEST  \(\d+(\.\d+)? MB free\)$", res.stdout, re.M) is not None,
                "info drive line", res)

        res = run_cli(lnk + ["-v", "info"])
        require(res.returncode == 0 and "\nDetails:\n" in res.stdout and "media ID 0xF8" in res.stdout
                and "sector size 512 bytes" in res.stdout and "protocol" in res.stdout, "info -v shows details", res)

        # the shell uses the same formatting
        res = run_cli(lnk + ["shell"], input_text="ls\nls -l SUBDIR\ninfo\nquit\n")
        require(res.returncode == 0 and "2 files (2.0 KB), 2 folders" in res.stdout
                and "NESTED.BIN" in res.stdout and "Drives:" in res.stdout and "entry(ies)" not in res.stdout, "shell ls/info", res)
    finally:
        stop_server(svr)
    print("[Test J] PASSED")


def make_fat12_floppy(path: Path) -> None:
    """Write an empty 1.44 MB FAT12 floppy image (no files)."""
    boot = bytearray(512)
    boot[0:3] = b"\xeb\x3c\x90"
    boot[3:11] = b"MSDOS5.0"
    boot[11:13] = (512).to_bytes(2, "little")
    boot[13] = 1                                   # sectors per cluster
    boot[14:16] = (1).to_bytes(2, "little")        # reserved
    boot[16] = 2                                   # FATs
    boot[17:19] = (224).to_bytes(2, "little")      # root entries
    boot[19:21] = (2880).to_bytes(2, "little")     # total sectors
    boot[21] = 0xF0
    boot[22:24] = (9).to_bytes(2, "little")        # sectors per FAT
    boot[24:26] = (18).to_bytes(2, "little")
    boot[26:28] = (2).to_bytes(2, "little")
    boot[510:512] = b"\x55\xaa"
    img = bytearray(2880 * 512)
    img[0:512] = boot
    for fat in (1, 10):
        img[fat * 512:fat * 512 + 3] = b"\xf0\xff\xff"
    path.write_bytes(bytes(img))


def test_cli_info_drives(opensvr: Path, openlnk: Path, tmp_path: Path) -> None:
    """Test K: info survives a drive that cannot be read, and reads free space only when cheap."""
    print("[Test K] info with a broken drive, --free and the skip hint...")
    pipe_prefix = tmp_path / "info_pipe"
    good = tmp_path / "good.img"
    broken = tmp_path / "broken.img"
    make_fat12_floppy(good)
    make_fat12_floppy(broken)
    svr = subprocess.Popen(
        [str(opensvr), "--pipe", str(pipe_prefix), "--drive", f"D:{good}", "--drive", f"E:{broken}"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    try:
        wait_for_fifos(pipe_prefix, svr)
        broken.write_bytes(broken.read_bytes()[:512])  # the FAT is gone: reads fail with a read fault
        lnk = [str(openlnk), "--peer-pipe", str(pipe_prefix)]
        res = run_cli(lnk + ["info"])
        require(res.returncode == 0 and res.stderr == "", "info with one broken drive: exit 0, quiet stderr", res)
        require(re.search(r"^  D:  1\.4 MB  FAT12.*\(1\.4 MB free\)$", res.stdout, re.M) is not None, "good drive with free space", res)
        require(re.search(r"^  E:  1\.4 MB  FAT12(?!.*free).*$", res.stdout, re.M) is not None, "broken drive listed without free space", res)

        # Slow link: the free space is skipped unless asked for.
        slow = lnk + ["--baud", "1200"]
        res = run_cli(slow + ["info"])
        require(res.returncode == 0 and "free)" not in res.stdout and "D:" in res.stdout
                and "use 'info --free'" in res.stderr, "slow link: no free space, hint on stderr", res)
        res = run_cli(slow + ["-q", "info"])
        require(res.returncode == 0 and res.stderr == "", "-q hides the hint", res)
        res = run_cli(slow + ["info", "--free"])
        require(res.returncode == 0 and res.stderr == "" and re.search(r"D:.*\(1\.4 MB free\)", res.stdout) is not None,
                "info --free reads the free space of every drive", res)
        res = run_cli(lnk + ["ls", "--free"])
        require(res.returncode == 2 and "only applies to info" in res.stderr, "--free is for info only", res)
    finally:
        stop_server(svr)
    print("[Test K] PASSED")


def test_cli_shell_absolute_paths(opensvr: Path, openlnk: Path, tmp_path: Path) -> None:
    """Test L: in the shell, a path that starts with / or \\ starts at the root, whatever the current folder."""
    print("[Test L] Shell absolute paths...")
    pipe_prefix = tmp_path / "abs_pipe"
    share_dir = tmp_path / "abs_share"
    create_share_fixture(share_dir)
    svr = subprocess.Popen(
        [str(opensvr), "--pipe", str(pipe_prefix), "--dir", str(share_dir)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    try:
        wait_for_fifos(pipe_prefix, svr)
        lnk = [str(openlnk), "--peer-pipe", str(pipe_prefix)]
        script = ("cd SUBDIR\nls /\nls \\\nls A:\\\nls A:/\ncat /HELLO.TXT\nmkdir /TOPD\nls /\nrm /TOPD\n"
                  "cd /\nls\ncd SUBDIR\ncd \\\nls\nquit\n")
        res = run_cli(lnk + ["shell"], input_text=script)
        require(res.returncode == 0, "shell script succeeds", res)
        require(res.stdout.count("A:\\  (label") == 7 and "A:\\SUBDIR" not in res.stdout, "every ls lists the root", res)
        require("Native E2E test" in res.stdout and "TOPD" in res.stdout, "cat and mkdir use the root", res)
        require("NESTED.BIN" not in res.stdout, "SUBDIR content is never listed", res)
        # rm /TOPD worked: the last listings no longer show it
        require(res.stdout.rsplit("TOPD", 1)[1].count("HELLO.TXT") >= 2, "rm /TOPD removed the folder", res)
    finally:
        stop_server(svr)
    print("[Test L] PASSED")


class StderrCollector:
    """Collects the stderr lines of a subprocess in a thread, so tests can wait with deadlines."""

    def __init__(self, proc: subprocess.Popen[str]) -> None:
        self.lines: list[str] = []
        self._lock = threading.Lock()
        self._thread = threading.Thread(target=self._pump, args=(proc,), daemon=True)
        self._thread.start()

    def _pump(self, proc: subprocess.Popen[str]) -> None:
        assert proc.stderr is not None
        for line in proc.stderr:
            with self._lock:
                self.lines.append(line.rstrip("\n"))

    def snapshot(self) -> list[str]:
        with self._lock:
            return list(self.lines)

    def count(self, needle: str) -> int:
        return sum(1 for line in self.snapshot() if needle in line)

    def wait_for(self, needle: str, timeout_s: float = 10.0, count: int = 1) -> None:
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            if self.count(needle) >= count:
                return
            time.sleep(0.02)
        raise AssertionError(f"timed out waiting for {count}x {needle!r} on opensvr stderr:\n" + "\n".join(self.snapshot()))

    def finish(self) -> str:
        self._thread.join(timeout=PROC_STOP_TIMEOUT_S)
        return "\n".join(self.snapshot())


def wait_exit(proc: subprocess.Popen[str], what: str, timeout_s: float = 10.0) -> int:
    try:
        return proc.wait(timeout=timeout_s)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=PROC_STOP_TIMEOUT_S)
        raise AssertionError(f"{what}: opensvr did not stop within {timeout_s} s")


def _default_stop_signals() -> None:
    """Child setup: the test may itself run as a background job, which ignores SIGINT."""
    import signal

    for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        signal.signal(sig, signal.SIG_DFL)


def test_server_start_stop(opensvr: Path, openlnk: Path, tmp_path: Path) -> None:
    """Test M: start summary, session lines, stop on SIGINT/SIGTERM with --dir changes saved."""
    import signal

    print("[Test M] opensvr start summary, session lines and clean stop...")
    share = tmp_path / "k_share"
    hello_bytes, _ = create_share_fixture(share)
    image = tmp_path / "k_disk.img"
    make_fat12_floppy(image)
    spool = tmp_path / "k_print.txt"
    payload = bytes((i * 7) & 0xFF for i in range(40000))
    src = tmp_path / "k_payload.bin"
    src.write_bytes(payload)

    def start(name: str, extra: list[str]) -> tuple[subprocess.Popen[str], StderrCollector, list[str]]:
        pfx = tmp_path / f"k_pipe_{name}"
        svr = subprocess.Popen(
            [str(opensvr), "--pipe", str(pfx), "--dir", str(share), "--image", str(image),
             "--lpt1", str(spool)] + extra,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            preexec_fn=_default_stop_signals,
        )
        col = StderrCollector(svr)
        wait_for_fifos(pfx, svr)
        return svr, col, [str(openlnk), "--peer-pipe", str(pfx)]

    # -q: nothing on stderr, not even when stopping; exit status 0.
    svr, col, lnk = start("q", ["-q"])
    try:
        run_checked(lnk + ["ls"])
        svr.send_signal(signal.SIGINT)
        rc = wait_exit(svr, "-q SIGINT")
        err = col.finish()
        require_text(rc == 0 and err == "", f"-q: exit 0 and empty stderr (rc={rc}, stderr={err!r})")
        require_text(svr.stdout is not None and svr.stdout.read() == "", "-q: empty stdout")
    finally:
        stop_server(svr)

    # Normal: summary of the shares, one line per session, a stop line, files saved on stop.
    for sig_name, sig in (("SIGINT", signal.SIGINT), ("SIGTERM", signal.SIGTERM)):
        svr, col, lnk = start(sig_name.lower(), [])
        try:
            col.wait_for("Waiting for the DOS PC")
            text = "\n".join(col.snapshot())
            require_text("opensvr 0." in text and "sharing 2 drives on pipe " in text, f"start line:\n{text}")
            require_text("k_share" in text and "folder," in text and "read-write" in text, f"folder share line:\n{text}")
            require_text("k_disk.img" in text and "disk image," in text, f"image share line:\n{text}")
            require_text("LPT1 -> " in text and "k_print.txt" in text, f"printer line:\n{text}")
            require_text("OPENLNK.SYS gives the drives its next free letters" in text, f"letters note:\n{text}")
            require_text("\x1b" not in text and "[opensvr]" not in text, f"plain text:\n{text}")
            require_text(any(re.match(r"^  A:\s+\S*k_share\s+folder,", line) for line in col.snapshot())
                         and any(re.match(r"^  B:\s+\S*k_disk\.img\s+disk image,", line) for line in col.snapshot()),
                         f"server letters A: and B: in share order:\n{text}")
            require_text(col.count("DOS PC connected") == 0, "no session before a client connects")

            dest = f"K{sig_name[3:]}.BIN"  # KINT.BIN / KTERM.BIN (8.3 names)
            run_checked(lnk + ["put", str(src), dest])
            col.wait_for("DOS PC connected", count=1)
            run_checked(lnk + ["ls"])
            col.wait_for("DOS PC connected", count=2)
            connected = [line for line in col.snapshot() if "DOS PC connected" in line]
            require_text(all(re.match(r"^\d\d:\d\d:\d\d  DOS PC connected \(\d+ baud\)$", line) for line in connected),
                         f"session line format: {connected}")
            require_text(col.count("DOS PC connected") == 2, f"one line per session, not per request: {connected}")

            svr.send_signal(sig)
            rc = wait_exit(svr, sig_name)
            err = col.finish()
            require_text(rc == 0, f"{sig_name}: exit status 0, got {rc}\n{err}")
            stop_lines = [line for line in err.splitlines() if line.startswith("Stopped")]
            require_text(len(stop_lines) == 1 and err.splitlines()[-1] == stop_lines[0],
                         f"{sig_name}: exactly one stop line, last:\n{err}")
            require_text(re.match(r"^Stopped after \d+ s - 2 sessions, \S+ \w+ read, \S+ \w+ written$", stop_lines[0]) is not None,
                         f"{sig_name}: stop line format: {stop_lines[0]!r}")
            require_text("error" not in err and "warning" not in err, f"{sig_name}: no errors:\n{err}")
            host_file = share / dest
            require_text(host_file.is_file() and host_file.read_bytes() == payload,
                         f"{sig_name}: file written by put exists on the host after stop")
        finally:
            stop_server(svr)

    # -v: connection details and a per-session summary are added.
    svr, col, lnk = start("v", ["-v"])
    try:
        col.wait_for("Waiting for the DOS PC")
        run_checked(lnk + ["get", "HELLO.TXT", "-o", str(tmp_path / "k_hello.out")])
        col.wait_for("DOS PC connected")
        svr.send_signal(signal.SIGINT)
        wait_exit(svr, "-v SIGINT")
        err = col.finish()
        for needle in ("frame mode:", "idle timeout:", "link speed 115200 baud", "requests,", "Stopped after"):
            require_text(needle in err, f"-v shows {needle!r}:\n{err}")
    finally:
        stop_server(svr)

    # Same port used by a second server run: a Ctrl-C right after start still stops cleanly.
    svr, col, lnk = start("early", [])
    try:
        col.wait_for("Waiting for the DOS PC")
        svr.send_signal(signal.SIGINT)
        rc = wait_exit(svr, "early SIGINT")
        err = col.finish()
        require_text(rc == 0 and "Stopped after" in err and "no DOS PC connected" in err,
                     f"stop without any client: rc={rc}\n{err}")
    finally:
        stop_server(svr)

    # A signal that was ignored on purpose (nohup) stays ignored.
    pfx = tmp_path / "k_pipe_nohup"
    svr = subprocess.Popen(
        [str(opensvr), "--pipe", str(pfx), "--dir", str(share)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        preexec_fn=lambda: (_default_stop_signals(), signal.signal(signal.SIGHUP, signal.SIG_IGN)),
    )
    col = StderrCollector(svr)
    try:
        wait_for_fifos(pfx, svr)
        col.wait_for("Waiting for the DOS PC")
        svr.send_signal(signal.SIGHUP)
        run_checked([str(openlnk), "--peer-pipe", str(pfx), "ls"])
        require_text(svr.poll() is None, "SIGHUP ignored at start must stay ignored")
        svr.send_signal(signal.SIGTERM)
        require_text(wait_exit(svr, "nohup SIGTERM") == 0, "SIGTERM still stops it")
    finally:
        stop_server(svr)

    test_server_lost_port(opensvr, tmp_path)
    test_rcopy_interrupt(opensvr, tmp_path)
    print("[Test M] PASSED")


def test_server_lost_port(opensvr: Path, tmp_path: Path) -> None:
    """A serial port that disappears ends the server with exit status 3 and no "Stopped" line."""
    import pty

    master, slave = pty.openpty()
    share = tmp_path / "k_lost_share"
    create_share_fixture(share)
    svr = subprocess.Popen(
        [str(opensvr), "--port", os.ttyname(slave), "--dir", str(share)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, preexec_fn=_default_stop_signals,
    )
    col = StderrCollector(svr)
    try:
        col.wait_for("Waiting for the DOS PC")
        os.close(master)
        os.close(slave)
        rc = wait_exit(svr, "lost port")
        err = col.finish()
        require_text(rc == 3, f"lost port: exit status 3, got {rc}\n{err}")
        require_text("lost the connection to the serial port" in err, f"lost port: error text:\n{err}")
        require_text("Stopped" not in err, f"lost port: no misleading stop line:\n{err}")
    finally:
        stop_server(svr)


def test_rcopy_interrupt(opensvr: Path, tmp_path: Path) -> None:
    """Ctrl-C during --rcopy aborts with a message and exit status 1 (nobody answers on the port)."""
    import pty
    import signal

    master, slave = pty.openpty()
    fxb = tmp_path / "k_FXB.COM"
    fxb.write_bytes(bytes(200))
    data = tmp_path / "k_rcopy.bin"
    data.write_bytes(bytes(1000))
    svr = subprocess.Popen(
        [str(opensvr), "--port", os.ttyname(slave), "--rcopy", str(fxb), str(data)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, preexec_fn=_default_stop_signals,
    )
    col = StderrCollector(svr)
    try:
        # Ready signal: the receiver upload has started, so the program is typing on the port.
        ready, _, _ = select.select([master], [], [], 10.0)
        require_text(bool(ready), "rcopy: no data arrived on the port within 10 s")
        os.read(master, 1)
        require_text(svr.poll() is None, "rcopy: still running while the DOS PC is silent")
        svr.send_signal(signal.SIGINT)
        rc = wait_exit(svr, "rcopy SIGINT")
        err = col.finish()
        require_text(rc == 1, f"rcopy interrupted: exit status 1, got {rc}\n{err}")
        require_text("opensvr: error: interrupted" in err and "Stopped" not in err,
                     f"rcopy interrupted: message:\n{err}")
    finally:
        stop_server(svr)
        os.close(master)
        os.close(slave)


def require_text(cond: bool, what: str) -> None:
    if not cond:
        raise AssertionError(what)


def run_cli_bytes_in(cmd: list[str], cwd: Path, *, input_bytes: bytes | None = None) -> subprocess.CompletedProcess[bytes]:
    return subprocess.run(cmd, capture_output=True, timeout=CMD_TIMEOUT_S, cwd=cwd, input=input_bytes)


def run_posix_tests(opensvr: Path, openlnk: Path) -> None:
    with tempfile.TemporaryDirectory(prefix="openlnk_e2e_") as tmp_dir:
        tmp_path = Path(tmp_dir)
        hello_bytes, nested_bytes = create_share_fixture(tmp_path / "share")
        test_posix_named_pipe(opensvr, openlnk, tmp_path, hello_bytes, nested_bytes)
        test_posix_pty_serial(opensvr, openlnk, tmp_path, hello_bytes)
        test_posix_read_only(opensvr, openlnk, tmp_path)
        test_posix_fat_write(opensvr, openlnk, tmp_path)
        test_posix_rcopy(opensvr, tmp_path)
        test_cli_errors_and_exit_codes(opensvr, openlnk, tmp_path)
        test_cli_quiet_output(opensvr, openlnk, tmp_path)
        test_cli_progress(opensvr, openlnk, tmp_path)
        test_cli_get_put(opensvr, openlnk, tmp_path)
        test_cli_tree_get(opensvr, openlnk, tmp_path)
        test_cli_tree_put(opensvr, openlnk, tmp_path)
        test_cli_tree_interrupt(opensvr, openlnk, tmp_path)
        test_cli_tree_raw_names(opensvr, openlnk, tmp_path)
        test_cli_shell_interrupt(opensvr, openlnk, tmp_path)
        test_cli_ls_info(opensvr, openlnk, tmp_path)
        test_cli_info_drives(opensvr, openlnk, tmp_path)
        test_cli_shell_absolute_paths(opensvr, openlnk, tmp_path)
        test_server_start_stop(opensvr, openlnk, tmp_path)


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

    with tempfile.TemporaryDirectory(prefix="openlnk_e2e_") as tmp_dir:
        check_cli_errors_without_connection(opensvr, openlnk, Path(tmp_dir))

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
    opensvr, openlnk = resolve_binaries(args.build_dir.resolve())
    print(f"Using opensvr={opensvr}, openlnk={openlnk} (platform={sys.platform})")

    if sys.platform == "win32":
        run_windows_tests(opensvr, openlnk)
    else:
        run_posix_tests(opensvr, openlnk)

    print("All native E2E tests PASSED.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
