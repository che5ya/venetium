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
import zipfile


METADATA = ".rt81-output-checkpoint.json"
STATE_FILES = (".ninja_log", ".ninja_deps")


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


def input_paths(ninja, out, root):
    names = set()
    for line in ninja_lines(ninja, out, "inputs", "chrome"):
        if line:
            names.add(line.strip('"') if os.name == "nt" else shlex.split(line)[0])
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
    with archive.open("xb") as stream, zipfile.ZipFile(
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
    if max_bytes and archive.stat().st_size > max_bytes:
        raise ValueError("The Ninja output checkpoint exceeds its cache budget")
    print(f"Saved {len(outputs):,} of {len(completed):,} completed outputs "
          f"and {len(input_state):,} input timestamps")


def compiled_outputs_for_source(ninja, out, source):
    if source.suffix not in (".c", ".cc", ".cpp"):
        raise ValueError("Only a single compiled source can be rebuilt from a prior checkpoint")
    target = Path(os.path.relpath(source, out)).as_posix()
    lines = list(ninja_lines(ninja, out, "query", target))
    if "  outputs:" not in lines:
        raise ValueError(f"Ninja did not report outputs for {target}")
    outputs = [Path(line.strip()).as_posix()
               for line in lines[lines.index("  outputs:") + 1:] if line.startswith("    ")]
    if not outputs or any(not name.endswith(".obj") for name in outputs):
        raise ValueError(f"The changed source has unexpected Ninja outputs: {target}")
    return {os.path.normcase(name) for name in outputs}


def restore(ninja, root, out, archive, identity, rebuild_source):
    with zipfile.ZipFile(archive) as checkpoint:
        metadata = json.loads(checkpoint.read(METADATA))
        if (metadata["identity"] != identity or metadata["graph"] != graph_hash(out)
                or metadata["ninja"] != file_hash(ninja)):
            raise ValueError("The checkout, Ninja or build graph changed")
        if rebuild_source and rebuild_source not in metadata["inputs"]:
            raise ValueError(f"The checkpoint has no input record for {rebuild_source}")

        inputs = []
        invalidated = set()
        for name, (mtime, digest) in metadata["inputs"].items():
            path = inside(root, name)
            stats = path.stat()
            if file_hash(path) != digest:
                if name != rebuild_source:
                    raise ValueError(f"Build input changed: {name}")
                invalidated = compiled_outputs_for_source(ninja, out, path)
                continue
            inputs.append((path, stats.st_atime_ns, mtime))

        if invalidated:
            metadata["outputs"] = {name: record for name, record in metadata["outputs"].items()
                                   if os.path.normcase(name) not in invalidated}
            print(f"Rebuilding {rebuild_source} and its dependents")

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
    parser.add_argument("--rebuild-source", default="")
    options = parser.parse_args()
    paths = (options.ninja.absolute(), options.root.absolute(),
             options.out.absolute(), options.archive.absolute())
    if options.operation == "save":
        save(*paths, options.identity, options.max_bytes)
    else:
        restore(*paths, options.identity, options.rebuild_source)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, KeyError, zipfile.BadZipFile) as error:
        raise SystemExit(str(error)) from error
