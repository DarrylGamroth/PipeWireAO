# B-001 · 64-bit PipeWireAO buffer ABI audit

**Decision.** Widen the existing buffer path in one breaking PipeWireAO release.
Keep fixed pools, FD brokering, mapped buffers, port roles and graph adoption.
Reject mixed deployments. There is no requirement for a legacy decoder, a
second mapped-object service or application-level segmentation on a local core.

**Scope.** B-001 records the 4.0.13 baseline. [B-002](#b-002--spa-layout)
covers the SPA layouts and allocator. [B-003](#b-003--memory-pool-and-mappings)
covers the native pool and mappings. [B-004](#b-004--native-protocol)
covers negotiation and sparse cross-process transfers. [B-005](#b-005--sdk-and-consumers)
records the local SDK and consumer validation. [B-006](#b-006--populated-transfers-and-recovery)
covers populated transfers and recovery. This worktree is an intermediate
ABI migration. Do not install individual components into a running deployment.
Source anchors refer to the
[release commit](https://github.com/DarrylGamroth/PipeWireAO/tree/44409856d6d1322886fd9949cfb7fb9eb6e887ab).
The [revision list](#review-inputs) identifies external checkouts.

**Release boundary.** Land B-002 through B-005 as a coordinated change
before installing any package. The [acceptance gates](#delivery-and-acceptance-gates)
apply to both ordinary frames and sparse parameter updates.

## What the cutover has to guarantee

A producer and consumer must agree on element type, axes, order, layout,
byte extent, stride and schema from negotiation through the final callback.
For an admitted buffer, the graph must see exactly the announced bytes even
when the **offset alone**, **one plane**, or **the pool as a whole** crosses
4 GiB. An unsupported size or peer must fail before lending a buffer. An
unsuccessful parameter change must leave the active plan usable.

| Value | Width decision for the new ABI |
| --- | --- |
| Payload, capacity, backing size, mapped span and byte displacement | `uint64_t` at native ABI boundaries. Use `int64_t` for signed byte stride. Keep zero and sign semantics specific to each format. |
| On the wire | SPA `Long` for extents, displacements and stride. Decode into signed 64-bit temporaries, reject negative extents and offsets, then convert. The interoperable ceiling for a nonnegative value is `INT64_MAX`. |
| In process | Checked `size_t` arithmetic on 64-bit hosts. Bound address differences by `PTRDIFF_MAX`, map offsets and file lengths by `off_t`, Rust slices by `isize::MAX` and Julia lengths by `typemax(Int)`. Apply tighter configured and device limits first. |
| Unchanged | Object, memory, port and buffer IDs, FD indices, counts, flags, alignment, page size, per-axis dimensions, type IDs, rates, metadata record lengths, Pod message lengths and offsets within a Pod. Preserve the positive signed 32-bit dimension constraint. |
| Distinct meanings | `spa_meta_header.offset` is a cycle offset. Bitmap and cursor offsets are within bounded metadata. `pw_buffer.size` is already 64-bit user accounting. None is the offset or capacity of an ndarray plane. |

Use fixed widths in exported buffer records and signatures that exchange
logical extents. Use Rust `u64/i64` and Julia `UInt64/Int64` for those fields.
Keep `size_t`, `usize` and `Int` for local allocation and indexing after
checked conversion. Reserve `ssize_t` for signed results of host APIs such as
`read`, and `ptrdiff_t` for pointer differences. Neither defines a wire type.
A struct containing pointers is process-local even with fixed-width counts.
Serialize individual fields. Keep SPA Long counters with bit-pattern
semantics separate from nonnegative lengths.

**One array still fits a single plane.** The ordinary `spa_chunk` describes
the valid region of that plane. Its presence does not require splitting an
array. A large pool still contains several independently reusable buffers.

Use the same admission rules in C, Rust and Julia.

- For packed ndarrays, compute `bytes = checked_product(shape) × element_size`
  and the contiguous-axis byte stride with checked multiplication. Widen the
  operands before multiplication. Retain alignment, layout and overlap checks.
- After checking `offset ≤ capacity` require `length ≤ capacity − offset`.
  Check backing-file length separately from plane capacity and valid data.
  Preserve existing generic SPA ring semantics where applicable. Reject wrapped
  or short packed arrays where the port requires one contiguous extent.
- Check every add, multiply and round-up, including metadata padding, plane
  alignment, buffer count, page rounding, double mappings and address ends.
  For a strided view check the complete span and direction. Avoid negating
  `INT64_MIN`. Validate before forming a pointer, slice or view.
- Validate the actual file or device extent where available. Preserve the
  separate import rules for non-mappable DMA-BUFs. A successful integer
  conversion does not establish backing, available RAM or page residency.

## Findings and implementation map

Severity is the risk **if missed during migration**. These are confirmed source
constraints and proposed changes. They do not establish corruption in a
matched 4.x installation.

### B-001.1 · Critical · Shared layouts and allocation (B-002)

| Source | Observed constraint and required change |
| --- | --- |
| [SPA buffer](../../spa/include/spa/buffer/buffer.h#L51) | Widen `spa_chunk.{offset,size,stride}` and `spa_data.{mapoffset,maxsize}`. Keep the FD, flags and counts. Recalculate array strides and all embedded records. `spa_buffer` holds pointers and counts, so its own size need not grow. |
| [SPA IO](../../spa/include/spa/node/io.h#L89) | `spa_io_memory.size` and `spa_io_range.{min_size,max_size}` also describe bytes. Widen in the same break for consistency. The header marks both IO forms unused by PipeWire. Keep `SPA_PARAM_IO_size` and `SPA_PARAM_META_size` for bounded descriptor and metadata sizes. |
| [Allocation helpers](../../spa/include/spa/buffer/alloc.h#L69) | `spa_buffer_alloc_info` already uses `size_t` totals. Guard metadata and chunk arrays, each aligned plane, total layout, inline-all and array allocation. Propagate fill errors before using the layout. Check `NO_DATA`, separate links, shared and inlined storage. Update the documented byte diagram. |
| [Core allocator](../../src/pipewire/buffers.c#L32) | Widen `data_sizes`, `data_strides`, element widths in `alloca` and the caller at lines 419–533. Preserve existing checked outer multiplications. Check intermediate additions and handle `spa_buffer_alloc_fill_info` failure. Keep independent bounds on blocks, buffers and metadata. |

On x86-64 the 4.0.13 `spa_chunk` is 16 bytes and `spa_data` is 40 bytes.
With the field order kept and all five fields widened, the expected sizes are
32 and 48 bytes, respectively. The `spa_data.data` pointer moves from byte 24
to 32. The [B-002 checks](#binary-layout) confirm this on both LP64 targets. A plugin
compiled with old headers would interpret a different field as the pointer,
even for a 4-byte sample. See [the ABI tests](../../test/test-spa-buffer.c#L68)
and [IO layout tests](../../test/test-spa-node.c#L17).

### B-001.2 · Critical · Buffer negotiation (B-002–B-004)

Change both [the parameter definitions](../../spa/include/spa/param/buffers.h#L24)
and [type information](../../spa/include/spa/param/buffers-types.h#L68).
Retain the property keys. Emit `Long` for **every** size and stride, including
small values. Convert fixed, enum, range, step, default and optional forms.
The [Pod macros](../../spa/include/spa/pod/vararg.h#L49) already support
`Long`. Pass actual `int64_t` values for every variadic argument, including
literals, and use matching pointer types on parse. Exercise numeric filtering,
intersection and fixation.

The [pool negotiator](../../src/pipewire/buffers.c#L424) parses optional
`Int` fields into 32-bit locals before combining candidate values. Changing
only a writer can silently drop the requested size. The [probe](#offline-evidence)
demonstrates the same problem in reverse. Distinguish **absent** (apply the
existing default) from **present with wrong type** (reject). Ensure an invalid
proposal cannot fall through to default allocation. Preserve signed stride
until its format-specific validation. Never compute a maximum via an unsigned
conversion of a negative stride.

Audit [filter allocation and DSP defaults](../../src/pipewire/filter.c#L972),
[queue forwarding](../../src/modules/queue/module-queue.c#L1627),
[discard](../../spa/plugins/discard/sink.c#L409), ordinary SPA sources, sinks,
converters, examples and negotiation fixtures. Update optional ALSA, JACK,
V4L2, GStreamer and other retained adapters if shipped. An adapter can retain
a smaller documented device limit while using the new Pod type. Exclude
unmigrated modules from the new installation.

Exercise both [queue copy and alias paths](../../src/modules/queue/buffer-transfer.c#L50).
Keep ownership and return order intact. The [discard digest loop](../../spa/plugins/discard/sink.c#L677)
uses 32-bit offset, size and byte index despite its 64-bit counters.
Widen all three and measure full-payload work separately from pass-through.

### B-001.3 · Critical · Mapping and pool accounting (B-003)

- [mem.h](../../src/pipewire/mem.h#L70) and [mem.c](../../src/pipewire/mem.c#L186)
  cover `pw_memblock.size`, `pw_memmap.{offset,size}`, internal `mapping`,
  `pw_memblock_map`, `pw_mempool_map_id`, `pw_mempool_import_map` and the
  `pw_map_range` helper. Widen offsets, lengths, page calculations and
  intermediate sums. The intra-page start can remain page-bounded. Audit
  subtraction when deriving the original base for unmap.
- [Allocation](../../src/pipewire/mem.c#L592) takes `size_t` but rejects above
  `UINT32_MAX`. Replace the limit and casts at 602, 640, 685 and 711 together.
  Check normal and huge-page rounding, fallback, `ftruncate`, map-on-allocate,
  and the double-map reservation at 288. Check errors on every unwind path.
- Replace [mapping reuse](../../src/pipewire/mem.c#L335) and [file range](../../src/pipewire/mem.c#L452)
  end comparisons with overflow-safe containment. Recheck import-map pointer
  differences at 884–930. Keep the owning FD and mapping alive until release.
- [Streams](../../src/pipewire/stream.c#L1013) and [filters](../../src/pipewire/filter.c#L1777)
  accumulate plane sizes in `int`. Widen both the per-buffer sum and the
  reference size. Check add, compare and diagnostics. Trace map, lock, unmap
  and removal at stream lines 809–847 and filter lines 1565–1602. Audit all
  byte-count log formats, traces and counters. Use width-correct format macros.

### B-001.4 · Critical · Both directions of the native protocol (B-004)

Keep the current core FD broker. Message framing, number of FDs and Pod
body lengths stay bounded. No matrix bytes or virtual addresses go into a Pod.

| Boundary | Required change |
| --- | --- |
| [Client-node interface](../../src/pipewire/extensions/client-node.h#L39) | Widen buffer offset and size and the shared-memory range arguments of transport, set-IO, port-set-IO and set-activation. Update all event declarations, callbacks and call sites. Continue restricting actual IO records to their declared layouts. |
| [Native marshalling](../../src/modules/module-client-node/protocol-native.c#L327) | Pair `port_buffers` 326–349 with 1136–1162 for client-allocated planes. Pair `port_use_buffers` 822–846 with 529–568 for server-provided ranges and plane fields. Pair the IO and activation writers at 677–920 with readers at 361–668. Recalculate message lengths from Pod types. |
| [Client node](../../src/modules/module-client-node/client-node.c#L858) | Widen `mem_offset` and `mem_size` at 391 and 705. Check pointer differences for the metadata/chunk backing region at 858–883. The wire slot currently called `data_id` carries either a memory ID or a relative byte displacement. Use a 64-bit slot, validate according to `d->type` and range-check IDs back to 32 bits, including defined sentinels. |
| [Remote node](../../src/modules/module-client-node/remote-node.c#L630) | Replace `SPA_PTR_TO_UINT32` in the writer at protocol line 843, `SPA_UINT32_TO_PTR` in the reader at 568 and `int offs = SPA_PTR_TO_INT(...)` at remote-node line 722 for `MemPtr`. Recover a checked displacement. Keep `MemId` lookup, FD association and ownership separate. Check metadata rounding, chunk-array bounds and `mlock` lengths before touching addresses. |

Version the altered client-node method/event tables and interface. In 4.0.13
[the factory](../../src/modules/module-client-node.c#L140) explicitly rejects
version zero while [the implementation](../../src/modules/module-client-node/client-node.c#L1867)
warns about old versions. Require the new ABI before resource use, including
the reverse direction with an old server. Reject incompatible clients at
connection or bind before exposing a pool. A socket rename alone is insufficient.
No new framing is required if the existing handshake enforces that condition.

### B-001.5 · Critical · AO graph and adapters (B-002–B-005)

| Source | Required change |
| --- | --- |
| [Ndarray format](../../spa/include/spa/param/ndarray-utils.h#L38) and [callback](../../src/pipewire/ndarray-filter.h#L151) | Keep checked `size_t` shape products. Widen callback size and capacity. Revise the callback version and exact version checks. In [ndarray-filter.c](../../src/pipewire/ndarray-filter.c#L311) update packed size and stride admission, Pod emission at 589, reference and capacity checks, callback fill at 819 and publication at 871. |
| [Graph host](../../spa/plugins/filter-graph/filter-graph-ndarray.c#L232) | Replace the 32-bit byte ceiling at 252 and stride ceiling at 286. Widen `cycle_offset`, `expected_offset`, storage chunk writes and per-port [introspection fields](../../spa/include/spa/filter-graph/filter-graph-ndarray.h#L78) including casts at 2184–2194. Protect aggregate output byte totals, alias checks, delayed storage, group output and rejection cleanup. |
| [Filter chain](../../src/modules/module-ndarray-filter-chain.c#L364) | Fix duplicated layout checks, the temporary parameter and group buffers at 469–724, buffer Pods at 1740 and corresponding stride locals. Keep bounded metadata and Pod builder offsets separate. Update both [C](../../spa/plugins/filter-graph/plugin_ndarray_example.c#L201) and [Rust](../../spa/plugins/filter-graph/plugin_ndarray_example.rs#L46) example plugins, including local ABI mirrors. |
| [Arrival merge](../../src/modules/module-ndarray-arrival-merge.c#L109) | Check the axis product, sample padding, queue footprint and `Long` fields. Keep the independent 64 MiB queue policy unless deliberately resized. A 64-bit transport does not require a multi-GiB real-time queue. |

The [FGN plugin ABI](../../spa/include/spa/filter-graph/ndarray-plugin.h#L29)
is v8 in this release. Bump it even when a descriptor contains only a pointer
to `spa_buffer`. The pointed-to contract changes. Update the
[graph specification](../../doc/dox/internals/filter-graph-ndarray.md#L57),
its traceability ledger and ABI fixtures together.

### B-001.6 · Critical · SDK, language bindings and plugins (B-005)

Paths below are within each named repository. Regenerate generated code using
its owning tools. Recompile everything that dereferences SPA buffers.

| Owner | Source anchors and disposition |
| --- | --- |
| PipeWireAO and PipeWireAO_jll.jl | [Meson](../../meson.build#L24) currently separates project version, SONAME, API and SPA names. Change SONAME, SDK identities, module and plugin search roots and package checks together. Rebuild the BinaryBuilder SDK and generate the JLL for Linux x86-64 (baseline, AVX2, AVX-512) and AArch64. Verify the native revision, artifact hashes, exported symbols and library paths. |
| PipeWireAO.jl | `src/PipeWireAO.jl:361–371` requires native 4.x. Update that guard and `Project.toml`. Run `gen/generator.jl` against the new SDK for `src/generated/LibPipeWire.jl`, including mapping signatures. Change `src/spa.jl:746–770` to use Long-valued choices only for size and stride. Fix `src/stream.jl:956,1436–1475,1536–1554,1607–1640` (BufferChunk, allocation, mapping and setters), `src/ndarray_exchange.jl:38` and callback field loads in `src/ndarray_filter.jl`. Preserve owners across GC and borrowed lifetimes. |
| PipeWireAO-rs | Rebuild `libspa-sys` and `pipewire-sys` with bindgen. Update Cargo links, system-deps and SDK bounds including `>= 4.0, < 5.0`. Update mutable and immutable chunk accessors and slice construction in `libspa/src/buffer/mod.rs:100–170`. Fix read, write and packed stride in `pipewire/src/buffer/ndarray.rs:100–185`. Validate lengths before unsafe views or conversions. |
| filtergraph-rs | `crates/filtergraph-fgn/src/abi.rs:15,151–164` manually mirrors SPA and FGN. Update both. `src/lib.rs:180,1723–1736,1843–1853,1965` caps bytes, constructs spans and publishes `as u32`. Update algorithm fixtures, bundle, exported plugin version and ABI tests. Verify CPU and CUDA host adapters separately. |
| JuliaFilterGraph | Update FilterGraphPipeWire dependencies, `src/diagnostic_publisher.jl:93` and callback/plan checks in `src/FilterGraphPipeWire.jl` and `src/graph_node.jl`. Preserve prepared plan ownership. FilterGraphAlgorithms `src/algorithms/control/pseudo_open_loop_reconstruction.jl:193` materializes `Matrix(values)`. Count that storage. |
| AdaptiveOpticsSimPipeWireHIL | `src/array_streams.jl:31` limits payload and `src/exchange.jl:192–222` limits stride. Update `deps/command_receiver.c:66–72,157–171`, matching Julia FFI, size-plus-header allocation and copy span. Rebuild cached helpers. |
| pipewireao-spa-plugins-core | Update the shared `spa/plugins/image-frame.h:23–25,58–77`, preserving the distinct header offset. Audit `pyrtc/node.c`. In `crates/pipewireao-spa-node/src` fix `format.rs:274`, `pod.rs:187–204`, `buffer.rs:75–86,199,300`, stride helpers, `factory.rs` and fixtures. Repin Rust bindings. |
| pipewireao-gui | Repin the Rust dependency in the workspace and native crate. `crates/native/src/pipewire_worker/sample_observation/stream.rs:467–525` consumes size, offset and stride. Check slice and video-stride conversions and retain bounded preview and group limits. Test explicit refusal for oversized observations. |
| adaptive-optics-simulations | Rebuild `test/satellite_graph.c:12–31` and its fixtures. Update package ranges, pinned profiles and runtime build inputs through their owners. Revalidate the same scientific inputs. No optical or calibration algorithm change follows from the ABI. |

#### WASM32 and the observation bridge

In pipewireao-gui `5eacde41a6b5` the native adapter owns the buffer loan.
Change `crates/native/src/pipewire_worker/sample_observation/parameters.rs:185–221`
from Int to Long for Size and Stride, and widen the stride input of
`capture.rs:570`. Keep buffer counts and masks at their current widths.
Check bounds before any conversion to `usize` or creation of a slice.

The browser uses `wasm32-unknown-unknown`. Its 32-bit pointers do not limit
a logical extent held in a 64-bit integer. Preserve the v5 bridge envelope's
32-bit **message** length and the 8 MiB restricted and 128 MiB full sample
budgets in `crates/bridge/src/backend/observation.rs:23–25`. Offer metadata
or a bounded preview for oversized products. Leave native pointers and FDs
on the host. Keep exact values in the binary codec. For any JavaScript API,
use BigInt or decimal strings beyond the safe Number integer range.

The 512 MiB checks in `crates/client/src/{artifact,file_transfer}.rs`,
`crates/bridge/src/files.rs` and `crates/native/src/{artifact_reader,rtc_adapter/codec,native_rtc/control/commands}.rs`
are separate admission policies. Coordinate any change with the RTC and
disk budgets. Retain bounded file transfer chunks (currently 256 KiB).

The B-001 Wasmtime check compiled the actual client `bridge_protocol.rs`
and `bridge_pod.rs` with Rust 1.101.0 for wasm32. One 72-byte message
containing a ParamBuffers Size Long round-tripped 2³², 2³² + 1, 8,334,959,616,
2⁵³ + 1 and 2⁶³ − 1 exactly. Checked conversion to wasm32 `usize` refused all
five. This verified the binary codec only. Browser rendering, native buffer
negotiation and bulk transport require separate tests.

**Device plugins.** Under `pipewireao-spa-plugin-*/spa/plugins/` the
Andor3, Aravis, EDT PDV, eGrabber (C++), FITS, FLISDK, Hamamatsu, Hermes and
Iris sources negotiate buffers. Also migrate ImageStreamIO `node.c` and ALPAO
`sink.c`, `bench-capture.c` and `fgn-command-normalization.c`. Synchronize
shared image-frame headers in the consumers using the plugin repositories'
source process. Update Meson header probes and pkg-config guards. Test both
small frames and explicit refusal at each device's maximum.

For HEART, inspect `heart/{source,sink,wfs-sink,dm-source,telemetry-node}.c`.
In particular `wfs-sink.c:932` and `telemetry-node.c:647` narrow chunk
offsets. Preserve the telescope packet and telemetry file formats.
`telemetry-format.c:134` and `telemetry-io.c:233` need checked adapter limits
where their own formats stay narrower. No WCC protocol change is implied.

**Device work outside the SDK tag.** The filtergraph-rs revision also contains
`crates/filtergraph-fgn/src/rdma.rs:15,87` and
`crates/filtergraph-fgn-bundle/src/device.rs:6,43` with 32-bit byte fields or
copy callbacks. PipeWireAO `codex/julia-device-algorithms` at `2fd9917c044e3`
adds `src/pipewire/{rdma,ndarray-rdma}.h`. PipeWireAO.jl
`codex/rdma-resident` at `d4f6804e719d` narrows capacities and copies in
`src/rdma.jl:15,109`. Migrate the paired APIs before integration or reject
oversize transfers explicitly at admission. Verify vendor transfer, indexing
and leading-dimension limits independently. Local host mapping proves none of
these device capabilities.

### B-001.7 · High · RTC admission, ownership and latency (B-005 and B-007)

Use the existing PipeWireAORTC `RTC-DEV-005` property and parameter paths.
Preserve the distinction between submission and observed activation.

| PipeWireAORTC source | Current limit or operation | Migration |
| --- | --- | --- |
| `src/control/runner_commands.jl:10`, `runner_codec.jl:30` | 512 MiB parameter ceiling including streamed declarations | Share a checked, configured admission policy. Keep the inline control envelope small. |
| `src/control/parameter_source.jl:39,251,348–355,407–409` | 512 MiB per payload and aggregate checks, signed 32-bit stride, two buffers | Check per-plane, per-pool, staged and total live bytes separately. Widen packed stride. Retain bounded source count. |
| `src/control/parameter_stream.jl:81–105,126,218–231`, `ext/calibration_capture.jl:100`, `ext/calibration_transport.jl:126`, `ext/latest_output.jl:93` | Negotiated receive buffers, mapped copy and capture limits | Migrate both endpoints. Replace the unchecked `Int64(data_map_offset(data)) + capacity(data)` at line 95 with checked containment. Verify stride and destination before copying. Preserve the MemFd shrink-seal check. |
| `src/deployment/artifacts.jl:15–16`, `src/graphs/runtime.jl:15`, `src/simulation/configuration.jl:24` | 512 MiB FITS and retained budgets, 256 MiB image limit | Review each independent file, decoded image and aggregate budget. Check the intended loading route before raising one. |
| `src/instruments/influence_functions.jl:2`, `src/calibration/acquisition.jl:22` | Separate 512 MiB influence and record caps | Preserve or configure per use case. These are policy limits. |

**Ownership and cost.** The source stages bytes at `parameter_source.jl:745,770`.
Its [release implementation](https://github.com/DarrylGamroth/pipewireao-rtc/blob/2149b376b3a3633d7523a999b5381adc6b417f9a/src/control/parameter_source.jl#L531)
dequeues, copies the entire payload, sets the chunk and queues it. Keep
`set_buffer_size!` in its existing sample units. The immediate attempt runs
under the thread-loop lock (830–845). The process and buffer-added callbacks
can retry (563, 599–600). Before enabling large live refreshes, account for
lock hold time, isolate the bulk copy from frame callbacks and measure
interference. A larger maximum must not silently authorize a GiB-scale copy
on a deadline-critical loop.

For the native chain, the [parameter handoff](../../src/modules/module-ndarray-filter-chain.c#L1056)
retains a pending loan per port while the serial owner prepares it. Preserve
the [graph transaction](../../doc/dox/internals/filter-graph-ndarray.md#L230)
and its bounded pending and retired state. Keep parameter buffers borrowed
for the declared interval. Release or requeue exactly once on success, error,
disconnect or cancellation. A retained pointer into a recycled pool is invalid.
When busy, reject or defer within the existing bound. Never accumulate an
unbounded backlog of matrices.

Budget physical storage by unique allocation. As an illustration, two shared
pool buffers plus a staging copy, active matrix and candidate matrix for the
full MORFEO example below require **6,426,325,568 bytes** using the measured
4.x layout. Mapping the same shared pages in two processes need not double
their physical cost. Add any distinct receiver, decoding, rollback, device,
pinned and scratch allocations. Recalculate with the new layout and negotiated
pool count. Actual peak memory requires measurement.

Prepare, validate, pre-fault and perform any device upload away from the
frame path. At cycle start adopt a complete plan without allocation, locks,
system calls or destruction. Record generation and first affected output
frame. On ambiguous confirmation read back the actual generation. Keep the
previous plan for rollback until all readers and asynchronous work finish,
then reclaim on the serial owner. On restart invalidate stale session tokens.

## Offline evidence

The [probe](buffer-abi-64.c) uses release headers on Linux x86-64. GCC 14.2
and Clang 19.1.7 gave identical output using both the source tree and the
installed 4.0.13+0 AVX-512 JLL headers (artifact `30ecd7c1d808b37cca1b2374d09954e8bcdaf2a6`).
It builds descriptors and computes layouts without
opening a core, mapping a large payload or calling a GPU. Reproduce on the
4.0.13 baseline headers from the repository root. The probe intentionally
checks the old overflow boundary.

```sh
out=$(mktemp -d)
git archive v4.0.13 spa/include src/pipewire | tar -x -C "$out"
cc -std=gnu11 -Wall -Wextra -Werror -isystem "$out/spa/include" -isystem "$out/src" \
  docs/review/buffer-abi-64.c -o "$out/probe"
"$out/probe"
# The temporary directory contains only the extracted headers and executable.
```

For the JLL check substitute the artifact's `include/spa-ao-0.2` and
`include/pipewire-ao-0.3` for the two include roots. The probe records
pre-migration behavior. After cutover the old overflow assertions belong
only to this historical baseline.

Each pair uses two buffers in one block, one packed plane, one Header record
per buffer and 64-byte alignment. Pair sizes include padding. The probe does
not cast payloads larger than `UINT32_MAX` into `spa_data`.

| F32 shape | Payload bytes | Pair bytes | First relevant constraint |
| --- | ---: | ---: | --- |
| 37 × 570 | 84,360 | 168,960 | Fits current size checks |
| 7,039 × 45,648 | 1,285,265,088 | 2,570,530,304 | Fits native layout. Exceeds RTC policy |
| 1 × 536,870,911 | 2,147,483,644 | 4,294,967,424 | Fits SPA Int. Pair exceeds `UINT32_MAX` by 129 bytes |
| 1 × 536,870,912 | 2,147,483,648 | 4,294,967,424 | Exceeds SPA Int |
| 1 × 1,073,741,824 | 4,294,967,296 | — | Exceeds current plane field |
| 45,648 × 45,648 | 8,334,959,616 | — | Metadata representable. SRTC stress case only |

`pw_map_range_init` with 4,096-byte pages accepts 4,294,963,200 bytes
at offset zero. Adding one byte or starting one byte into the page returns
`-EOVERFLOW`. A 32-bit capacity alone overstates the usable mapped size.

A `Long` size of 4,294,967,297 round-trips with the matching getter.
An optional `Int` getter returns zero fields and leaves the destination at
−1. An optional `Long` getter given `Int(4096)` does the same. This is
parser behavior. The probe does not claim the daemon allocated a wrong buffer.

## Delivery and acceptance gates

Use a coordinated major release. B-002 selects FGN 9 and client-node 7.
Reserve SDK 5 and ndarray filter events 6 subject to the versions available
at integration. Change the config version if its contract
changes. Keep a single supported ABI. Upgrade or roll back an entire deployment
as one unit, including cached Julia images, helper binaries and plugin paths.
Restart the private daemon and clients together. Verify loaded identities and
reject stale plugins before calling into their process methods.

| Gate | Required evidence before promotion |
| --- | --- |
| B-002 · headers and layout | Assert `sizeof`, `alignof` and `offsetof` on x86-64 and AArch64 against C, Rust and Julia. Test all allocation modes with alignment, zero and invalid shapes, a short final plane, multi-plane sums and checked arithmetic near the signed and host limits. No huge allocations for arithmetic cases. |
| B-003 · memory | Extend [test-mempool](../../test/test-mempool.c#L44) and [negotiation tests](../../src/tests/test-buffers-negotiate.c). Use a sparse object with markers before and after 2³¹ and 2³² and at its last byte. Map a small subview above 4 GiB. Test import, reuse, page boundaries, normal and huge-page fallback, failure and release. Verify no FD or mapping leak. |
| B-004 · protocol | Two processes on an isolated private core. Test both allocation directions, MemPtr relative offsets, MemFd/MemId, many planes and a pair crossing 4 GiB. Exercise small Longs, wrong types, malformed ranges, negative sizes, invalid IDs, stale peers in both directions and teardown mid-transfer. Assert refusal before first borrow. |
| B-005 · consumers | Rebuild SDK, plugins, generated bindings, graph runtimes, HIL, GUI and RTC from a clean prefix. Run the [native graph suite](../../.github/workflows/ndarray-graph.yml#L28), matching Julia and Rust fixtures and device-adapter software tests. Check an independent observer sees exact bytes, shape, stride, identity and generation. |
| B-006 · end to end | Exercise ordinary small frames, 512 MiB policy boundaries, 2³¹ and 2³² ± one element and exact boundaries. Cross each threshold independently for length, displacement and total allocation. Verify data at both ends, bounded backpressure, removal, reconnect and cleanup. Run sparse and fully populated cases separately. |
| B-007 · MORFEO | Publish one fully populated 7,039 × 45,648 F32 reconstructor against an independent command reference. Stage a second, switch at a cycle boundary, lose an acknowledgement, read back and roll back. Check zero mixed generations, stale updates, gaps and drops. Test at capacity, one candidate over budget, slow consumer, abort during preparation and owner restart. |

For B-007 record publisher submission to ready, ready to first active frame,
and frame arrival to command under steady state and refresh. Compare against
the same pinned 4.x small-frame workload and the selected profile's deadline,
rate and loss policy. Report sample count, median, p99, p99.9, maximum,
deadline misses, queue occupancy, allocation and copy counts, peak unique
resident and locked memory, faults and CPU placement. Record transfer and
device memory separately for GPU runs. Check cold, warm and rollback paths.
Hardware timing and memory headroom remain unqualified.

## B-002 · SPA layout

Implemented on top of `44409856d6d1` in the existing `codex/b-001-buffer-abi`
worktree on 2026-12-24. At the start of B-002 the only local changes were
the B-001 README link, this audit and its offline probe. The findings above
describe v4.0.13. The following results apply to the updated source.

| Gate | Evidence | State |
| --- | --- | --- |
| B-002.1 | [C layout assertions](../../test/test-spa-buffer-layout.c), [Rust plugin](../../spa/plugins/filter-graph/plugin_ndarray_example.rs), bindgen and [Julia layout check](../../test/test-spa-buffer-layout.jl) | Passed on both LP64 targets as described below |
| B-002.2 | [SPA allocator](../../spa/include/spa/buffer/alloc.h) and all 16 flag combinations, three slots, mixed alignment, empty and invalid input, short last plane, overflow and pointer bounds | Passed, including ASan and UBSan on x86-64 |
| B-002.3 | [Core allocation](../../src/pipewire/buffers.c), [negotiation](../../src/tests/test-buffers-negotiate.c), private-core and graph tests | Passed for ordinary buffers |

### Binary layout

All six records have 8-byte alignment. Offsets follow declaration order,
in bytes. `spa_chunk.reserved` occupies the final four bytes and is zeroed
during layout. Its stride is signed. The other widened byte counts are
unsigned. `spa_buffer` keeps its original pointers and counts.

| Record | Bytes in 4.0.13 → B-002 | B-002 offsets |
| --- | --- | --- |
| `spa_chunk` | 16 → 32 | 0, 8, 16, 24, 28 |
| `spa_data` | 40 → 48 | 0, 4, 8, 16, 24, 32, 40 |
| `spa_buffer` | 24 → 24 | 0, 4, 8, 16 |
| `spa_io_memory` | 16 → 24 | 0, 8, 16 |
| `spa_io_range` | 16 → 24 | 0, 8, 16 |
| `spa_buffer_alloc_info` | 80 → 80 | 0, 4, 8, 12, 16, 24, 32, 40, 48, 56, 64, 72 |

The allocator now measures each aligned plane from its actual prefix. In
4.0.13 a shared buffer with 8 metadata bytes and planes of 25 and 1 bytes
aligned to 8 and 64 needed 129 bytes. It reported a 128-byte stride. The
same calculation now yields a 192-byte stride. The test also uses a
57-byte first plane, which would expose the same error with 32-byte chunks.
`NO_DATA` preserves the supplied pointers without reserving payload.
The core propagates layout errors before publishing the array. It no longer
builds an unused stride vector. A request for 96-byte alignment fails with
`-EINVAL` in both shared and inline modes.

### Cache lines

A placement probe on CPU 12 used its reported 64-byte L1 data line, eight
shared slots starting at a 64-byte boundary, one 4,096-byte plane per slot
and 64-byte plane alignment. Each pair shows 4.0.13 → B-002. The prefix
contains padded metadata only. The chunk immediately follows it.

| Metadata | Prefix bytes | Chunks spanning two lines out of eight | Payload offset | Shared bytes per slot |
| --- | ---: | ---: | ---: | ---: |
| None | 0 | 0 → 0 | 64 → 64 | 4160 → 4160 |
| Header | 32 | 0 → 0 | 64 → 64 | 4160 → 4160 |
| Header + OpticalChopping | 40 | 0 → 8 | 64 → 128 | 4160 → 4224 |
| Header + AcquisitionIdentity | 72 | 0 → 0 | 128 → 128 | 4224 → 4224 |
| Previous row + ExposureTiming | 96 | 0 → 0 | 128 → 128 | 4224 → 4224 |
| Previous row + ReferenceTimestamp | 120 | 8 → 8 | 192 → 192 | 4288 → 4288 |

For an 8-byte-aligned chunk, starts at byte 40, 48 or 56 modulo 64 now
span two lines. The old record crossed only at 56. Individual aligned
64-bit fields stay within a line. At 40 the offset, size and stride still
fit together, while the flags move to the next line. At 56 even offset
and size use separate lines. The private descriptor array also grows
by 8 bytes per plane. With no metadata a one-plane skeleton grows from
64 to 72 bytes. Its base and stride determine which records share lines.

These are address measurements. Actual misses and false sharing depend
on the fields touched and the cores writing them. Keep natural alignment.
Before adding padding, compare producer and consumer handoff with the
deployed metadata, slot count and alignment under the B-007 timing plan.
A change to shared chunk placement must also update the remote reader.

### Validation and outstanding work

Linux x86-64 checks ran on housekeeping CPU 12 with GPU visibility disabled.
GCC 14.2 and Clang 19.1.7 ran the standalone C test. Clang also ran it with
address and undefined behavior sanitizers. AArch64 C and Julia ran under
QEMU 10.0.13. Julia 1.13.5 field offsets, alignment and sizes matched
the C output on both architectures. Rust 1.101.0 compiled the in-tree
plugin and the bindgen 0.73.2 layout assertions for both targets, with
AArch64 cross-compiled. This checks proposed layouts independently of
the installed bindings. The 8,334,959,616-byte shape and larger boundary
cases used arithmetic only.

The configured Meson build and separate C++ header test passed. All 40
selected buffer and graph tests passed, including
the C and Rust graph plugins, SPA, protocol, stream, filter, remote ndarray
and queue tests. The negotiation suite covered 256 ordinary combinations
plus metadata and failure cases. The C, retained C and Rust example plugin
entry points accepted ABI 9 and rejected 8 and 10. The strict graph ledger
check still reports 196 errors and 17 warnings, down from 197 and 18 with
the release ledger and specification. No new finding was added. Missing
links account for 156 errors. The ABI row records remaining qualification.

Reproduce from the repository root with an isolated runtime directory and
the test-built plugins. Use a fresh build directory outside the checkout.
On the measurement host start the shell with `taskset -c 12 bash`.

```sh
work=$(mktemp -d)
export CUDA_VISIBLE_DEVICES="" HIP_VISIBLE_DEVICES="" ROCR_VISIBLE_DEVICES=""
export XDG_RUNTIME_DIR="$work/run"
mkdir -m 700 "$XDG_RUNTIME_DIR"
unset PIPEWIREAO_REMOTE PIPEWIRE_REMOTE PIPEWIREAO_RUNTIME_DIR PIPEWIRE_RUNTIME_DIR
meson setup "$work/build" -Dauto_features=disabled -Dflatpak=disabled \
  -Dspa-plugins=enabled -Ddocs=disabled -Dexamples=disabled -Dtests=enabled
ninja -C "$work/build" -j1
ninja -C "$work/build" -j1 spa/plugins/filter-graph/libspa-filter-graph-ndarray-example-rust.so
meson test -C "$work/build" --no-rebuild -j1 --timeout-multiplier 3 --print-errorlogs \
  test-spa test-spa-buffer-layout test-pw-utils pw-test-buffers-negotiate \
  pw-test-protocol-native pw-test-stream pw-test-stream-buffer-return pw-test-filter \
  'spa-filter-graph-ndarray-*' 'pw-test-ndarray-*' pipewireao-queue-buffer-transfer \
  pipewireao-queue-remote-buffer-properties pipewireao-queue-remote-buffer-properties-lease \
  pipewireao-queue-remote-video-properties
meson test -C "$work/build" --no-rebuild -j1 pw-test-cpp
julia --startup-file=no --project=@stdlib test/test-spa-buffer-layout.jl
```

**Migration boundary.** FGN is now ABI 9. Client-node is version 7. The
server refuses mismatched client-node resources. Both directions of
`port_buffers` and `port_use_buffers` use checked SPA Longs for plane
`mapoffset` and `maxsize`. Parsing an Int directly into a widened field
would leave half the field unwritten. B-002 temporarily rejected mappings
above `UINT32_MAX` until B-003 widened the range helper.

B-004 completes the client-node protocol transition described below.
B-005 must regenerate bindings, migrate consumers and isolate the SDK.
Do not deploy this intermediate build. There is no end-to-end claim for
large buffers or hardware latency.

## B-003 · Memory pool and mappings

Implemented and tested 2026-12-24–25 on `codex/b-001-buffer-abi` in
`worktrees/b-001/PipeWireAO`. Baseline `44409856d6d1` included local
B-001 and B-002 work on 21 tracked and four untracked paths. The scope
is native Linux x86-64 allocation, local sharing and mapping.

| Gate | Implementation and evidence | State |
| --- | --- | --- |
| B-003.1 | [Memory ABI](../../src/pipewire/mem.h) and [range tests](../../test/test-mempool.c) cover page boundaries, zero, 2³¹, 2³², signed file limits, invalid alignment and overflow before publishing a range | Passed |
| B-003.2 | [Pool](../../src/pipewire/mem.c) allocation, sealing, sparse reads, page rounding, mapping reuse, hugetlb and ordinary fallback | Passed |
| B-003.3 | [Pool tests](../../test/test-mempool.c) exercise import by FD, block and pointer, tags, nonzero source offsets, truncated files, private mappings, release order and forced teardown | Passed |
| B-003.4 | [Negotiation](../../src/tests/test-buffers-negotiate.c), [stream and filter fixture](../../src/tests/test-wide-buffer-map.h) and [client-node range checks](../../src/modules/module-client-node/client-node.c) exercise aggregate sizes, partial failure, borrowed planes and refusal of unsupported displacements | Passed locally |

`pw_memblock.size`, `pw_memmap.{offset,size}`, `pw_map_range.{offset,size}`
and their API arguments are `uint64_t`. The LP64 records occupy 56, 64 and
24 bytes. The intra-page start, page size, IDs and tags remain 32-bit.
The helper accepts zero for sizing. A real mapping requires a nonempty
span. Check the logical end against `off_t` and `INT64_MAX` and the rounded
span against `SIZE_MAX` and `PTRDIFF_MAX`. A page may extend beyond EOF.
Only the logical file bytes may be accessed.

The pool checks `fstat` again before reuse. A view holds its block until
release. Imported views share the underlying mapping and keep the original
owner alive during normal unref. Explicit source-pool destruction invalidates
the borrowed FD while the imported address remains mapped until its last
view closes. Only matching mapping flags permit reuse. The old double-map
example was compiled out. `PW_MEMMAP_FLAG_TWICE` now consistently returns
`ENOTSUP`, including on a cache hit.

[Streams](../../src/pipewire/stream.c) and [filters](../../src/pipewire/filter.c)
use the [same plane mapper](../../src/pipewire/buffer-map.h). It records the
actual base and rounded length once during buffer setup. On failure it
unwinds mappings across planes and buffers, leaving caller-owned pointers
alone. No per-frame allocation was added.

### Sparse validation

The original allocation returned `EOVERFLOW` on the 45,648 × 45,648 F32
extent. The same probe now passes. It writes single bytes at zero, one byte
before, at and one byte after 2³¹ and 2³², and at the last byte. Independent
`pread` checks verified all eight markers. System-call traces confirmed
the following sizes.

| Operation | Observed result in bytes |
| --- | --- |
| Sealed MemFd | File length 8,334,959,616. Mapping and unmap length 8,334,962,688. Allocated storage from `st_blocks × 512` was 24,576. |
| Independent FD view | An 8,192-byte mapping started at 4,294,967,296. The requested data began one byte later. A second view reused the mapping across a page boundary. |
| Local negotiation | Five 1 GiB buffers with 32-byte chunks occupied 5,368,709,280. The fifth payload began at 4,294,967,456. Releasing the pool allocation kept the outstanding view valid. |
| Stream and filter | Both read and wrote an unaligned high window and a single 4,294,971,392-byte plane. Failure on a later plane or slot left no published partial buffer. |
| Huge pages | A sparse 4,294,967,313-byte request rounded to 4,297,064,448 with the 2 MiB hint. The wide hugetlb file was never fully mapped. A separate 2 MiB mapping verified readback at offset 4,097. |

An additional 32-cycle test requested 4 GiB + 17 bytes with a 1 GiB hint
on a host with zero 1 GiB pages. The 5 GiB hugetlb mapping failed with
`ENOMEM`. Each retry used the original length on ordinary pages. The test
checked seals, refused shrink, oversized imports, an unmappable allocation
and alternating source unref and forced destruction. The counts in
`/proc/self/fd` and MemFd mappings in `/proc/self/maps` returned to baseline
after every cycle, also under GCC and Clang sanitizers. The pool test
sources use `fcntl` and `mincore` to check closure and unmapping directly.

### Reproduction and limits

Use the [B-002 build and test commands](#validation-and-outstanding-work)
on housekeeping CPU 12 with GPUs hidden, then run the following additional
filter test and inspect the pool suite. The complete selection covers 42
Meson tests, including ordinary traffic on isolated private cores.

```sh
meson test -C "$work/build" --no-rebuild -j1 --print-errorlogs pw-test-filter-output-return
"$work/build/test/test-pw-utils" --filter-suite=pw_mempool
strace -f -e trace=memfd_create,ftruncate,mmap,munmap,pread64 \
  "$work/build/test/test-pw-utils" --filter-test=mempool_sparse
strace -e trace=ftruncate,munmap,pread64 "$work/build/src/tests/pw-test-buffers-negotiate"
```

The GCC 14.2 build passed all 42 tests. All nine pool cases passed with
AddressSanitizer and UndefinedBehaviorSanitizer in GCC and Clang 19.1.7
debug builds. GCC also passed the instrumented stream, filter and negotiation
tests at `-O1`. Clang passed the filter and negotiation cases. Clang ignores
the stream fixture's `-fwhole-program` flag and left two internal symbols
unresolved. At `-O1` GCC UBSan reported an object-size issue in the existing
[linker section scan](../../test/pwtest.c#L568) even with no matching suite.
The GCC debug pool run used `-O0`. An independent arbitrary-precision check
of `pw_map_range_init` matched all 27,600 edge and seeded random cases.

**B-003 boundary.** At this stage the client-node envelope used
32-bit shared offset and length fields and a signed 32-bit MemPtr
displacement. A direct check of `buffer_range` accepted an ordinary record
and rejected a high offset, excessive length, excessive displacement and
a short backing region. The local five-slot test uses an Int-sized request
for each slot. It does not exercise a multi-GiB transfer through a remote
port. B-004 below exercises the remote path.
Sparse tests establish addressability and ownership. They give no assurance
of resident capacity, full-matrix bandwidth or real-time latency.

## B-004 · Native protocol

The baseline is `44409856d6d1` plus the local B-001 through B-003 changes
(27 tracked and six untracked paths) on `codex/b-001-buffer-abi`.
Scope is the native transport and negotiation. B-005 owns the coordinated
SDK and external consumers. B-006 owns fully populated large payloads.

| Gate | Implementation and validation | State |
| --- | --- | --- |
| B-004.1 | Fixed, range, step and enum Longs, signed stride, absent properties, wrong types, negative size, duplicates and malformed choices from either peer | Passed in [negotiation tests](../../src/tests/test-buffers-negotiate.c) |
| B-004.2 | Both wire directions, invalid IDs, signed limits, short files, shared FD ownership, IO and activation ranges | Passed in [native decoder tests](../../src/tests/test-wide-buffer-protocol.c) |
| B-004.3 | Two processes on one private core, both allocators, high offsets, aggregate pools, abrupt teardown and reconnect | Passed in [remote test](../../src/tests/test-wide-buffer-remote.py) |
| B-004.4 | 4.0.13 client with new core and new client with 4.0.13 core | Both rejected before buffer setup |

### Protocol and deployment

Client-node v8 uses factory `client-node-v8`, events v2 and methods v1.
The old core can continue after a version warning. A distinct factory name
makes lookup fail in both directions. The constructor enforces the exact
interface version. The ndarray filter callback ABI is now v6.

ParamBuffers size and stride and the client-node byte fields use SPA Long.
Sizes and offsets must be nonnegative and their sum must fit `INT64_MAX`.
The plane reference carries a relative byte displacement for MemPtr or a
checked memory ID for MemId. IO records retain a bounded size and activation
records require the native layout. The FD broker carries shared memory
handles. Port Pods carry descriptors. See the [interface](../../src/pipewire/extensions/client-node.h)
and [native codec](../../src/modules/module-client-node/protocol-native.c).

### Sparse transport results

Ran on Linux x86-64 on CPU 12 with GPU visibility disabled. Each case used
separate producer and consumer processes and two slots on a private daemon.
Each normal case exercised both slots over four frames, including a full
span and a 16-byte tail view. The receiver checked chunk offsets, sizes,
signed strides and per-frame, per-plane byte markers around 2³¹ and 2³²
where in range, plus the last byte. MemFd checks also read the backing file
with `pread`. See the [stream fixture](../../src/tests/test-wide-buffer-client.c).

| Allocation | Bytes per plane | Planes per slot | Receiver observation |
| --- | ---: | ---: | --- |
| Core MemFd | 4,096 | 64 | Markers matched on every plane |
| Core MemFd | 2,147,487,744 | 1 | Second slot started at 2,147,495,936 and ended above 4 GiB |
| Core MemFd | 8,334,959,616 | 1 | Second slot started at 8,334,970,880 |
| Core MemPtr | 4,294,971,392 | 2 | Second plane displacement exceeded 4 GiB and second slot started at 8,589,943,040 |
| Producer MemFd | 4,294,971,392 | 1 | Each file used offset 4,294,967,419, including a 123-byte page displacement |

The 8,334,959,616-byte case uses the byte count of a 45,648 × 45,648 F32
array. The test touches sparse markers only. B-006 covers populated data,
memory pressure and bandwidth. B-007 covers scientific correctness and timing.

On a separate producer allocation the reader exited forcibly while holding
a checked buffer. After both endpoints exited, the Linux test checked the
daemon for open files or memfd mappings of at least 4 GiB. A new pair
exchanged 4 KiB frames on the same daemon.

### Reproduction

Use the [B-002 build commands](#validation-and-outstanding-work) with
`-Dbuildtype=debug` and the updated source. Run the following
from the PipeWireAO root with `build` pointing to the build directory.

```sh
ninja -C "$build" -j1
meson test -C "$build" --no-rebuild -j1 --print-errorlogs \
  pw-test-buffers-negotiate pw-test-wide-buffer-protocol pw-test-wide-buffer-remote
```

For the version check, build `44409856d6d1` separately with the same options.
For each pairing start `src/daemon/pipewire-ao` in a fresh, private
`PIPEWIREAO_RUNTIME_DIR` and run the opposite build's
`src/tests/pw-test-ndarray-filter-remote-client`. Set `PIPEWIREAO_REMOTE` to
`pipewire-ao-0` and point each process's `PIPEWIREAO_MODULE_DIR`,
`PIPEWIREAO_CONFIG_DIR` and `PIPEWIREAO_SPA_PLUGIN_DIR` at its own build's
`src/modules`, `src/daemon` and `spa/plugins`. Both clients exited 1 with
`unknown factory name` for the requested factory before streaming. Both
daemons stayed alive.

All 46 ordinary regression tests passed, covering SPA, pool, protocol, stream, filter,
discard, queue, ndarray and C/Rust graph tests. A second build compiled
the examples, PipeWire JACK, V4L2 and video converter. Other optional
adapters and external SDK consumers need their B-005 build checks.

## B-005 · SDK and consumers

2026-12-25 on `rtc`, Linux x86-64, CPUs 12–15, no GPU or sanitizers.
The native worktree stayed on `codex/b-001-buffer-abi` at `44409856d6d1`
with 105 tracked changes and nine untracked paths from the earlier stages.
The 23 missing sibling worktrees were restored clean at the revisions below
on `codex/b-005-sdk`. The archived aggregate plugins checkout remains unchanged.
Only the B-001 worktrees and local validation outputs are involved.

### Local ABI cutover

| Interface | Decision |
| --- | --- |
| SDK | PipeWireAO 5.0.0, SONAME `libpipewire-ao-5.0.so.5`, pkg-config `libpipewire-ao-5.0` and `libspa-ao-5.0`. Header, module and SPA search directories use 5.0. The client-node factory is v8, ndarray filter events v6 and FGN v9. Rebuild all participants together. |
| Julia | PipeWireAO_jll 5.0.0+0 and PipeWireAO.jl 0.10.0. Clang.jl 0.19.3 regenerated the ABI from the SDK. Long sizes and strides round-trip through choices. An explicit MemFd mapping validates the backing extent and retains the page displacement for unmapping. |
| Rust | PipeWireAO-rs 0.12.0, generated sys crates, FGN mirror, shared plugin core and GUI use the same layouts. Host views must fit the host slice range. The separate 32-bit device API rejects oversize transfers before driver loading. |
| Applications | HIL's C helper and Julia FFI agree on byte counts. The graph publisher and RTC use wide packed strides. SPA metadata sizes, counts, rate components, axes, header offsets, HEART telemetry files and WCC packets keep their own contracts. The GUI negotiates Long fields while enforcing its preview limits. WASM receives bounded bridge messages. |

The CLI, codec and source share a checked F32 extent calculation.
`PIPEWIREAO_RTC_PARAMETER_BYTES` defaults to 512 MiB for a payload and for
aggregate staging. `PIPEWIREAO_RTC_PARAMETER_LIVE_BYTES` defaults to 1536 MiB
for staging plus the two requested pool buffers. Configure both in every
participating process before startup. These estimates do not measure resident memory. Inline controls, file limits and retained graph
budgets are independent. No live large-copy or latency qualification follows
from changing either setting. This separation applies to all instruments.

### Verification

Debug Meson prefix and four separately staged release builds. GCC 14.2,
Meson 1.7.0, Rust 1.101.0, Julia 1.13.5, BinaryBuilder 0.6.6. The local
release builds used GCC on Debian 13 and the AArch64 cross compiler.
BinaryBuilder generated the wrappers. The untagged x86 entry reuses the
baseline build. Verified SHA-256 and Git tree hashes, ELF architecture,
SONAME, version and mapping/filter exports. The first standalone daemon
launch failed to locate its library without `LD_LIBRARY_PATH`. Added a
relative runpath to the packaged consumers and regenerated the JLL.
All x86 daemon variants then printed 5.0.0 with no library path override.
Julia loaded the AVX-512 artifact. AArch64 was inspected offline only.
The full HIL, graph, RTC and satellite runs preceded the packaging fix. The
client library stayed byte-identical. Rechecked the final archives in a fresh
Julia environment, regenerated the JLL with no differences and reran the
bindings, private-core exchange, observer, old-library rejection and live
diagnostic checks. The complete RTC service was outside this run.

| Exercised path | Result |
| --- | --- |
| Native tests from B-004, including the graph CI selection | 46 passed, including sparse cross-process transfers beyond 4 GiB. |
| PipeWireAO.jl | 2,941 suite checks, two retired-library rejection checks, 136 prepared private-core checks and 35 independent observer checks passed. An unaligned window at 2³² + 17 rejected a file one byte short, then mapped and wrote the last byte. |
| Independent observer | Eight 2×3 U8 frames through a native filter. The sink checked the negotiated shape, six distinct bytes, three-byte stride, sequence, acquisition identity and generations above 2³². The process-wide allocation counter reported 112–128 bytes during concurrent traffic. A full allocation sample found zero in the measured call. The test now checks the callback task with a positive allocating control and passed three consecutive runs. |
| Graph and HIL | FilterGraphPipeWire 3,840 checks and 53 private diagnostic checks passed. The live diagnostic run logged two xruns on housekeeping CPUs. HIL ran 3,510 checks, including command adoption, held calibration and managed CPU workers. |
| RTC | The access module built against the clean prefix. Parameter ndarray, FITS and calibration capture passed 83, 33 and 152 checks respectively. A 2³² + 4 byte stream declaration was admitted only under an explicit larger budget. The test did not allocate that payload. |
| Rust | Bindings 118 checks and example builds, FGN and bundle 89 checks, algorithm declarations nine, device-size refusal one, shared core 37. Native GUI 257 passed and 19 ignored. Bridge 139 passed and three ignored. Workspace all-targets check and WASM32 client check passed. |
| Native adapters | 68 Meson software tests passed across the core and 12 adapter repositories, including 12 HEART checks. Iris used its CI-pinned 0.2.4 Debian package extracted privately. No physical vendor qualification. |
| Simulation fixture | 748 checks comparing the CPU reference with Julia and the native C host loading the Rust FGN bundle for Float32 and UInt16 inputs. The resolved AOC 0.18.10 lacks the fixture's experimental SatelliteSpots module. Loaded the unmodified local module from the 0.18.2 satellite study into the validation process only. This does not establish a clean registry-only simulation install. |

### Reproduction and remaining gates

Use the local `worktrees/b-001/sdk5-artifacts` instructions for the four
archives, generated JLL, toolchain, commands and validation environment.
The native input fingerprint is SHA-256
`aeaafbe722108642269bacf05c8d0767bfb0b7bb86e05bbab8c45f5eff773f61`
over `git diff --binary HEAD -- meson.build spa src` followed by
`src/pipewire/buffer-map.h`. The untracked B-004 test fixtures are separate.

This is a local integration result. JLL downloads are local file URLs.
Cargo paths point to the sibling Rust checkout. Publish coordinated source
revisions and portable artifacts, update CI pins, and check clean installs
before rollout. The separately developed RDMA branches remain outside this
SDK cohort. B-007 owns MORFEO load, scheduling and interference measurements.

## B-006 · Populated transfers and recovery

**Passed on Linux x86-64.** The final populated run on `rtc` verified 85
publications in 35 cases on one private daemon. The producer and reader
exchanged 97,710,645,236 payload bytes (91.00 GiB) through two shared MemFd
slots. The reader checked every 32-bit word, including the guards around
short chunks, for 110.50 GiB of plane data before loan rechecks. No payload
mismatches, unexpected loans or surviving pool references were observed.
The separate sparse run and five other native regression tests also passed.

### Coverage

For each T of 512 MiB, 2 GiB and 4 GiB, the
[driver](../../src/tests/test-wide-buffer-remote.py) tested T − 4, T and
T + 4 bytes. One element is a little-endian Float32. The
[clients](../../src/tests/test-wide-buffer-client.c) checked the negotiated
shape, element type, row-major layout, capacity, slot coordinates and file
identity. The reader checked chunk offset, size and stride, inverted the
frame-specific sequence at every word and used `pread` to cross-check the
first and last payload words at their absolute file positions.

| Varied quantity | Quantities held fixed for the three values | Result |
| --- | --- | --- |
| Full frame length | Slot 1 starts at T + 4096. Pool size is 2 × (T + 4096). | Both complete frames passed at all nine lengths. |
| Slot 1 `mapoffset` | 4096-byte frames in a T + 8192 byte file. Slot 0 starts at zero. | Both processes saw all nine requested offsets, including 4,294,967,300. |
| MemFd file length | Each slot spans T/2 − 4 bytes. Slot 1 follows slot 0 immediately. | Exact file sizes passed, including 4,294,967,292, 4,294,967,296 and 4,294,967,300 bytes. |
| `spa_chunk.offset` | 4096 valid bytes in a T + 8192 byte plane. | All nine views passed with the entire enclosing plane written and verified. |

The first three scans use producer-allocated files with filled gaps and
tails. The chunk and recovery cases use core allocation. Backing blocks
covered the whole file in each of the 39 pools. The largest file was
8,589,959,168 bytes. The smallest sampled host `MemAvailable` after a pool
was filled was 17.73 GiB. These are file allocation and host headroom
observations. They do not establish locked memory or peak resident usage.

**Backpressure and recovery.** At 4 KiB and each T + 4, the reader retained
both loans. Two batches of eight producer dequeues separated by 50 ms
returned no buffer in every case (64 attempts total). The pool stayed at
two slots. The reader rechecked slot 0 and returned it. Only slot 0 was
reused, and slot 1 still matched on recheck. The test killed the reader
while it held the replacement frame. The producer removed both buffers
and returned to paused state. The same producer and daemon then accepted a
new reader on a distinct pool and delivered the next two frames.

For all 39 generations, after reader exit and before further allocation,
the daemon and still-live producer had no FD or mapping for the old
device/inode in `/proc`. The daemon returned to its baseline FD count after
every case, delivered final 4 KiB frames and removed its socket at shutdown.

**RTC admission.** The sibling `pipewireao-rtc/test/test_parameter_ndarray.jl`
passed 113 checks on Julia 1.13.5 with the B-005 SDK. The default 512 MiB
payload policy and explicit 2 GiB and 4 GiB limits admitted T − 4 and T,
and rejected T + 4. Admitted stream descriptors round-tripped in under
1024 control bytes. The source check allowed storage for staging and two
slots. Production limits are unchanged. These are RTC codec and admission
checks. The populated data path above uses native clients.

### Cost of filling and checking the two exact-length frames

| Bytes per frame | Fill, both slots | Verify, both slots | Fill GiB/s | Verify GiB/s |
| ---: | ---: | ---: | ---: | ---: |
| 536,870,912 | 305.9 ms | 93.3 ms | 3.27 | 10.72 |
| 2,147,483,648 | 1163.7 ms | 372.7 ms | 3.44 | 10.73 |
| 4,294,967,296 | 2262.5 ms | 707.9 ms | 3.54 | 11.30 |

These are single-run CPU observations from the exact-length cases. Rates
divide 2T by summed unrounded `CLOCK_MONOTONIC` intervals for each operation.
Fill includes first writes to fresh pages. Verification includes the two
file reads per frame. Neither interval includes queueing or scheduling
between processes. Keep bulk preparation outside the frame callback.
B-007 still needs to measure live MORFEO activation and interference.

### Reproduce B-006

Used existing `worktrees/b-001/PipeWireAO` at `44409856d6d1` on
`codex/b-001-buffer-abi` with 110 modified and nine untracked paths, and
`worktrees/b-001/pipewireao-rtc` at `2149b376b3a3` on `codex/b-005-sdk` with
23 modified paths at entry. The native input fingerprint above was unchanged.
Only the two B-004 test fixtures, this record and the existing RTC test
changed for B-006. GCC 14.2.0, Meson 1.7.0 and Python 3.13.5 ran on CPUs
12–15 with GPU visibility disabled and `b_sanitize=none`.

Use the [B-002 environment and setup](#validation-and-outstanding-work) from
the PipeWireAO root with `-Dbuildtype=debugoptimized`. On `rtc` set affinity
with `taskset -pc 12-15 "$$"` first. The populated sweep is opt-in and
serial. Check the host and cgroup memory budget first. The driver requires
Linux `/proc` and checks host `MemAvailable` for the next pool plus 8 GiB.

```sh
build="$work/build"
meson test -C "$build" -j2 --print-errorlogs \
  pw-test-wide-buffer-protocol pw-test-wide-buffer-remote \
  pw-test-buffers-negotiate pw-test-stream pw-test-stream-buffer-return \
  pw-test-ndarray-filter-chain-buffer-removal
PIPEWIREAO_CONFIG_DIR="$build/src/daemon" \
PIPEWIREAO_MODULE_DIR="$build/src/modules" \
PIPEWIREAO_SPA_PLUGIN_DIR="$build/spa/plugins" \
LD_LIBRARY_PATH="$build/src/pipewire" \
  python3 -u src/tests/test-wide-buffer-remote.py \
    "$build/src/daemon/pipewire-ao" "$build/src/tools/pwao-link" \
    "$build/src/tests/pw-test-wide-buffer-client" --populated
```

For the RTC check use the local B-005 `sdk5-artifacts/setup.jl` environment
and run `julia --startup-file=no --project="$env" --threads=3,0 -g0 test/test_parameter_ndarray.jl`
from the sibling RTC root. RTC requires Julia 1.13 or later.

## Review inputs

Review date 2026-12-24. The review branch is `codex/b-001-buffer-abi` under
`worktrees/b-001/PipeWireAO`. The starting tree and the 26 detached sibling
audit worktrees were clean. The source checkouts with existing changes were
PipeWireAO `master` (6 paths), pipewireao-spa-plugins `main` (1),
JuliaFilterGraph and filtergraph-rs `codex/starlite-dm13107` (22 and 28)
and AdaptiveOpticsSimPipeWireHIL `main` (5). Those edits are outside the
review. The SDK release was chosen over the older local native master.
Detached sources below are identified by commit, independent of branch tips.

| Repository or group | Audited Git revisions |
| --- | --- |
| PipeWireAO and PipeWireAO_jll.jl | `44409856d6d1` (v4.0.13), `c653220362c6` (4.0.13+0) |
| PipeWireAO.jl and pipewireao-rtc | `1cee05435d0c` (0.9.10), `2149b376b3a3` (0.10.2) |
| PipeWireAO-rs, JuliaFilterGraph, filtergraph-rs | `0897f4137df5`, `965238a11b89`, `ce0951ae1138` |
| AdaptiveOpticsSimPipeWireHIL, adaptive-optics-simulations, pipewireao-gui | `2c221c7f6efb`, `2dc854ae441c`, `5eacde41a6b5` |
| pipewireao-spa-plugins-core and pipewireao-spa-plugins catalog | `6bb95ba397ce`, `d81e952a52a6` |
| `pipewireao-spa-plugin-*` | alpao `bf663c6a6b59`, andor3 `9c2462675033`, aravis `fdd01dac54bb`, edtpdv `04b23be2b4d7`, egrabber `d72d94d901b3`, fits `e1bceb0bb130`, flisdk `178d974abf02`, hamamatsu `ae921e7f866f`, heart `1586bdfc776b`, hermes `7ddfa85ba4d0`, imagestreamio `3e667a0081df`, iris `8bf9f435b5e7` |
| Boundary checks | AdaptiveOpticsCalibration `acb7783f921f` and AdaptiveOpticsSim.jl `1bf6e413b7ee` have no direct SPA plane access in the scan. The wireplumber checkout `9fbe964c5815` targets system PipeWire in `meson.build`. Keep it outside the AO ABI rollout. |

For a reproducible native file inventory, run these searches against the
release commit. They return 75 and 184 candidate files respectively, with
overlap. The inventory includes tests and optional modules.
Some hits require no edits. Follow type aliases, assignments and helper
calls beyond these lexical matches.

```sh
git grep -lE 'SPA_PARAM_BUFFERS_(size|stride)' v4.0.13 -- '*.h' '*.c' '*.cpp' '*.rs'
git grep -lE '\b(maxsize|mapoffset|spa_data|spa_chunk|pw_map_range|pw_memblock|pw_memmap|pw_client_node_buffer|pw_ndarray_filter_buffer|spa_fgn_graph_port_info)\b|SPA_PARAM_BUFFERS_(size|stride)' \
  v4.0.13 -- '*.h' '*.c' '*.cpp' '*.rs'
```
