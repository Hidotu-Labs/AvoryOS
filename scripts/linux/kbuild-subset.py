#!/usr/bin/env python3
"""kbuild-subset.py -- evaluate selected graphics/network Kbuild files.

The selected baseline Makefiles are the source of truth for which .c files compile,
which include paths apply and which per-file flags exist.  This script
evaluates that subset against kernel/linuxkpi/include/generated/autoconf.h
and writes kernel/linux/Makefile.kbuild, which kernel/GNUmakefile includes
after linux/Makefile.files.

Supported syntax (everything else is an error, never a guess):

  * variable assignment: VAR =, VAR :=, VAR +=, VAR ?=, computed names
    (VAR-$(CONFIG_X) := ...), backslash continuations, # comments;
  * conditionals: ifdef/ifndef/ifeq/ifneq/else/endif (including else-if);
  * include path/Makefile (missing includes are fatal, as in Kbuild);
  * make functions used by these trees: addprefix, addsuffix, filter,
    filter-out, patsubst, subst, strip, sort, firstword, word, words,
    notdir, dir, basename, if, call, info, warning, error;
  * $(call cc-option,...), $(call cc-disable-warning,...) and
    $(call gcc-min-version,...) answer for the host GCC.

The generator never modifies the imported tree.  It fails with a non-zero
exit code if any construct is unsupported, an object's source is missing,
or a known-object sanity check fails.

Usage:
  scripts/linux/kbuild-subset.py --tree kernel/linux \
      --config kernel/linuxkpi/include/generated/autoconf.h \
      --out kernel/linux/Makefile.kbuild \
      --report kernel/linux/kbuild-report.txt
"""

import argparse
import os
import re
import sys

from kbuild_eval import Evaluator, MakeError, split_words

# Directories evaluated per root, with the object-list variable to collect.
# (root Makefile relative to the tree, base dir for object paths, variable)
ROOTS = [
    ("drivers/gpu/drm/amd/amdgpu/Makefile",
     "drivers/gpu/drm/amd/amdgpu", "amdgpu-y", "amd"),
    ("drivers/gpu/drm/nouveau/Kbuild",
     "drivers/gpu/drm/nouveau", "nouveau-y", "nouveau"),
    ("drivers/gpu/drm/i915/Makefile",
     "drivers/gpu/drm/i915", "i915-y", "i915"),
    ("drivers/gpu/drm/display/Makefile",
     "drivers/gpu/drm/display", "drm_display_helper-y", "display"),
    # Network drivers and the wireless core are evaluated from the pinned
    # Kbuild files just like the graphics imports. Profiles below set only the
    # narrowly selected CONFIG symbols needed to obtain each object closure.
    # Emission order is link order, and therefore initcall order within a
    # level. Mirror upstream: mdio-bus.o before libphy.o (mdio_bus_init must
    # register the bus before phy_init registers the generic PHY drivers),
    # and drivers/net/phy/ before drivers/net/ethernet/ so the Realtek PHY
    # driver is registered before r8169 probes and attaches it.
    ("drivers/net/phy/Makefile", "drivers/net/phy", "mdio-bus-y", "mdio_bus"),
    ("drivers/net/phy/Makefile", "drivers/net/phy", "libphy-y", "phylib"),
    ("drivers/net/phy/realtek/Makefile",
     "drivers/net/phy/realtek", "realtek-y", "realtek_phy"),
    ("drivers/net/ethernet/realtek/Makefile",
     "drivers/net/ethernet/realtek", "r8169-y", "r8169"),
    ("drivers/net/wireless/realtek/rtw89/Makefile",
     "drivers/net/wireless/realtek/rtw89", "rtw89_core-y", "rtw89_core"),
    ("drivers/net/wireless/realtek/rtw89/Makefile",
     "drivers/net/wireless/realtek/rtw89", "rtw89_pci-y", "rtw89_pci"),
    ("drivers/net/wireless/realtek/rtw89/Makefile",
     "drivers/net/wireless/realtek/rtw89", "rtw89_8852be-objs", "rtw89_8852be"),
    ("drivers/net/wireless/realtek/rtw88/Makefile",
     "drivers/net/wireless/realtek/rtw88", "rtw88_core-y", "rtw88_core"),
    ("drivers/net/wireless/realtek/rtw88/Makefile",
     "drivers/net/wireless/realtek/rtw88", "rtw88_pci-objs", "rtw88_pci"),
    ("drivers/net/wireless/realtek/rtw88/Makefile",
     "drivers/net/wireless/realtek/rtw88", "rtw88_8822c-objs", "rtw88_8822c"),
    ("drivers/net/wireless/realtek/rtw88/Makefile",
     "drivers/net/wireless/realtek/rtw88", "rtw88_8822ce-objs", "rtw88_8822ce"),
    ("net/wireless/Makefile", "net/wireless", "cfg80211-y", "cfg80211"),
    ("net/mac80211/Makefile", "net/mac80211", "mac80211-y", "mac80211"),
]

# Objects that must be in the generated list.  If one disappears, the
# Makefile grammar or the config changed in a way this script did not model.
KNOWN_OBJECTS = [
    "drivers/gpu/drm/amd/amdgpu/amdgpu_drv.c",
    "drivers/gpu/drm/amd/amdgpu/gfx_v10_0.c",
    "drivers/gpu/drm/amd/amdgpu/psp_v13_0.c",
    "drivers/gpu/drm/amd/pm/swsmu/smu13/smu_v13_0_5_ppt.c",
    "drivers/gpu/drm/amd/pm/powerplay/hwmgr/hwmgr.c",
    "drivers/gpu/drm/amd/display/amdgpu_dm/amdgpu_dm.c",
    "drivers/gpu/drm/amd/display/amdgpu_dm/dc_fpu.c",
    "drivers/gpu/drm/amd/display/dc/core/dc.c",
    "drivers/gpu/drm/amd/display/dc/dml/dcn314/dcn314_fpu.c",
    "drivers/gpu/drm/amd/display/dmub/src/dmub_dcn31.c",
    "drivers/gpu/drm/nouveau/nouveau_drm.c",
    "drivers/gpu/drm/nouveau/nvif/object.c",
    "drivers/gpu/drm/nouveau/nvkm/engine/device/base.c",
    "drivers/gpu/drm/nouveau/dispnv04/disp.c",
    "drivers/gpu/drm/nouveau/dispnv50/disp.c",
    "drivers/gpu/drm/display/drm_dp_helper.c",
    "drivers/gpu/drm/display/drm_dsc_helper.c",
    "drivers/net/phy/phy.c",
    "drivers/net/phy/phy_device.c",
    "drivers/net/phy/mdio_bus.c",
    "drivers/net/phy/mdio_device.c",
    "drivers/net/phy/mdio_devres.c",
    "drivers/net/phy/stubs.c",
    "drivers/net/phy/realtek/realtek_main.c",
]
KNOWN_OBJECT_ALTERNATIVES = [
    ("drivers/gpu/drm/amd/display/dc/dcn31/dcn31_hwseq.c",
     "drivers/gpu/drm/amd/display/dc/hwss/dcn31/dcn31_hwseq.c"),
]



def load_config(path):
    config = {}
    with open(path, "r", encoding="utf-8") as f:
        for line in f:
            m = re.match(r"^#define\s+(CONFIG_[A-Za-z0-9_]+)\s+(.*?)\s*$", line)
            if not m:
                continue
            value = m.group(2)
            config[m.group(1)] = "y" if value == "1" else value
    return config


def read_pin(tree):
    pin = os.path.join(tree, ".pin")
    if not os.path.isfile(pin):
        return None
    data = {}
    with open(pin, "r", encoding="utf-8") as f:
        for line in f:
            if "=" in line:
                key, value = line.strip().split("=", 1)
                data[key] = value
    return data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", required=True,
                        help="imported Linux tree (e.g. kernel/linux)")
    parser.add_argument("--config", required=True,
                        help="autoconf.h to evaluate CONFIG_* from")
    parser.add_argument("--out", required=True,
                        help="generated Makefile fragment")
    parser.add_argument("--report", help="write a human-readable report here")
    parser.add_argument("--prefix", help="published tree path relative to kernel/, for staged imports")
    args = parser.parse_args()

    tree = os.path.abspath(args.tree)
    if not os.path.isdir(tree):
        raise SystemExit("kbuild-subset: tree not found: %s" % args.tree)
    config = load_config(args.config)
    prefix = os.path.relpath(tree, os.path.dirname(tree))
    if prefix == ".":
        prefix = ""
    if args.prefix is not None:
        prefix = args.prefix

    all_objects = []
    all_duplicates = []
    include_flags = []
    per_file = []
    per_file_removals = []
    reports = []
    groups = {}

    pin = read_pin(tree)
    for makefile, base, var, label in ROOTS:
        if label == "i915" and not (pin or {}).get("tag", "").startswith("v6.18."):
            continue
        ev = Evaluator(tree)
        ev.prefix = prefix
        # Config symbols become make variables exactly as Kbuild's
        # include/config/auto.conf would define them.  The host compiler is
        # GCC, which dml/Makefile probes for via CONFIG_CC_IS_GCC.
        for name, value in config.items():
            ev.vars[name] = [value, True]
        profile_config = {
            "phylib": {"CONFIG_PHYLIB": "y", "CONFIG_MDIO_BUS": "y"},
            "mdio_bus": {"CONFIG_PHYLIB": "y", "CONFIG_MDIO_BUS": "y"},
            "realtek_phy": {"CONFIG_REALTEK_PHY": "y"},
            "display": {"CONFIG_DRM_DISPLAY_DSC_HELPER": "y"},
            "i915": {"CONFIG_DRM_I915": "y"},
            "rtw89_core": {"CONFIG_RTW89_CORE": "y"},
            "rtw89_pci": {"CONFIG_RTW89_PCI": "y"},
            "rtw89_8852be": {"CONFIG_RTW89_8852BE": "y"},
            "rtw88_core": {"CONFIG_RTW88_CORE": "y"},
            "rtw88_pci": {"CONFIG_RTW88_PCI": "y"},
            "rtw88_8822c": {"CONFIG_RTW88_8822C": "y"},
            "rtw88_8822ce": {"CONFIG_RTW88_8822CE": "y"},
        }.get(label, {})
        for name, value in profile_config.items():
            ev.vars[name] = [value, True]
        ev.vars["CONFIG_CC_IS_GCC"] = ["y", True]
        # Linux 6.12 DML uses architecture-supplied FPU flag variables.
        # Match our x86 GCC build; remove the corresponding base flags in
        # the compile recipe rather than capturing CFLAGS before arch setup.
        ev.vars["CC_FLAGS_FPU"] = ["-msse -msse2 -mhard-float -mpreferred-stack-boundary=3", True]
        ev.vars["CC_FLAGS_NO_FPU"] = ["-mno-80387 -mno-mmx -mno-sse -mno-sse2", True]
        ev.vars["srctree"] = ["", True]
        ev.vars["src"] = [base, True]

        ev.parse_file(makefile)
        if ev.cond_stack:
            raise SystemExit("kbuild-subset: unclosed conditional in %s" % makefile)
        objects, duplicates = ev.collect_objects(var, base)
        if label == "phylib":
            # Kbuild's built-in PHYLIB closure includes these direct objects
            # beside the flattened libphy-y composite above.
            builtins = split_words(ev.expand("$(obj-y)"))
            for required in ("stubs.o", "mdio_devres.o"):
                if required not in builtins:
                    raise MakeError("PHYLIB Kbuild no longer selects %s" % required)
                source = ev.normalize_obj(required, base)
                if source not in objects:
                    objects.append(source)
        includes = ev.collect_include_flags()
        flags = ev.collect_per_file_flags(base, objects)
        removals = ev.per_file_removals
        groups[label] = (objects, includes, flags, removals)
        include_flags.extend(includes)
        per_file.extend(flags)
        per_file_removals.extend(removals)
        all_objects.extend(objects)
        all_duplicates.extend(duplicates)
        if ev.unknown:
            reports.append("UNSUPPORTED constructs in %s:" % makefile)
            reports.extend("  " + u for u in ev.unknown)
        reports.append("%-10s %4d object(s) from %s" % (label, len(objects), var))
        ev.dropped_flags = [f for f in ev.dropped_flags]
        if ev.dropped_flags:
            reports.append("  dropped flag tokens: "
                           + " ".join(sorted(set(ev.dropped_flags))))

    known_missing = [k for k in KNOWN_OBJECTS if k not in all_objects]
    known_missing.extend("one of: " + " | ".join(group)
                         for group in KNOWN_OBJECT_ALTERNATIVES
                         if not any(path in all_objects for path in group))
    if "i915" in groups:
        for path in ("i915_driver.c", "i915_pci.c", "gt/intel_gt.c",
                     "gem/i915_gem_object.c", "display/intel_display_driver.c"):
            source = "drivers/gpu/drm/i915/" + path
            if source not in groups["i915"][0]:
                known_missing.append(source)
    total = len(all_objects)

    pin_desc = "unknown"
    if pin:
        pin_desc = "%s (%s)" % (pin.get("tag", "?"), pin.get("commit", "?"))

    report_lines = [
        "kbuild-subset report",
        "  tree        : %s" % args.tree,
        "  pin         : %s" % pin_desc,
        "  config      : %s" % args.config,
        "  objects     : %d" % total,
        "  includes    : %d" % len(include_flags),
        "  per-file    : %d rule(s)" % len(per_file),
        "",
    ] + reports
    if all_duplicates:
        report_lines.append("")
        report_lines.append("duplicate object entries (kept once):")
        report_lines.extend("  " + d for d in all_duplicates)
    if known_missing:
        report_lines.append("")
        report_lines.append("MISSING known objects:")
        report_lines.extend("  " + k for k in known_missing)
    text = "\n".join(report_lines) + "\n"
    print(text, end="")
    if args.report:
        with open(args.report, "w", encoding="utf-8") as f:
            f.write(text)

    if all_duplicates:
        pass  # informational only
    if any(r.startswith("UNSUPPORTED") for r in reports) or known_missing:
        raise SystemExit("kbuild-subset: refusing to emit; fix the errors above")

    with open(args.out, "w", encoding="utf-8") as f:
        f.write("# Generated by scripts/linux/kbuild-subset.py -- do not edit.\n")
        f.write("# Linux tree: %s\n" % pin_desc)
        f.write("# Config: %s\n" % args.config)
        f.write("#\n")
        if "i915" in groups:
            f.write("LINUX_KBUILD_HAS_I915 := 1\n\n")
        for label, (objects, includes, flags, removals) in groups.items():
            if label == "display":
                condition = "ifneq ($(filter 1,$(KPI_AMDGPU) $(KPI_NOUVEAU) $(KPI_I915)),)"
            elif label in ("cfg80211", "mac80211"):
                condition = "ifneq ($(filter 1,$(KPI_RTW89) $(KPI_RTW88)),)"
            elif label in ("phylib", "mdio_bus", "realtek_phy"):
                condition = "ifeq ($(KPI_R8169),1)"
            elif label.startswith("rtw89_"):
                condition = "ifeq ($(KPI_RTW89),1)"
            elif label.startswith("rtw88_"):
                condition = "ifeq ($(KPI_RTW88),1)"
            else:
                gate = {"amd": "AMDGPU", "nouveau": "NOUVEAU",
                        "i915": "I915", "r8169": "R8169"}.get(label)
                if not gate:
                    raise SystemExit("kbuild-subset: no gate mapping for group %s" % label)
                condition = "ifeq ($(KPI_%s),1)" % gate
            f.write("# %s objects and flags from the selected Kbuild.\n" % label)
            f.write(condition + "\n")
            f.write("linux-obj-y += " + " ".join(objects) + "\n")
            # Includes belong to these exact objects, including objects whose
            # Kbuild reaches into a sibling directory. Never leak them into
            # shared DRM or another driver.
            targets = " ".join("obj-$(ARCH)/linux/%s.o" % obj for obj in objects)
            if includes:
                f.write("%s: LINUX_CPPFLAGS += %s\n" % (targets, " ".join(includes)))
            selected_symbols = {
                "r8169": ("CONFIG_R8169", "CONFIG_PHYLIB", "CONFIG_MDIO_BUS",
                          "CONFIG_REALTEK_PHY"),
                "phylib": ("CONFIG_PHYLIB", "CONFIG_MDIO_BUS"),
                "mdio_bus": ("CONFIG_PHYLIB", "CONFIG_MDIO_BUS"),
                "realtek_phy": ("CONFIG_PHYLIB", "CONFIG_MDIO_BUS",
                                "CONFIG_REALTEK_PHY"),
            }.get(label, ())
            if selected_symbols:
                f.write("%s: LINUX_CPPFLAGS += %s\n" %
                        (targets, " ".join("-D%s=1" % symbol
                                           for symbol in selected_symbols)))
            if label in ("r8169", "phylib", "mdio_bus", "realtek_phy"):
                f.write("%s: LINUX_CPPFLAGS += -DLINUXKPI_NET_FRONTEND\n" % targets)
            if label == "r8169":
                f.write("%s: LINUX_CPPFLAGS += -UKBUILD_MODNAME -DKBUILD_MODNAME='\"r8169\"'\n" % targets)
            elif label == "rtw88_8822ce":
                f.write("%s: LINUX_CPPFLAGS += -UKBUILD_MODNAME -DKBUILD_MODNAME='\"rtw88_8822ce\"'\n" % targets)
            for path, value in flags:
                f.write("obj-$(ARCH)/linux/%s.o: LINUX_CFLAGS += %s\n" % (path, value))
            for path, value in removals:
                f.write("obj-$(ARCH)/linux/%s.o: LINUX_REMOVE_CFLAGS += %s\n" % (path, value))
            f.write("endif\n\n")
    print("kbuild-subset: wrote %s (%d objects)" % (args.out, total))


if __name__ == "__main__":
    try:
        main()
    except MakeError as exc:
        raise SystemExit("kbuild-subset: %s" % exc)
