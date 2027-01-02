#!/usr/bin/env python3
"""Verify `dyn init` scaffolds canonical, vetted, testable executable and library modules."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = Path(os.environ.get("DYN", ROOT / "build/dyn-release")).resolve()
ENV = {**os.environ, "DYN_SDK": str(ROOT)}


def run(*args, cwd=None, check=True):
    p = subprocess.run(args, cwd=cwd, env=ENV, capture_output=True, text=True)
    if check and p.returncode != 0:
        raise AssertionError(f"failed ({p.returncode}): {args}\nstdout:\n{p.stdout}\nstderr:\n{p.stderr}")
    return p


def main():
    help_out = run(str(DYN), "help", "init")
    assert "Usage: dyn init" in help_out.stdout, help_out.stdout

    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)

        # 1. Executable project in new nested directory
        app = tmp / "nested" / "app"
        out = run(str(DYN), "init", str(app))
        assert "initialized executable module" in out.stdout, out.stdout
        for name in ("dyn.dcf", "main.dyn", "main_test.dyn", ".gitignore", ".gitattributes"):
            assert (app / name).is_file(), f"missing {name}"
        assert "*.dyn merge=dyn" in (app / ".gitattributes").read_text()
        assert (app / "dyn.dcf").read_text().startswith("//@schema $dyn/manifest\n"), (app / "dyn.dcf").read_text()
        run(str(DYN), "fmt", "--check", str(app))
        run(str(DYN), "vet", str(app), "--no-cache")
        test_out = run(str(DYN), "test", str(app), "--no-cache")
        assert "PASS test_greet" in test_out.stdout, test_out.stdout
        test_json = run(str(DYN), "test", "--json", "--cached", str(app))
        payload = json.loads(test_json.stdout)
        assert payload["ok"] is True and payload["passed"] == 1 and payload["failed"] == 0, payload
        assert payload["tests"][0]["name"] == "test_greet" and payload["tests"][0]["status"] in ("pass", "cached"), payload
        test_json2 = run(str(DYN), "test", "--json", "--cached", str(app))
        payload2 = json.loads(test_json2.stdout)
        assert payload2["ok"] is True and payload2["cached"] == 1 and payload2["tests"][0]["status"] == "cached", payload2
        run_out = run(str(DYN), "run", str(app), "--no-cache")
        assert run_out.stdout.strip() == "hello, dyn", run_out.stdout

        # 2. Refuses to overwrite existing project files
        dup = run(str(DYN), "init", str(app), check=False)
        assert dup.returncode != 0 and "already exists" in dup.stderr, dup.stderr

        # 3. Library project in existing directory with existing .gitignore/.gitattributes preserved
        lib = tmp / "mylib"
        lib.mkdir()
        (lib / ".gitignore").write_text("# custom\n")
        (lib / ".gitattributes").write_text("# custom attrs\n")
        out_lib = run(str(DYN), "init", "--lib", cwd=str(lib))
        assert "initialized library module" in out_lib.stdout, out_lib.stdout
        assert (lib / ".gitignore").read_text() == "# custom\n"
        assert (lib / ".gitattributes").read_text() == "# custom attrs\n"
        for name in ("dyn.dcf", "lib.dyn", "lib_test.dyn"):
            assert (lib / name).is_file(), f"missing {name}"
        run(str(DYN), "fmt", "--check", str(lib))
        run(str(DYN), "vet", str(lib), "--no-cache")
        lib_test = run(str(DYN), "test", str(lib), "--no-cache")
        assert "PASS test_add" in lib_test.stdout, lib_test.stdout

        # 4. Rejects unknown option
        bad = run(str(DYN), "init", "--bogus", str(tmp / "x"), check=False)
        assert bad.returncode == 2, bad.returncode
        assert not (tmp / "x").exists()


if __name__ == "__main__":
    main()
