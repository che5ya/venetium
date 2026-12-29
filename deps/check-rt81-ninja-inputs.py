"""Report missing declared inputs that Ninja cannot generate."""

import os
from pathlib import Path
import re
import subprocess
import sys


FILE_NODE = re.compile(r'^"[^"]+" \[label="(.*)"\]$')


def ninja_lines(ninja, output_dir, *args):
    result = subprocess.run(
        [ninja, "-C", str(output_dir), "-t", *args],
        check=True,
        capture_output=True,
        encoding="utf-8",
    )
    return result.stdout.splitlines()


def path_key(path):
    return os.path.normcase(os.path.normpath(path))


def main(ninja, out):
    output_dir = Path(out)
    # Graph labels preserve paths with spaces, including direct phony inputs.
    inputs = {
        node[1]
        for line in ninja_lines(ninja, output_dir, "graph", "chrome")
        if (node := FILE_NODE.fullmatch(line))
    }
    if "chrome" not in inputs:
        sys.exit("Ninja did not report the chrome target graph")
    generated = {
        path_key(entry.rsplit(": ", 1)[0])
        for entry in ninja_lines(ninja, output_dir, "targets", "all")
    }
    external_inputs = (path for path in inputs if path_key(path) not in generated)
    missing = sorted(
        path for path in external_inputs if not (output_dir / path).exists()
    )
    if missing:
        print("Missing Ninja inputs with no generating rule:", file=sys.stderr)
        for path in missing:
            print(f"  {path}", file=sys.stderr)
        return 1
    print(f"Checked {len(inputs):,} nodes in the chrome build graph.")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main(*sys.argv[1:]))
    except subprocess.CalledProcessError as exc:
        text = exc.stderr.strip()
        sys.exit(text or f"Ninja exited with status {exc.returncode}")
