# LinuxKPI driver development

LinuxKPI is the selected compatibility layer that lets imported Linux driver
code use AvoryOS kernel services. It is a project-specific subset, not a
complete Linux kernel API or a loadable-module ABI.

## Source layout

- `kernel/linuxkpi/include/` contains the Linux-facing headers provided by
  AvoryOS.
- `kernel/linuxkpi/src/` implements bridges and compatibility services.
- `kernel/src/linuxkpi/` contains native integration points and diagnostics.
- `kernel/linux/` is generated from a pinned upstream Linux subset; imported
  source is kept distinct from AvoryOS-owned shims and overlays.

The imported drivers are linked into a static kernel. Missing APIs should
fail clearly during compilation or linking instead of silently resolving to
unrelated compatibility stubs.

LinuxKPI imports do not produce independently loadable `.ko` files. Driver
changes affect the kernel link and should be tested as a complete boot path;
successful compilation is not equivalent to successful PCI probe or
hardware operation.

## Build gates

When the Linux tree is present, the kernel makefile exposes these selections:

| Variable | Default | Scope |
| --- | --- | --- |
| `KPI_AMDGPU` | `1` | Imported AMDGPU objects |
| `KPI_NOUVEAU` | `1` | Imported Nouveau objects |
| `KPI_R8169` | `1` | Imported Realtek wired driver objects |
| `KPI_RTW89` | `0` | Realtek RTW89 wireless objects |
| `KPI_RTW88` | `0` | Realtek RTW88 wireless objects |

These are build selections, not device support guarantees. Runtime probe
gates and kernel command-line parameters are separate controls. For example,
`kpi_amdgpu=0` disables the AMDGPU probe path for a diagnostic boot.

The imported tree is regenerated from the recorded Linux stable pin. To
refresh it intentionally, update the baseline and subset inputs, run
`scripts/linux-import.sh`, then rebuild and test the selected gate. Do not
edit generated `kernel/linux/` files directly.

## Validation and maintenance

Run the focused kernel/LinuxKPI tests through the build and QEMU workflows.
`scripts/kpi-triage.sh` summarizes compile failures in a generated file under
`build/`; generated diagnostics are not committed documentation. Update the
source-linked compatibility notes here when a real API contract changes.

Sources: [kernel build gates](../../kernel/GNUmakefile),
[LinuxKPI implementation](../../kernel/linuxkpi/),
[kernel integration](../../kernel/src/linuxkpi/),
[triage script](../../scripts/kpi-triage.sh),
[GPU workflows](display-desktop-and-gpu-support.md).
