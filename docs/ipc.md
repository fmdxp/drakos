# Kernel IPC core

Milestone 10 adds a kernel-only message endpoint in `include/kernel/ipc.hpp`
and `src/kernel/ipc.cpp`. It is not exposed as a syscall, and SSM does not use
it. Future syscall work can install `IpcEndpoint` objects into the existing
generation-checked process handle table because endpoints derive from
`KernelObject` and use `KernelObjectType::IpcEndpoint`.

## Endpoint and ownership

`ipc_endpoint_create()` returns a new endpoint with one caller-owned reference,
or `nullptr` if endpoint or queue allocation fails. Release a reference with
`endpoint->release()`. Handle-table installation and acquisition retain the
object using the existing handle ownership rules.

`close()` closes the queue and wakes all blocked receivers. Its first call
returns `Success`; later calls return `AlreadyClosed`. Sends after close return
`EndpointClosed`. Receivers may drain messages already queued; once the queue
is empty, they return `EndpointClosed`. The endpoint and its buffered messages
are destroyed when the last reference is released. Closing does not implicitly
drop caller or handle references.

Each send and receive operation takes a temporary endpoint reference and
records it on the current thread. A blocked receiver therefore keeps the
endpoint alive even if its owner closes and releases its reference. If that
thread is terminated while blocked, thread destruction releases the outstanding
operation reference. Normal completion clears and releases it before returning.
The API requires a running scheduler-managed thread for send and receive;
calling these operations without one returns `SchedulerUnavailable`. Endpoint
creation and close do not require a scheduled caller.

## Messages and queue behavior

The queue holds up to **16 messages**, each up to **256 bytes**. A message is a
length plus copied payload bytes; it contains no pointers or kernel object
references. Zero-length messages are valid. Send copies the payload into the
endpoint before returning; receive copies it into the caller's buffer. Neither
side transfers buffer ownership, and no kernel address is returned.

Send is nonblocking. If all 16 slots are occupied, it returns `QueueFull`
without changing the queue. Multiple senders are serialized by the endpoint
lock; FIFO order is the order in which sends enter that lock. The implementation
does not promise sender fairness.

`receive(buffer, capacity, &size, block)` requires a non-null size output. It
sets the output to zero before waiting, then to the message length when a
message is available. If capacity is too small, it returns `BufferTooSmall`,
stores the required size, and leaves the message queued. A nonblocking receive
on an empty open endpoint returns `WouldBlock`. A blocking receive sleeps on
the scheduler wait channel until a message or close is observed.

## Blocking, wakeup, and SMP

The receiver checks queue state and registers its scheduler wait while holding
the endpoint lock. Send and close update endpoint state and wake registered
threads before releasing that same lock. This ordering closes the empty-check
to sleep lost-wakeup race. The scheduler's existing `THREAD_BLOCKING` and
`THREAD_WAIT_SWITCH` wake latch handles a wake that arrives before switch-out
finishes. Wakeups are broadcast; receivers that lose the queue race recheck
under the endpoint lock and sleep again.

The endpoint spinlock disables local interrupts and serializes queue mutation
across CPUs. It is never held across a scheduler yield. The lock order is
endpoint lock followed by scheduler lock; scheduler operations do not acquire
endpoint locks. A process may be terminated while a thread blocks in receive:
the scheduler retires the thread, and the thread destructor drops its recorded
IPC operation reference. The QEMU runtime test exercises this process-level
termination path on four virtual CPUs.

## Results

`IpcResult` reports `Success`, `InvalidArgument`, `MessageTooLarge`,
`BufferTooSmall`, `QueueFull`, `WouldBlock`, `EndpointClosed`, `AlreadyClosed`,
or `SchedulerUnavailable`. Endpoint creation reports allocation failure with
`nullptr`. Operations made without an available scheduler-managed thread
return `SchedulerUnavailable`.

Blocking receive has no independent interruption or cancellation result. A
terminated thread does not resume to receive an error; its cleanup path releases
the IPC operation reference. There are no blocking senders, timeouts, endpoint
pair abstraction, userspace syscall wrappers, shared memory, or service
registry in this milestone. A future syscall wrapper must validate user ranges
and copy user message data before calling this kernel API.

## Tests

`make test-ipc` exercises allocation failures, message bounds, FIFO ordering,
buffer-too-small preservation, queue-full behavior, empty queue behavior,
multiple queued messages, concurrent senders and receivers, close semantics,
blocked receiver wakeup, and reference cleanup against the actual endpoint
implementation. `make qemu-test-ipc` runs the kernel-backed blocking/wakeup,
close, process termination, and resource-release checks with four virtual
CPUs. These tests are targeted checks rather than an exhaustive proof of all
SMP interleavings.
