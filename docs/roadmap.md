# drakos development roadmap

This roadmap records implementation dependencies observed in the current tree.
It does not imply that listed future capabilities already work.

## Userspace process-launching foundation

- **Milestone 1 complete:** process lifecycle, creator/thread/deferred-cleanup
  references, explicit user address-space creation, and transactional process
  initialization are documented in
  [process-lifecycle.md](process-lifecycle.md).
- **Milestone 2 complete:** reusable ELF64 `ET_EXEC` validation and loading
  into a caller-owned address space is implemented and host-tested. The loader
  does not create processes or threads; see [elf-loading.md](elf-loading.md).
- **Milestone 3 complete:** `user_process_create_from_elf` prepares a process,
  image, initial ABI stack, and ring-3 thread before scheduler publication.
  QEMU verifies user instructions, stack state, a `getpid` syscall, failure
  rollback, and deferred cleanup; normal boot still starts no user process.
  See [user-process-launch.md](user-process-launch.md).
- **Milestone 4 complete:** bounded arguments and environment are copied to a
  System V AMD64 initial stack; libc startup passes `(argc, argv, envp)` to
  `main`; host and QEMU tests check the values. See
  [user-process-launch.md](user-process-launch.md).
- **Milestone 5 complete:** `exit` preserves a process status, terminates all
  process threads across CPUs, and defers resource cleanup until no thread can
  use the address space. Four-CPU QEMU tests cover concurrent exit, status
  defaults, and unrelated-process progress. See
  [process-lifecycle.md](process-lifecycle.md).
- **Milestone 6 complete:** parent-owned child links retain child objects;
  `waitpid` supports a selected child or any child, blocks without polling,
  collects status once, and safely orphans children when a parent exits. Host
  lifecycle tests and four-CPU QEMU wait/reap races pass. See
  [process-lifecycle.md](process-lifecycle.md).
- **Milestone 7 complete:** syscall 62 requests process-wide termination of a
  direct child. The scheduler marks every target thread dead, reschedules
  remote CPUs, and uses the existing deferred cleanup and `waitpid` status
  paths. Four-CPU QEMU checks invalid/unrelated PIDs, a two-thread child, and
  status collection; see [process-lifecycle.md](process-lifecycle.md).
- **Milestone 8 complete:** per-thread user-stack mappings are retired before
  address-space references, process and address-space creation rollback is
  failure-injection tested, and four-CPU QEMU checks exercise process cleanup,
  active-root rejection, and SMP teardown. The SMP test exposed and fixed
  shootdowns targeting CPUs that had already switched away from a private user
  root. The current CR3 reload model and remaining limitations are documented
  in [process-lifecycle.md](process-lifecycle.md).
- **Milestone 9 complete:** normal boot attempts to load `/sata/ssm.elf` after
  kernel services, SMP, and scheduler startup. Syscall 59 provides bounded
  direct-child spawn through the existing transactional ELF launcher. The
  Ring 3 SSM loads the VFS configuration, starts dependency-ordered services,
  blocks in `waitpid`, collects statuses, applies restart policy, and performs
  reverse-order controlled shutdown. Four-CPU QEMU tests exercise service
  execution, dependency ordering, missing/invalid optional executables,
  restart behavior, and shutdown; see
  [user-process-launch.md](user-process-launch.md) and
  [system-service-manager.md](system-service-manager.md).

## System services

The SSM runtime is implemented in `userspace/ssm/`. Its host policy tests are
`make test-ssm`; actual process management is exercised by
`make qemu-test-userspace` with four virtual CPUs. Runtime timeouts, service
privilege separation, SSM IPC integration/service discovery, shell/login, and
recovery userspace remain future work and are not part of Milestone 9.

See [system-service-manager.md](system-service-manager.md) for the current
architecture, config format, test scope, and explicit limitations.

## Kernel IPC

- **Milestone 10 complete:** reference-counted message endpoints use bounded
  16-slot FIFO queues with 256-byte copied messages, explicit close and queue
  results, blocking receive on the scheduler wait latch, and thread-owned
  operation references for termination cleanup. Host queue/concurrency tests
  and four-CPU QEMU wake, close, and process-termination tests pass. See
  [ipc.md](ipc.md).
- **Milestone 11 complete:** Ring 3 endpoint syscalls and libc wrappers support
  create, send, blocking receive, shutdown, and one explicit endpoint capability
  passed to a newly spawned direct child. Four-CPU QEMU tests verify actual
  communication between independent Ring 3 processes. SSM integration remains
  future work. See [ipc.md](ipc.md) and [syscalls.md](syscalls.md).
- **Milestone 12 complete:** shared-memory kernel objects own zeroed physical
  frames; per-process VM-region references keep objects alive independently of
  handles; transactional borrowed PTE mappings share those frames across user
  address spaces. Restricted direct-child capability inheritance supports
  read-only or writable handles. Four-CPU QEMU verifies independent Ring 3
  mappings, cross-process writes, rights checks, handle closure, and termination
  with an active mapping. See [shared-memory.md](shared-memory.md).

## Other documented memory and userspace limits

- `mprotect`, file-backed VM fault resolution, and Copy-on-Write are not
  implemented.
- NX enforcement is unavailable on CPUs without NX support.
- The current user isolation boundary is an early kernel foundation, not a
  complete security model.
