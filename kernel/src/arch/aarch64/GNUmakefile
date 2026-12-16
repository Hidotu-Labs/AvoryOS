.DEFAULT_GOAL := all

AARCH64_CC ?= clang
AARCH64_LD ?= ld.lld
AARCH64_BOOT := src/arch/aarch64
AARCH64_RULES := GNUmakefile $(AARCH64_BOOT)/GNUmakefile
AARCH64_OBJ := $(addprefix obj-aarch64/,entry.o vectors.o boot.o early_vm.o platform.o interrupt.o user.o block.o root.o core.o kthread.o smp.o net.o)
AARCH64_OBJ += $(addprefix obj-aarch64/,mm/pmm.o mm/pmm_init.o mm/pmm_buddy.o mm/numa.o mm/vma.o sched/eevdf/eevdf.o lib/rbtree.o lib/string.o lib/kprintf.o kprintf.o drivers/storage/block.o net/core.o sched/wait/wait.o font/font.o)
AARCH64_FLAGS := --target=aarch64-none-elf -ffreestanding -fno-stack-protector \
	-I include -I uacpi/include \
	-DLOCKDIAG=0 -fno-pic -mgeneral-regs-only -mno-outline-atomics -ffunction-sections -fdata-sections -O2 -g -Wall -Wextra -Werror

.PHONY: all clean
all: bin-aarch64/kernel

bin-aarch64/kernel: $(AARCH64_OBJ) linker-scripts/aarch64.lds $(AARCH64_RULES)
	@mkdir -p "$(@D)"
	$(AARCH64_LD) -m aarch64elf --gc-sections -z max-page-size=4096 -T linker-scripts/aarch64.lds $(AARCH64_OBJ) -o "$@"

obj-aarch64/%.o: $(AARCH64_BOOT)/%.S $(AARCH64_RULES)
	@mkdir -p "$(@D)"
	$(AARCH64_CC) --target=aarch64-none-elf -g -c "$<" -o "$@"

obj-aarch64/%.o: $(AARCH64_BOOT)/%.c $(AARCH64_BOOT)/early.h limine-protocol/include/limine.h $(AARCH64_RULES)
	@mkdir -p "$(@D)"
	$(AARCH64_CC) $(AARCH64_FLAGS) -MMD -MP -I src -I limine-protocol/include -c "$<" -o "$@"

# Recompile the uname implementation when a release override or build tag changes.
.PHONY: force-aarch64-identity
obj-aarch64/build-identity: force-aarch64-identity
	@mkdir -p "$(@D)"
	@printf '%s\n' '$(BUILD_NAME)' '$(BUILD_VERSION)' '$(BUILD_TAG)' > "$@.tmp"
	@cmp -s "$@.tmp" "$@" || mv "$@.tmp" "$@"
	@rm -f "$@.tmp"

obj-aarch64/user.o: obj-aarch64/build-identity
obj-aarch64/user.o: AARCH64_FLAGS += $(CPPFLAGS)

obj-aarch64/drivers/storage/block.o: AARCH64_FLAGS += -I src/include
obj-aarch64/mm/vma.o: AARCH64_FLAGS += -DAVORY_VMA_ANONYMOUS_ONLY

obj-aarch64/%.o: src/%.c $(AARCH64_RULES)
	@mkdir -p "$(@D)"
	$(AARCH64_CC) $(AARCH64_FLAGS) -Wno-unknown-attributes -MMD -MP -I src -I limine-protocol/include -c "$<" -o "$@"

-include $(AARCH64_OBJ:.o=.d)

clean:
	rm -rf bin-aarch64 obj-aarch64
