# Device-only GPUDirect RDMA handoff

The optional API in `pipewire/rdma.h` lends device addresses to a dedicated
coordinator. It requires a 64-bit Linux build with `-Dgpudirect=true`, CUDA
driver headers with PCIe DMA-BUF range export, and the CUDA driver library.
The default build exports the same functions and returns `-ENOTSUP`.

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
4. Pass inputs followed by outputs to `pw_rdma_begin`. Addresses include both
   map and chunk offsets. Admission checks FD identity, access, capacity,
   alignment, distinct allocations, implicit fences and context. Explicit
   timelines are unsupported. The host flushes peer writes when device ordering
   requires it. On failure, submit nothing. A pending peer returns `-EAGAIN`.
5. Submit graph work in the owning context. Keep all storage and descriptors
   exclusively borrowed. Call `pw_rdma_finish` exactly once after success,
   rejection or application failure. It synchronizes the **entire primary
   context** before setting completed sizes as a group. This can block and
   includes unrelated streams. Never call it on an RT data loop.
6. Queue or notify the peer only after accepted completion. Discard leaves
   sizes zero but does not undo device writes or controller state. Use a
   transactional graph and distinct uncommitted output slots. On a failed
   finish, quarantine every loan, stop the peer, and tear down the session.
7. Stop transfers, deregister the allocations and close every duplicate before
   destroying the pool. Failed cleanup retains ownership for a destruction retry.

## CPU-only validation

With suitable CUDA headers on the compiler search path, build and run
`meson test -C build pw-test-rdma`. The test links the implementation directly
against `src/tests/rdma-test-driver.c`. It uses shared memfd pages to simulate
device storage. It never links the CUDA driver. Never install the test provider.
The test covers allocation rollback, admission, visibility policy, payload
offsets, rejection, publication and failed completion.

Deployment qualification still requires real peer registration, CQ completion,
write visibility, buffer rotation, fault injection and timing on the target
PCIe topology. Neither the mapped DMA-BUF option nor a successful CPU test
demonstrates a direct hardware path.
