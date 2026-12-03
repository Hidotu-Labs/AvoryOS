# Upstream Linux driver imports

The project imports a selected subset of a pinned Linux stable tree. The
importer shallow-clones the revision specified by
[`scripts/linux/baseline.txt`](../../scripts/linux/baseline.txt), copies the
paths from `scripts/linux/subset.txt` and `scripts/linux/files.txt` into the
generated `kernel/linux/` tree, and creates generated Kbuild fragments.
The imported directory is regenerated; do not make AvoryOS-specific edits
there.

## Import and build

```sh
scripts/linux-import.sh
make -C kernel
```

The importer needs Git, Python 3, `bc` for generated kernel time constants,
and a host C compiler for generated CRC tables. The top-level `make kernel`
target checks the recorded pin and imports the configured subset if necessary.

The import script stores its shallow-clone cache in `build/linux-src` by
default and writes the generated subset under `kernel/linux/` (ignored by
Git). `--force` recopies the configured sources even when the pin matches.
The regular x86_64 kernel can also build without the imported tree, but
AMDGPU, Nouveau, and selected Realtek functionality depend on their imported
objects and LinuxKPI bridges.

Keep AvoryOS-specific behavior in LinuxKPI shims, generated configuration,
Kbuild selection, or explicit overlays. Update the subset lists and pin
together when changing the upstream source closure. Review the generated
object list and test the independent driver build gates before selecting a
new default.

Sources: [import script](../../scripts/linux-import.sh),
[baseline pin](../../scripts/linux/baseline.txt),
[source subset](../../scripts/linux/subset.txt),
[file list](../../scripts/linux/files.txt),
[Kbuild subset generator](../../scripts/linux/kbuild-subset.py),
[LinuxKPI guide](../graphics/linuxkpi-driver-development.md).
