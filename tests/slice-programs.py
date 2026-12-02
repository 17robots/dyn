#!/usr/bin/env python3
"""Build and run the end-to-end Dyn feature suites (Slices 1, 2a-2c, 3, 5a)."""

import os
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get("DYN", str(ROOT / "build/dyn-release"))).resolve())
ENV = {**os.environ, "DYN_SDK": str(ROOT)}

TEST_MODULES = [
    "slice1-stdlib",
    "slice2a-align-union",
    "slice2b-bitfields",
    "slice2c-wide-types",
    "slice3-tls-fiber-event",
]

BIN_MODULES = [
    ("slice5a-net-db", "SLICE5A_OK"),
]


def main():
    for name in TEST_MODULES:
        mod = ROOT / "tests" / name
        for mode, flags in [("debug", []), ("release", ["--release"])]:
            r = subprocess.run(
                [DYN, "test", *flags, "--no-cache", str(mod)],
                env=ENV, capture_output=True, text=True, timeout=120,
            )
            assert r.returncode == 0, f"{name} ({mode}) dyn test failed:\n{r.stdout}\n{r.stderr}"

    with tempfile.TemporaryDirectory(prefix="dyn-slice-programs-") as td:
        out_dir = Path(td)
        for name, marker in BIN_MODULES:
            mod = ROOT / "tests" / name
            for mode, flags in [("debug", []), ("release", ["--release"])]:
                exe = out_dir / f"{name}-{mode}"
                b = subprocess.run(
                    [DYN, "build", str(mod), *flags, "--no-cache", "--quiet", "--output", str(exe)],
                    env=ENV, capture_output=True, text=True, timeout=120,
                )
                assert b.returncode == 0, f"{name} ({mode}) build failed:\n{b.stdout}\n{b.stderr}"
                r = subprocess.run([str(exe)], env=ENV, capture_output=True, text=True, timeout=60)
                assert r.returncode == 0, f"{name} ({mode}) run failed ({r.returncode}):\n{r.stdout}\n{r.stderr}"
                assert marker in r.stdout, f"{name} ({mode}) missing {marker}:\n{r.stdout}"
    print("PASS slice-programs")


if __name__ == "__main__":
    main()
