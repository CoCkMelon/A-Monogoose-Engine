#!/usr/bin/env python3
"""Give the benchmark its own temporary cwd/pref tree; never use player saves."""
import os
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    raise SystemExit("usage: run_biscuit_persistence.py PATH_TO_BENCH")
with tempfile.TemporaryDirectory(prefix="ame-biscuit-bench-") as work:
    # Avoid user-provided developer level overrides. Use the build's OBJ path.
    env = os.environ.copy()
    env.pop("BF_LEVEL_OBJ", None)
    subprocess.run([os.path.abspath(sys.argv[1]), "--private-workspace"], cwd=work, env=env, check=True)
