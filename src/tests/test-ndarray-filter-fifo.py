#!/usr/bin/env python3
# PipeWire
# SPDX-FileCopyrightText: Copyright © 2026 PipeWireAO contributors
# SPDX-License-Identifier: MIT

"""Observe a finite native FIFO burst and output-return-driven backlog recovery."""

import argparse
import csv
import importlib.util
import io
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
_spec = importlib.util.spec_from_file_location(
    "ndarray_remote", Path(__file__).with_name("test-ndarray-filter-remote.py"))
remote = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(remote)


def check_trace(directory, callbacks):
    paths = list(directory.glob("ndarray-filter-*.csv"))
    if len(paths) != 1:
        raise remote.TestFailure("expected one native helper trace")
    text = paths[0].read_text()
    print("--- helper trace\n" + text, flush=True)
    lines = text.splitlines()
    if not lines or not lines[0].endswith(" omitted=0"):
        raise remote.TestFailure("native helper trace is incomplete")
    records = list(csv.DictReader(io.StringIO("\n".join(lines[1:]))))
    expected = [(100 + packet // 4, (packet % 4) * 2) for packet in range(8)]
    def events(event):
        return [row for row in records if row["event"] == event]
    def identities(rows):
        return [(int(row["frame"]), int(row["offset"])) for row in rows]
    given, ended, recycled, dequeued = map(events, ("G", "E", "R", "D"))
    if any(identities(rows) != expected[:callbacks] for rows in (given, ended, recycled)):
        raise remote.TestFailure("FIFO callback or recycle order differs from original rows")
    if identities(dequeued) != expected[:min(callbacks + 1, 8)]:
        raise remote.TestFailure("queued next input was not preserved")
    if any(int(row["result"]) != 0 for row in records):
        raise remote.TestFailure("native helper trace records an operation failure")
    for index in range(callbacks):
        if len({rows[index]["native_slot"] for rows in (dequeued, given, ended, recycled)}) != 1:
            raise remote.TestFailure("standalone input loan identity changed")
        if not given[index]["activation"] == ended[index]["activation"] == recycled[index]["activation"]:
            raise remote.TestFailure("one input crossed callback activation boundaries")
    for index in range(1, len(dequeued)):
        if dequeued[index]["activation"] != ended[index - 1]["activation"]:
            raise remote.TestFailure("next original row was not already queued at callback end")
    if identities(events("O")) != expected[1:callbacks]:
        raise remote.TestFailure("OUTPUT_UNAVAILABLE output was published or output order changed")


def check_chain(text):
    # Capture the slot before passing each loan back to PipeWire.
    rows = {"D": [], "R": [], "O": []}
    callbacks = []
    activation = 0
    for line in text.splitlines():
        if line == "NATIVE_ACTIVATION":
            activation += 1
        elif line.startswith("CALLBACK "):
            callbacks.append(activation)
        elif line.startswith("LOAN "):
            _, event, cycle, slot, frame, offset = line.split()
            rows[event].append((int(cycle), slot, int(frame), int(offset)))
    expected = [(100 + i // 4, 2 * (i % 4)) for i in range(8)]
    for event, loans in rows.items():
        identities = expected[1:] if event == "O" else expected
        if [row[2:] for row in loans] != identities:
            raise remote.TestFailure(f"chain {event} identities differ")
    if len(callbacks) != 8 or any(
            not previous <= row[0] <= current
            for row, previous, current in zip(rows["D"], [0] + callbacks, callbacks)):
        raise remote.TestFailure("chain dequeued outside the one-loan callback window")
    if [row[1] for row in rows["D"]] != [row[1] for row in rows["R"]]:
        raise remote.TestFailure("chain returned the wrong input loan")
    if ([row[0] for row in rows["R"]] != callbacks or
            [row[0] for row in rows["O"]] != callbacks[1:] or
            len(set(callbacks)) != 8):
        raise remote.TestFailure("chain callback, publication or recycle cycle differs")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("paths", type=Path, nargs=4)
    parser.add_argument("--chain", type=Path)
    parser.add_argument("--expect-stall", action="store_true")
    parser.add_argument("--periodic", action="store_true")
    args = parser.parse_args()
    daemon_path, link_path, filter_path, client_path = args.paths
    expect_stall = args.expect_stall
    temporary = Path(tempfile.mkdtemp(prefix="pwao-native-fifo."))
    runtime = temporary / "run"
    runtime.mkdir(mode=0o700)
    trace = temporary / "trace"
    trace.mkdir()
    environment = os.environ.copy()
    environment.update({"PIPEWIREAO_RUNTIME_DIR": str(runtime),
        "PIPEWIREAO_REMOTE": "pipewire-ao-0", "PIPEWIREAO_LOG_SYSTEMD": "false",
        "PW_NDARRAY_FILTER_TRACE_DIR": str(trace)})
    logs = {name: temporary / f"{name}.log" for name in ("daemon", "filter", "client")}
    handles = {name: path.open("w+") for name, path in logs.items()}
    processes = []
    try:
        daemon = subprocess.Popen([str(daemon_path), "-P",
            "{ context.data-loops = [ { loop.name=daemon-event loop.class=data.rt loop.idle=eventfd } ] }"],
            env=environment, stdout=handles["daemon"], stderr=subprocess.STDOUT)
        processes.append(daemon)
        remote.wait_for(lambda: (runtime / "pipewire-ao-0").is_socket(), 5, "native core")
        host = [str(filter_path)]
        if args.chain:
            host.append(str(args.chain.resolve()))
            environment["PIPEWIREAO_MODULE_DIR"] += os.pathsep + str(args.chain.resolve().parent)
        filt = subprocess.Popen(host, env=environment, stdin=subprocess.PIPE, text=True,
            stdout=handles["filter"], stderr=subprocess.STDOUT)
        processes.append(filt)
        command = [str(client_path)] + (["--periodic"] if args.periodic else [])
        client = subprocess.Popen(command, env=environment, stdin=subprocess.PIPE, text=True,
            stdout=handles["client"], stderr=subprocess.STDOUT)
        processes.append(client)
        remote.wait_for_text(filt, logs["filter"], "READY", 5)
        remote.wait_for_text(client, logs["client"], "READY", 5)
        remote.link_nodes(link_path, environment, "ndarray-fifo-source", "ndarray-fifo-filter")
        remote.link_nodes(link_path, environment, "ndarray-fifo-filter", "ndarray-fifo-sink")
        remote.wait_for_text(filt, logs["filter"], "PREPARED", 5)
        remote.wait_for_text(client, logs["client"], "STREAMING", 5)
        filt.stdin.write("H")
        filt.stdin.flush()
        remote.wait_for_text(filt, logs["filter"], "HELD_OUTPUT_POOL", 5)
        client.stdin.write("B")
        client.stdin.flush()
        remote.wait_for_text(client, logs["client"], "BURST_DONE produced=8", 5)
        time.sleep(0.1)
        initial = remote.read_log(logs["filter"])
        if initial.count("CALLBACK ") != 0:
            raise remote.TestFailure("held negotiated outputs did not starve the native output pool: " + initial)
        filt.stdin.write("R")
        filt.stdin.flush()
        if expect_stall:
            remote.wait_for_text(filt, logs["filter"], "SUPPRESSED_BACKLOG_REQUEST", 5)
            time.sleep(1)
            before = remote.read_log(logs["filter"]).count("CALLBACK ")
            time.sleep(0.1)
            after = remote.read_log(logs["filter"]).count("CALLBACK ")
            if before != after or not 1 <= after < 8 or filt.poll() is not None:
                raise remote.TestFailure("disabled backlog did not leave stable live backlog")
        else:
            remote.wait_for_text(client, logs["client"], "RESULT produced=8 received=7", 5)
        # Both drivers must become idle after the bounded burst. Allow
        # outstanding buffer returns to settle before checking quiescence.
        time.sleep(0.05)
        activations = remote.read_log(logs["filter"]).count("NATIVE_ACTIVATION")
        time.sleep(0.1)
        if remote.read_log(logs["filter"]).count("NATIVE_ACTIVATION") != activations:
            raise remote.TestFailure("native driver did not become idle")
        # Stop the helper before removing the source pool: removal would correctly
        # invalidate retained inputs and obscure the negative control's outcome.
        if args.chain:
            filt.stdin.write("Q")
            filt.stdin.flush()
        else:
            filt.send_signal(signal.SIGTERM)
        helper_status = filt.wait(timeout=5)
        text = remote.read_log(logs["filter"])
        if expect_stall:
            if helper_status != 1 or f"SUMMARY callbacks={after} retained={int(after >= 2)} error=0" not in text:
                raise remote.TestFailure("disabled-backlog failure was not a clean live stall: " + text)
        elif args.chain:
            if helper_status or "RETAINED packet=2" not in text:
                raise remote.TestFailure(f"chain failed retention or teardown ({helper_status})")
            check_chain(text)
        elif helper_status != 0 or "RESULT callbacks=8 retained=1" not in text:
            raise remote.TestFailure("native FIFO processing was incomplete: " + text)
        if not expect_stall:
            client.stdin.write("Q")
            client.stdin.flush()
            if client.wait(timeout=5) != 0:
                raise remote.TestFailure("native endpoint client failed")
        client_log = remote.read_log(logs["client"])
        held = int(initial.split("HELD_OUTPUT_POOL ")[1].splitlines()[0])
        if ("QUEUED_INPUTS 7" not in text or held != client_log.count("SINK_POOL ") or
                client_log.count("EMPTY_CAPACITY_RETURN") != held):
            raise remote.TestFailure("incomplete starvation or capacity return")
        print(f"activations={activations} ticks={client_log.count('PERIODIC_TICK')} "
              f"requests={client_log.count('REQUEST_PROCESS')} held={held}")
        if args.periodic:
            if "PERIODIC_TICK" not in client_log or "REQUEST_PROCESS" in client_log.splitlines():
                raise remote.TestFailure("unexpected periodic driver activation")
        elif "PERIODIC_TICK" in client_log or "REQUEST_PROCESS" not in client_log.splitlines():
            raise remote.TestFailure("unexpected request driver activation")
        sources = [line for line in client_log.splitlines() if line.startswith("SOURCE ")]
        if sources != [f"SOURCE {packet}" for packet in range(1, 9)]:
            raise remote.TestFailure("finite source published unexpected original inputs")
        if not args.chain:
            check_trace(trace, after if expect_stall else 8)
        if daemon.poll() is not None:
            raise remote.TestFailure("native core exited during FIFO proof")
        print("native FIFO disabled-backlog stall passed" if expect_stall else
              "native FIFO burst and output-capacity recovery passed")
        return 0
    except (remote.TestFailure, subprocess.TimeoutExpired) as error:
        print(f"native FIFO proof failed: {error}", file=sys.stderr)
        return 1
    finally:
        for process in reversed(processes):
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
        for handle in handles.values():
            handle.close()
        for name, path in logs.items():
            print(f"--- {name}.log\n{remote.read_log(path)}", flush=True)
        print(f"EVIDENCE_DIRECTORY={temporary}", flush=True)
        # Retain the bounded original logs and trace for qualification review.


if __name__ == "__main__":
    sys.exit(main())
