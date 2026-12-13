# Process lifecycle and creation ownership

## Scope

This documents user-process creation, execution, process-wide exit, controlled
termination of direct children, parent-child relationships, and wait/reap.
Initial userspace boot and direct-child spawning are provided; see
`docs/user-process-launch.md` and `docs/system-service-manager.md`.

## Lifecycle

`ProcessState` transitions are atomic compare-and-swap operations:

```text
Created -> Initializing -> Ready -> Running -> Terminating -> Exited
                            |                     ^
                            +---------------------+
```

- **Created:** private user-process allocation before resource initialization.
- **Initializing:** the process transaction is acquiring its user address
  space. It is not returned to the caller or eligible for scheduler enrollment.
- **Ready:** process metadata and its owned user address space are initialized.
  A Ready process can exist with zero threads.
- **Running:** the scheduler has selected one of its threads.
- **Terminating:** an explicit userspace exit has requested process-wide
  termination, its final enrolled thread has been retired, or its final
  external reference is being released while it is still empty and Ready.
- **Exited:** owned address space, handles, and VM-region metadata have been
  cleaned. The process object can remain alive while references remain.

There is no Reaped state or global process registry. Exited is terminal; a
successful wait removes the parent-child relationship while the Process object
may remain alive for other outstanding references. Kernel worker processes use
the kernel address space as a borrowed root and start Ready.

## Process exit and controlled termination

The `exit` syscall stores its low 32-bit argument as a signed `int32_t` process
exit status. The first exit request wins if multiple threads call `exit`
concurrently. Processes terminated without an explicit status retain the
default status `0`; `has_explicit_exit_status()` distinguishes that default
from an explicitly supplied zero. The status remains available while the
Exited Process object is retained.

The scheduler serializes process exit with thread publication and selection
under its run-queue lock. It changes Ready/Running to Terminating, marks every
enrolled thread in that process dead, and prevents future publication into the
terminating process. It sends reschedule IPIs to other CPUs currently running
its threads. Threads already inside a syscall are stopped before returning to
userspace by the syscall return check; a thread already in userspace is
preempted by its reschedule IPI. Other processes continue to schedule.

Syscall 62, `terminate(pid, status)`, requests the same process-wide
transition for one direct child. A process may target only a PID still present
in its own child list, which is the authorization check; unrelated and reaped
processes cannot be looked up or targeted. PID zero returns `EINVAL`; a PID
that is not an unreaped direct child, or a child no longer in a terminable
state, returns `ESRCH`; calls outside a user process return `EPERM`. Success
returns zero. The target is retained while the relationship lock is released
and the scheduler accepts the request, so concurrent reaping cannot invalidate
the target pointer. The syscall never destroys the process directly.

The scheduler applies the request under the run-queue lock used by thread
publication and selection. It records the first requested status; later
requests while the process is Terminating are idempotent and do not replace
that status. It marks all enrolled target threads dead and sends reschedule
IPIs to CPUs running them. A Ready child with no threads enters the existing
deferred cleanup queue directly. Otherwise, the last safely retired thread
queues that same cleanup path. `waitpid` observes the resulting Exited state
and requested status through the existing child relationship.

The final retired thread queues deferred process cleanup. Only after no thread
can be running in the address space does the scheduler destroy process-owned
address-space resources, close handles, clear VM-region metadata, transition
Terminating to Exited, and release its cleanup reference. Thread objects and
the Process remain protected by their existing references until deferred
reclamation finishes. Publishing Exited notifies an attached parent and wakes
its waiters.

Each user Thread owns its one-page user stack mapping and Stack VM-region entry
from successful mapping and region registration until that Thread is retired.
The scheduler removes that region and unmaps the stack after the thread is no
longer current or pending on any CPU, before dropping its address-space
reference. A thread destroyed before publication uses the same cleanup path.
The VMM releases the stack frame because this stack mapping was created as an
owned mapping; thread cleanup never frees a frame separately. If `munmap`
already removed the region, cleanup treats that as completed and does not
unmap a later mapping that reused the address.

## Parent-child ownership and wait/reap

`process_attach_child(parent, child)` establishes a relationship only between
distinct user processes in valid lifecycle states. A parent owns each child
link, and each link holds one child reference so an exited child remains
available for status collection. The child's back-reference to its parent is
weak; this avoids a reference cycle. Relationship mutation and lookup are
serialized by the process relationship lock. PIDs increase monotonically and
the allocator stops rather than wrapping, so a relation cannot accidentally
refer to a later process after PID reuse.

`user_process_create_from_elf` accepts an optional parent Process. The caller
still receives its creator reference. Kernel-created processes may omit a
parent. Syscall 59 now uses this same API to create a caller-owned direct child;
its bounded input-copy and error behavior are described below.

The userspace syscall ABI assigns number 61 to `waitpid(pid, status*)`:

- A positive PID waits for that direct child.
- `-1` waits for any direct child.
- A null status pointer is allowed; otherwise it must reference writable
  userspace memory.
- Success returns the reaped child PID and, when requested, stores its signed
  exit status in an `int32_t`.
- Errors return negative `EINVAL` for PID 0 or values below -1, `ECHILD` when
  there is no matching unreaped child, `EFAULT` for an invalid status pointer,
  `EPERM` outside a user process, and `EAGAIN` if the current thread cannot be
  blocked by the scheduler.

The kernel checks child state and prepares the current thread to block while
holding the relationship lock. A scheduler handoff state latches a wake that
arrives before switch-out completes, closing the condition-check/sleep race
without polling. Child exit and successful reaping wake all threads waiting for
that parent; each waiter rechecks the child list under lock. Only one waiter
can unlink and collect a child. Reaping takes a temporary child reference
before dropping the parent's link reference, then releases it after copying
out PID and status. The status pointer is checked before waiting and checked
again while holding the process mapping-operation lock before copyout; mmap and
munmap use that same lock so a sibling thread cannot remove the output mapping
during the final copy.

If a parent reaches Exited before its children, cleanup clears their weak
parent back-references and releases the parent's child-link references. The
children become orphans and continue running; no userspace init/reaper adopts
them. They do not leak solely because of an abandoned relationship, although
other owners (including a process-creation caller reference) must still release
their references. A future init process may add adoption policy.

The relationship lock serializes concurrent exits, termination requests,
waiters, and reaps on SMP and is never held while a parent blocks. The API does
not add wait options, arbitrary cross-process signaling, or global PID lookup.
Termination is limited to direct children; there is no user/group privilege
model.

## Creation transaction

`Process::create_user` is the creation transaction. It allocates an unpublished
Process object, enters Initializing, creates a VMM address space, attaches the
owned root, initializes its process-owned handle and VM-region tables, and only
then transitions to Ready and returns the creator reference. Process-owned
tables are fixed-capacity members, so their constructors do not allocate or
fail. The address-space allocation is the current fallible resource step.

On allocation failure, the output remains null and the Process object is
released. The VMM address-space creator rolls back its root page if registry
registration fails. A failure while committing the Ready state destroys the
new root before releasing the object; failure to roll back is fatal rather
than silently leaking the root.

The default `Process` constructor is for kernel processes and borrows the
kernel page-table root. User processes must use `Process::create_user`; a
thread constructor no longer creates a process address space implicitly.

## Ownership and cleanup

`Process::create_user` returns one creator reference. `retain` and `release`
manage intrusive atomic references. Each `Thread` retains its containing
Process for its entire object lifetime. Since the scheduler owns an enrolled
Thread until it has safely left every CPU's current/pending context, this
Thread reference keeps the Process alive across scheduling and deferred thread
reclamation. The scheduler also takes an explicit reference when queuing
terminal process cleanup. A parent relationship adds one child reference; the
weak parent pointer adds none. Successful wait or parent orphan cleanup
releases that relationship reference.

The scheduler thread count is protected by the scheduler lock. A process is
not destroyed while that count is nonzero. Each enrolled user thread also
retains its VMM address space; the scheduler releases that VMM reference only
after the thread is no longer executing. When the last thread is retired, the
scheduler transitions the Process to Terminating and tries to destroy its
owned root. Busy or active-root failures are retried through the existing
deferred cleanup queue. Once the root is destroyed, the process closes its
handle table, clears VM-region references, and becomes Exited. The kernel root
is never freed by Process cleanup.

The final `release` uses a temporary destroying reference value to prevent
concurrent retains while it cleans an empty Ready process. If cleanup fails,
the reference is restored and an explicit error is returned so the caller can
retry. A Process object is deleted only after it is Exited and its last
reference is released.

| Resource | Owner and ownership start | Release point |
| --- | --- | --- |
| Process object | Creator reference returned by `Process::create_user` | Final `release` after Exited and all thread, parent-link, and scheduler references drain |
| User root and lower page tables | Process owns the registered VMM address space; VMM owns page-table pages | Process deferred cleanup after thread count and VMM references reach zero and no CPU reports the root active |
| ELF image pages | VMM owned mappings created by the ELF loader; VM-region table records ranges | Address-space destruction after process threads retire; load rollback unmaps pages already installed |
| User stack page and Stack region | Thread records the mapping after map success and registers the region before publication; VMM owns the physical frame. If region registration fails, the mapping is immediately rolled back. | Thread retirement after it is absent from every CPU's active/pending scheduler slots; VMM unmap frees the frame |
| Thread kernel stack and FPU state | Thread object | Thread destructor after scheduler retirement, or immediately for an unpublished thread |
| Process handles | Process handle table owns its handle references | `close_all` during process resource cleanup |
| Parent-child link | Parent list owns one retained child reference; child's parent pointer is weak | Successful wait/reap or parent orphan detachment |
| Scheduler cleanup reference | Scheduler takes one Process reference when final-thread cleanup is queued | After successful terminal cleanup; retained across retries |
| Wait state | Wait queue entries point to Threads; each waiter Thread retains its Process | Wake/recheck and normal Thread retirement; there is no separate wait-object allocation |
| Executable `FileObject` | Caller of `user_process_create_from_elf` | Caller closes/releases it; ELF loading does not take ownership |

## Address-space and SMP cleanup guarantees

The scheduler's global run-queue lock serializes process termination,
thread publication, and thread selection. It removes dead threads only when
they are absent from every CPU's current and switch-pending slots. A retiring
thread switches to another root before its user stack is unmapped, and its VMM
address-space reference remains held until after that unmap. The last thread's
deferred cleanup reference keeps the Process alive while its root is destroyed;
cleanup retries a root that is still active or has outstanding VMM references.

Address-space activity includes the bootstrap processor as well as application
processors. Per-page user unmaps send invalidation IPIs only to online CPUs
whose published active root is the affected user root. CPUs that switched away
have reloaded CR3 without PCID, which discards their non-global translations;
new activations of the root cannot race root destruction because the scheduler
no longer has a live enrolled thread for that process. Shared kernel mappings
still invalidate all online CPUs, including the bootstrap processor. VMM
shootdown waits run with the existing high-priority IPI delivery enabled.

These are kernel/QEMU guarantees under the current no-PCID address-space
switching model. They do not establish device DMA quiescence, real-hardware
behavior, or safety for future shared address spaces, PCID use, or new ways to
activate a root outside scheduler enrollment. Such changes must extend the
shootdown and lifetime protocol before they can be considered safe.

## Thread and scheduler integration

User-thread construction now requires a Ready or Running user Process with an
owned address space. It separately allocates its kernel stack and one user
stack page, reserves a non-overlapping user stack slot atomically, maps the
page, and registers the VM region. A failed mapping or metadata insertion
leaves the thread unschedulable; rollback failure is fatal. Scheduler
enrollment checks process readiness while holding the run-queue lock and
rejects terminal processes. The scheduler marks a process Running only when
selecting one of its threads.

No allocation or blocking wait was added to scheduler critical sections.
Reference changes are atomic; VMM destruction and handle/VM-region cleanup
remain outside the run-queue lock.

## Testing and limitations

Host tests use the Process factory and VMM implementation to verify relationship
registration, invalid/duplicate links, direct-child target validation,
exit-before-wait collection, status preservation, one-time reaping, and orphan
detachment. Four-CPU QEMU tests
exercise the userspace wait syscall, invalid status pointers, concurrent parent
waiters, blocked wakeup, multiple child exits, single reaping, status copyout,
and a parent exiting while a live orphan continues to run. The controlled
termination QEMU test requests termination of a two-thread child from its
parent, exercises cleanup of a Ready child with no threads, checks invalid and
unrelated PIDs, verifies that both child threads stop on four CPUs, then
collects the requested statuses with `waitpid`.

Milestone 8 runtime checks add process-object and address-space-creation
failure injection, invalid-parent registration rollback, 32 repeated empty
process/address-space create-and-destroy cycles, and a two-thread process where
one thread faults while its sibling remains alive. The test verifies that the
faulting thread's stack frame and VM region are released while the process is
still running, then terminates and reaps the remaining thread and checks that
the root registry entry and thread references drain. These are targeted
failure and four-CPU scheduler tests, not exhaustive race proofs.

Direct `scheduler_terminate_thread` still terminates one thread only; the
userspace `exit` syscall and direct-child `terminate` syscall are process-wide.
Dynamic ELF loading and
command-line/environment construction and userspace spawn are implemented.

## Initial userspace and service lifecycle

After kernel initcalls have initialized VFS/storage, the kernel enables
syscalls, initializes SMP and the scheduler, releases application processors,
and creates kernel service threads. It then opens `/sata/ssm.elf` through VFS
and publishes it with the existing transactional
`user_process_create_from_elf` path. Its arguments identify `/sata/ssm.cfg`;
its initial stack uses the same validated System V AMD64 ABI as other launched
user processes. Missing, invalid, or unpublishable initial userspace is
reported to boot diagnostics and leaves the kernel running without a partial
process.

Syscall 59 (`spawn`) lets a user process create a direct child from a VFS ELF
path. It validates and copies the path, argument vector, and environment vector
from user memory before opening and loading the ELF. The kernel uses the
existing process creation transaction and scheduler publication; it does not
maintain a second process loader. Successful children are linked to the
calling process and are therefore subject to the existing direct-child
`waitpid` and `terminate` rules. The caller retains no raw kernel pointers into
its user memory after the copying stage.

The initial process is the SSM runtime. It loads its version 1 configuration
from VFS, uses the existing dependency planner, launches eligible services
with `spawn`, and blocks in `waitpid(-1, ...)` for child exits. It records
statuses, applies the policy core's restart decisions and bounded backoff,
and requests service termination in reverse dependency order during required
failure or its test shutdown. See `docs/system-service-manager.md` for the
configuration and runtime limitations.

The syscall entry stores the user's RSP in a per-CPU GS slot. A syscall may
block and resume on a different CPU, so the scheduler saves that slot in the
outgoing user thread and restores the selected syscall context's value on the
new CPU before `SYSRET`. This preserves the syscall return stack across
migration; it does not change the existing process/address-space ownership or
TLB rules.

## IPC operation lifetime

Kernel IPC endpoints are reference-counted `KernelObject`s. A send or receive
temporarily retains the endpoint and records that reference on the current
Thread. Blocking receive registers a scheduler wait channel keyed by the
endpoint while holding the endpoint queue lock; send and close wake waiters
before releasing that lock. The scheduler's existing wake latch covers
threads between `THREAD_BLOCKING` and switch-out. If process termination kills
a blocked receiver, deferred thread destruction releases its endpoint
operation reference, so endpoint close and final release do not depend on the
waiter returning to kernel code. Full IPC semantics are documented in
[`ipc.md`](ipc.md).

Milestone 11 adds process-local IPC endpoint handles. The ordinary process
handle-table cleanup releases them after the process's threads have stopped.
`spawn_with_ipc` installs a single explicitly selected endpoint into the
unpublished direct child with READ and WRITE rights before scheduler
publication; other handles are not inherited. The child consumes the initial
handle value once through `ipc_take_inherited_endpoint()`.
