AARCH64_CPUS ?= 1
ifneq ($(AARCH64_CPUS),1)
ifneq ($(AARCH64_CPUS),4)
$(error AARCH64_CPUS must be 1 or 4)
endif
endif
AARCH64_RAM_MIB ?= 1024
ifeq ($(AARCH64_RAM_MIB),1024)
AARCH64_ESP := build/aarch64/boot.img
else ifeq ($(AARCH64_RAM_MIB),512)
AARCH64_ESP := build/aarch64/boot-512.img
else
$(error AARCH64_RAM_MIB must be 512 or 1024 for the early boot profile)
endif
ifeq ($(AARCH64_CPUS),4)
AARCH64_ESP := $(basename $(AARCH64_ESP))-smp.img
endif
AARCH64_KERNEL := kernel/bin-aarch64/kernel
AARCH64_CC ?= clang
AARCH64_LD ?= ld.lld
AARCH64_INIT := build/aarch64/init.elf
AARCH64_HELLO := build/aarch64/hello.elf
AARCH64_SHELL := build/aarch64/shell.elf
ZIG ?= zig
QEMU_AARCH64 ?= qemu-system-aarch64
AARCH64_DISPLAY ?= gtk
export AARCH64_ROOT_PERSIST ?= 0
export AARCH64_CPU ?= max,lpa2=off
export AARCH64_TCG_TB_MIB ?= 128

.PHONY: all kernel image run run-arm64 run-minimal run-storage run-root run-shell run-dynamic run-shared run-libc run-libc-root run-libc-dso-root run-net run-net-user clean
all: image

kernel:
	@tag='$(BUILD_TAG)'; \
		if [ -z "$$tag" ]; then tag=$$(python3 scripts/kernel-build-tag.py --aarch64) || exit; fi; \
		$(MAKE) -C kernel ARCH=aarch64 BUILD_TAG="$$tag"

$(AARCH64_INIT): userland/aarch64/probe.S userland/aarch64/probe.lds scripts/aarch64/GNUmakefile
	@mkdir -p "$(@D)"
	$(AARCH64_CC) --target=aarch64-none-elf -c "$<" -o "$(@D)/init.o"
	$(AARCH64_LD) -m aarch64elf -z max-page-size=4096 -T userland/aarch64/probe.lds "$(@D)/init.o" -o "$@"

$(AARCH64_HELLO): userland/aarch64/hello.S userland/aarch64/probe.lds scripts/aarch64/GNUmakefile
	@mkdir -p "$(@D)"
	$(AARCH64_CC) --target=aarch64-none-elf -c "$<" -o "$(@D)/hello.o"
	$(AARCH64_LD) -m aarch64elf -z max-page-size=4096 -T userland/aarch64/probe.lds "$(@D)/hello.o" -o "$@"

$(AARCH64_SHELL): userland/aarch64/shell.c userland/aarch64/probe.lds scripts/aarch64/GNUmakefile
	@mkdir -p "$(@D)"
	$(AARCH64_CC) --target=aarch64-none-elf -ffreestanding -fno-stack-protector -Wall -Wextra -Werror -O2 -c "$<" -o "$(@D)/shell.o"
	$(AARCH64_LD) -m aarch64elf -z max-page-size=4096 -T userland/aarch64/probe.lds "$(@D)/shell.o" -o "$@"

build/aarch64/dynamic-hello.elf: userland/aarch64/hello.S userland/aarch64/dynamic.lds scripts/aarch64/GNUmakefile
	@mkdir -p "$(@D)"
	$(AARCH64_CC) --target=aarch64-none-elf -DAVORY_DYNAMIC_PROBE -c "$<" -o "$(@D)/dynamic-hello.o"
	$(AARCH64_LD) -m aarch64elf -pie -z max-page-size=4096 --dynamic-linker /lib/ld-avory-aarch64.so -T userland/aarch64/dynamic.lds "$(@D)/dynamic-hello.o" -o "$@"

build/aarch64/interpreter.elf: userland/aarch64/interpreter.c userland/aarch64/interpreter.lds kernel/include/ascension/sched/elf.h kernel/src/arch/aarch64/elf_auxv.h scripts/aarch64/GNUmakefile
	@mkdir -p "$(@D)"
	$(AARCH64_CC) --target=aarch64-none-elf -I kernel/src -I kernel/include -ffreestanding -fpie -fno-stack-protector -mgeneral-regs-only -O2 -Wall -Wextra -Werror -c "$<" -o "$(@D)/interpreter.o"
	$(AARCH64_LD) -m aarch64elf -pie -z max-page-size=4096 --no-dynamic-linker -T userland/aarch64/interpreter.lds "$(@D)/interpreter.o" -o "$@"

build/aarch64/libavory-probe.so: userland/aarch64/dynamic-lib.S userland/aarch64/interpreter.lds scripts/aarch64/GNUmakefile
	@mkdir -p "$(@D)"
	$(AARCH64_CC) --target=aarch64-none-elf -c "$<" -o "$(@D)/dynamic-lib.o"
	$(AARCH64_LD) -m aarch64elf -shared --entry=avory_probe_value --soname=libavory-probe.so --hash-style=sysv -z max-page-size=4096 -T userland/aarch64/interpreter.lds "$(@D)/dynamic-lib.o" -o "$@"

build/aarch64/shared-hello.elf: userland/aarch64/hello.S userland/aarch64/dynamic.lds build/aarch64/libavory-probe.so scripts/aarch64/GNUmakefile
	$(AARCH64_CC) --target=aarch64-none-elf -DAVORY_DYNAMIC_PROBE -DAVORY_SHARED_PROBE -c "$<" -o "$(@D)/shared-hello.o"
	$(AARCH64_LD) -m aarch64elf -pie --hash-style=sysv -z max-page-size=4096 --dynamic-linker /lib/ld-avory-aarch64.so -T userland/aarch64/dynamic.lds "$(@D)/shared-hello.o" build/aarch64/libavory-probe.so -o "$@"

build/aarch64/libc-probe.elf: userland/aarch64/libc-probe.c scripts/aarch64/GNUmakefile
	@mkdir -p "$(@D)"
	$(ZIG) cc -target aarch64-linux-musl -static -Os -s "$<" -o "$@"

build/aarch64/libc-dynamic.elf: userland/aarch64/libc-probe.c scripts/aarch64/GNUmakefile
	@mkdir -p "$(@D)"
	$(ZIG) cc -target aarch64-linux-musl -dynamic -DAVORY_DYNAMIC_LIBC -Os -s "$<" -o "$@"

build/aarch64/libc-dso.elf: userland/aarch64/libc-probe.c build/aarch64/libavory-probe.so scripts/aarch64/GNUmakefile
	$(ZIG) cc -target aarch64-linux-musl -dynamic -DAVORY_DYNAMIC_LIBC -DAVORY_ROOT_LIBRARY -Os -s "$<" build/aarch64/libavory-probe.so -o "$@"

build/aarch64/net-probe.elf: userland/aarch64/net-probe.c scripts/aarch64/GNUmakefile
	@mkdir -p "$(@D)"
	$(ZIG) cc -target aarch64-linux-musl -static -Os -s "$<" -o "$@"

image: $(AARCH64_ESP)

# The recursive build may update the kernel after make reads timestamps.
# Compare the finished kernel and packaging inputs before replacing the image.
$(AARCH64_ESP): kernel $(AARCH64_INIT) $(AARCH64_HELLO) scripts/aarch64/GNUmakefile scripts/aarch64/boot.sh scripts/aarch64/limine.conf limine/BOOTAA64.EFI
	@for dependency in "$(AARCH64_KERNEL)" $(filter-out kernel,$^); do \
		if test ! -f "$@" || test "$$dependency" -nt "$@" || \
		   test "$$(cat "$@.cpu" 2>/dev/null)" != "$$AARCH64_CPU"; then \
			QEMU_AARCH64="$(QEMU_AARCH64)" AARCH64_RAM_MIB="$(AARCH64_RAM_MIB)" AARCH64_CPUS="$(AARCH64_CPUS)" bash scripts/aarch64/boot.sh image "$@" "$(AARCH64_KERNEL)" "$(AARCH64_INIT)" "$(AARCH64_HELLO)" && \
			printf '%s\n' "$$AARCH64_CPU" > "$@.cpu"; \
			exit $$?; \
		fi; \
	done

run run-minimal: $(AARCH64_ESP)
	QEMU_AARCH64="$(QEMU_AARCH64)" AARCH64_RAM_MIB="$(AARCH64_RAM_MIB)" AARCH64_CPUS="$(AARCH64_CPUS)" bash scripts/aarch64/boot.sh run "$(AARCH64_ESP)"

run-storage: $(AARCH64_ESP)
	QEMU_AARCH64="$(QEMU_AARCH64)" AARCH64_RAM_MIB="$(AARCH64_RAM_MIB)" AARCH64_CPUS="$(AARCH64_CPUS)" bash scripts/aarch64/boot.sh storage "$(AARCH64_ESP)"

run-root: $(AARCH64_ESP)
	QEMU_AARCH64="$(QEMU_AARCH64)" AARCH64_RAM_MIB="$(AARCH64_RAM_MIB)" AARCH64_CPUS="$(AARCH64_CPUS)" bash scripts/aarch64/boot.sh root "$(AARCH64_ESP)" "$(AARCH64_INIT)" "$(AARCH64_HELLO)"

run-shell: $(AARCH64_ESP) $(AARCH64_SHELL)
	QEMU_AARCH64="$(QEMU_AARCH64)" AARCH64_RAM_MIB="$(AARCH64_RAM_MIB)" AARCH64_CPUS="$(AARCH64_CPUS)" bash scripts/aarch64/boot.sh shell "$(AARCH64_ESP)" "$(AARCH64_SHELL)"

AARCH64_BASH_ROOT := build/aarch64/bash-root.img
AARCH64_CONSOLE_ROOT := $(or $(AARCH64_ROOT_IMAGE),$(AARCH64_BASH_ROOT))
AARCH64_CONSOLE_MODE := $(if $(AARCH64_ROOT_IMAGE),root-disk,root-bash)

$(AARCH64_BASH_ROOT): scripts/aarch64/bash-root.sh
	@mkdir -p "$(@D)"
	bash "$<" "$@"

run-arm64: $(AARCH64_ESP) $(if $(AARCH64_ROOT_IMAGE),,$(AARCH64_BASH_ROOT))
	QEMU_AARCH64="$(QEMU_AARCH64)" AARCH64_RAM_MIB="$(AARCH64_RAM_MIB)" AARCH64_CPUS="$(AARCH64_CPUS)" AARCH64_DISPLAY="$(AARCH64_DISPLAY)" bash scripts/aarch64/boot.sh graphics "$(AARCH64_ESP)" "" "$(AARCH64_CONSOLE_ROOT)" "$(AARCH64_CONSOLE_MODE)"


run-dynamic: $(AARCH64_ESP) build/aarch64/dynamic-hello.elf build/aarch64/interpreter.elf
	QEMU_AARCH64="$(QEMU_AARCH64)" AARCH64_RAM_MIB="$(AARCH64_RAM_MIB)" AARCH64_CPUS="$(AARCH64_CPUS)" bash scripts/aarch64/boot.sh dynamic "$(AARCH64_ESP)" build/aarch64/dynamic-hello.elf build/aarch64/interpreter.elf

run-shared: $(AARCH64_ESP) build/aarch64/shared-hello.elf build/aarch64/interpreter.elf
	QEMU_AARCH64="$(QEMU_AARCH64)" AARCH64_RAM_MIB="$(AARCH64_RAM_MIB)" AARCH64_CPUS="$(AARCH64_CPUS)" bash scripts/aarch64/boot.sh shared "$(AARCH64_ESP)" build/aarch64/shared-hello.elf build/aarch64/interpreter.elf build/aarch64/libavory-probe.so

run-libc: $(AARCH64_ESP) build/aarch64/libc-probe.elf
	QEMU_AARCH64="$(QEMU_AARCH64)" AARCH64_RAM_MIB="$(AARCH64_RAM_MIB)" AARCH64_CPUS="$(AARCH64_CPUS)" bash scripts/aarch64/boot.sh libc "$(AARCH64_ESP)" build/aarch64/libc-probe.elf

run-libc-root: $(AARCH64_ESP) build/aarch64/libc-dynamic.elf
	QEMU_AARCH64="$(QEMU_AARCH64)" AARCH64_RAM_MIB="$(AARCH64_RAM_MIB)" AARCH64_CPUS="$(AARCH64_CPUS)" bash scripts/aarch64/boot.sh libc-root "$(AARCH64_ESP)" "$(AARCH64_INIT)" build/aarch64/libc-dynamic.elf "$(AARCH64_MUSL_LOADER)"

run-libc-dso-root: $(AARCH64_ESP) build/aarch64/libc-dso.elf
	QEMU_AARCH64="$(QEMU_AARCH64)" AARCH64_RAM_MIB="$(AARCH64_RAM_MIB)" AARCH64_CPUS="$(AARCH64_CPUS)" bash scripts/aarch64/boot.sh libc-root "$(AARCH64_ESP)" "$(AARCH64_INIT)" build/aarch64/libc-dso.elf "$(AARCH64_MUSL_LOADER)" build/aarch64/libavory-probe.so

run-net: $(AARCH64_ESP)
	QEMU_AARCH64="$(QEMU_AARCH64)" AARCH64_RAM_MIB="$(AARCH64_RAM_MIB)" AARCH64_CPUS="$(AARCH64_CPUS)" bash scripts/aarch64/boot.sh net "$(AARCH64_ESP)"

run-net-user: $(AARCH64_ESP) build/aarch64/net-probe.elf
	QEMU_AARCH64="$(QEMU_AARCH64)" AARCH64_RAM_MIB="$(AARCH64_RAM_MIB)" AARCH64_CPUS="$(AARCH64_CPUS)" bash scripts/aarch64/boot.sh net-user "$(AARCH64_ESP)" build/aarch64/net-probe.elf

clean:
	$(MAKE) -C kernel ARCH=aarch64 clean
	rm -rf build/aarch64
