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

### Clock reads without a system call

Both kinds of programs read the clock from a page the kernel maps into them.
`syscalls/vdso.c` is the 64-bit one. `syscalls/vdso32.c` is for i386 programs,
such as 32-bit Windows games under Wine; its page also holds the signal return
code. The page also has `__kernel_vsyscall`, and `AT_SYSINFO` must point at it:
given a clock page, glibc makes its i386 system calls through that address. It
uses `int 0x80`, as `SYSENTER` is not set up.

### System call filters

A seccomp filter runs on every system call of its threads. For each chain of
filters the kernel remembers which calls are allowed whatever their arguments
are, and lets those through without running the filters again. A newly added
filter starts with an empty memory (`sched/seccomp/seccomp.c`).

## Waiting for events

`poll`, `select` and `epoll` sleep on the wait queue of each file and are woken
by `epoll_notify_event()`. An epoll set also looks at all its files again from
time to time, because some drivers never notify:

- A file whose driver notifies every change sets `FS_POLL_NOTIFIES` in its node
  flags. If all files in a set have it, the gap between two looks grows from
  10 ms to 100 ms, so the looks wake the CPU about 10 times a second, not 100.
  Events do not shorten it again. Pipes, eventfd, timerfd, signalfd, pidfd, inotify,
  Unix, IPv4, IPv6 and netlink sockets, terminals, input devices, graphics
  devices, rfkill, `mountinfo` and the first reader of a named FIFO have it.
- A file without a poll handler never changes its state, so it is not looked at
  and does not count: `/proc/swaps`, `memory.pressure`, ALSA control devices.
- One other file without the flag keeps the whole set at 10 ms. PCM sound
  devices, cameras, FUSE, other FIFO ends, io_uring, packet sockets and an epoll
  set inside another one are such files.
- `[EPOLL] missed wake` in the log means that a look found an event nobody
  announced. After four of them the set stays at 10 ms; fewer are forgotten
  after 64 looks that find nothing. For a file with the flag this is a driver
  bug: add the missing `epoll_notify_event()`.

`scripts/tests/pty/run.sh` and the `announce` case of `scripts/tests/tcp/run.sh`
check on the host that every change is announced. In a guest,
`scripts/tests/test_epoll_sources_boot.py` measures the delay for each source.

`poll` and `select` look up their descriptors once per call and join all wait
queues in one step (`wait_queue_add_batch()`). `scripts/tests/wait_batch/run.sh`
races that with wake-ups on the host.

The number of timerfds is not limited; `scripts/tests/timerfd/run.sh` tests them on
the host.

Set the flag only if every change of readiness, including errors and hang-up,
is announced.

## Faults and signal handlers

A SIGSEGV, SIGBUS, SIGILL or SIGFPE caused by an instruction belongs to the
thread that ran it, and is delivered before any other pending signal. Programs
may fault again inside a handler (`SA_NODEFER`) or leave it with `siglongjmp()`.
If the signal is blocked or ignored the program ends, as on Linux.
`scripts/tests/test_segv_handler_boot.py` checks this in a VM.
