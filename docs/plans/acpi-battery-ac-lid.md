# ACPI battery, AC adapter, and lid plan

Target: Lenovo G500. Goal: Cinnamon shows charge, charging state, and time
remaining; low-battery warnings work; and closing the lid is reported to
userspace.

Status (2026-12-23): Phases 1 to 3 are implemented and pass in QEMU with fake
devices, including with real UPower and logind daemons. None has run on the
G500. Phases 0 and 4 are open.

## Starting point

- uACPI runs AML, and [uacpi_host.c](../../kernel/src/acpi/uacpi_host.c) has the
  Embedded Controller (EC) region handler plus `kecq`, which polls for EC
  events and runs `_Qxx`. Battery and AC notifications usually arrive that way.
- [thermal_zone.c](../../kernel/src/acpi/thermal_zone.c) is the pattern to
  follow: probe after namespace initialization, let Notify only wake a thread,
  evaluate AML in that thread on the BSP, and serve cached values from sysfs.
- [sysfs.c](../../kernel/src/fs/pseudo/sysfs.c) used to create a fake `ACAD`
  supply reporting `online=1` on every machine. Phase 2 removed it.
- Attributes made with `asc_sysfs_attr_file()` do not broadcast uevents.
  `sysfs_uevent_write()` does, but only for nodes set up by
  `sysfs_enable_uevent()`, which replaces a static file's write handler.
- [evdev.c](../../kernel/src/drivers/input/evdev.c) has exactly two devices,
  keyboard and mouse, and no switch (`EV_SW`) state. Phase 3 added both.
- The root filesystem package list already includes UPower.

## Phase 0: capture the G500's firmware data

From a Linux live USB on the laptop, save the ACPI tables (`acpidump`) and the
contents of `/sys/class/power_supply/*/uevent` on AC, on battery, and charging.
Record which of `_BIF`, `_BIX`, and `_BST` exist, whether units are mWh or mAh,
and which `_Qxx` methods notify the battery, AC adapter, and lid. Tables can
contain serial numbers, so keep them out of git.

**Exit check.** Known reference values to compare AvoryOS against.

## Phase 1: read battery and AC state

Add `kernel/src/acpi/power_supply.c` and its header.

- Find `PNP0C0A` (battery) and `ACPI0003` (AC) devices. Support two batteries.
- Battery: check `_STA` bit 4 for presence, read static data from `_BIX` with
  `_BIF` as fallback, and live data from `_BST`. AC: read `_PSR`.
- Validate every package: element count, types, and the unknown value
  `0xFFFFFFFF`. Treat a zero design or full capacity as unknown. Clamp the
  percentage to 0-100. Some firmware reports the rate as a negative 16-bit value.
- A `kpower` thread refreshes every 30 s and on Notify. After a failed read,
  keep the last good value, retry with backoff, and log once.
- Never evaluate AML from a sysfs read, a Notify handler, or an interrupt.

Two EC region handler bugs were fixed first. Reads ORed bytes into a value that
was never cleared, and accesses subtracted the region base from an address that
was already absolute, so regions not starting at 0 used the wrong registers.

**Exit check.** The boot log shows the battery and AC state, matching Phase 0.

## Phase 2: sysfs and uevents

- Remove the fake `ACAD`. Publish `BAT0`/`ADP0`-style entries named from the
  ACPI nodes, only for devices that exist.
- Battery attributes: `type`, `scope`, `status`, `present`, `technology`,
  `capacity`, `capacity_level`, `voltage_now`, `voltage_min_design`,
  `manufacturer`, `model_name`, `serial_number`, `cycle_count`, `alarm`. Use
  `energy_*` and `power_now` for mWh batteries, `charge_*` and `current_now`
  for mAh. Values are in micro-units. AC attributes: `type`, `online`.
- Create an attribute only once its value is known. If the value is lost later,
  reads return `ENODATA`.
- Devices live in `/sys/devices/virtual/power_supply/`. Unplugging a battery
  removes its `/sys/class/power_supply` link and sends `remove`.
- Add a `subsystem` link and a `uevent` file with the matching
  `POWER_SUPPLY_*` fields.
- Add a sysfs helper that broadcasts `change` for a dynamic `uevent` file. Call
  it from `kpower`, only on a real change: AC state, status, presence, or a
  whole percent.

**Exit check.** `upower -d` is correct, `udevadm monitor` shows one event per
plug or unplug, and the Cinnamon applet updates without a restart. A machine
with no battery shows none.

## Phase 3: lid switch

- [lid.c](../../kernel/src/acpi/lid.c) finds `PNP0C0D` and evaluates `_LID` in
  its own `klid` thread, at boot and on Notify `0x80`. A failed read is retried
  with backoff.
- The third evdev device, "Lid Switch" (`event2`), has `EV_SW`/`SW_LID`,
  `EVIOCGSW`, `EVIOCGBIT`, and the sysfs `capabilities` that udev and UPower
  read. It appears only on machines with a lid, once its state is known, and
  sends an event only when the state changes.
- No lid policy is shipped: logind and Plasma keep their defaults, which suspend
  on lid close. LinuxKPI's PCI layer only has runtime power management
  callbacks, so i915 is not known to survive that S3.

`acpi_lid=0` turns the driver off. `scripts/tests/test_acpi_lid_boot.py` tests
it; with `--demo` it writes a table for trying a moving lid under `make run`.

**Exit check.** Close and open are reported to userspace.

## Phase 4: low battery and suspend

- Confirm UPower's warning and critical action on real hardware. Prefer a clean
  power-off for the critical action until S3 and S4 are proven on the G500.
- After S3 or S4 resume, wake `kpower` and re-read battery, AC, and lid. Do not
  evaluate AML while ACPI is in atomic mode.
- Prove suspend on lid close with repeated S3 cycles with i915.

**Exit check.** An unattended discharge ends in a clean shutdown with an
undamaged filesystem.

## Testing

- **Host tests:** `scripts/tests/power/run.sh` covers package decoding (mWh,
  mAh, unknown values, short packages, zero capacity, negative rates) and runs
  the EC region handler against a model controller.
- **QEMU:** `scripts/tests/test_acpi_battery_boot.py` loads a generated SSDT
  with fake batteries and an AC adapter through `-acpitable`. It covers probing,
  Notify, hotplug, failed reads, sysfs contents, and uevents. It cannot model
  the G500's EC. `--case` runs a single boot.
- **G500:** the only check for EC timing, `_Qxx` events, and real values.

Risks: slow EC reads holding the EC lock and delaying thermal polling; missed
notifications, covered by the 30 s refresh; and firmware bugs, limited by
validation. `acpi_battery=0` turns the driver off.

## Order

Phases 0 to 2 are the useful first release. The lid follows separately, and
suspend on lid close last.
