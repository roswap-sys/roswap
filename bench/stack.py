#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Bring up a one-provider roswap stack on the local rxe device, run a command, tear it down."""

from __future__ import annotations

import argparse
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tests" / "e2e"))

from cluster import Cluster  # noqa: E402
from env import CHUNK_MB  # noqa: E402


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--capacity-mb", type=int, default=1024)
    parser.add_argument("--remote-mb", type=int, default=512)
    parser.add_argument("--log-dir", type=Path, default=Path("/tmp/roswap-bench"))
    parser.add_argument("cmd", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    cmd = args.cmd[1:] if args.cmd[:1] == ["--"] else args.cmd
    if not cmd:
        parser.error("a command to run is required after --")
    c = Cluster(args.log_dir)
    c.num_chunks = max(1, -(-args.remote_mb // CHUNK_MB))
    failed = True
    try:
        c.prepare()
        c.bring_up(capacity_mb=args.capacity_mb)
        rc = subprocess.run(cmd, check=False).returncode
        failed = rc != 0
        return rc
    finally:
        c.cleanup(failed)


if __name__ == "__main__":
    sys.exit(main())
