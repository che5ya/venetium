"""Reserve runner time for a checkpoint after stopping Ninja."""

import os
import re
import subprocess
import sys
import threading


FAILED_EDGE = re.compile(r"^(?:\x1b\[[0-9;]*m)*FAILED:")
CHECKPOINT_EXIT = 124


def run_build(seconds, command):
    failed = threading.Event()
    stopping = threading.Event()
    with subprocess.Popen(
        command,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        encoding="utf-8",
        errors="replace",
    ) as process:
        def relay_output():
            for line in process.stdout:
                if FAILED_EDGE.match(line) and not stopping.is_set():
                    failed.set()
                print(line, end="", flush=True)

        output = threading.Thread(target=relay_output)
        output.start()
        try:
            status = process.wait(timeout=seconds)
        except subprocess.TimeoutExpired:
            stopping.set()
            print("Build deadline reached. Stopping the build tree.", flush=True)
            if os.name == "nt":
                subprocess.run(
                    ["taskkill", "/PID", str(process.pid), "/T", "/F"],
                    check=False,
                )
            else:
                process.kill()
            process.wait(timeout=30)
            output.join()
            if failed.is_set():
                print("A Ninja action failed before the deadline.", file=sys.stderr)
                return 1
            return CHECKPOINT_EXIT

        output.join()
        return 1 if status == CHECKPOINT_EXIT else status


if __name__ == "__main__":
    sys.exit(run_build(float(sys.argv[1]), sys.argv[2:]))
