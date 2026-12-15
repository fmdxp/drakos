# Shared memory (Milestone 12)

`SharedMemoryObject` owns a bounded array of zero-initialized order-0 PMM pages.
The maximum object size is 16 MiB. It exposes no physical frame addresses or
kernel virtual pointers to Ring 3. User mappings are 4 KiB leaves in independent
process page tables and reference the same backing frames.

## Ownership and lifetime

The object begins with one creator reference. Installing a process-local handle
retains it; acquiring a handle temporarily retains it; each shared VM region
retains it independently. The final object reference frees all backing frames
exactly once. Closing a handle therefore does not invalidate an active mapping.
Different processes have separate VM-region records and may map the same object
at different virtual addresses or map distinct page-aligned offsets.

Mapping records are published only after every requested PTE succeeds. If a
page-table allocation or existing PTE prevents a later page from mapping, the
operation unmaps only leaves created by that attempt and leaves prior mappings
intact. Each leaf is a borrowed VMM mapping: the VMM never frees the shared data
frame. The shared object remains the sole owner.

Unmap validates that the requested range belongs to one shared region and that
all PTEs point at the expected object frames. It removes the PTEs and completes
VMM TLB invalidation before removing the VM-region reference. The local
reference and region snapshot keep the object alive through that operation.
Process teardown destroys the inactive address space with the existing
cross-CPU TLB flush, then clears VM-region metadata; thus mapped frames remain
alive until no stale translation can access them. A terminated process with a
mapping is covered by the four-CPU QEMU test.

## Rights and API

The small libc interface is declared in
`userspace/libc/include/shared_memory.h`:

```c
int shared_memory_create(size_t size);
intptr_t shared_memory_map(int handle, uintptr_t address, size_t size,
                          size_t offset, unsigned permissions);
int shared_memory_unmap(uintptr_t address, size_t size);
int64_t spawn_with_shared_memory(const char *path, const char *const argv[],
                                 const char *const envp[], int handle,
                                 unsigned permissions);
int shared_memory_take_inherited(void);
```

Successful create returns a generation-checked local handle; successful map
returns a user virtual address. Failures are negative errno values. Syscall 3
(`close`) closes only the local handle. Create size, map size, offset, explicit
address, and unmap size must be 4096-byte aligned; the object is 1 page through
16 MiB, and mappings must fit within both the object and the lower user range.
Passing address zero asks the kernel to reserve a candidate address.

The creator receives READ, WRITE, MAP, and DUPLICATE. Mapping always requires
READ and MAP; WRITE is allowed only with a WRITE-capable handle. EXECUTE and
unknown mapping flags are rejected. Shared-memory mapping requires CPU NX
support so data mappings can be made non-executable. `spawn_with_shared_memory`
is the only cross-process transfer path in this milestone: it passes one
capability to a new direct child, which gets READ and MAP plus optional WRITE.
The transfer requires DUPLICATE and every requested right from the parent.
The child takes its local handle once with `shared_memory_take_inherited`; no
general handle-table lookup or transfer to an already-running process exists.

READ is inherent in x86 user mappings; WRITE is controlled by the PTE and
handle rights. Rights restrict access to mappings created through the kernel
API. The kernel cannot prevent a process from copying bytes it has read into a
different writable buffer.

## Synchronization

Kernel metadata updates reuse the process user-mapping spinlock, VM-region table
lock, VMM lock, and reference-count atomics. Mapping operations do not block
while holding these locks. VMM performs the existing cross-CPU page invalidation
for map/unmap; process teardown flushes address spaces before releasing region
references. These are kernel lifetime guarantees, not a userspace lock API.

Processes coordinate concurrent reads and writes themselves using atomics or
other application-level protocols in shared memory. The implementation adds no
futex, mutex, or semaphore facility. QEMU verifies shared writes on four virtual
CPUs, but does not exhaustively explore all SMP interleavings.

## Verification and limits

`make test-vmm` exercises the actual shared object, PMM frames, page tables, VM
regions, permission flags, failure injection at intermediate table allocation,
partial-map rollback, collision rollback, and final-reference frame release.
`make qemu-test-shared-memory` runs independent Ring 3 processes on four virtual
CPUs and checks cross-process writes at distinct virtual addresses, rights
restriction (including a QEMU write fault on a read-only shared page),
close-while-mapped, concurrent map/unmap, and termination with an active
mapping.

Mappings are eager, private to the object, and limited to 16 MiB. There is no
resize, file backing, copy-on-write, arbitrary handle transfer, shared-memory
name service, or futex. Host and QEMU coverage is targeted; it is not a formal
proof of SMP correctness or a complete system security boundary.
