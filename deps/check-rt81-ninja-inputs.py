"""Report missing declared inputs that Ninja cannot generate."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import sys


FILE_NODE = re.compile(r'^"[^"]+" \[label="(.*)"\]$')
OBJECT_NODE = re.compile(r"(?:[a-zA-Z0-9_-]+/)?obj/[^\r\n]+\.obj")
COMPILED_OBJECT = re.compile(r"\[\d+/\d+ @ [\d.]+s\] (?:CC|CXX) (.+\.obj)$")
ANSI_ESCAPE = re.compile(r"\x1b\[[0-?]*[ -/]*[@-~]")
PLANNED_CUTOFF = "Build deadline reached. Stopping the build tree."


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


def chrome_inputs(ninja, output_dir):
    # Graph labels preserve paths with spaces, including direct phony inputs.
    inputs = {
        node[1]
        for line in ninja_lines(ninja, output_dir, "graph", "chrome")
        if (node := FILE_NODE.fullmatch(line))
    }
    if "chrome" not in inputs:
        sys.exit("Ninja did not report the chrome target graph")
    return inputs


def check_inputs(ninja, output_dir):
    inputs = chrome_inputs(ninja, output_dir)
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


def completed_objects(log_text):
    completed = set()
    for line in log_text.splitlines():
        if PLANNED_CUTOFF in line:
            return completed
        if match := COMPILED_OBJECT.search(ANSI_ESCAPE.sub("", line)):
            completed.add(path_key(match[1]))
    raise ValueError("The seed job log does not contain a planned cutoff")


def ninja_escape(path):
    return path.replace("$", "$$").replace(" ", "$ ").replace(":", "$:")


def write_cache_shard(ninja, output_dir, seed_log, index, count):
    objects = sorted(path for path in chrome_inputs(ninja, output_dir)
                     if OBJECT_NODE.fullmatch(path))
    completed = completed_objects(seed_log.read_text(encoding="utf-8"))
    pending = [path for path in objects if path_key(path) not in completed]
    if len(pending) == len(objects):
        raise ValueError("The seed job did not compile any matching browser objects")
    targets = pending[index::count]
    if not targets:
        raise ValueError("No remaining Chromium objects in this shard")

    # The existing Ninja rules, build directory and compiler arguments are
    # unchanged. This adds only a target that avoids a long command line.
    manifest = output_dir / "rt81-cache-shard.ninja"
    dependencies = " ".join(ninja_escape(path) for path in targets)
    manifest.write_text(f"include build.ninja\nbuild rt81_cache_shard: phony {dependencies}\n",
                        encoding="utf-8")
    print(f"Shard {index + 1}/{count} selected {len(targets):,} of {len(pending):,} remaining objects")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ninja")
    parser.add_argument("output_dir", type=Path)
    parser.add_argument("--seed-log", type=Path)
    parser.add_argument("--shard-index", type=int, default=0)
    parser.add_argument("--shard-count", type=int, default=1)
    options = parser.parse_args()
    if options.seed_log is None:
        return check_inputs(options.ninja, options.output_dir)
    if not 0 <= options.shard_index < options.shard_count:
        parser.error("shard index must be less than the shard count")
    write_cache_shard(options.ninja, options.output_dir, options.seed_log,
                      options.shard_index, options.shard_count)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.CalledProcessError as exc:
        text = exc.stderr.strip()
        sys.exit(text or f"Ninja exited with status {exc.returncode}")
    except ValueError as exc:
        sys.exit(str(exc))
