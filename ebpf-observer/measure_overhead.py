#!/usr/bin/env python3
"""Time two busy programs with and without the observer attached.

Usage: bazel build //observer && sudo ./measure_overhead.py
"""
import os
import signal
import statistics
import subprocess
import sys
import time
from pathlib import Path

OBSERVER = Path(__file__).resolve().parent / "bazel-bin/observer/observer"
RUNS = 5
PINGPONG = """
import os
r1, w1 = os.pipe(); r2, w2 = os.pipe()
if os.fork():
    for _ in range(100000):
        os.write(w1, b"x"); os.read(r2, 1)
    os.wait()
else:
    for _ in range(100000):
        os.read(r1, 1); os.write(w2, b"x")
    os._exit(0)
"""
WORKLOADS = {
    "syscall-heavy (dd, 4 million calls)": ["dd", "if=/dev/zero", "of=/dev/null", "bs=1", "count=2000000"],
    "switch-heavy (pipe ping-pong)": [sys.executable, "-c", PINGPONG],
}


def timed(command, observed):
    """Seconds the command takes; it starts paused so the observer can attach first."""
    child = subprocess.Popen(["bash", "-c", 'kill -STOP $$; exec "$@"', "bash", *command],
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    observer = None
    try:
        os.waitpid(child.pid, os.WUNTRACED)
        if observed:
            observer = subprocess.Popen([OBSERVER, str(child.pid)], stdout=subprocess.DEVNULL,
                                        stderr=subprocess.PIPE, text=True)
            line = observer.stderr.readline()
            if "Watching" not in line:
                raise SystemExit(f"observer did not attach: {line}{observer.stderr.read()}")
        start = time.monotonic()
        child.send_signal(signal.SIGCONT)
        if child.wait() != 0:
            raise SystemExit(f"workload failed: {command[0]}")
        return time.monotonic() - start
    finally:
        child.kill()
        if observer:
            observer.terminate()
            observer.wait()


def main():
    if os.geteuid() != 0:
        raise SystemExit("run with sudo")
    print("| Workload | Alone (s) | Observed (s) | Slowdown |\n| --- | --- | --- | --- |")
    for name, command in WORKLOADS.items():
        # alternate, so that drift in the machine's speed affects both alike
        pairs = [(timed(command, False), timed(command, True)) for _ in range(RUNS)]
        alone, observed = (statistics.median(column) for column in zip(*pairs))
        print(f"| {name} | {alone:.3f} | {observed:.3f} | {100 * (observed / alone - 1):+.1f}% |")


if __name__ == "__main__":
    main()
