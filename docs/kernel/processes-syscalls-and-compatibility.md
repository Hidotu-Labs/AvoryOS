# Processes, syscalls, and compatibility

The syscall dispatcher and syscall implementations live in
`kernel/src/syscalls/`. Process/thread state and scheduling live in
`kernel/src/sched/`; ELF loading and the transition to user mode are part of
the process execution path.

## Syscall path

The x86_64 entry stub saves user state, dispatches through the kernel's
registered syscall handlers, and returns either a result or a negative errno.
Handlers are registered by subsystem during `syscall_init()` (process,
memory, sockets, signals, timers, polling, shared memory, and asynchronous
I/O). Unregistered syscall numbers return `ENOSYS`; a Linux syscall name
appearing in a tracing table is not proof that its handler is implemented.

The implemented interfaces include process creation/exec/exit/wait, file
descriptors and filesystem calls, memory mappings, signals, futexes, timers,
poll/epoll, sockets, shared memory, namespaces, and selected Linux
compatibility calls. The code also contains a 32-bit compatibility dispatcher.
Presence of a handler is not a claim that every Linux ABI corner case is
implemented.

For build-time syscall tracing, pass `SYSCALL_LOG` to the kernel build:

```sh
make -C kernel SYSCALL_LOG=1
make -C kernel SYSCALL_LOG=browser
make -C kernel SYSCALL_LOG=sddm
```

`1` traces every process and is very noisy; `browser` and `sddm` filter
selected process trees. These are compile-time settings, not kernel command
line options. The generic test inventory and boot-based checks are in
[testing and diagnostics](../development/testing-diagnostics-and-benchmarks.md).

The target userland uses glibc from the Axon rootfs. Compatibility should
therefore be described in terms of actual programs and tests rather than as
full Linux compatibility. Existing test programs cover syscall behavior,
signals, futexes, process lifecycle, sockets, and memory operations; see
[testing and diagnostics](../development/testing-diagnostics-and-benchmarks.md).

Sources: [syscall implementations](../../kernel/src/syscalls/),
[process and scheduler code](../../kernel/src/sched/),
[userland tests](../../userland/),
[glibc toolchain setup](../../scripts/glibc-toolchain.sh).
