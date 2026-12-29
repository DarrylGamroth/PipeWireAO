# Finite FIFO recovery in both NDArray hosts

[PipeWireAO #15](https://github.com/DarrylGamroth/PipeWireAO/issues/15)
was reproduced on `release/5.0.0` at `6221eff3bd9cde0de5a2f77e890afc4a70097043`.
The private-core tests used the same source, sink, capacity controls and
driver modes for the standalone filter and the FGN filter-chain module.
Both have the same FIFO progress contract.

## Reproduction

Run from the project root with Meson and the native test dependencies.

```sh
meson setup build-fifo -Dauto_features=disabled -Dflatpak=disabled \
  -Dspa-plugins=enabled -Ddocs=disabled -Dexamples=disabled -Dtests=enabled
meson test -C build-fifo -j 4 --print-errorlogs --repeat 10 'pw-test-ndarray-filter*fifo-*'
meson test -C build-fifo -j 4 --print-errorlogs 'pw-test-ndarray*' \
  'spa-filter-graph-ndarray*' pw-test-run-control pw-test-row-transport-mix \
  pw-test-row-transport-order pw-test-filter-output-return
```

For the original failure, use the base revision with only the fixture and
Meson changes from `src/tests`. Select the five integration tests with
`'pw-test-ndarray-filter*fifo-queued' 'pw-test-ndarray-filter*fifo-periodic'
pw-test-ndarray-filter-fifo-no-backlog`. The separate readiness unit test
uses the new module helper. Meson captures the per-process logs and standalone
CSV trace in `meson-logs/testlog.txt`.

1. Dequeue the entire negotiated output pool on the filter data loop.
   All three output buffers were held. Offer packets 1–8, then stop.
   Before release, one input was retained and seven were queued.
   There were no callbacks.
2. Return the three empty buffers and request one cycle to present them.
   The sink returns each empty and requests progress. No more data arrives.
   The request-driven source now runs only on `RequestProcess`. The periodic
   source ignores those commands and runs on a 20 ms timer until drain.
3. Callback 1 writes a sentinel and withholds its output using standalone
   `OUTPUT_UNAVAILABLE` or a zero-sized FGN conditional output. Callback 2
   checks the same address and sentinel before publishing packet 2.
   This is synchronous retention, distinct from worker completion.
4. Match source packet numbers to frame sequences 100 and 101, each with
   row offsets 0, 2, 4 and 6. Check acquisition metadata, native input
   identity from dequeue through recycle, callback order, output identities
   and sink data. After allowing 50 ms for pending returns, require the
   activation count to stay constant for 100 ms and check teardown.

## Observations

With the original production sources, only `pw-test-ndarray-filter-chain-fifo-queued`
failed. It dequeued frame 100 row 0 on activation 1 and recycled it on
activation 12. The driver received four requests including capacity returns.
No output was published and the five-second wait expired with seven inputs
outstanding. The periodic module test drained. A retained output produces
no return event, and the module had no request for the next queued input.

After the change, the following activation numbers were observed in the
ten repetitions. They describe this fixture, not a guaranteed cycle count.

| Host and driver | Activations running callbacks | Requests observed | Inputs recycled | Packets published |
| --- | --- | ---: | ---: | --- |
| Standalone, request | 12–19 | 11 | 8 | 2–8 |
| Module, request | 12–19 | 11 | 8 | 2–8 |
| Standalone, periodic | 17–24 | 11 ignored | 8 | 2–8 |
| Module, periodic | 17–24 | 11 ignored | 8 | 2–8 |
| Standalone, backlog request suppressed | 12 | 4 | 1 | none |

The negative control stayed alive with a stable backlog. All 60 checks
passed, including the multiport readiness unit test. All 39 regression
tests passed with no skips in both an isolated build and the working tree
with separate profiling edits. This verifies functional progress on a
private software core. The fixtures log inside callbacks and provide no
latency, hardware or sustained-load measurements.

## Sharing boundary

- `src/pipewire/ndarray-fifo.h` shares returning a held input and clearing
  its slot, plus coalescing a main-loop wakeup with rollback on signal
  failure. Only the data loop handles the loans. The main loop clears
  the pending bit before asking the driver for another cycle.
- The module prefetches at most one oldest data loan per port after
  successful synchronous processing. It requires real input and every
  required peer, or any arrival in independent mode. It skips parameter
  ports and private feedback. Missing output capacity still uses
  `PW_FILTER_FLAG_OUTPUT_RETURN_RETRY`.
- Keep admission and output handling in each host. The module understands
  optional ports, feedback commits and conditional output sizes. The
  standalone helper tracks per-input availability, diagnostic records and
  output flags. They also validate absent DMA-BUF inputs differently.
  Parameter handoff, deferred completion, buffer invalidation, driver
  dispatch, error handling and latest-input selection stay host-specific.
