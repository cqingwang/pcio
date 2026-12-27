#!/usr/bin/env python3
"""Read-only host prerequisites check for the pcio target (sparknet ring4)."""
from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path


def _read(path: str) -> str:
    try:
        return Path(path).read_text(encoding="utf-8", errors="replace").strip()
    except OSError:
        return ""


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--node", default="")
    args = parser.parse_args(argv)
    node = args.node or os.uname().nodename
    problems: list[str] = []
    if "kho=off" not in _read("/proc/cmdline").split():
        problems.append("kernel command line lacks kho=off")
    try:
        import resource

        if resource.getrlimit(resource.RLIMIT_MEMLOCK)[0] != resource.RLIM_INFINITY:
            problems.append("ulimit -l is not unlimited")
    except (ImportError, ValueError, OSError):
        pass
    for tool in ("gcc", "cc"):
        if shutil.which(tool):
            break
    else:
        problems.append("no C compiler")
    if not Path("/usr/include/infiniband/verbs.h").exists():
        problems.append("missing libibverbs headers")
    for netdev in ("enp1s0f0np0", "enp1s0f1np1", "enP2p1s0f0np0", "enP2p1s0f1np1"):
        mtu = _read(f"/sys/class/net/{netdev}/mtu")
        if not mtu:
            problems.append(f"{netdev} is missing")
        elif mtu != "9000":
            problems.append(f"{netdev} MTU {mtu} != 9000")
    cuda_root = Path("/usr/local/cuda")
    if not (cuda_root / "bin/nvcc").is_file():
        problems.append("/usr/local/cuda/bin/nvcc is missing")
    if not (cuda_root / "targets/sbsa-linux/lib/libcublasLt.so.13").exists():
        problems.append("/usr/local/cuda libcublasLt.so.13 is missing")
    if problems:
        print("\n".join(problems), file=sys.stderr)
        return 1
    print(f"hostcheck node={node} ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
