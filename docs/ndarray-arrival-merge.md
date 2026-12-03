# NDArray arrival merge

`libpipewire-module-ndarray-arrival-merge` exposes two or more named NDArray
inputs and one NDArray output in a PipeWireAO core. Each input accepts a single
link. The exclusive output uses reliable, synchronous buffer exchange with one
consumer. The upstream nodes and downstream consumer can have separate graph
owners. The links must share a driver island that runs graph cycles while the
output is linked, including cycles between upstream arrivals. Deploy the module
with the PipeWireAO library from the same build.

```ini
context.modules = [
    { name = libpipewire-module-ndarray-arrival-merge
      args = {
        node.name = example-arrivals
        inputs = [ first second ]
        output = residual
        element-type = F32_LE
        shape = [ 468 ]
        layout = row-major
        schema = example/actuator-residual-f32/1
        rate = 100/1
        queue.max-buffers = 32
        metadata = [
            { type = 0x300 size = 40 required = false } # AcquisitionIdentity
            { type = 0x301 size = 24 required = false } # ExposureTiming
        ]
      }
    }
]
```

Link one producer to `example-arrivals:first` and another to
`example-arrivals:second`. Link `example-arrivals:residual` to the downstream
consumer. The same fixed format is offered on all ports. The format uses an
SPA element-type name, a positive shape, and `row-major` or `column-major`
storage. Supply `rate` and `schema` when the peers use them in their wire
format. The nominal rate property describes that format. Graph scheduling
determines the actual output service rate.

The module offers the input format as a single packed memory block. It
forwards the payload and chunk flags, publishes a packed output block, and
copies negotiated sample metadata with the public SPA metadata API. Header
is always required. Each additional metadata entry declares an exact byte
size and whether the input must provide a valid fact. The output must
negotiate storage for every declared record, so it can carry any input's
facts. When an optional input does not negotiate a record, its output storage
is initialized and cannot carry an earlier sample's fact. Each link retains
ownership of its transport metadata.

Each process cycle can admit an arrival from every ready input. The FIFO
orders those arrivals by the `inputs` declaration, irrespective of producer
link order. Earlier cycles' pending arrivals precede later cycles' arrivals.
An arrival here is a complete buffer visible to the module's process callback.
Header PTS, exposure timestamps, and upstream physical event times play no
role in ordering. The output publishes at most one sample per graph cycle,
and the consumer must handle that cadence. A tied backlog needs follow-up
cycles.

The queue holds a maximum of `queue.max-buffers` pending samples, in the
range 1–1024 with a default of 32. One instance reserves up to 64 MiB for
the queue payload and records at initialization. It copies samples into
that storage and returns the upstream buffers during the same cycle.
When the consumer stalls, the reliable link retains any output already handed
off, and the module retains pending samples and admits arrivals until the queue
fills. Returned output buffers let the FIFO continue draining even after the
upstream producers go idle. The next arrival at capacity
fails the node with `ENOBUFS`. Restart the module after resolving the
overload. Choose a driver cadence and queue capacity that cover the admitted
aggregate arrival rate and burst depth.

A format or metadata violation also fails the node. An empty input chunk
produces no arrival. While the output has no negotiated pool, input buffers
are returned and their payloads are discarded. Suspending or withdrawing a
pool clears pending samples. An idle cycle with an empty FIFO produces no
output.

The live tests use independent producer nodes in a private PipeWireAO
context. They check declaration order across three consecutive ties, a
staggered arrival, and preservation of Header, acquisition identity,
exposure timing, and an opaque record. A stalled-consumer run withholds
consumption until after a nine-sample burst exceeds the four-buffer
output pool, then checks ordered drain. A capacity-one run checks
overflow and the observable node error. Run the tests with
`meson test -C build 'pw-test-ndarray-arrival-merge*'`.
