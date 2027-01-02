"""Save successful Ninja outputs and restore them after checking build inputs."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
from tempfile import TemporaryDirectory
import time
import zipfile


METADATA = ".rt81-output-checkpoint.json"
STATE_FILES = (".ninja_log", ".ninja_deps")
BINDGEN = "bindgen/bin/bindgen.exe"


def file_hash(path):
    with path.open("rb") as file:
        return hashlib.file_digest(file, "sha256").hexdigest()


def graph_hash(out):
    digest = hashlib.sha256()
    for path in sorted(out.rglob("*.ninja")):
        digest.update(path.relative_to(out).as_posix().encode() + b"\0")
        digest.update(bytes.fromhex(file_hash(path)))
    return digest.hexdigest()


def ninja_lines(ninja, out, *tool_args):
    command = [ninja, "-t", *tool_args]
    with subprocess.Popen(command, cwd=out, stdout=subprocess.PIPE, text=True,
                          encoding="utf-8") as process:
        for line in process.stdout:
            yield line.rstrip("\r\n")
        if process.wait():
            raise ValueError(f"Ninja tool failed: {' '.join(tool_args)}")


def declared_input_names(ninja, out):
    for line in ninja_lines(ninja, out, "inputs", "chrome"):
        if line:
            yield line.strip('"') if os.name == "nt" else shlex.split(line)[0]


def input_paths(ninja, out, root):
    names = set(declared_input_names(ninja, out))
    for line in ninja_lines(ninja, out, "deps"):
        if line.startswith("    "):
            names.add(line[4:])

    paths = set()
    for name in names:
        path = Path(os.path.abspath(out / name))
        if path.is_relative_to(root) and not path.is_relative_to(out) and path.is_file():
            paths.add(path)
    return sorted(paths)


def inside(directory, name):
    # Check archive-relative names before interpreting them as native paths.
    relative = Path(name)
    if relative.drive or relative.anchor or "\\" in name or ".." in relative.parts:
        raise ValueError(f"Invalid checkpoint path: {name}")
    return directory / relative


def successful_outputs(out):
    with (out / ".ninja_log").open(encoding="utf-8") as log:
        if log.readline().rstrip() not in ("# ninja log v5", "# ninja log v6"):
            raise ValueError("Unsupported Ninja build log format")
        results = {}
        for line in log:
            fields = line.rstrip("\r\n").split("\t")
            if len(fields) == 5:
                name = Path(fields[3]).as_posix()
                path = inside(out, name)
                if not name.endswith(".ninja") and path.is_file():
                    results[name] = line
    return results


def output_order(name):
    if name.endswith((".h", ".inc")):
        return 0, name
    if name.endswith(".obj"):
        return 1, name
    return 2, name


def save(ninja, root, out, archive, identity, max_bytes):
    input_state = {
        path.relative_to(root).as_posix(): [path.stat().st_mtime_ns, file_hash(path)]
        for path in input_paths(ninja, out, root)
    }
    outputs = {}
    previous = out / METADATA
    old_outputs = json.loads(previous.read_text(encoding="utf-8"))["outputs"] if previous.is_file() else {}
    archive.parent.mkdir(parents=True, exist_ok=True)
    completed = successful_outputs(out)
    # Reserve space for the Ninja logs, manifest and ZIP central directory.
    limit = max_bytes - min(max_bytes // 4, 128 << 20)
    # A resumed job may still have the downloaded checkpoint at this path.
    with TemporaryDirectory(prefix="ninja-save-", dir=archive.parent) as staging_dir:
        staged_archive = Path(staging_dir) / archive.name
        with staged_archive.open("xb") as stream, zipfile.ZipFile(
            stream, "w", zipfile.ZIP_DEFLATED, compresslevel=1
        ) as checkpoint:
            for name in sorted(completed, key=output_order):
                path = inside(out, name)
                stats = path.stat()
                if limit and stream.tell() + stats.st_size + (64 << 10) > limit:
                    continue
                record = completed[name]
                digest = file_hash(path)
                old = old_outputs.get(name)
                if old is not None and record == old[2] and digest != old[1]:
                    # A rebuild changed the output but never recorded success.
                    continue
                outputs[name] = [stats.st_mtime_ns, digest, record]
                checkpoint.write(path, f"out/{name}")
            if not outputs:
                raise ValueError("No completed Ninja outputs are available")
            for name in STATE_FILES:
                path = out / name
                if path.is_file():
                    checkpoint.write(path, "out/" + name)
            metadata = {
                "identity": identity,
                "graph": graph_hash(out),
                "ninja": file_hash(ninja),
                "inputs": input_state,
                "outputs": outputs,
            }
            checkpoint.writestr(METADATA, json.dumps(metadata))
        if max_bytes and staged_archive.stat().st_size > max_bytes:
            raise ValueError("The Ninja output checkpoint exceeds its cache budget")
        staged_archive.replace(archive)
    print(f"Saved {len(outputs):,} of {len(completed):,} completed outputs "
          f"and {len(input_state):,} input timestamps")


def outputs_for_changed_input(ninja, out, name, path):
    is_source = path.suffix in (".c", ".cc", ".cpp")
    if not is_source and name != BINDGEN:
        raise ValueError(f"Unsupported changed build input: {name}")
    aliases = {alias for alias in declared_input_names(ninja, out)
               if Path(os.path.abspath(out / alias)) == path}
    outputs = set()
    for alias in sorted(aliases):
        lines = list(ninja_lines(ninja, out, "query", alias))
        if "  outputs:" in lines:
            outputs.update(Path(line.strip()).as_posix()
                           for line in lines[lines.index("  outputs:") + 1:] if line.startswith("    "))
    if not outputs or (is_source and any(not output.endswith(".obj") for output in outputs)):
        raise ValueError(f"The changed input has unexpected Ninja outputs: {name}")
    return {os.path.normcase(output) for output in outputs}


def restore(ninja, root, out, archive, identity, rebuild_inputs):
    with zipfile.ZipFile(archive) as checkpoint:
        metadata = json.loads(checkpoint.read(METADATA))
        if metadata["identity"] != identity:
            raise ValueError("The checkpoint revision or Windows runner image changed")
        if metadata["ninja"] != file_hash(ninja) or metadata["graph"] != graph_hash(out):
            raise ValueError("The Ninja executable or build graph changed")
        if not rebuild_inputs.issubset(metadata["inputs"]):
            raise ValueError("The checkpoint does not record all requested rebuild inputs")

        inputs = []
        invalidated = set()
        changed = []
        for name, (mtime, digest) in metadata["inputs"].items():
            path = inside(root, name)
            stats = path.stat()
            if file_hash(path) != digest:
                if name not in rebuild_inputs:
                    raise ValueError(f"Build input changed: {name}")
                invalidated.update(outputs_for_changed_input(ninja, out, name, path))
                changed.append((name, path, stats.st_atime_ns))
                continue
            inputs.append((path, stats.st_atime_ns, mtime))

        if invalidated:
            fresh_mtime = time.time_ns()
            if fresh_mtime <= max(record[0] for record in metadata["outputs"].values()):
                raise ValueError("The runner clock cannot invalidate outputs from the checkpoint")
            metadata["outputs"] = {name: record for name, record in metadata["outputs"].items()
                                   if os.path.normcase(name) not in invalidated}
            for name, path, atime in changed:
                inputs.append((path, atime, fresh_mtime))
                print(f"Rebuilding outputs affected by {name}")

        with TemporaryDirectory(prefix="ninja-restore-", dir=out.parent) as staging_dir:
            staging = Path(staging_dir)
            for name, (mtime, digest, _) in metadata["outputs"].items():
                path = inside(staging, name)
                path.parent.mkdir(parents=True, exist_ok=True)
                with checkpoint.open("out/" + name) as source, path.open("wb") as target:
                    shutil.copyfileobj(source, target, 1 << 20)
                if file_hash(path) != digest:
                    raise ValueError(f"Output checksum mismatch: {name}")
                os.utime(path, ns=(mtime, mtime))
            for name in STATE_FILES:
                if "out/" + name in checkpoint.namelist():
                    checkpoint.extract("out/" + name, staging)

            for name in metadata["outputs"]:
                path = inside(out, name)
                path.parent.mkdir(parents=True, exist_ok=True)
                inside(staging, name).replace(path)
            for name in STATE_FILES:
                state = staging / "out" / name
                if state.exists():
                    state.replace(out / name)
            for path, atime, mtime in inputs:
                os.utime(path, ns=(atime, mtime))
            (out / METADATA).write_text(json.dumps(metadata), encoding="utf-8")
    print(f"Restored {len(metadata['outputs']):,} completed outputs")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("operation", choices=["save", "restore"])
    parser.add_argument("ninja", type=Path)
    parser.add_argument("root", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("archive", type=Path)
    parser.add_argument("identity")
    parser.add_argument("--max-bytes", type=int, default=0)
    parser.add_argument("--rebuild-input", action="append", default=[])
    options = parser.parse_args()
    paths = (options.ninja.absolute(), options.root.absolute(),
             options.out.absolute(), options.archive.absolute())
    if options.operation == "save":
        save(*paths, options.identity, options.max_bytes)
    else:
        restore(*paths, options.identity, set(options.rebuild_input))


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, KeyError, zipfile.BadZipFile) as error:
        raise SystemExit(str(error)) from error
