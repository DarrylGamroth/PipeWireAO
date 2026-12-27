#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check sparse or fully populated buffers on an isolated native core."""

from contextlib import ExitStack
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import tempfile
import time

DAEMON, LINK, CLIENT, *options = sys.argv[1:]
if options not in ([], ["--populated"]):
    raise SystemExit("usage: test-wide-buffer-remote.py DAEMON LINK CLIENT [--populated]")
GIB = 1 << 30


def stop(child):
    if child.poll() is None:
        child.terminate()
        try:
            child.wait(timeout=3)
        except subprocess.TimeoutExpired:
            child.kill()
            child.wait()


def start(stack, env, log, *args):
    child = subprocess.Popen(args, env=env, stdin=subprocess.PIPE,
                             stdout=stack.enter_context(log.open("wb")), stderr=subprocess.STDOUT)
    stack.callback(child.stdin.close)
    stack.callback(stop, child)
    return child


def wait(child, check, message, timeout=5):
    deadline = time.monotonic() + timeout
    while child.poll() is None and time.monotonic() < deadline:
        if check():
            return
        time.sleep(0.01)
    raise RuntimeError(f"{child.args} failed waiting for {message} (status {child.poll()})")


def transfer(root, env, mode, size, planes=1, hold=False):
    with ExitStack() as stack:
        source, sink = root / "source.log", root / "sink.log"
        args = mode, str(size), str(planes)
        writer = start(stack, env, source, CLIENT, "source", *args)
        reader = start(stack, env, sink, CLIENT, "hold" if hold else "sink", *args)
        for process, log in [(writer, source), (reader, sink)]:
            wait(process, lambda: "READY" in log.read_text(), "node")
        subprocess.run([LINK, "-w", "wide-source", "wide-sink"], env=env, check=True, timeout=5)
        for process, log in [(writer, source), (reader, sink)]:
            wait(process, lambda: "STREAMING" in log.read_text(), "link")
        for frame in range(1, 2 if hold else 5):
            writer.stdin.write(b"!")
            writer.stdin.flush()
            marker = "HELD" if hold else f"FRAME {frame}"
            wait(reader, lambda: marker in sink.read_text(), marker)
        print(mode, "disconnect" if hold else "verified", writer.pid, reader.pid,
              [s for s in sink.read_text().splitlines() if s.startswith("ADD ")], flush=True)
        if hold:
            reader.kill()
            reader.wait(timeout=3)
        else:
            stop(reader)
            if reader.returncode:
                raise RuntimeError(f"reader exit {reader.returncode}")
        stop(writer)
        if writer.returncode:
            raise RuntimeError(f"writer exit {writer.returncode}")


def wide_buffers_released(pid):
    """Check the Linux daemon after both clients have exited."""
    proc = Path("/proc") / str(pid)
    for fd in (proc / "fd").iterdir():
        try:
            if fd.stat().st_size >= 4 * GIB:
                return False
        except FileNotFoundError:
            continue
    for line in (proc / "maps").read_text().splitlines():
        start, end = line.split()[0].split("-")
        if "memfd:" in line and int(end, 16) - int(start, 16) >= 4 * GIB:
            return False
    return True


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def memory_available():
    for line in Path("/proc/meminfo").read_text().splitlines():
        if line.startswith("MemAvailable:"):
            return int(line.split()[1]) * 1024
    raise RuntimeError("MemAvailable missing")


def file_stats(pid):
    for fd in (Path("/proc") / str(pid) / "fd").iterdir():
        try:
            yield fd.stat()
        except FileNotFoundError:
            continue


def released(pid, identity):
    """Check the exact former pool, even if only a short subview survives."""
    if any((st.st_dev, st.st_ino) == identity for st in file_stats(pid)):
        return False
    for line in (Path("/proc") / str(pid) / "maps").read_text().splitlines():
        _, _, _, device, inode, *_ = line.split()
        major, minor = (int(field, 16) for field in device.split(":"))
        if (os.makedev(major, minor), int(inode)) == identity:
            return False
    return True


def command(process, value):
    process.stdin.write(value)
    process.stdin.flush()


def expect(process, log, marker, count=1):
    wait(process, lambda: log.read_text().splitlines().count(marker) >= count, marker, timeout=30)


def files(log):
    return [tuple(map(int, groups)) for groups in re.findall(
        r"^FILE (\d+) dev=(\d+) ino=(\d+) bytes=(\d+) offset=(\d+)$", log.read_text(), re.M)]


def result(log, frame):
    match = re.search(rf"^PASS {frame} slot=(\d+) offset=(\d+) ns=(\d+)$", log.read_text(), re.M)
    require(match, f"missing frame {frame} in {log}")
    return tuple(map(int, match.groups()))


def populated_case(root, env, core, name, capacity, *, payload=None, second=0, total=0,
                   pressure=False):
    """Serialize large cases. Never have two generations of the pool resident."""
    payload = payload or capacity
    mode = "client" if total else "fd"
    required = total or 2 * (capacity + 8192)
    require(memory_available() >= required + 8 * GIB, "insufficient free memory for populated case")
    args = (mode, str(capacity), "1", str(payload), str(second), str(total))
    before = len(list(file_stats(core.pid)))
    print("START", name, "capacity", capacity, "payload", payload,
          "second", second, "total", total, flush=True)
    with ExitStack() as stack:
        src = root / "source.log"
        writer = start(stack, env, src, CLIENT, "source", *args, "0")
        expect(writer, src, "READY")
        previous = None
        frame = 0
        for generation in range(1 + int(pressure)):
            stall = pressure and generation == 0
            dst = root / f"sink-{generation}.log"
            reader = start(stack, env, dst, CLIENT, "hold" if stall else "sink", *args, str(frame))
            expect(reader, dst, "READY")
            subprocess.run([LINK, "-w", "wide-source", "wide-sink"], env=env, check=True, timeout=10)
            for process, log, count in [(writer, src, generation + 1), (reader, dst, 1)]:
                expect(process, log, "FORMAT", count)
                expect(process, log, "STREAMING", count)
            pool = files(dst)
            require(len(pool) == 2 and pool == files(src)[2 * generation:],
                    "different producer and reader pool")
            require(pool[0][0] == 0 and pool[1][0] == 1 and pool[0][1:4] == pool[1][1:4],
                    "expected two slots of one MemFd")
            _, dev, ino, size, first_offset = pool[0]
            second_offset = pool[1][4]
            require(second_offset >= first_offset + capacity, "overlapping MemFd slots")
            if total:
                require((first_offset, second_offset) == (0, second), "wrong mapped displacement")
            identity = dev, ino
            require(identity != previous, "old pool reused across reader loss")
            require(not total or size == total, "wrong backing file length")
            passes = 3 if stall or capacity > payload else 2
            slots = []
            for index in range(passes):
                if stall and index == 2:
                    for attempt in (1, 2):
                        if attempt == 2:
                            time.sleep(0.05)
                        command(writer, b"?")
                        expect(writer, src, f"BLOCKED {frame}", attempt)
                    require(files(src)[2 * generation:] == pool, "pool grew under backpressure")
                    print(f"STALLED {name} blocked=16 slots=2", flush=True)
                    command(reader, b"0")
                    expect(reader, dst, "RELEASED 0")
                command(writer, b"!")
                expect(reader, dst, f"RECEIVED {frame}")
                slot, offset, write_ns = result(src, frame)
                other, read_offset, read_ns = result(dst, frame)
                expected = 0 if capacity == payload else capacity - 8192 + 4 * (index - 1)
                require((slot, offset) == (other, read_offset) and offset == expected,
                        "slot or chunk displacement mismatch")
                slots.append(slot)
                print(f"FRAME {frame} slot={slot} offset={offset} write_ns={write_ns} read_ns={read_ns}",
                      flush=True)
                frame += 1
            require(set(slots[:2]) == {0, 1}, "both slots must carry complete frames")
            stat = next(st for st in file_stats(writer.pid) if (st.st_dev, st.st_ino) == identity)
            require(stat.st_blocks * 512 >= size, "pool has unpopulated pages")
            print(f"POOL {name} generation={generation} bytes={size} backed={stat.st_blocks * 512}"
                  f" offsets={first_offset},{second_offset} available={memory_available()}", flush=True)
            if stall:
                require(slots[2] == 0, "producer overwrote the held second slot")
                command(reader, b"1")
                expect(reader, dst, "RELEASED 1")
                # The replacement frame in slot zero is still on loan.
                reader.kill()
                reader.wait(timeout=5)
                require(reader.returncode == -signal.SIGKILL, "lost reader before forced disconnect")
            else:
                stop(reader)
                require(reader.returncode == 0 and dst.read_text().splitlines().count("REMOVE 2") == 1,
                        "reader removal failed")
            expect(writer, src, f"REMOVE {2 * (generation + 1)}")
            expect(writer, src, "READY", generation + 2)
            for process in (core, writer):
                wait(process, lambda: released(process.pid, identity), "pool FD and mapping release")
            print(f"RELEASED {name} generation={generation}", flush=True)
            previous = identity
        stop(writer)
        require(writer.returncode == 0, "producer removal failed")
    wait(core, lambda: len(list(file_stats(core.pid))) == before, "baseline daemon FD count")
    print("OK", name, flush=True)


def populated(root, env, core):
    # All lengths, offsets and pool sizes below are in bytes. Keep the other
    # two coordinates fixed across each three-point scan.
    populated_case(root, env, core, "small", 4096, pressure=True)
    for boundary in (GIB // 2, 2 * GIB, 4 * GIB):
        for delta in (-4, 0, 4):
            n = boundary + delta
            populated_case(root, env, core, f"length-{n}", n, second=boundary + 4096,
                           total=2 * (boundary + 4096))
            populated_case(root, env, core, f"map-{n}", 4096, second=n, total=boundary + 8192)
            half = boundary // 2 - 4
            populated_case(root, env, core, f"pool-{n}", half, second=half, total=n)
        # Three consecutive frames vary only the start of a 4 KiB chunk.
        populated_case(root, env, core, f"chunk-{boundary}", boundary + 8192, payload=4096)
        populated_case(root, env, core, f"reconnect-{boundary}", boundary + 4, pressure=True)
    populated_case(root, env, core, "final-small", 4096)


def main():
    with tempfile.TemporaryDirectory() as tmp, ExitStack() as stack:
        root = Path(tmp)
        env = dict(os.environ, PIPEWIREAO_RUNTIME_DIR=tmp, XDG_RUNTIME_DIR=tmp,
                   PIPEWIREAO_REMOTE="pipewire-ao-0", PIPEWIREAO_LOG_SYSTEMD="false")
        core = start(stack, env, root / "daemon.log", DAEMON)
        try:
            wait(core, (root / "pipewire-ao-0").is_socket, "private core")
            if options:
                populated(root, env, core)
                stop(core)
                require(core.returncode == 0 and not (root / "pipewire-ao-0").exists(),
                        "private daemon shutdown or socket cleanup failed")
                return
            transfer(root, env, "fd", 4096, 64)
            transfer(root, env, "fd", 2 * GIB + 4096)
            transfer(root, env, "fd", 45648 * 45648 * 4)
            transfer(root, env, "ptr", 4 * GIB + 4096, 2)
            transfer(root, env, "client", 4 * GIB + 4096)
            transfer(root, env, "client", 4 * GIB + 4096, hold=True)
            if sys.platform.startswith("linux"):
                wait(core, lambda: wide_buffers_released(core.pid), "wide buffer cleanup")
            transfer(root, env, "fd", 4096)
        except Exception:
            for path in root.glob("*.log"):
                print(path.name, path.read_text()[-2500:], file=sys.stderr)
            raise


if __name__ == "__main__":
    main()
