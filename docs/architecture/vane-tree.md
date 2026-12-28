# VANE tree

VANE (Versatile Adaptive Node Engine) is the default runqueue of the PULSE
scheduler. It keeps tasks in exact order: lowest service first, then first in,
first out. The core is [vane_tree.h](../../kernel/src/lib/vane_tree.h), the
adapter is [pulse_vane.c](../../kernel/src/sched/pulse/pulse_vane.c), and the
types and build switches are in
[pulse.h](../../kernel/include/ascension/sched/pulse.h).

## Structure

- **Front:** a small sorted group that holds the first tasks of the queue. On a
  desktop the whole queue usually fits here.
- **Back:** an exact red-black tree for everything else, with cached first and
  last entries.

Every key in the front comes before every key in the back, so the next task is
the head of the front, or the first entry of the back when the front is empty.
Removing a task never refills the front from the back. That keeps the cost of
one removal bounded.

## Rules for changes

- The tree node is the first member of the scheduling entity. The tree never
  allocates or frees.
- A queued key must not change in place. Rebasing is the only exception, and
  the core does it.
- The caller holds the runqueue lock.
- Keep the operations inline. Outlined versions measured slower.

## Build switches

| Switch | Default | Meaning |
|---|---|---|
| `PULSE_RQ_BACKEND` | `vane` | `rbtree` and `bucket` are the alternatives |
| `PULSE_VANE_FRONT_CAP` | 16 | Front size of the generic core, a power of two |
| `PULSE_WINDOW` | 1 | Lookahead for tasks that recently woke up |

With the defaults, a runqueue and a scheduling entity take 72 bytes each.

## Performance

On a Ryzen 5 7600, compared with the red-black tree backend, a full dispatch
took about 0.65 to 0.7 times as long with 1 to 16 tasks, and between equal and
8% longer with 32 or more. Bare-metal AvoryOS was not measured.

## Tests

```sh
make -C scripts/tests/pulse
python3 scripts/tests/test_pulse7_bench_boot.py --label vane --cpus 4
```

The differential test compares every operation with a reference model. Run it
after any change to the core or the adapter. The bare-metal procedure is in
[the baremetal README](../../scripts/tests/pulse/baremetal/README.md).
