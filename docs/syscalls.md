# Syscall ABI notes

System calls use the existing x86-64 register ABI and return either a
nonnegative value or a negative errno value in RAX. The current libc wrappers
return those negative values directly; they do not set a global `errno`.

## IPC calls (Milestones 11-12)

| Number | Call | Arguments | Success |
| ---: | --- | --- | --- |
| 200 | `ipc_endpoint_create()` | none | process-local handle |
| 201 | `ipc_send(handle, message, size)` | RDI, RSI, RDX | `0` |
| 202 | `ipc_receive(handle, buffer, capacity, size_out)` | RDI, RSI, RDX, R10 | received byte count |
| 203 | `ipc_shutdown(handle)` | RDI | `0` |
| 204 | `spawn_with_ipc(path, argv, envp, endpoint)` | RDI, RSI, RDX, R10 | child PID |
| 205 | `ipc_take_inherited_endpoint()` | none | one child-local handle |

The existing syscall **3**, exposed through `ipc_close(handle)`, closes only
that process-local handle. Syscall 203 closes the shared endpoint queue and
requires ADMIN rights. Closing a local handle does not invalidate references
held by another process. A handle inherited by `spawn_with_ipc` has READ and
WRITE only, so it cannot shut down the shared queue or duplicate the endpoint.

`spawn_with_ipc` accepts only a valid endpoint handle with DUPLICATE, READ, and
WRITE rights and creates one direct child through the existing transactional
loader. The kernel retains and installs the endpoint into the child's local
handle table before publishing its initial thread. The child retrieves that
handle once with syscall 205. No kernel pointer or parent handle-table entry is
exposed.
Ordinary `spawn` does not inherit handles.

## Shared memory calls (Milestone 12)

| Number | Call | Arguments | Success |
| ---: | --- | --- | --- |
| 206 | `spawn_with_shared_memory(path, argv, envp, handle, permissions)` | RDI, RSI, RDX, R10, R8 | child PID |
| 207 | `shared_memory_take_inherited()` | none | one child-local handle |
| 208 | `shared_memory_create(size)` | RDI | process-local handle |
| 209 | `shared_memory_map(handle, address, size, offset, permissions)` | RDI, RSI, RDX, R10, R8 | user virtual address |
| 210 | `shared_memory_unmap(address, size)` | RDI, RSI | `0` |

Syscall 3 closes the local shared-memory handle. Create size, map size, offset,
address, and unmap size are page aligned; object size is between one page and
16 MiB. Mapping permissions are `READ` and optional `WRITE`; execute and unknown
bits are rejected. Address zero asks the kernel to select a user virtual range.
The map handle must have READ and MAP, plus WRITE for a writable mapping.
Invalid/stale/insufficient-rights handles return `-EBADF`; malformed sizes,
offsets, flags, and ranges return `-EINVAL`; frame or page-table exhaustion
returns `-ENOMEM`. Shared-memory mapping also requires NX support so the kernel
can enforce non-executable mappings.

`spawn_with_shared_memory` transfers only a valid shared-memory object handle
with DUPLICATE and the requested rights. The direct child receives READ and
MAP, and WRITE only if requested. No other handle rights are inherited. The
child retrieves this handle once with syscall 207. Details about frame lifetime,
mapping references, cleanup, and libc declarations are in
[shared-memory.md](shared-memory.md).

Messages are copied in and out of kernel memory and are at most 256 bytes. Send
does not block and returns:

- `-EBADF` for an invalid, stale, wrong-type, or insufficient-rights handle.
- `-EFAULT` for an invalid message pointer.
- `-EMSGSIZE` for a message larger than 256 bytes.
- `-EAGAIN` when the bounded queue is full.
- `-EPIPE` after endpoint shutdown.

Receive blocks until a message or shutdown. `capacity` must be at most 256 and
`size_out` must be writable. A successful call returns the byte count and
writes it to `*size_out`. A too-small buffer returns `-EMSGSIZE`, writes the
required size, and leaves the message queued. Invalid user ranges return
`-EFAULT`; shutdown with an empty queue returns `-EPIPE`. The destination is
revalidated when a blocked receive wakes. If it became invalid while sleeping,
the result is `-EFAULT`; the dequeued message is consumed, but endpoint queue
state remains consistent.

Endpoint creation returns `-ENOMEM` if endpoint allocation fails and `-EMFILE`
if the process handle table has no free slot. `ipc_shutdown` returns `-EALREADY`
if the endpoint was already shut down. `ipc_take_inherited_endpoint` returns
`-ENOENT` when this child did not receive an endpoint or already took it.

The libc surface is declared in `userspace/libc/include/ipc.h`. The queue is a
single shared FIFO; it is not a directional endpoint pair. Multiple receivers
compete for the next queued message. Userspace protocols must coordinate
message order. Blocking receive has no timeout or separate cancellation result.
