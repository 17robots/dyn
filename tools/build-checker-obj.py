#!/usr/bin/env python3
"""Compile a stdlib *_checker.dyn into a relocatable .o with one exported symbol."""
import argparse
import os
from pathlib import Path
import subprocess
import sys


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--compiler", required=True)
    p.add_argument("--source", required=True)
    p.add_argument("--symbol", required=True)
    p.add_argument("--output", required=True)
    args = p.parse_args()

    out = Path(args.output)
    out.parent.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ)
    env["DYN_SKIP_CHECKERS"] = "1"
    env["DYN_CHECKER_SYMBOL"] = args.symbol
    env["DYN_SDK"] = str(Path(__file__).resolve().parents[1])
    env.pop("DYN_TARGET", None)
    cmd = [
        args.compiler, "build", "--shared", "--release",
        "--emit-object", "--no-link", "--no-cache", "--quiet",
        args.source, "--output", str(out),
    ]
    r = subprocess.run(cmd, env=env)
    if r.returncode != 0:
        sys.exit(r.returncode)


if __name__ == "__main__":
    main()
