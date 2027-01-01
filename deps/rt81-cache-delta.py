"""Share completed sccache object entries between Windows build jobs."""

import argparse
from pathlib import Path
import re
import shutil


CACHE_KEY = re.compile(r"[0-9a-f]{64}")


def entries(cache):
    # sccache's local object cache stores a key under its first two digits.
    # Preprocessor metadata has its own directory and is not exchanged.
    for path in cache.glob("[0-9a-f]/[0-9a-f]/*"):
        name = path.name
        if (CACHE_KEY.fullmatch(name) and path.relative_to(cache).parts[:2] == tuple(name[:2])
                and path.is_file() and not path.is_symlink()):
            yield path


def record(cache, inventory):
    keys = sorted(path.name for path in entries(cache))
    if not keys:
        raise ValueError("The supplied checkpoint has no compiler object entries")
    inventory.write_text("\n".join(keys) + "\n", encoding="ascii")
    print(f"Recorded {len(keys):,} seed entries")


def copy_entry(path, destination):
    target = destination / path.name[0] / path.name[1] / path.name
    if target.exists():
        return False
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(path, target)
    return True


def export(snapshot, inventory, destination):
    existing = set(inventory.read_text(encoding="ascii").splitlines())
    destination.mkdir(exist_ok=True)
    added = sum(copy_entry(path, destination) for path in entries(snapshot)
                if path.name not in existing)
    print(f"Exported {added:,} new compiler objects")


def merge(bundles, cache):
    added = 0
    for bundle in sorted(bundles.iterdir()):
        if bundle.is_dir():
            added += sum(copy_entry(path, cache) for path in entries(bundle))
    if not added:
        raise ValueError("The cache shards contained no new compiler objects")
    print(f"Merged {added:,} compiler objects into the local cache")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    subparsers = parser.add_subparsers(dest="operation", required=True)
    record_parser = subparsers.add_parser("record")
    record_parser.add_argument("cache", type=Path)
    record_parser.add_argument("inventory", type=Path)
    export_parser = subparsers.add_parser("export")
    export_parser.add_argument("snapshot", type=Path)
    export_parser.add_argument("inventory", type=Path)
    export_parser.add_argument("destination", type=Path)
    merge_parser = subparsers.add_parser("merge")
    merge_parser.add_argument("bundles", type=Path)
    merge_parser.add_argument("cache", type=Path)
    options = parser.parse_args()
    if options.operation == "record":
        record(options.cache, options.inventory)
    elif options.operation == "export":
        export(options.snapshot, options.inventory, options.destination)
    else:
        merge(options.bundles, options.cache)


if __name__ == "__main__":
    try:
        main()
    except ValueError as exc:
        raise SystemExit(str(exc)) from exc
