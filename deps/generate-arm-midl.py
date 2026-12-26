#!/usr/bin/env python3
"""Generate and verify the Windows ARM32 MIDL files listed in arm-midl.tsv."""

import argparse
from collections import defaultdict
from contextlib import chdir
import csv
import hashlib
import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from urllib.request import urlretrieve


CHROMIUM_URL = (
    "https://raw.githubusercontent.com/chromium/chromium/"
    "a432ac4385eeea1fffb88bb8785f778918a1a322"
)
MIDL_WRAPPER = "build/toolchain/win/midl.py"
UPDATER_GENERATOR = "chrome/updater/app/server/win/generate_user_system_idl.py"
SDK_VERSION = "10.0.26100.0"


def retrieve(root, relative_path):
    path = root / relative_path
    path.parent.mkdir(parents=True, exist_ok=True)
    urlretrieve(f"{CHROMIUM_URL}/{relative_path}", path)
    return path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk", required=True, type=Path)
    parser.add_argument("--clang", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    if sys.platform != "win32":
        parser.error("the Microsoft Windows SDK MIDL compiler requires Windows")

    env = os.environ.copy()
    sdk_bin = args.sdk / "bin" / SDK_VERSION / "x64"
    sdk_include = args.sdk / "Include" / SDK_VERSION
    if not (sdk_bin / "midl.exe").is_file():
        parser.error(f"MIDL {SDK_VERSION} was not found under {sdk_bin}")
    env["PATH"] = os.pathsep.join([str(sdk_bin), env["PATH"]])
    env["INCLUDE"] = os.pathsep.join(
        str(sdk_include / name) for name in ("shared", "um", "ucrt", "winrt")
    )

    groups = defaultdict(list)
    with Path(__file__).with_name("arm-midl.tsv").open(newline="") as stream:
        for row in csv.DictReader(stream, delimiter="\t"):
            source, *_ = row["source"].split(" -> ")
            groups[source].append((Path(row["path"]), row["sha256"]))

    with tempfile.TemporaryDirectory() as temp:
        root = Path(temp).resolve()
        spec = importlib.util.spec_from_file_location("chromium_midl", retrieve(root, MIDL_WRAPPER))
        midl = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(midl)
        generator = retrieve(root, UPDATER_GENERATOR)
        work = root / "out" / "rt81"
        work.mkdir(parents=True)
        generated = {}
        for source, outputs in groups.items():
            input_path = retrieve(root, source)
            stem = input_path.stem
            if source.endswith(".template"):
                idl = work / "gen" / Path(source).with_suffix(".idl")
                idl.parent.mkdir(parents=True, exist_ok=True)
                template = idl.with_suffix(".template")
                subprocess.run(
                    [sys.executable, generator, "--idl_template_file", input_path,
                     "--idl_output_file", template],
                    check=True,
                )
                midl.generate_idl_from_template(template, None, idl)
                idl_arg = idl.relative_to(work).as_posix()
            else:
                idl_arg = f"../../{source}"

            options = ["midl", "/nologo", "/char", "signed", "/env", "arm32", "/Oicf"]
            if any(path.suffix == ".tlb" for path, _ in outputs):
                options.extend(["/tlb", f"{stem}.tlb"])
            options.extend([
                "/h", f"{stem}.h", "/dlldata", f"{stem}.dlldata.c",
                "/iid", f"{stem}_i.c", "/proxy", f"{stem}_p.c",
                "/cpp_cmd", str(args.clang.resolve()),
                "/cpp_opt", "-E -nologo -Wno-nonportable-include-path", idl_arg,
            ])
            with chdir(work):
                result, compiled = midl.run_midl(options, env)
            if result != 0:
                raise SystemExit(f"MIDL exited with code {result} for {source}")
            for path, expected in outputs:
                data = (Path(compiled) / path.name).read_bytes()
                actual = hashlib.sha256(data).hexdigest()
                if actual != expected:
                    raise SystemExit(f"{path} SHA-256 differs: {actual}")
                generated[path] = data
            shutil.rmtree(compiled)
            print(f"Verified {len(outputs)} files from {source}")
    for path, data in generated.items():
        destination = args.output / path
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_bytes(data)
    print(f"Verified and staged {len(generated)} ARM32 MIDL outputs.")


if __name__ == "__main__":
    main()
