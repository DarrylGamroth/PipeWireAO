\page page_filter_graph_ndarray Filter Graph Ndarray proof of concept

# Filter Graph Ndarray proof of concept

Status: active proof-of-concept contract

Review date: 2026-08-28

## Scope

The proof of concept implements a synchronous graph of typed ndarray plugins.
The graph host is C. Plugin libraries may be implemented in C, Rust, or another
language that can export the versioned C ABI in
`spa/filter-graph/ndarray-plugin.h`.

The proof of concept establishes the plugin ABI, loader, graph validation,
intermediate buffer ownership, typed property routing, synchronous graph
execution, and a `pw_filter` adapter. The adapter exposes the composite as one
PipeWire node and translates external graph ports to ordinary SPA ndarray
Format, Buffers, and Meta parameters.

## Mapped DMA-BUF transport on Linux

Set `pipewireao.ndarray.mapped-dmabuf = true` in the ndarray filter-chain
module arguments or in the client configuration's `filter.properties` before
creating an ndarray filter. The default remains MemPtr and MemFd. Enabling
this option adds DMA-BUF to the allowed types on data ports. A peer must
supply linear, CPU-mappable buffers. Check the negotiated type on each link.
Parameter ports keep their existing allocation rules.

Supply one plane with a fixed mapping and a readable input or read/write
output. Use a separate allocation for every output. Finish peer writes before
handoff and wait for publication before reading results. The host polls the
implicit fence without waiting and brackets each callback with Linux DMA-BUF
cache synchronization. Deferred submission consumes the input during submit.
Completion reacquires the outputs and releases them before publication.
Synchronization failure is a transport error and suppresses publication.
Exporter ioctls can sleep. Qualify the exporter and scheduling before RTC use.

Explicit sync timelines and device-only memory are unsupported here.
GPUDirect RDMA needs a separate device-address interface, a matching exported
allocation, peer completion and CUDA visibility ordering. Never pass a CUDA
device address to the host pointer interface.

## Vocabulary

FGN follows PipeWire filter-chain terminology wherever the two graph hosts
share a concept:

- A **plugin library** exports one `spa_fgn_plugin` descriptor registry.
- A **descriptor** is selected by the configured node `label` and describes
  one loadable plugin.
- An **instance** is constructed from that descriptor and owns plugin state.
- A graph contains **nodes**, **ports**, and **links**. Each node owns one
  plugin instance.
- A **property** is a typed low-rate value exposed through `SPA_PARAM_PropInfo`
  and `SPA_PARAM_Props`. The node `props` object supplies initial runtime
  property values. This differs deliberately from the audio filter chain's
  `control` object because FGN values are typed properties, not control ports.
- A **parameter port** carries a sparse large ndarray update. It is not a
  scalar property or a per-frame data port.
- A Calculon **algorithm** and its **plan** remain scientific-layer concepts.
  The FGN adapter exposes an algorithm as a plugin without renaming the
  scientific contract.

The terms algorithm, plugin library, descriptor, instance, and node are not
interchangeable at the FGN boundary. A filter is a graph role, while an
operation remains a mathematical or scientific action inside an algorithm.

## Normative contract

This document and `spa/filter-graph/ndarray-plugin.h` are the normative
authorities for the FGN ABI and graph host. Uppercase requirement terms use the
meanings defined by BCP 14 (RFC 2119 and RFC 8174). There is no admitted
latency target yet; real-time requirements below constrain mechanism and
steady-state allocation rather than claiming a percentile latency.
Implementation and verification status is maintained in
`filter-graph-ndarray-traceability.toml` beside this document.

### FGN-ABI-001 — Versioned C boundary

A plugin library MUST expose the exact ABI version requested by the host and
use only the declared C-layout structures, fixed-width scalar fields, pointers,
and callbacks across the shared-library boundary. Descriptors, port arrays,
formats, shapes, descriptor strings, property descriptors, choices, and their
strings remain valid until instance cleanup or library unload as documented in
the public header. A plugin whose immutable registry or language runtime has
process lifetime MUST set `SPA_FGN_PLUGIN_FLAG_RETAIN_LIBRARY`. The host MUST
then keep that library mapped until process termination. Such a plugin MUST
bound retained registry state per mapped library, not per graph or instance.

ABI v9 uses the 64-bit SPA buffer layout. The host MUST reject ABI v8 even
when the descriptor has the same size. The data and chunk records reached
through a buffer pointer have changed. See the [layout tests](../../../test/test-spa-buffer-layout.c).

Descriptor growth MUST be append-only and gated by `struct_size`. The host
MUST accept ABI-v9 descriptors with the original descriptor prefix ending
after `process()` and MUST only read a tail field when its complete size fits.
The process-thread preparation and prepared-metadata callbacks are optional.
The ABI-v9 `process_flags` field is optional and defaults to zero when absent.
The host MUST reject descriptors that advertise unknown bits in that field.

### FGN-FORMAT-001 — Exact per-port ndarray meaning

Each port format MUST identify its element type, packed layout, positive exact
shape, optional rate, and optional versioned scientific schema. A non-null
schema MUST be a nonempty string and MUST identify the complete scientific
meaning needed to interpret the payload, including its quantity, coordinate
or axis meanings, and logical ordering. All strings and shapes are immutable
plugin-owned instance data that remain valid through instance cleanup. Graph
creation MUST compare every field exactly, including the presence and value of
schema, and reject an otherwise structurally compatible link whose schema
differs.

Different scientific interpretations of the same structural ndarray MUST use
distinct versioned schema identifiers. Schema changes therefore require graph
reconstruction and SPA format renegotiation; they MUST NOT be accepted through
a runtime property or parameter update. Device identity, calibration
generation, and other provenance that does not change payload interpretation
belongs in construction configuration, parameters, or buffer metadata.

Verification intent: inspect the ABI-v7 C and Rust layouts; accept equal
optional schemas; reject schema mismatch and presence mismatch; and verify SPA
schema projection, validation, and duplicate-key rejection.

The shared `spa_format_ndarray_ext_build_choices_schema()` helper in
`spa/param/ndarray-utils.h` constructs both Format and EnumFormat PODs from a
size-bounded `spa_ndarray_info`, optional choices, and an optional exact schema
string. The ndarray filter and FGN adapter use this helper with fixed values.
A null schema or absent rate omits its property. Schema meaning and nonempty
schema validation remain the port owner's responsibility. Existing builders
delegate to this helper with a null schema. Failed construction returns null
and sets `errno`; insufficient builder capacity reports `ENOSPC`. Encodings
whose object body reaches `SPA_POD_MAX_SIZE` report `EOVERFLOW`. Shape and
choice counts are bounded before their arrays are traversed, schema scanning
is bounded by that same limit, and the completed POD must pass
`SPA_POD_IS_VALID`. A failed construction may advance the builder.

### FGN-CONFIG-001 — Construction configuration boundary

A node `config` value MUST be an object in PipeWire's relaxed SPA JSON syntax.
Before `instantiate()`, the graph host MUST recursively canonicalize that
object to standard JSON, including quoted keys and strings, colons, and
commas. A missing `config` value MUST be passed as the standard JSON object
`{}`. Construction-only and graph-rebuild values MUST travel through this
pre-instantiation configuration boundary; the initial node `props` object MUST
NOT be used for either class.

### FGN-LIFE-001 — Callback concurrency and ownership

The host and plugin MUST follow this callback matrix:

| Callback family | Calling context | May overlap `process()` | Borrowed data lifetime |
|---|---|---:|---|
| instantiate, cleanup | serial lifecycle owner | no | config only for instantiate; executor interface through cleanup |
| port and property enumeration | serial admission owner | no | returned descriptor storage lives with instance |
| get property | serial control owner | yes | returned string through callback return and immediate POD copy |
| prepare properties | serial control owner | yes | assignments and strings only for prepare call |
| commit properties | data-loop owner at graph-cycle start | no node processing has begun | prepared object transfers to plugin |
| discard properties | serial control owner | yes | prepared object consumed by callback |
| prepare/discard parameter or parameter set | serial parameter owner | yes | input buffers only for prepare call |
| commit parameter | serial parameter owner, or data-loop owner for a graph transaction | legacy serial commit may overlap | prepared object transfers to plugin |
| adopt parameter set | data-loop owner at graph-cycle start | no node processing has begun | none |
| activate, deactivate, reset | serial lifecycle owner | no | no retained host data |
| prepare process thread | exact data-loop owner after activation | no | no retained host data |
| property revision | control and data-loop observers | yes | none |
| process | data-loop owner | one data-loop caller | buffers only for process call |

A plugin copies any string, buffer content, or other borrowed input retained
after its callback returns. The host serializes control callbacks with one
another but does not lock the data loop; every control/data publication
therefore uses an explicit release/acquire or stronger protocol.

After activating the executor and plugin instances, the host MUST invoke every
present `prepare_process_thread()` callback on the exact coordinator that will
subsequently call `process()`. This lifecycle callback MAY allocate, compile,
take locks, touch pages, adopt a language-runtime thread, and synchronously
enter persistent helper lanes. The graph MUST reject processing with
`-EAGAIN` until all requested callbacks succeed. The PipeWire adapter MUST
schedule the callback on the filter data loop rather than assuming its state
listener is the process owner. A plugin that requires thread identity MUST
reject `process()` from a different thread. Deactivation invalidates the
preparation and the next active interval MUST prepare again.

### FGN-BUF-001 — Buffer admission and completion

Before invoking a plugin, the host MUST admit exactly one data plane per
connected buffer, verify offset and extent arithmetic against `maxsize`, verify
element and known-metadata alignment, reject duplicate metadata types, and
reject overlap among data, chunk, metadata, input, and mutable output regions.
Mutable output regions MUST also be disjoint from the caller's outer input and
output pointer arrays and from every graph-owned plugin-facing buffer array.
The admitted limits permit at most 16 metadata entries and 4096 total
metadata bytes per buffer. A plugin MUST preserve the supplied output offset,
leave output size zero until processing succeeds, publish the exact completed
size only after success, and leave size zero on failure. An output marked
`SPA_FGN_PORT_FLAG_CONDITIONAL` MAY also leave size zero on success. The host
MUST treat that result as an absent artifact rather than an empty ndarray and
MUST retain an unpublished external output buffer for a later graph cycle.

Verification intent: exercise nonzero output offsets, shared descriptors with
shifted chunks, misaligned data, excessive and duplicate metadata, metadata
aliasing, and a plugin failure after output admission.

### FGN-SCHEMA-001 — Descriptor admission

The graph host MUST reject a plugin descriptor surface before activation when
IDs or names are duplicated, required names/descriptions/units are empty, a
descriptor, port, or property local name exceeds 255 UTF-8 bytes, flags are
unknown or contradictory, scalar kinds disagree, a range is unsupported or
invalid, a default violates its constraint, or choice names or values are duplicated.
The name limit keeps configured and namespaced lookup lossless. Boolean and
string descriptors do not use ordered ranges. One graph admits at most 1024
nodes, 4096 links, and 1024 external ports per direction. One node admits at
most 1024 ports and 4096 properties; one property admits at most 1024 choices,
and one transaction admits at most 4096 assignments per node.

### FGN-PROP-001 — Failure-atomic preparation

`spa_fgn_graph_set_props()` MUST parse its complete namespaced Props structure,
and an initial node `props` object MUST parse its complete local property
object. Both paths reject malformed/trailing/duplicate/unknown/non-runtime
values and prepare every affected plugin instance before publishing any of
them. A preparation failure discards every prepared object and leaves the
active and pending graph transaction unchanged.

### FGN-PROP-002 — Graph-cycle publication

One successfully prepared non-empty graph property transaction MUST occupy a
bounded pending slot and return `-EBUSY` while that slot or its unreclaimed
retired transaction is unavailable. At the beginning of one later graph cycle,
the data-loop owner publishes every affected plugin instance before processing
any node, so one cycle cannot observe a transaction on only a subset of its
affected nodes. An empty transaction succeeds without occupying the slot.
Initial runtime properties MUST be prepared by the admission owner into this
same bounded pending transaction and committed at the first process boundary.
The admission owner MUST NOT call `commit_props()` directly.

### FGN-PROP-003 — Prepared-object lifetime

A plugin `prepare_props()` callback MUST return a self-contained prepared
object or an error and copy every string it retains. `commit_props()` consumes
that object without failure, allocation, blocking, destruction, or unwinding;
`discard_props()` consumes an unpublished object on the control path.

### FGN-PROP-004 — Property observation

The host MUST validate the type and descriptor constraint of every value
returned by `get_prop()` before building `SPA_PARAM_Props`. A plugin brackets
an externally visible change by advancing a monotonic 64-bit revision from an
even stable value to odd for the complete duration of every observable
mutation and then to a greater even value. Overlapping writers MUST keep the
revision odd until all writers complete. The graph rejects an
odd or changed control snapshot, reports one bounded process change flag, and
the PipeWire adapter retries and publishes the snapshot outside the data loop.

### FGN-PARAM-001 — Failure-atomic ndarray parameter preparation

`spa_fgn_graph_set_parameters()` MUST accept a non-empty bounded set of unique
external parameter input ports, validate every buffer before scientific
preparation, group assignments by plugin instance, and invoke each affected
instance's `prepare_parameters()` callback exactly once. One local callback
MUST compose all of its assignments into one complete private replacement.
The host MUST prepare every affected instance before publishing any of them.
If validation or preparation fails, it MUST discard every prepared token and
leave active and requested plans unchanged.

`spa_fgn_graph_update_parameter()` MUST use this transaction path when the
descriptor exposes the batch callbacks. Descriptors without those callbacks
MAY retain the legacy single-parameter publication behavior. One transaction
admits at most 4096 assignments.

Verification intent: replace two calibration planes on one node without an
observable mixed plane, reject duplicate ports and inconsistent scientific
preparation, and discard an already prepared first node when a later node
rejects its assignment.

### FGN-PARAM-002 — Graph-cycle ndarray parameter publication

One successfully prepared graph parameter transaction MUST occupy one bounded
pending graph slot and return `-EBUSY` while that slot or its unreclaimed
retired transaction is unavailable. At one later graph-cycle start, the data
loop MUST publish every affected instance and then invoke every affected
instance's `adopt_parameters()` callback before processing any node. Commit
and adoption MUST be bounded, non-failing, allocation-free, lock-free,
destruction-free, syscall-free, and unwind-contained. Prepared and retired
tokens MUST be destroyed only on the serial control path.

This guarantee is a coherent graph-cycle plan change. It does not roll back
algorithm state if numerical processing later fails.

Verification intent: update parameters on two linked nodes, verify that the
next output uses both replacements, observe deterministic backpressure, and
verify that a failed multi-node preparation preserves both active plans.

### FGN-EXEC-001 — Synchronous acyclic artifact execution

One graph process call MUST execute ready nodes in topological order. The host
MUST reject a directed cycle. A connected output and input MUST have the same
exact specified rate. All external per-call data inputs MUST share one
activation rate, and all specified data inputs on one node MUST match. An
output MAY differ from its node's input rate only when that output is declared
conditional. This explicit rate transition describes artifact cadence; the
host MUST NOT imply resampling, interpolation, or a hidden time-domain
conversion.

The module option `graph.rate=N/D` specifies a positive rational media rate
in Hz for external data ports whose plugin format omits a rate. The adapter
MUST offer the reduced fraction and accept equivalent positive fractions on those ports. Sparse parameter
ports and ports with explicit plugin rates MUST keep their declared formats.

A plugin with a conditional output MAY successfully defer that artifact by
leaving its completed size zero. The host MUST skip a downstream node whose
required input is absent and MUST leave that node's outputs absent. An optional
downstream input MUST receive a null buffer for the absent artifact. The host
MUST still invoke independent ready branches in the same graph cycle. A
non-conditional output MUST be complete whenever its node succeeds.

The outer PipeWire adapter MUST publish only completed external outputs. It
MUST retain, without publishing or recycling, the caller-owned buffer assigned
to a deferred output until that output completes or processing fails. A graph
failure MUST publish no external output for that call. Because returning an
output buffer through the PipeWire output queue is itself publication, the
adapter MUST retain dequeued outputs until filter error teardown returns their
ownership.

A feedback decomposition therefore requires an explicit unit-delay operation
with specified initial value, state, metadata, reset, and failure behavior.
No such operation is admitted in this proof of concept. A scientific
operation that requires feedback MUST remain atomic until that operation and
its equivalence evidence exist.

Verification intent: reject a two-node cycle and a link with unequal specified
rates; admit a node whose input and output rates differ; defer its conditional
output over several calls; prove that required consumers are skipped and are
invoked exactly once when the artifact completes; and prove external-buffer
retention and cleanup in the PipeWire adapter.

### FGN-FAIL-001 — Processing failure and rollback boundary

The host MUST validate the complete external buffer set before invoking any
plugin. If a plugin fails after graph execution begins, the host MUST leave
every admitted external output size zero. A descriptor that advertises
`SPA_FGN_PROCESS_FLAG_SAMPLE_REJECTION` MAY return `SPA_FGN_SAMPLE_REJECTED`
from its node callback when the current sample is unusable. The rejecting
node MUST leave every output size zero and preserve output offsets. Without
that descriptor flag, `-ENODATA` remains a fatal processing error. Hosts
predating the flag also treat `-ENODATA` as fatal.

On explicit sample rejection the graph MUST stop before invoking any remaining
nodes, clear every admitted external output size, and return
`SPA_FGN_PROCESS_RESULT_SAMPLE_REJECTED`. The graph MUST also report
`SPA_FGN_PROCESS_RESULT_PROPS_CHANGED` when a property revision or cycle-start
transaction would have set it on a completed cycle, including changes made by
the rejecting node. The PipeWire adapter MUST return the consumed inputs,
retain all dequeued output buffers for a later call, suppress feedback commits,
and handle property publication and parameter retries as on a completed cycle.
Conditional output deferral continues to follow FGN-EXEC-001.

Cycle-start property and parameter adoption, workspaces, internal buffers, and
state already changed by node callbacks remain in place after failure or rejection.
A decomposition whose scientific contract requires whole-operation rollback
MUST remain one atomic algorithm or add a separately specified
prepare/commit/abort processing protocol before replacing it.

Verification intent: verify pre-callback buffer rejection and zero external
output sizes after a numerical failure. Verify flagged and unflagged
`-ENODATA`, malformed rejection output, property changes, prior state,
withheld downstream work, and successful continuation on the same buffers.
Inspect stateful decompositions and retain fused implementations wherever
rollback equivalence is required.

### FGN-RT-001 — Repeated graph path

`spa_fgn_graph_process()`, graph-transaction publication, property-revision
sampling, and plugin-instance `process()` callbacks MUST perform bounded work
without allocation, blocking, locks, system calls, reference-count destruction,
or unwinding. Graph construction, parsing, validation, preparation, and retired
object reclamation remain off the repeated path. This syscall-free boundary is
the FGN graph and plugin-instance path, not the outer PipeWire module notification:
that adapter MAY issue one coalesced event-source wake-up after construction,
but MUST NOT use a dynamically growing generic invoke queue from its data-loop
callback.

### FGN-WORKER-001 — Host-owned fixed execution

The graph MAY configure zero through 63 persistent helper lanes in addition to
its data-loop coordinator. Worker storage MUST be fixed before instance
construction. The host MUST pass every instance one immutable versioned
executor interface that remains valid through cleanup, start helper threads
before plugin activation, and stop and join them only after plugin
deactivation. With zero helpers, the same interface MUST execute synchronously
on the coordinator as the serial fallback.

The polling policy implemented by ABI v7 MUST use no wake system call in
repeated dispatch. Each helper's command generation and completion generation
MUST use distinct cache lines and C11 lock-free atomics. The coordinator MUST
publish a completely initialized immutable task with release ordering; a helper
MUST observe it with acquire ordering, publish status and completion with
release ordering, and the coordinator MUST observe completion with acquire
ordering before returning borrowed storage. A startup acknowledgement MUST
precede the first command. Each slot's single coordinator-owned generation
MUST advance for every command to that slot, including shutdown, so a helper
cannot confuse a new command with its initial observation. Before publishing a
command, the coordinator MUST rearm that slot's completion token to a value
different from the command generation; this rule also applies when the
generation counter wraps.

The ABI-v7 dense-F32 primitive MUST evaluate a row-major matrix over one
declared half-open column range and either replace or accumulate the output. It
MUST validate dimensions, address arithmetic, element alignment, flags, and
mutable-output overlap before dispatch. Each lane MUST own a disjoint output
row range. Every internal range boundary MUST align to a cache-line boundary in
the actual output address, including when the output base itself is not
cache-line aligned. ABI v7 MUST use the pinned Calculon dense-F32 reduction
profile: a four-accumulator fused scalar fallback, an AVX2/FMA 32-element
four-accumulator kernel on capable x86-64 hosts, and a 16-element
four-accumulator NEON kernel on AArch64, with 2,048-element blocks at 8,192
columns and above. This makes one task bitwise invariant across helper counts
and matches the corresponding native `PreparedGemv<f32>` profile on the same
target. Architectures can differ, and splitting one range across ordered
ACCUMULATE calls can group floating-point additions differently from one
whole-range call. Such progressive equivalence requires its own declared
numerical contract. The call MUST remain synchronous so matrix, input, output,
and task storage are no longer borrowed when it returns.

The executor MAY also expose a synchronous fixed-lane task primitive for
generated language adapters and MUST report the cache-line size used by its
worker implementation. Its task MUST contain a struct size, zero flags, an
opaque borrowed context, one lane function, and a requested lane count.
The host MUST reject an unknown flag, a missing function, a zero lane count,
or a lane count greater than the executor capacity before dispatch. It MUST
invoke the function exactly once for every lane in `[0, n_lanes)`, with lane
zero on the data-loop coordinator, and MUST wait for every invoked lane before
returning. If more than one lane reports failure, the coordinator result and
then the lowest-numbered helper result MUST take precedence. The primitive
MUST NOT retain the task, context, or data reachable through that context.

A language adapter MAY use the process-thread lifecycle callback to enter all
fixed lanes once before streaming. First-use adoption, compilation, and page
touching belong there and MUST NOT be deferred to the first repeated task.

The fixed-lane primitive is an adapter facility, not a scientific authoring
API. An adapter that uses it MUST establish disjoint mutable ownership or a
separately specified deterministic reduction before dispatch, contain every
language-runtime failure inside each lane function, and satisfy FGN-RT-001 for
the lane body. Opaque context prevents the C executor from validating those
algorithm-specific arrays. A declaration without the matching adapter support
MUST continue through its ordinary serial process method.

One plugin instance MUST NOT enter its executor concurrently or recursively.
The fixed rendezvous performs algorithmically bounded polling but depends on
every admitted helper being runnable. A deployment that enables helpers
without reserving adequate scheduling capacity is not qualified for the
bounded-latency claim. ABI v7 does not provide affinity, NUMA placement,
parking, an asynchronous queue, buffer-retention tokens, or multi-batch
pipelining. Those are separate capabilities and MUST NOT be inferred from the
dense task's column-range fields.

### FGN-PORT-001 — Ndarray role separation

The ABI MUST represent per-frame values as ordinary data ports, sparse large
prepared artifacts as parameter input ports, and low-rate scalars as
properties. A parameter update copies or prepares retained plugin state before
publication and returns `-EBUSY` rather than growing an unbounded queue.
A valid graph MAY expose zero external inputs or zero external outputs for a
pure source or sink. The graph and PipeWire adapter MUST NOT depend on the
implementation-defined return value of a zero-size allocation, and graph
processing MUST accept a null external pointer array exactly when its count is
zero.

### FGN-SPA-001 — Standard parameter projection

The PipeWire adapter MUST expose runtime scalar values through standard
`SPA_PARAM_PropInfo` and `SPA_PARAM_Props` while documenting that this view
does not preserve canonical units, local IDs, or distinct read-only,
construction-only, and graph-rebuild classes. The plugin ABI remains the
complete descriptor authority.

### FGN-RUST-001 — Rust adaptation contract

A Rust `PluginInstance` MUST be `Send + Sync`, use an unsafe extension contract
for handwritten callback implementations, prevent unwinding across every C
callback, keep Rust-only layouts and allocator-owned handles behind an opaque
instance pointer, and use a panic-free, allocation-free processing
implementation. Adapter-owned `UnsafeCell` workspaces MUST document and
enforce the single-data-owner rule. The delivered build configuration and tests
must establish ABI layout, callback containment, and warmed processing behavior
for each admitted plugin.

## Configuration

The graph uses the same relaxed JSON/config syntax as PipeWire's existing
filter chain:

```text
{
    workers = { helpers = 3 }
    nodes = [
        {
            type = ndarray
            name = calibration
            plugin = "/usr/lib/pipewire-ao/filter-graph/libcalculon-fgn.so"
            label = pixel-calibration
            config = {
                detector-width = 320
                row-block-rows = 16
            }
            props = {
                "flat-sequence" = 42
            }
        }
        {
            type = ndarray
            name = slopes
            plugin = "/usr/lib/pipewire-ao/filter-graph/libcalculon-fgn.so"
            label = shack-hartmann
            config = {
                subapertures = 64
            }
        }
    ]
    links = [
        { output = "calibration:out" input = "slopes:pixels" }
    ]
    inputs = [
        { name = image endpoint = "calibration:in" }
        { name = reconstructor endpoint = "slopes:reconstructor" }
    ]
    outputs = [ { name = measurements endpoint = "slopes:slopes" } "slopes:flux" ]
}
```

`workers.helpers` is an optional graph-operational value in the inclusive
range zero through 63. It is not scientific algorithm configuration. Omitting
`workers` selects the one-lane serial fallback. Unknown or duplicate worker
fields are rejected.

`plugin` is passed to `dlopen()` and `label` selects a descriptor exported by
that library. Every port supplies one exact element type, shape, layout,
optional rate, and schema after instance construction. Graph creation
rejects incompatible links and directed cycles before activation. A link's
two rates must match exactly. External data inputs have one activation rate;
an explicit aggregating node may expose a different conditional-output rate.

The graph host converts each relaxed `config` object to standard JSON before
calling the plugin. Plugin authors can therefore use ordinary typed JSON
decoders and do not need to implement PipeWire's relaxed syntax. The separate
`props` object accepts runtime properties only and is prepared during graph
admission for adoption at the first process boundary.

The graph can be loaded with standard PipeWire tools. For example:

```text
pw-cli load-module libpipewire-module-ndarray-filter-chain '{
    node.name = ao-composite
    filter.graph = {
        nodes = [
            {
                type = ndarray
                name = calibration
                plugin = "/usr/lib/pipewire-ao/filter-graph/libcalculon-fgn.so"
                label = pixel-calibration
                config = { detector-width = 320 }
            }
        ]
    }
}'
```

Each entry in `inputs` or `outputs` exports one port. A string such as
`"slopes:flux"` advertises the resolved `node:port` name. An object with
`name` and `endpoint` advertises the supplied name as PipeWire's
`port.name`. In the example a client links to `image`, `reconstructor`,
`measurements`, and `slopes:flux`. Parameter inputs also set
`port.control = true`.

Each name must be a nonblank string, unique within its direction, and at
most 511 bytes after decoding. Each endpoint can be exported once. A node
name alone selects its sole port in that direction, counting parameter
inputs with data inputs. Internal links, startup parameter bindings, and
feedback bindings use the original `node:port` endpoints.

### Loading the current Calculon plugins

No Calculon-specific C loader is required by the current implementation.
`calculon-fgn` derives descriptors and callbacks directly from portable
Calculon algorithm declarations. A deployment bundle selects declaration
types but repeats no configuration, port, shape, schema, property, parameter,
or callback facts. The proof library directly exports
`spa_filter_graph_ndarray_plugin_get_interface`.

The current loading path is:

```mermaid
flowchart LR
    Algorithm["ordinary typed Calculon operation"]
    Declaration["portable declaration<br/>config, ports, schemas, updates"]
    Adapter["calculon-fgn<br/>generated FGN adapter"]
    Library["deployment type selection<br/>ordinary FGN shared library"]
    Loader["filter-graph-ndarray.c<br/>dlopen + label lookup"]
    Module["module-ndarray-filter-chain<br/>PipeWire node"]

    Algorithm --> Declaration --> Adapter --> Library --> Loader --> Module
```

Build the proof library in the Calculon repository with:

```sh
RUSTFLAGS='-C link-arg=-Wl,--exclude-libs,ALL' \
  cargo build --release --locked -p calculon-fgn --features oxiblas \
  --example calculon-fgn-declaration-fixture
```

Then point an ndarray node at that shared library and select one descriptor by
label:

```text
{
    type = ndarray
    name = integrator
    plugin = "/path/to/libcalculon_fgn_declaration_fixture.so"
    label = leaky-integrator-f32
    config = {
        extent = 277
        initial_state = 0.0
        input_schema = "org.calculon.ao.controller-residual-error/1"
        output_schema = "org.calculon.ao.controller-command/1"
        rate = [ 1000 1 ]
    }
    props = { gain = 0.25 pole = 0.9 }
}
```

For this node, the graph host opens the library, resolves the generic FGN
entry point, requests the supported ABI version, finds the
`leaky-integrator-f32` descriptor, and instantiates it. Port discovery,
property transactions, parameter updates, and processing then use only the
FGN ABI. The host neither knows nor needs to know that the implementation was
generated from a Calculon algorithm.

The declaration proof library selects all 39 current production Rust
declarations. Selection is a deployment type list; descriptor facts remain
owned by the declarations beside the scientific implementations. A smaller
REVOLT fixture selects only the eight declarations used by its SHWFS and
deformable-mirror direct-call tests.
The reference SHWFS controller is this synchronous graph:

```text
calibrated image -> image-backed Shack-Hartmann -> reconstruction
                 -> leaky integrator -> PDM command
```

Region origins, detector coordinates, reference slopes, threshold pairs,
active subapertures, and the reconstruction matrix have typed sparse ndarray
parameter ports. The C graph-host proof checks construction, formats,
properties, metadata, standard rate projection, parameter adoption,
and the four-node result. A separate REVOLT-scale benchmark uses a 352 by 352
detector, 512 slopes, and 277 actuators.

The same generated REVOLT library can expose the deformable-mirror boundary as
five nodes: controller-to-VDM, VDM-to-PDM, atomic PDM command conditioning,
PDM-feedback-to-VDM, and VDM-feedback-to-controller. Six sparse matrix
parameter ports carry the projections; frame vectors remain data ports. The C
host proves this acyclic path at 277 actuators. It does not close the feedback
cycle or replace Calculon's fused deformable-mirror operation. That replacement
requires an explicit unit delay and whole-operation rollback semantics that
the current synchronous graph does not provide.

## Processing and ownership

The host allocates fixed intermediate `spa_buffer` storage when it constructs
the graph. Each plugin instance receives arrays of `spa_fgn_buffer`, which pair
the ordinary `spa_buffer` with its exact ndarray format. An instance may inspect
standard SPA data, chunk, Header, and Acquisition structures directly.

`process()` handles exactly one complete buffer quantum. It must not allocate,
block, retain or modify an input buffer, or unwind across the ABI. The host
executes nodes in topological order on the caller's data-loop thread. No
scheduler boundary exists between nodes in the composite. Input and
output structural, metadata, and data regions are distinct; an adapter rejects
overlapping regions before constructing language-level borrowed views. A
plugin instance writes at the supplied output chunk offset, preserves it, keeps
the completed size zero until success, and explicitly propagates any input
metadata required by its output contract.

## Prepared graph inspection

After graph construction, the control path can inspect the admitted graph
without duplicating it into another plan representation. The inspection API in
`spa/filter-graph/filter-graph-ndarray.h` exposes:

- graph counts, executor lanes and flags, and graph-owned output capacity;
- nodes in resolved topological execution order, including configured and
  plugin identities and capabilities visible from the admitted contract;
- each port's descriptor, exact ndarray format, payload extent, external or
  linked source, output fanout, and graph-owned buffer capacity; and
- links expressed in the same execution-order coordinates.

The getters allocate nothing, invoke no plugin callback, and return borrowed
strings and descriptors that remain valid until graph destruction. They report
only immutable construction facts. In particular, a reset callback makes a
node `resettable`; it does not prove that the underlying algorithm has temporal
state. Allocated output capacity describes storage the current host already
reserves for every node output. The internal subset identifies storage selected
for links rather than caller-supplied external outputs; neither number implies
a separate scratch allocator.

`spa/debug/filter-graph-ndarray.h` renders these facts as text. The PipeWire
module emits that report once during construction when its debug log topic is
enabled. Inspection and rendering stay off the repeated processing path. This
initial surface deliberately does not instrument or time individual nodes;
sampled timings require a separate opt-in design with an explicit measurement
contract.

## Properties

Plugin descriptors enumerate local scalar property information. The host
exports it as standard `SPA_PARAM_PropInfo` and `SPA_PARAM_Props`, qualifying
each name with its configured instance name:

```text
controller:loop-gain
controller:active-loop-gain
controller:requested-generation
controller:active-generation
```

ABI version 4 describes stable local IDs and names, Bool, Int, Long, Float,
Double, Id, and String values, defaults, descriptions, canonical units, ranges,
and enumerated choices. Every property has exactly one update class:

| Update class | Initial node `props` | Runtime `SPA_PARAM_Props` |
|---|---|---|
| read-only | no | no |
| runtime | yes | yes |
| construction-only | no; use `config` | no |
| graph-rebuild | no; use `config` and rebuild | no; the adapter must rebuild the graph |

Ranges and choice sets are mutually exclusive. The graph validates descriptor
metadata and every incoming value before it calls a plugin. Enum choices become
standard SPA enum choices and label pairs. SPA PropInfo has no unit field, so
the canonical unit remains available at the plugin ABI but is not preserved
as machine-readable metadata in the standard PipeWire parameter view.

A property update is a two-phase graph transaction. The host validates and
prepares every affected plugin instance first. It commits none if any preparation
fails. A successful non-empty transaction occupies one graph-owned pending
slot. At the start of a later graph cycle, the data loop invokes every commit
callback before it processes any node. Each affected instance therefore sees
the update at its process boundary in the same graph cycle. Commit callbacks
use preallocated plugin storage and do not allocate or destroy prepared state.

The graph returns `-EBUSY` while the pending transaction or its control-path
reclamation slot is occupied. Individual plugins may apply a tighter bounded
capacity. Requested and active generations are monotonic and independently
observable; an empty graph transaction is a no-op and advances neither.

A plugin instance may expose a monotonic property revision as an even/odd sequence
counter. The revision remains odd while one or more writers change observable
state and advances to a greater even value after the final writer completes.
The graph rejects a control snapshot
that sees an odd or changed revision, and samples the counter around
`process()`. It returns
`SPA_FGN_PROCESS_RESULT_PROPS_CHANGED` when externally visible values changed.
The PipeWire adapter schedules the property snapshot on the main loop; the data
loop never calls an external notification callback. Per-frame measurements and
validity still belong in ndarray outputs or metadata rather than properties.

Large matrices and prepared artifacts are ndarray buffers or plugin-owned
prepared state. They are not property values.

C plugins can declare descriptors as a static table. The initializer and
enumeration helpers in `spa/filter-graph/ndarray-plugin.h` keep SPA type tags,
structure sizes, and table iteration out of the callback body:

```c
static const struct spa_fgn_property_info properties[] = {
    SPA_FGN_PROPERTY_INFO_INIT(
        PROPERTY_GAIN,
        SPA_FGN_PROPERTY_FLAG_RUNTIME | SPA_FGN_PROPERTY_FLAG_RANGE,
        "gain", "Scalar gain", "1",
        SPA_FGN_VALUE_FLOAT_INIT(1.0f),
        SPA_FGN_VALUE_FLOAT_INIT(0.0f),
        SPA_FGN_VALUE_FLOAT_INIT(2.0f), 0, NULL),
};

return spa_fgn_enum_prop_info_table(properties,
        SPA_N_ELEMENTS(properties), index, info);
```

The plugin still owns its current-value mapping, replacement state, and
lock-free publication strategy. Those parts depend on the concrete C state
representation and cannot be inferred safely by the ABI.

## Large parameter ports

Reconstructors, calibration matrices, masks, reference vectors, and similarly
large state use sparse ndarray input ports marked
`SPA_FGN_PORT_FLAG_PARAMETER`. They are ordinary typed PipeWire ports at the
outer node boundary, but they do not supply a buffer on every frame cycle.
Their schema distinguishes their semantic role from frame data with
the same element type and shape.

An upstream node that participates in the frame schedule queues a zero-length
chunk when it has no replacement. The outer adapter recycles that buffer
without invoking parameter preparation. A full-size chunk carries one sparse
replacement. This keeps one frame driver and makes absence explicit instead of
adding a competing Parameter driver or relying on scheduler timing.

The adapter hands an arrived parameter buffer to
`spa_fgn_graph_update_parameter()` on a serial control or worker context. The
instance's `prepare_parameter()` callback must copy the array, build plans, or
otherwise produce bounded plugin-owned state before returning. The borrowed
`spa_buffer` is recycled by the data loop after the worker finishes with it.
`commit_parameter()` publishes the prepared state, and `process()` adopts it at
the next frame boundary.
`spa_meta_header.seq` can carry the producer's update sequence; plugins
expose requested and active sequences as read-only scalar properties.

For a coherent replacement containing several parameter ports,
`spa_fgn_graph_set_parameters()` validates the complete assignment set and
calls `prepare_parameters()` once per affected instance. It prepares all
instances before publication. At the next graph-cycle boundary, the data loop
commits every token and adopts every affected instance before executing the
first node. The generated Calculon adapter composes same-node assignments into
one private plan, rejects duplicate ports, and requires all Header sequences
present on one node to agree. Headerless assignments use the next adapter-owned
sequence. A later preparation failure discards earlier prepared tokens.

The direct graph API therefore supports atomic multi-port and multi-node
replacement. The outer PipeWire module currently delivers one arrived
parameter buffer at a time and has no standard buffer-level transaction marker;
it does not yet expose this batching guarantee to unrelated asynchronous port
arrivals.

The example plugins preallocate two coefficient slots. The control thread
writes only the inactive slot and publishes its index with a release store.
The data loop observes that index with an acquire load, changes the active slot,
then releases the old slot. If another update arrives before adoption, prepare
returns `-EBUSY`; storage and work are therefore bounded. A production
reconstructor can use more preallocated slots, but it must specify its capacity
and full/coalescing policy rather than growing a queue.

The C and Rust publication rule is:

| Field | Writer | Reader | Publication rule |
|---|---|---|---|
| inactive parameter slot | serial control worker | data loop after publication | ordinary writes before release publication |
| requested slot | control worker | data loop | release store, acquire load |
| active slot | data loop | control worker | release store, acquire load |

The standalone fixtures publish requested and active parameter sequences in
separate atomics. One atomic publication word combines a two-bit active-writer
count with a 62-bit completed-generation counter. Writer completion increments
the generation and decrements the writer count in one indivisible transition,
so overlapping property, parameter, and process writers cannot transiently
expose an even revision. Callback ownership admits at most one control writer
and one process writer. Headerless updates derive their sequence from the
latest accepted requested sequence, not from a stale active slot.

No matrix copy, allocation, destruction, lock, or reference-count operation is
performed by `process()`.

## Rust plugins

Rust plugins use `crate-type = ["cdylib"]` and export
`spa_filter_graph_ndarray_plugin_get_interface`. Only `#[repr(C)]` structures,
fixed-width integers, pointers, and `extern "C"` callbacks cross the boundary.
The Rust side owns its plans and workspaces behind an opaque instance pointer.

Every exported Rust callback must prevent unwinding across the C boundary;
no Rust reference, slice, trait object, `String`, `Vec`, or allocator-owned
pointer is part of the ABI. Construction and property preparation may
allocate. `process()` and state adoption may not.

Calculon's raw `PluginInstance` extension trait is unsafe and requires
`Send + Sync`.
The declarative deployment macros implement that boundary using audited
single-data-owner workspace adapters. Release artifacts use unwinding so the
callback barrier can translate a panic to `-EFAULT`; a release cdylib fixture
verifies this behavior through the exported C ABI.

Calculon's `calculon-fgn` crate is the maintained Rust adaptation contract.
Scientists implement an ordinary typed operation and one portable declaration
beside it. `AlgorithmPlan` and the scalar-property interface remain useful but
are not required merely to expose a prepared typed kernel. The declaration
contains construction fields, logical ports and shapes, scientific schemas,
property policy, parameter replacements, and direct preparation/process/reset
expressions. It contains no FGN type or callback.

The generic adapter derives the exact descriptor, row-major Rust formats,
checked typed buffer views, workspace ownership, error translation, metadata
policy, every C callback, two-slot publication, revision sequencing, panic
containment, and retired-plan reclamation. Property-free declarations use a
fixed plan owner; property and parameter declarations select the matching
bounded plan owner at compile time.

The proof library's 41-entry type list covers every current production Rust
declaration, including mixed U16/F32 pixel calibration, image views,
whole-frame and progressive SHWFS/PWFS reconstruction, control, calibration,
optical-gain, and deformable-mirror operations. Progressive operation markers
retain exact typed plan and workspace projections; the adapter delegates only
cache-line-isolated reconstructed-output ranges to the fixed-lane primitive.
The generic checked-buffer surface admits packed Bool8, signed and unsigned
integer widths, F32, and F64 arrays. Rust integration tests cover warmed
process allocation/deallocation, state, sparse parameter adoption, worker
failure, conditional terminal publication, and REVOLT dimensions. This does
not replace process-wide allocator, lock, or system-call interposition.

The current Calculon adapter uses `config` for construction-only and
graph-rebuild values. Its shared `PropertyRuntime` and
`PropertyParameterRuntime` accept only runtime properties in live or initial
`props` transactions. A future construction adapter may translate initial
properties before instantiation, but must not pretend that a
post-instantiation plan update is construction.

The generated-declaration C integration test uses this graph host directly. An
isolated live PipeWire smoke test loads a generated leaky-integrator
descriptor, the four-node image-view REVOLT graph, and the five-node
decomposed deformable-mirror graph. It also loads the complete nine-node
REVOLT Classic profile from a template resolved to the exact freshly built
Calculon DSO, then discovers all 15 inputs, six outputs, and the generated
property and parameter descriptors. The test submits multi-property
transactions and exercises repeated synchronized teardown. The same smoke test
loads closed-loop correction from its generated declaration and retains a
legacy source fixture only for an adapter shape that has not yet migrated. It
does not drive ndarray buffers, submit the Classic calibration arrays, or prove
active-value republication through the complete PipeWire module; those remain
separate admission work.

The build contains C and Rust implementations of the same scalar-gain
and sparse-coefficient plugin. The same test loads each shared library,
constructs two linked instances, applies namespaced SPA properties
transactionally, verifies bounded coefficient update back pressure and
frame-boundary adoption, processes a two-dimensional F32 ndarray, and verifies
standard Header propagation.

## Historical SHWFS native-SPA comparison

The retired `benchmark-filter-graph-ndarray-calculon` compared the former fused
Calculon SPA controller with either the generated four-node image-view graph or
an eight-node graph with the deformable-mirror projections exposed. Both were
selected by the type-only `calculon-fgn-revolt-fixture` deployment. The harness
constructed the same input and reconstruction matrix, required bit-exact
demanded-command output before timing, alternated measurement order, reported
mean and tail percentiles, and wrote raw paired CSV observations. The fused
baseline still materialized detector regions, so the comparison established
viability of the intended graph rather than isolating dispatch from fusion.
The native Calculon SPA controller and this transitional benchmark are no
longer built; scientific operations now use Calculon FGN declarations.

Across five CPU-pinned Ryzen 7 6800H development-host runs with a 352 by 352
detector, 22 by 22-pixel subapertures, and 277 actuators, median p50 was 142.577
microseconds for the generated graph and 178.074 microseconds for the existing
fused node. The per-run graph/fused ratio was 0.7895 to 0.8038. Cycle sampling
attributed 89.60% to center-of-gravity measurement, 4.97% to the OxiBLAS dot
kernel, 0.78% to PDM processing, and 0.15% to the C graph scheduler. Adding an
unused declaration changed linked code placement and performance, so each
deployment must qualify its exact type selection rather than substitute an
all-algorithm convenience bundle. The host used a `powersave` governor with
boost enabled, so these values are engineering evidence rather than an
acceptance threshold.

The `PW_FGN_BENCHMARK_DM=direct|decomposed` environment variable selects the
deformable-mirror boundary. In a separate three-run smoke experiment pinned to
CPU 2, with 1,000 warmups and 10,000 calls per run, the direct graph's
median-of-run p50 was 135.695 microseconds and the decomposed graph's was
151.013 microseconds, an 11.3% increase. Both demanded-command results were
bit-exact with the fused reference; the zero-feedback case also produced zero
projected controller feedback. The additional time is not pure dispatch cost:
the decomposed path executes six additional projections and publishes an extra
output. Graph-only `perf stat` smoke runs reported approximately 13.4% more
cycles and 7.3% more instructions for that path, with hardware events
multiplexed to about 83%.

This is preliminary direct callback service time, not PipeWire scheduling or
device latency and not a normative percentile claim. The full limitations are
retained in the historical `docs/fgn-shwfs-performance.md` record in the
Calculon repository; its native-SPA comparison harness is retired.

## Complete REVOLT Classic direct-call qualification

`benchmark-filter-graph-ndarray-revolt-classic` reads the resolved filter-chain
template used by the live module, loaded its then-current 38-declaration Calculon
production DSO, and constructs the complete Classic graph at the pinned 352 by
352 detector, 188-subaperture, 376-slope, 221-controlled-coordinate, and
277-actuator dimensions. It prepares all 13 sparse calibration inputs as one
graph transaction before activation and adopts them before the first numerical
node callback. The host carries controller constraint feedback from the
preceding successful frame explicitly; the synchronous graph does not imply or
insert that delay.

Against a fixture generated by the direct typed Calculon replay, all seven
frames matched at calibrated pixels, slopes, reconstructed DM error,
unconstrained VDM command, and demanded PDM command. Calibrated pixels were
bitwise equal and all other observed errors were zero. A further 1,024-frame
comparison matched the VDM command, demanded PDM command, and delayed
controller feedback, including 1,022 frames with nonzero constraint feedback.
The same complete host run passed AddressSanitizer, UndefinedBehaviorSanitizer,
and LeakSanitizer with leak detection enabled. The generated Rust bundle uses
`SPA_FGN_PLUGIN_FLAG_RETAIN_LIBRARY`, so its one process-lifetime descriptor
registry remains reachable while graph and algorithm instances are destroyed.

The harness times only `spa_fgn_graph_process()`. In a stable five-run
development-host experiment, the graph median-of-run p50 was 128.241
microseconds and the direct typed replay p50 was 133.992 microseconds, a ratio
of 0.9571. Per-run paired ratios ranged from 0.9422 to 0.9790. The processes
alternated order on one pinned Ryzen 7 6800H logical CPU, used `SCHED_FIFO`
priority 1, and ran with the `performance` governor. This establishes a
repeatable callback-boundary development result, not scheduled end-to-end
latency or a target-controller regression threshold.

The earlier 1.1923 result was not filter-graph dispatch overhead. The complete
decomposed graph was executing two exact 221 by 221 identity controller maps as
dense GEMVs while the fused replay bypassed them. Calculon revision
`19b2d6cc938bdfb84a42f32c58a2c8e1fb39a87f` recognizes those maps during
preparation and retains the explicit scientific boundaries while executing
bounded copy or sum paths. A post-change cycle profile attributed 0.64% of
self samples to the C graph scheduler. The reproducible driver records raw
samples, process order, load, pressure, revisions, and artifact hashes. Exact
method and limitations are in `scripts/qualify_fgn_revolt_classic.py` and
`docs/fgn-revolt-classic-qualification.md` in the Calculon repository.

`benchmark-filter-graph-ndarray-executor` isolates one synchronous dense-F32
executor call. It verifies the configured helper count bit-for-bit against the
one-lane executor before and after timing, separates warmup, records every raw
service-time and paired-clock observation, and reports p50, p90, p99, p99.9,
and maximum when the sample count supports them. This is a closed-loop service
time benchmark: it does not model camera arrivals, queueing, deadlines, or
overload. Run each helper count in a process cpuset with enough distinct
physical cores and record that mapping; ABI v7 does not assign affinity itself.

## Controller timing

The ndarray filter chain can publish stage statistics and detailed traces
through the native profiler. Set the following options in the process that
loads `libpipewire-module-ndarray-filter-chain`, before creating the graph.

- `PIPEWIREAO_PROFILE_STAGES=1` records controller processing time,
  scheduling delay and successful stage durations in preallocated
  HdrHistogram_c histograms. A successful fused dispatch contributes one
  duration for the group. A worker merges intervals every 500 ms and
  publishes cumulative counts, p50, p99, p99.9, maximum and overflows.
  Collection continues without a subscriber.
- `PIPEWIREAO_TRACE_STAGES=1` arms detailed records in a bounded ring.
  Recording pauses when no profiler subscriber requests detailed timing.
  The optional CUDA plugin can supply device durations with
  `PIPEWIREAO_TRACE_GPU=1` or individual step spans with
  `PIPEWIREAO_TRACE_GPU=algorithms`.

Meson checks for a system `hdr_histogram` by default. Use
`-Dhdr-histogram=system` to require it and package its runtime library.
The graph CI and PipeWireAO_jll use `-Dhdr-histogram=embedded` to link
the required parts of HdrHistogram_c 0.12.1 privately into libpipewire-ao.
The Meson wrap pins the source revision. For offline builds, stage that
checkout under `subprojects/hdr_histogram` and copy the Meson file from
`subprojects/packagefiles/hdr_histogram` into it before setup.

With `-Dhdr-histogram=disabled` or no detected library in auto mode, the filter chain
rejects a histogram attachment, warns and continues processing with stage
timing disabled. Leave `PIPEWIREAO_PROFILE_STAGES` unset to use detailed
tracing alone. WFS latency snapshots come from the acquisition producer
and can be transported independently.

The profiler global advertises `profiler.modes`. Set the client property
`profiler.mode` before binding. All four modes receive available histogram
snapshots. Use `latency` for snapshots alone, `cycles` to add graph cycles,
`frames` to add detailed timings, or `trace` to add both. An unspecified
mode selects `trace` for compatibility.

## Adapter boundaries and remaining work

`libpipewire-module-ndarray-filter-chain` negotiates exact ndarray formats and
standard Buffer, Header, and Acquisition parameters. It passes frame buffers
directly to `spa_fgn_graph_process()`, forwards graph PropInfo and Props, and
moves parameter preparation to a dedicated worker. One parameter buffer may be
in flight per parameter port. A newer arrival is rejected and recycled while
that slot is occupied; a plugin instance's `-EBUSY` response is retried after
the next graph process boundary.

The maintained `pw-test-ndarray-filter-chain-props` test loads this module and
the C `scale-f32` example in a client connected to an isolated daemon. It sends
two property updates while the source is unlinked, observes the module's
occupied-slot rejection, then links and triggers one ndarray frame. A Props
subscriber must receive the first accepted gain as both requested and active;
the rejected gain must never appear. Run it with
`meson test -C build pw-test-ndarray-filter-chain-props --print-errorlogs`.
The same test uses a test-only plugin to hold two related values at revision 1,
requires the module to reject that odd snapshot, then completes revision 2 and
requires the coherent pair to be published.

The `pw-test-ndarray-filter-chain-teardown` test blocks main-loop dispatch after
the data loop signals its real eventfd. It destroys the module while that
notification is pending, requires teardown to remove that exact event source,
and then completes a core roundtrip. Run it with
`meson test -C build pw-test-ndarray-filter-chain-teardown --print-errorlogs`.
The production teardown removes the filter from its graph under the data-loop
lock, stops the parameter worker, and removes the main-loop event before it
releases graph and callback storage.

The adapter does not yet rebuild a graph when a format-defining configuration
value changes or expose the dropped-parameter counter as a node property. The
direct callback benchmark does not yet cover the outer PipeWire scheduler,
device I/O, overload, or a declared percentile deadline. The plugin ABI does
not need to become a full SPA-node ABI for those additions. Only the composite
adapter participates in the PipeWire graph.

The direct graph API has atomic preparation and same-cycle adoption across
parameter ports on several nodes. The PipeWire module does not yet assemble
asynchronous parameter buffers into that API. The graph has no graph-wide
rollback after a downstream failure or explicit feedback-delay primitive. It
admits explicit rate-changing nodes and conditional artifacts, but it does not
invent a general multi-rate schedule or resampler; connected rates still must
match exactly. Related projection matrices therefore need coherent
initialization, and the fused deformable-mirror and closed-loop operations
remain authoritative where delay or rollback semantics are part of their
scientific contract.

## Julia and additional language bindings

Status: shared-executor binding proved; production plugin admission remains
future work.

The portable declaration is a source-level scientist API, while the FGN C ABI
is already the language-neutral deployment boundary. A second Calculon plugin
ABI and `plugin_calculon.c` are not justified unless they add a capability the
FGN ABI cannot express; a forwarding ABI would add ownership and lifetime
surface without reducing scientist work.

Julia now has a native declaration macro with stateful processing, sources,
properties, sparse parameters, and explicit column-major formats. It can be
used by a Julia or AdaptiveOpticsSim graph without PipeWire. This does not by
itself admit Julia on a PipeWire data-loop thread.

The deployment-only `CalculonFGN` Julia package now validates and calls the
same ABI-v1 executor table used by C and Rust. A qualification invokes four
independent declared leaky-integrator instances on one coordinator and three
persistent C helper pthreads, separates first adoption from 10,000 warmed
rendezvous, observes the helpers in Julia's `:foreign` thread pool, reports
zero warmed Julia heap bytes in every lane, and exercises the shared dense-F32
primitive. The append-only ABI-v7 lifecycle extension gives a future Julia
plugin an explicit data-loop preparation point. This is boundary evidence,
not a generated Julia descriptor, buffer projection, AOT artifact, or
hard-real-time admission.

A Julia FGN implementation must choose and qualify one runtime ownership
model, normally one preinitialized runtime and registry rather than one runtime
per graph node. Acceptance requires ahead-of-time preparation, safe foreign
thread entry, explicit GC and lock behavior, bounded allocation-free processing,
panic/exception containment, parameter/property frame-boundary equivalence,
unload stress, and numerical fixtures shared with native execution. Until
those gates close, Julia is supported for native simulation and off-loop
preparation but is not claimed as a hard-real-time FGN plugin.

## Optional execution groups

`execution-groups = true` opts into cold preparation of connected, adjacent
nodes loaded from the same shared library. The default is false. First graph
activation publishes and adopts pending startup properties and parameters,
then looks up `spa_fgn_prepare_group` in each candidate library. Missing
symbols and `-ENOTSUP` preserve ordinary node execution. Other preparation
errors fail activation. A declined or failed preparation must leave instances
unchanged. Accepted groups remain installed through stop/start until graph
reconstruction. Property and parameter updates targeting their nodes return
`-EBUSY` before plugin preparation.

The extension uses `spa_fgn_group_node` from `ndarray-plugin.h`. It does not
change plugin ABI 9. Before interpreting an instance, check that its
`descriptor` belongs to the plugin. The dynamic loader can also resolve
extension symbols in a dependency. Nodes occur in host
processing order. Input and output arrays use direction-specific port
ordinals, not descriptor port indices. Each input identifies its producer's
local node ordinal and output ordinal. An outside producer uses `UINT32_MAX`.
Parameter inputs carry `SPA_FGN_GROUP_INPUT_PARAMETER`. Host-private feedback
inputs carry `SPA_FGN_GROUP_INPUT_FEEDBACK` and can identify a later producer.
The filter-chain module annotates its explicit feedback bridges before first
activation. Other hosts can use `spa_fgn_graph_bind_feedback`.

Output `SPA_FGN_GROUP_OUTPUT_VISIBLE` requires a host-readable payload for an
external port or a consumer outside the group. A privately bound feedback
output instead carries `SPA_FGN_GROUP_OUTPUT_FEEDBACK`, which also requires a
host-readable payload for the host delay copy. Both flags apply if a feedback
output additionally feeds an outside consumer. An internal output with neither
flag can retain its payload privately, but must still publish its ordinary
chunk and metadata for the host's per-node validation and scheduling.

For a complete graph the host can offer one publication callback by passing
writable `spa_fgn_group_execution` storage. On success the plugin supplies
`process`, `destroy` and private data. The host validates the single data input,
all output payload ranges and metadata before replay. On success it publishes
the output sizes together and forwards the input facts. The host destroys the
execution once before cleaning up any member.

A null execution pointer offers grouped member callbacks only. The host can
make this offer after a publication decline or when the candidate is a
subgraph. The first member can run the combined work and subsequent members
can publish cached results. Both modes share state and reset behavior.
Incompatible per-frame layouts use member callbacks. `SPA_FGN_GROUP_RETRY`
also requests member processing of the same frame before any state or
payload commits.

Candidates exclude independent-input graphs, retained inputs, optional
ordinary inputs, conditional outputs or scheduling, and measurement producers
or consumers. After the first node, ordinary inputs must come from earlier
nodes in the candidate. Feedback and parameter inputs are also allowed.

A group with a sample-rejecting descriptor must cover the complete graph.
The plugin must preserve rejection notifications and leave private feedback
unchanged. Member callbacks preserve earlier nodes' ordinary local commits.
The host withdraws every output and skips the feedback update.
An unflagged publication returning the same error remains a process failure.
The plugin must decline a group if it cannot preserve these guarantees.

Other process failures in private feedback groups require a reset of all
nodes and feedback bridges. The filter-chain module latches processing off
until a stopped reset zeroes every bridge and resets every node. Stop/start
alone preserves this latch. Hosts must exclude feedback groups when other
nodes can suppress a commit by skipping work or rejecting a sample.

See [Device-only GPUDirect RDMA handoff](ndarray-rdma.md) for the optional
coordinator API and its ownership and completion requirements.
