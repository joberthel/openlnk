#!/usr/bin/env python3
"""Build and run libopenlnk C99 unit tests under 16-bit MS-DOS (Open Watcom v2 + DOSBox-X).

All tests in cleanroom/tests/test_libopenlnk.c combined require more static data
than 640 KiB conventional DOS memory. This runner splits each test_* function into
its own standalone large-model DOS EXE (pruning unreachable static functions so
every EXE fits well within conventional RAM), executes all EXEs in a single
headless DOSBox-X session via RUN.BAT, and verifies each reports failures=0.
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent

CORE_SOURCES: tuple[str, ...] = (
    "openlnk.c",
    "crc16.c",
    "protocol.c",
    "storage_mem.c",
    "server.c",
    "client.c",
    "fxb.c",
)

STATIC_FUNC_RE = re.compile(
    r"^static\s+(?:const\s+)?[a-zA-Z_][a-zA-Z0-9_\s\*]*?\b([a-zA-Z_][a-zA-Z0-9_]*)\s*\([^;=]*?\)\s*\{",
    re.M | re.S,
)

MAIN_RE = re.compile(r"^int\s+main\s*\(\s*void\s*\)\s*\{.*\Z", re.M | re.S)

C_COMMENT_OR_LITERAL_RE = re.compile(
    r"//[^\n]*|/\*.*?\*/|\"(?:\\.|[^\"\\])*\"|'(?:\\.|[^'\\])*'",
    re.DOTALL,
)

STALE_ARTIFACT_RE = re.compile(r"^(?:T\d+\.(?:C|OBJ|EXE|TXT)|LIBOLNK\.LIB|RUN\.BAT)$", re.I)


def _strip_c_comments(source: str) -> str:
    """Blank out C comments while preserving newlines, literals, and exact character offsets."""

    def _repl(match: re.Match[str]) -> str:
        text = match.group(0)
        if text.startswith("//") or text.startswith("/*"):
            return re.sub(r"[^\n]", " ", text)
        return text

    return C_COMMENT_OR_LITERAL_RE.sub(_repl, source)


def extract_test_names(source: str) -> list[str]:
    """Return all test_*() function calls invoked in main(), in order."""
    clean = _strip_c_comments(source)
    main_m = MAIN_RE.search(clean)
    if not main_m:
        raise ValueError("Could not find 'int main(void)' in test_libopenlnk.c")
    names = re.findall(r"\b(test_[a-zA-Z0-9_]+)\s*\(\s*\)\s*;", main_m.group(0))
    if not names:
        raise ValueError("No test_*() calls found in main()")
    return names


def find_static_functions(source_before_main: str) -> list[tuple[str, int, int]]:
    """Locate top-level static C function definitions as (name, start, end) spans."""
    clean = _strip_c_comments(source_before_main)
    funcs: list[tuple[str, int, int]] = []
    n = len(clean)
    for m in STATIC_FUNC_RE.finditer(clean):
        name = m.group(1)
        start = m.start()
        i = m.end() - 1
        depth = 0
        while i < n:
            c = clean[i]
            if c in ('"', "'"):
                quote = c
                i += 1
                while i < n:
                    if clean[i] == "\\":
                        i += 2
                    elif clean[i] == quote:
                        i += 1
                        break
                    else:
                        i += 1
            elif c == "{":
                depth += 1
                i += 1
            elif c == "}":
                depth -= 1
                i += 1
                if depth == 0:
                    funcs.append((name, start, i))
                    break
            else:
                i += 1
        if depth != 0:
            raise ValueError(f"Unclosed function body for {name}")
    return funcs


def build_single_test_source(source: str, target_test: str) -> str:
    """Emit standalone C source containing only target_test and its reachable static helpers."""
    clean_full = _strip_c_comments(source)
    main_m = MAIN_RE.search(clean_full)
    if not main_m:
        raise ValueError("Could not find 'int main(void)' in test_libopenlnk.c")
    body_before_main = source[: main_m.start()]
    clean_body = clean_full[: main_m.start()]
    funcs = find_static_functions(body_before_main)
    func_map = {name: (s, e) for name, s, e in funcs}
    if target_test not in func_map:
        raise ValueError(f"Static test function not found: {target_test}")

    needed = {target_test}
    changed = True
    while changed:
        changed = False
        for fn in list(needed):
            s, e = func_map[fn]
            fn_text = clean_body[s:e]
            for cand in func_map:
                if cand not in needed and re.search(rf"\b{re.escape(cand)}\b", fn_text):
                    needed.add(cand)
                    changed = True

    parts: list[str] = []
    pos = 0
    for name, s, e in sorted(funcs, key=lambda item: item[1]):
        if name not in needed:
            parts.append(body_before_main[pos:s])
            pos = e
    parts.append(body_before_main[pos:])
    code = "".join(parts)

    # Route EXPECT_* diagnostics to stdout so DOS redirection (> Txx.TXT) captures them.
    code = code.replace("fprintf(stderr,", "fprintf(stdout,")
    code += (
        f"\nint main(void) {{\n"
        f"    {target_test}();\n"
        f'    printf("DOS_TEST {target_test} failures=%d\\n", g_failures);\n'
        f"    return g_failures ? 1 : 0;\n"
        f"}}\n"
    )
    return code


def parse_test_output(test_name: str, text: str) -> int:
    """Extract the failure count from a single DOS test output file."""
    m = re.search(rf"^DOS_TEST\s+{re.escape(test_name)}\s+failures=(\d+)\r?$", text, re.M)
    if not m:
        raise AssertionError(f"Missing DOS_TEST sentinel for {test_name} in output: {text!r}")
    return int(m.group(1))


def _clear_stale_artifacts(work_dir: Path, *, outputs_only: bool = False) -> None:
    for entry in work_dir.iterdir():
        if not entry.is_file():
            continue
        if outputs_only:
            if re.match(r"^T\d+\.TXT$", entry.name, re.I):
                entry.unlink()
        elif STALE_ARTIFACT_RE.match(entry.name):
            entry.unlink()


def _run_checked(cmd: list[str], cwd: Path | None = None) -> None:
    res = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, check=False)
    if res.returncode != 0:
        if res.stdout:
            print(res.stdout, file=sys.stderr)
        if res.stderr:
            print(res.stderr, file=sys.stderr)
        raise RuntimeError(f"Command failed (exit {res.returncode}): {' '.join(cmd)}")


def build_test_exes(
    repo_root: Path,
    work_dir: Path,
    test_names: list[str],
    watcom_docker: str | None = None,
) -> None:
    """Generate per-test C files and compile/link them with Open Watcom v2 (large model)."""
    repo_root = repo_root.resolve()
    work_dir = work_dir.resolve()
    _clear_stale_artifacts(work_dir)

    test_src = (repo_root / "cleanroom" / "tests" / "test_libopenlnk.c").read_text(encoding="utf-8")
    for idx, tname in enumerate(test_names, start=1):
        (work_dir / f"t{idx:02d}.c").write_text(
            build_single_test_source(test_src, tname),
            encoding="utf-8",
        )

    bat_lines = ["@echo off"]
    for idx in range(1, len(test_names) + 1):
        bat_lines.append(f"T{idx:02d}.EXE > T{idx:02d}.TXT")
    (work_dir / "RUN.BAT").write_text("\r\n".join(bat_lines) + "\r\n", encoding="ascii")

    if watcom_docker:
        if not shutil.which("docker"):
            raise RuntimeError("Docker executable 'docker' not found in PATH")
        core_cmds = "\n".join(
            f'wcc -q $CFLAGS -fo="{Path(c).stem}.obj" "/workspace/cleanroom/src/{c}"'
            for c in CORE_SOURCES
        )
        wlib_objs = " ".join(f"+{Path(c).stem}.obj" for c in CORE_SOURCES)
        test_cmds = "\n".join(
            f'wcc -q $CFLAGS -fo="t{idx:02d}.obj" "t{idx:02d}.c"\n'
            f'wlink system dos option quiet option eliminate option stack=8192 '
            f'name T{idx:02d}.EXE file t{idx:02d}.obj library libolnk.lib'
            for idx in range(1, len(test_names) + 1)
        )
        build_script = (
            'cd /work\n'
            'CFLAGS="-ml -zm -zt=512 -0 -za99 -wx -os -bt=dos -i=/workspace/cleanroom/include"\n'
            f"{core_cmds}\n"
            f"wlib -q -n -b libolnk.lib {wlib_objs}\n"
            f"{test_cmds}\n"
        )
        cmd = ["docker", "run", "--rm", "--platform", "linux/amd64"]
        if hasattr(os, "getuid") and hasattr(os, "getgid"):
            cmd.extend(["-u", f"{os.getuid()}:{os.getgid()}"])
        cmd.extend([
            "-v",
            f"{repo_root}:/workspace:ro",
            "-v",
            f"{work_dir}:/work",
            watcom_docker,
            "sh",
            "-ec",
            build_script,
        ])
        _run_checked(cmd)
        return

    missing = [tool for tool in ("wcc", "wlib", "wlink") if not shutil.which(tool)]
    if missing:
        raise RuntimeError(
            f"Open Watcom tool(s) not found in PATH: {', '.join(missing)} (or pass --watcom-docker)"
        )

    src_dir = repo_root / "cleanroom" / "src"
    inc_dir = repo_root / "cleanroom" / "include"
    cflags = [
        "-q",
        "-ml",
        "-zm",
        "-zt=512",
        "-0",
        "-za99",
        "-wx",
        "-os",
        "-bt=dos",
        f"-i={inc_dir}",
    ]

    wlib_args: list[str] = []
    for src_name in CORE_SOURCES:
        obj_name = f"{Path(src_name).stem}.obj"
        _run_checked(["wcc", *cflags, f"-fo={obj_name}", str(src_dir / src_name)], cwd=work_dir)
        wlib_args.append(f"+{obj_name}")

    _run_checked(["wlib", "-q", "-n", "-b", "libolnk.lib", *wlib_args], cwd=work_dir)

    for idx in range(1, len(test_names) + 1):
        _run_checked(
            ["wcc", *cflags, f"-fo=t{idx:02d}.obj", f"t{idx:02d}.c"],
            cwd=work_dir,
        )
        _run_checked(
            [
                "wlink",
                "system",
                "dos",
                "option",
                "quiet",
                "option",
                "eliminate",
                "option",
                "stack=8192",
                "name",
                f"T{idx:02d}.EXE",
                "file",
                f"t{idx:02d}.obj",
                "library",
                "libolnk.lib",
            ],
            cwd=work_dir,
        )


def run_in_dosbox(
    work_dir: Path,
    test_names: list[str],
    dosbox: str = "dosbox-x",
    timeout: int = 120,
) -> int:
    """Execute RUN.BAT inside headless DOSBox-X and verify all test outputs."""
    work_dir = work_dir.resolve()
    if '"' in str(work_dir):
        raise ValueError(f"work_dir cannot contain double quotes for DOSBox-X mount: {work_dir}")
    _clear_stale_artifacts(work_dir, outputs_only=True)

    env = os.environ.copy()
    env.pop("DISPLAY", None)
    env.pop("WAYLAND_DISPLAY", None)
    env["SDL_VIDEODRIVER"] = "dummy"
    env["SDL_AUDIODRIVER"] = "dummy"

    cmd = [
        dosbox,
        "-defaultconf",
        "-nogui",
        "-silent",
        "-fastlaunch",
        "-exit",
        "-set",
        "cpu cycles=max",
        "-set",
        "sdl output=surface",
        "-c",
        f'mount c "{work_dir}"',
        "-c",
        "c:",
        "-c",
        "RUN.BAT",
    ]
    try:
        res = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=timeout, check=False)
    except FileNotFoundError:
        print(f"DOSBox-X executable not found: {dosbox}", file=sys.stderr)
        return 1
    except subprocess.TimeoutExpired:
        completed = sorted(
            p.name.upper() for p in work_dir.iterdir() if p.is_file() and re.match(r"^T\d+\.TXT$", p.name, re.I)
        )
        print(
            f"DOSBox-X timed out after {timeout}s. Completed outputs: {', '.join(completed) or 'none'}",
            file=sys.stderr,
        )
        return 1

    if res.returncode != 0:
        print(f"DOSBox-X exited with {res.returncode}", file=sys.stderr)
        if res.stdout:
            print(res.stdout, file=sys.stderr)
        if res.stderr:
            print(res.stderr, file=sys.stderr)
        return 1

    # On case-sensitive Linux filesystems, DOSBox-X may create t01.txt or T01.TXT.
    files_upper = {p.name.upper(): p for p in work_dir.iterdir() if p.is_file()}
    failed = 0
    for idx, tname in enumerate(test_names, start=1):
        out_name = f"T{idx:02d}.TXT"
        out_path = files_upper.get(out_name)
        if out_path is None:
            print(f"FAIL [{idx:02d}/{len(test_names)}] {tname}: missing {out_name}", file=sys.stderr)
            failed += 1
            continue
        text = out_path.read_text(encoding="ascii", errors="replace")
        try:
            count = parse_test_output(tname, text)
        except AssertionError as exc:
            print(f"FAIL [{idx:02d}/{len(test_names)}] {tname}: {exc}", file=sys.stderr)
            failed += 1
            continue
        if count == 0:
            print(f"PASS [{idx:02d}/{len(test_names)}] {tname}")
        else:
            print(f"FAIL [{idx:02d}/{len(test_names)}] {tname}: {count} failure(s)", file=sys.stderr)
            print(text, file=sys.stderr)
            failed += 1

    passed = len(test_names) - failed
    if failed:
        print(f"{failed}/{len(test_names)} libopenlnk DOS unit tests FAILED.", file=sys.stderr)
        return 1
    print(f"{passed}/{len(test_names)} libopenlnk DOS unit tests PASSED.")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Build and run libopenlnk unit tests under Open Watcom v2 + DOSBox-X"
    )
    parser.add_argument("--repo-root", type=Path, default=REPO_ROOT, help="Repository root directory")
    parser.add_argument("--dosbox", default="dosbox-x", help="DOSBox-X executable name or path")
    parser.add_argument(
        "--watcom-docker",
        default=None,
        help="Optional Docker image containing Open Watcom v2 (e.g. openlnk-watcom)",
    )
    parser.add_argument("--timeout", type=int, default=120, help="DOSBox-X timeout in seconds")
    parser.add_argument(
        "--keep-build-dir",
        type=Path,
        default=None,
        help="Optional directory to write generated sources, EXEs, and outputs instead of a temp dir",
    )
    args = parser.parse_args(argv)

    repo_root = args.repo_root.resolve()
    test_src = (repo_root / "cleanroom" / "tests" / "test_libopenlnk.c").read_text(encoding="utf-8")
    test_names = extract_test_names(test_src)

    if args.keep_build_dir is not None:
        keep_dir = args.keep_build_dir.resolve()
        keep_dir.mkdir(parents=True, exist_ok=True)
        build_test_exes(repo_root, keep_dir, test_names, args.watcom_docker)
        return run_in_dosbox(keep_dir, test_names, args.dosbox, args.timeout)

    with tempfile.TemporaryDirectory(prefix="openlnk-dos-tests-") as tmp:
        work_dir = Path(tmp).resolve()
        build_test_exes(repo_root, work_dir, test_names, args.watcom_docker)
        return run_in_dosbox(work_dir, test_names, args.dosbox, args.timeout)


if __name__ == "__main__":
    sys.exit(main())
