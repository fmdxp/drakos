# drakos System Service Manager

## Runtime status

The SSM policy core is also used by the freestanding userspace runtime in
`userspace/ssm/main.cpp`. At boot, the kernel opens `/sata/ssm.elf` through the
VFS, creates the initial process with `user_process_create_from_elf`, supplies
`/sata/ssm.cfg` as its argument, and publishes its first thread after scheduler
and SMP initialization. The SSM itself runs in Ring 3 and is the parent of the
service processes it starts.

SSM loads the configuration from VFS, uses the existing parser and dependency
planner, opens each executable to check that it is available, and launches it
through syscall 59 (`spawn`). The kernel spawn path uses the existing
transactional ELF process launcher and copies bounded path, argument, and
environment data from the caller before loading. Each spawned process is a
direct child, so SSM can block in `waitpid(-1, ...)`, collect its exit status,
and apply policy without polling or holding an SSM lock. Restarted processes
replace the PID recorded for that service.

The default configuration starts two diagnostic workers: `base` prints a
startup line and remains active; `child` depends on `base`, prints its own
startup line, and remains active. This keeps the initial SSM process alive as
the service monitor. `services-test.cfg` is a QEMU fixture that additionally
exercises a successful diagnostic exit, `Always` and `OnFailure` restart,
optional missing/invalid executables, and controlled shutdown. It is not
installed as the default configuration.

## Configuration version 1

The file is line based. Blank lines and lines whose first non-space character
is `#` are ignored. Values may be unquoted or double-quoted; quoted values
support `\\` and `\"` escapes. The parser has fixed capacities documented in
`userspace/ssm/service_manager.hpp` and rejects unknown keys, unsupported
versions, malformed values, missing required services, and over-capacity
definitions.

```ini
version = 1

[service base]
name = "Initial diagnostic worker"
exec = /sata/bas.elf
restart = never

[service child]
name = "Dependent diagnostic worker"
exec = /sata/chi.elf
depends = !base
restart = never
```

`depends = !id` declares a required dependency; `depends = ?id` declares an
optional dependency. Required dependencies must exist and be in `Running`
state before a dependent can start. Cycles and unresolved required
dependencies make planning fail. The startup plan is deterministic and
preserves registration order when dependencies allow it.

Each service may contain `arg = value` and `env = NAME=value` entries. The
runtime passes those values to `spawn` as `argv` and `envp`; the executable path
is also `argv[0]`. Executable paths are VFS paths. Missing files and ELF load
errors are reported as service startup failures. `optional = true` prevents an
optional service's startup or runtime failure from stopping unrelated
services. A required service failure initiates shutdown of already-started
services and makes SSM exit with an error.

Restart policies are `never`, `on-failure`, and `always`. An intentional stop
does not restart. `restart-limit` bounds retries and the delay doubles from
`restart-backoff-ms` up to `restart-backoff-max-ms`. Restart decisions and
delays come from the tested policy core. The runtime has no independent timer
or event thread: it uses the supported blocking `waitpid` syscall and
`nanosleep` backoff.

## Failure and shutdown behavior

If the initial SSM file is missing, invalid, or cannot be published, the
kernel logs a user-readable diagnostic and continues in the initialized kernel
state without a partially published process. SSM configuration read, parse,
or dependency-plan failures are logged in Ring 3 and cause SSM to exit with a
nonzero status. Optional service failures are recorded and the remaining
eligible services continue. A required startup failure or exhausted required
restart policy stops active services.

Shutdown walks the computed startup plan in reverse. For each running direct
child it uses the existing `terminate(pid, status)` request and blocks in
`waitpid(pid, ...)` before moving to the next service. The intentional-stop
state suppresses restart policy. The shutdown guard makes repeated internal
shutdown requests idempotent. This is a process-level shutdown path, not a
power-management or reboot facility.

## Tests and SMP scope

`make test-ssm` tests parsing, duplicate identifiers, dependency validation and
ordering, lifecycle transitions, restart decisions, retry limits, and capped
backoff. `make qemu-test-userspace` boots with four virtual CPUs and an AHCI
FAT32 disk containing the initial executable, service executables, test
configuration, and invalid ELF fixture. It checks Ring 3 SSM execution,
service process creation, missing/invalid service handling, dependency worker
execution, observed exit statuses, restart, reverse-order termination, and
reaping. `make qemu-test-userspace-default` checks the default persistent
service set; `make qemu-test-userspace-failures` checks missing and invalid
initial SSM executables; and `make qemu-test-ssm-required-failure` checks
required startup failure and reverse-order cleanup. Kernel SMP runtime checks
are covered separately by `make qemu-test-address-space`.

The SSM runtime is single-threaded; service state is owned by that one event
loop. Scheduler, process termination, wait/reap, address-space lifetime, and
cross-CPU thread retirement use the kernel's existing SMP synchronization.
The four-CPU test exercises simultaneous service activity and blocked waits,
but it is not an exhaustive concurrency proof and does not instrument the CPU
on which every service ran.

## Limits

- There is no shell, user login, IPC service discovery, or graphical session.
- The initial user process is the SSM itself; the kernel does not provide a
  separate init process that supervises SSM.
- The default workers are small diagnostics, not production system services.
- Service startup and shutdown timeout fields are parsed by the policy core
  but are not enforced by this runtime.
- A persistent required-service failure shuts down managed services and exits
  SSM; there is no fallback shell or recovery userspace.
- Storage is required for `/sata/ssm.elf`, its configuration, and service
  executables. If the device or mount is unavailable, the kernel remains
  operational and reports the missing initial executable.
- The syscall currently launches VFS paths available to the caller; there is
  no executable permission model or service privilege separation.
