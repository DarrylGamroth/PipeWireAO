# GPUDirect RDMA handoff

## Choose the buffer path

| Boundary storage | FGN module setting | Callback payload | Transfers at the boundary |
| --- | --- | --- | --- |
| MemPtr or MemFd | Default | Host memory | CUDA processing may upload and download |
| [CPU-mappable DMA-BUF](filter-graph-ndarray.md#mapped-dma-buf-transport-on-linux) | `pipewireao.ndarray.mapped-dmabuf = true` | Host mapping | Cache synchronization around access, plus any accelerator transfers |
| Pool DMA-BUF with a host processor | `pipewireao.ndarray.staged-rdma = true` | Pinned host scratch | Device to host on input, host to device on publication |
| Pool DMA-BUF with a device processor | `pipewireao.ndarray.device-rdma = true` | Device addresses and a borrowed stream | Device copies or status transfers may remain |

Choose at most one setting. Both pool modes need the same GPUDirect
capabilities and exclusive pool attachment. Staging cannot make a GPU
without RDMA support eligible. For such systems use ordinary host memory
or a CPU-mappable exporter. The module rejects pool modes with a deferred
completion timeout or feedback bridges. Only direct mode supports FIFO
or independent inputs among the two pool modes.

## Build and admission

The optional API in `pipewire/rdma.h` lends device addresses to a dedicated
coordinator. It requires a 64-bit Linux build with `-Dgpudirect=true`, CUDA
driver headers with PCIe DMA-BUF range export, and the CUDA driver library.
The default build exports the same functions and returns `-ENOTSUP`.

A successful build alone does not establish that the driver can export
an allocation. Check the return value before exporting any descriptors.

| Operation and error | What to check |
| --- | --- |
| Pool creation, `-ENODEV` | Make the CUDA primary context current on the calling thread. |
| Pool creation, `-ENOTSUP` | Check the build option, GPU RDMA and DMA-BUF capabilities, and write ordering or host flush support. |
| Host attachment, `-EINVAL` | Supply complete rotations of the active input and output ports, with 2–64 rotations and at most 4096 slots total. |
| Begin, `-EAGAIN` | Keep the buffers private. Retry only after confirming peer completion and fence readiness. |
| Finish failed | Withhold all outputs and quarantine the loans. Follow the teardown procedure below. |

The coordinator owns graph preparation, admission, metadata, deadlines and
buffer queuing. This API does not install a PipeWire transport module or
perform NIC registration. Use FD-only linear DMA-BUF ports supplied from the
pool. Keep them separate from the CPU-mapped ndarray callbacks.

1. Make the CUDA primary context current. Serialize all operations on the same
   owner. Create a pool of 2 to 4096 capacities in bytes. Reserve room for
   offsets and rotation. Initial zeroing finishes before the first export.
2. Export each slot, pass the owned duplicate to the peer and arrange
   registration, for example with a DMA-BUF capable NIC. Restrict peer access to
   the agreed payload. Never send a device address between processes.
3. Dequeue buffers and obtain evidence of peer completion for this acquisition
   and each reused slot. A ready FD alone cannot prove an RDMA write finished.
   Supply one plane per buffer, NULL data, a live exported FD, the appropriate
   access flag, and an exact input chunk size or zero output size. Enforce
   format, schema, contiguous layout and frame identity before beginning.
4. Pass inputs followed by outputs to `pw_rdma_begin_stream`. Addresses include both
   map and chunk offsets. Admission checks FD identity, access, capacity,
   alignment, distinct allocations, implicit fences and context. Explicit
   timelines are unsupported. The host flushes peer writes when device ordering
   requires it. On failure, submit nothing. A pending peer returns `-EAGAIN`.
5. Each port carries the same borrowed nonblocking CUDA stream. Submit all
   device access on that stream, or join other streams to it with events
   before returning. Never retain or destroy the borrowed stream. Keep all storage and descriptors
   exclusively borrowed. Call `pw_rdma_finish` exactly once after success,
   rejection or application failure. It waits for the pool stream before
   setting completed sizes as a group. A stream wait can block. Use a
   dedicated coordinator for direct execution.
6. Queue or notify the peer only after accepted completion. Discard leaves
   sizes zero but does not undo device writes or controller state. Use a
   transactional graph and distinct uncommitted output slots. On a failed
   finish, quarantine every loan, stop the peer, and tear down the session.
7. Stop transfers, deregister the allocations and close every duplicate before
   destroying the pool. Failed cleanup retains ownership for a destruction retry.

## CPU-only validation

On 64-bit Linux, put CUDA headers defining
`CU_MEM_RANGE_FLAG_DMA_BUF_MAPPING_TYPE_PCIE` on the compiler include path
before configuring Meson. Use a separate build directory.

```sh
meson setup build-loans -Dauto_features=disabled -Dflatpak=disabled \
  -Dtests=enabled -Dspa-plugins=enabled -Dsupport=enabled -Dgpudirect=false
meson test -C build-loans --print-errorlogs pw-test-rdma pw-test-rdma-admission
```

The tests compile the device implementation directly
against `src/tests/rdma-test-driver.c`. They use shared memfd pages to simulate
device storage. They never link the CUDA driver. Never install the test provider.
The tests cover allocation rollback, admission, visibility policy, payload
offsets, rejection, publication and failed completion.

Deployment qualification still requires real peer registration, CQ completion,
write visibility, buffer rotation, fault injection and timing on the target
PCIe topology. Neither the mapped DMA-BUF option nor a successful CPU test
demonstrates a direct hardware path.

## Staged synchronous graph hosts

The stock ndarray hosts accept FD-only boundaries with pinned host scratch.
Prepare 2 to 64 complete sets of slots in external port order, inputs followed
by outputs in each set. For one input and one output, input slots are 0, 2,
… and output slots are 1, 3, … in C. Each slot must cover its port extent.
Export the input slots **before** attaching the pool. The upstream producer
must allocate its output buffers from those duplicates. The stock filter
allocates its own rotating output DMA-BUFs from the matching output slots.
Use a trusted peer that queues or returns buffers only after its completion
queue confirms DMA has stopped. PipeWire readiness cannot establish this.

- Construct an ndarray filter with `pw_ndarray_filter_new_staged`.
- For the FGN module, install the pool temporarily with
  `pw_context_set_object(context, "PipeWireAO:RDMA:Pool", pool)` while
  loading with `pipewireao.ndarray.staged-rdma = true`. Clear the entry
  immediately after loading, including on failure.

The module or filter exclusively owns the pool loan until destruction. Keep
the primary context current during preparation. Use synchronous, complete
data ports with fixed calibration. Deferred completion, mapped DMA-BUFs,
FIFO, independent inputs, parameter ports and FGN feedback bridges are
excluded. The data loop pushes the pool context, orders peer writes, stages
inputs D2H and waits before calling the normal host graph. Available outputs
are copied H2D before the second stream wait and queueing. A CUDA graph
using host inputs and outputs can incur its own additional copies. This is
a blocking interoperability path without an RTC latency guarantee. An error
after execution can invalidate publication without rolling back graph state.
Stop the peer, tear down the graph and deregister before releasing the pool.

The CPU tests `pw-test-rdma-admission` and `pw-test-rdma-chain` drive the
stock callbacks with controlled queues and deferred mock copies. The latter
also accepts a graph configuration argument for an external Float32 identity
plugin with four elements, a single input and a single output.

## Direct device callbacks

Select `pipewireao.ndarray.device-rdma = true` with the same scoped pool
and synchronous completion. Each FGN library must export
`spa_fgn_prepare_device_v2`. Terminal preparation lends the quiescent instance
after startup properties have been applied. Fixed parameter ports consume no
stream loans. Active inputs retain declaration order. Missing independent
camera inputs have empty spans. Progressive streams require FIFO ordering.
Internal edges use pool device scratch. Unsupported nodes, external Bool8
inputs, execution groups, feedback links and runtime updates fail closed.

The callback inherits metadata by default. Conditional processors can defer
publication or explicitly produce metadata. Rejection withdraws publication.
On stop the abandon hook discards incomplete work. Reset restores initial state.
The host supplies CPU metadata separately from device payloads.

For native filters use `pw_ndarray_filter_new_device`. Device filters support
FIFO delivery and independent inputs. A missing camera has the input-unavailable
flag and no payload. Independent delivery skips empty gap buffers. A corrupt
camera cannot suppress a valid camera in the same cycle. A dependent FIFO
callback receives rejected blocks as unavailable so it can abandon partial
state. Check availability before reading addresses or metadata. The standard
complete-frame path suppresses a rejected cycle. Only the device
callback may interpret the loan addresses as device pointers. Submit all
work on its borrowed stream and never retain addresses beyond completion.
PipeWireAO drains before returning loans. A persistent drain failure retains
the affected resources until process exit. Use a separate process for recovery.

With the CPU driver double, set `PW_TEST_UDMABUF=1` to export sealed memfd
backing through `/dev/udmabuf`. The test peer maps real DMA-BUFs and brackets
access with `DMA_BUF_IOCTL_SYNC`. To repeat the two CPU tests with real descriptors, use

```sh
PW_TEST_UDMABUF=1 meson test -C build-loans --print-errorlogs pw-test-rdma pw-test-rdma-admission
```

For a separate FGN integration check, pass a graph configuration followed by
`device` to pw-test-rdma-chain to exercise a device identity chain.
These tests exercise file descriptors and callback ordering only.
