CC := cc
CFLAGS := -O2 -Wall -Wextra -Werror -pthread -DRAVE_TREE_STATS -I. -Ishims -I../../../kernel/src

SRCS_COMMON := host_alloc.c ../../../kernel/src/lib/rave_tree.c ../../../kernel/src/lib/rave_tree_insert.c ../../../kernel/src/lib/rave_tree_erase.c \
	../../../kernel/src/lib/rave_tree_iter.c ../../../kernel/src/lib/rave_tree_debug.c

.PHONY: all test bench disasm clean

all: rave_test rave_bench

rave_test: rave_test.c $(SRCS_COMMON)
	$(CC) $(CFLAGS) -o $@ $^

rave_bench: rave_bench.c $(SRCS_COMMON)
	$(CC) $(CFLAGS) -o $@ $^

test: rave_test
	./rave_test

bench: rave_bench
	./rave_bench

disasm: rave_bench
	objdump -d -M intel rave_bench | awk '/<rave_lookup>:/,/^$$/'
	objdump -d -M intel rave_bench | awk '/<rave_lookup_lockless>:/,/^$$/'

clean:
	rm -f rave_test rave_bench
