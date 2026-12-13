# Initial user-thread preparation

`user_process_create_from_elf` in `include/kernel/user_process.hpp` connects
the process lifecycle, ELF loader, user stack, thread context, and scheduler.
The caller supplies an already-open `VFS::FileObject` and an executable byte
range. The helper keeps the file caller-owned and returns a `UserProcessImage`
containing the process's creator reference, entry point, initial stack pointer,
and image metadata.

The preparation order is:

1. Create an unpublished user `Process` with its own address space.
2. Load and validate the ELF image into that address space and register its
   VM regions.
3. Allocate the initial user thread, kernel stack, and one-page user stack.
4. Validate argument/environment arrays and bounded strings, then initialize a
   System V AMD64 process-entry stack with copied strings, pointer arrays,
   null terminators, a null auxiliary vector terminator, and 16-byte aligned
   RSP. The strings and pointers are inside the process's one-page user stack.
5. Validate the initial context and publish the fully initialized thread to
   the scheduler.

The thread context uses the existing `iretq` path with user CS `0x23`, user SS
`0x1b`, IF enabled, and IOPL clear. Its RIP is the validated ELF entry point.
The scheduler API now returns `SchedulerPublishResult`; it retains the
address-space and process thread references before adding a thread to the
shared run queue. User-thread initialization reports a `ThreadInitResult`,
including separate stack allocation, map, and VM-region failures.

On failure, no thread is published. The helper destroys the unpublished
process, which reclaims ELF mappings, registered image regions, and any stack
resource already attached. The supplied file remains caller-owned. Cleanup
failures are treated as kernel errors instead of being silently ignored.
During thread retirement, the thread's own user stack mapping is removed before
its address-space reference is dropped; failed unpublished creation follows the
same stack cleanup ownership path.

`user_process_create_from_elf` accepts `UserProcessArguments` with kernel-owned
pointer arrays. It rejects missing arrays or strings, more than 32 arguments
or environment entries, strings longer than 255 bytes plus NUL, and aggregate
string storage above 2048 bytes. Pointers are copied into the user stack; no
kernel pointer is exposed. The caller must provide readable kernel pointers
that remain stable for the duration of the call. Invalid input is rejected
before process/address-space allocation, and stack-construction failures
prevent scheduler publication.

At ELF entry, RSP points to `argc`, followed by `argv[0..argc-1]`,
`argv[argc] == NULL`, `envp[0..envc-1]`, `envp[envc] == NULL`, and the
`AT_NULL, 0` auxiliary-vector terminator. RSP is 16-byte aligned. Argument,
environment, and terminator pointers are user virtual addresses in the stack
page. `userspace/libc/crt0.S` passes these values as `(argc, argv, envp)` to
`main`; existing applications can ignore them. The libc does not yet parse
auxiliary-vector entries or provide a richer process startup runtime.

The built `userspace/args_env_test.elf` validates the entry stack. The QEMU
address-space test uses the same assembly test program in a minimal test ELF,
launches it through this API with two arguments and one environment entry, and
verifies ring-3 code checks, pointer/string contents, stack alignment, a
`getpid` syscall, and controlled invalid-opcode retirement. The kernel test
also checks the exception's CPL, RIP, RSP, process association, and stack
marker. Failure injection covers ELF validation, thread allocation,
user-stack allocation and mapping, thread initialization, scheduler publication,
process-object allocation, address-space creation, and invalid parent-child
registration. The invalid-parent case verifies the propagated error, null
output process, and cleanup of its test parent reference; it does not count all
physical frames used during the ELF transaction.

## Initial process and userspace spawn

After kernel initialization, scheduler and SMP startup, and creation of
essential kernel service threads, `kernel_main` opens `/sata/ssm.elf` through
the VFS and calls `user_process_create_from_elf`. The process is published by
the existing transactional launcher and receives `/sata/ssm.cfg` as its
configuration argument. The initial process is the userspace System Service
Manager (SSM), not a shell or desktop. Missing or invalid files and process
creation failures are logged while the kernel remains available for diagnosis.

Syscall 59, exposed as `spawn(path, argv, envp)` in libc, creates a direct child
of the caller. The kernel copies the absolute VFS path and bounded
argument/environment arrays from the caller's address space before loading the
ELF. It uses the same process, ELF, user-stack, and scheduler publication
transaction as the initial launcher. A failed spawn returns an error and does
not publish a partial child. The returned PID can be monitored using the
existing `waitpid`; a direct child can be stopped with `terminate`.

Milestone 11 adds `spawn_with_ipc(path, argv, envp, endpoint)`. This is a
deliberate one-endpoint capability handoff to that new child: the kernel
installs a read/write-only handle before the child thread is published. The
child retrieves it once with `ipc_take_inherited_endpoint()`. This does not
inherit other parent handles or permit transfer to an unrelated process; see
[`ipc.md`](ipc.md).

SSM uses the existing policy parser and dependency plan. It waits for child
termination through blocking `waitpid(-1, ...)`, records statuses, applies
Never/OnFailure/Always restarts with bounded backoff, and stops services in
reverse startup order on required failure or its QEMU shutdown path. The default
configuration starts two small diagnostic workers; the QEMU fixture separately
tests restart and failure behavior. See
[system-service-manager.md](system-service-manager.md).

## Limits

- A general-purpose shell, login, and service privilege separation are not
  implemented.
- The one-page initial stack and fixed count/string/storage limits are
  intentionally bounded. Auxiliary-vector data currently contains only
  `AT_NULL`.
- SSM startup/shutdown timeout fields are parsed but are not enforced. The
  initial user process requires the FAT32 `/sata` mount and its
  executable/configuration files; a missing file is recoverably reported.
- The test program terminates through the existing fault-retirement test path;
  process exit is provided by the `exit` syscall and is documented in
  [process-lifecycle.md](process-lifecycle.md).
- ELF format limits are documented in [elf-loading.md](elf-loading.md).
