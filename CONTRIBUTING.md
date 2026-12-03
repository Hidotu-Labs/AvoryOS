# Contributing to AvoryOS

Thank you for considering a contribution to AvoryOS. The project is an
experimental x86_64 operating system, so changes to the kernel, drivers,
boot flow, and image tooling can affect the whole system. Keep changes
focused, explain their impact, and verify them with the most relevant
available build or test.

## Before you start

- Read the [project README](README.md) and the relevant guides in
  [`docs/`](docs/index.md).
- For substantial changes, open an issue or discussion first so the intended
  behavior and scope can be agreed before implementation.
- Check the current worktree before editing. Avoid including unrelated local
  changes in a commit or pull request.
- Do not include credentials, private keys, personal data, generated build
  outputs, or files unrelated to the change.

## Development setup

The supported top-level build targets x86_64 on a Linux host. Start with the
dependency and bootstrap instructions in
[`docs/getting-started/building.md`](docs/getting-started/building.md):

```sh
./bootstrap.sh
make
```

The default `make` builds more than the kernel: it prepares the regular root
filesystem, boot ISO, desktop disk image, OVMF, and the configured Nouveau
firmware profile. Use a narrower target when appropriate, and account for
host dependencies documented in the build guide.

## Making changes

- Follow the surrounding code's conventions and keep each change focused.
- Prefer fixing the underlying issue over adding a workaround or an
  unrelated abstraction.
- Update relevant documentation when behavior, configuration, build
  requirements, or test procedures change. Verify documentation statements
  against the implementation and its tests.
- Do not edit generated files under `kernel/linux/` directly. Update the
  pinned import inputs or LinuxKPI integration as appropriate; see
  [upstream driver imports](docs/development/upstream-driver-imports.md) and
  [LinuxKPI development](docs/graphics/linuxkpi-driver-development.md).
- Treat generated images and files under `build/`, `toolchain/`, and other
  build-output directories as local artifacts unless a change explicitly
  requires a tracked input file.
- Avoid running destructive storage diagnostics against personal or
  production disks. In particular, NVMe data self-tests require scratch
  media; read the test and its target before enabling them.

## Building and testing

Run the smallest checks that meaningfully cover your change, and include
additional checks when behavior crosses subsystem boundaries.

Examples:

```sh
# Build the project
make

# Build userland targets
make userland-build

# Boot-based filesystem test (requires its documented host tools and images)
python3 scripts/tests/test_exfat_read_boot.py

# QEMU benchmark and experimental systemd boot checks
make test-benchmarks
make test-systemd
```

Not every test is suitable for every change. Some tests build images, launch
QEMU, need additional host packages, or exercise experimental hardware paths.
Do not claim a test passed unless you ran it. If a check cannot be run, say
which one and why. See
[`docs/development/testing-diagnostics-and-benchmarks.md`](docs/development/testing-diagnostics-and-benchmarks.md)
for test scope and limitations.

For kernel, driver, or boot changes, include the relevant serial log or
diagnostic output when reporting a failure. For hardware-specific results,
record the device identity, firmware, kernel build tag, command line, and
test setup.

## Pull requests

A useful pull request includes:

- A concise description of the problem and the behavior being changed.
- The affected subsystem and any compatibility or migration implications.
- The build and test commands run, with their outcomes; mention checks that
  were not run.
- Logs or screenshots when they help explain a user-visible issue.
- Documentation updates for changed behavior or workflows.

Keep pull requests reviewable: avoid mixing unrelated refactors, generated
artifacts, or formatting-only changes with functional changes. Respond to
review feedback with follow-up commits; do not rewrite shared history unless
the maintainers request it.

## Commit messages

Use a short imperative summary and, where useful, a subsystem scope. Existing
repository history uses prefixes such as `docs:`, `fix(fs):`, and
`feat(bootloader):`.

Examples:

```text
docs: clarify the root filesystem boot order
fix(net): handle unavailable default interfaces
```

## Documentation contributions

Keep durable user and developer guidance in the categorized `docs/` pages,
with links from [`docs/index.md`](docs/index.md). Do not add temporary plans,
AI-generated task notes, or investigation logs as general project
documentation. Preserve technical inputs used by scripts or builds, but keep
them beside the consuming code rather than treating them as prose guides.
