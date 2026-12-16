CC := cc
CFLAGS := -O2 -Wall -Wextra -Werror -std=gnu11 -I. -I../../../kernel/src -I../../../kernel/include
KERN_CFLAGS := $(CFLAGS) -Ishims
LDFLAGS := -lm

SRCS := pulse_sim.c ../../../kernel/src/lib/rbtree.c
KERN_SRCS := pulse_kern_test.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/eevdf/eevdf.c ../../../kernel/src/lib/rbtree.c

.PHONY: all test bench clean

all: pulse_sim pulse_kern_test pulse_kern_test_bucket pulse_diff_test pulse_bench_rbtree pulse_bench_bucket

pulse_sim: $(SRCS) pulse_model.h
	$(CC) $(CFLAGS) -o $@ $(SRCS) $(LDFLAGS)

pulse_kern_test: $(KERN_SRCS) ../../../kernel/include/ascension/sched/pulse.h ../../../kernel/include/ascension/sched/eevdf.h ../../../kernel/include/ascension/sched/eevdf_math.h
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -o $@ $(KERN_SRCS) $(LDFLAGS)

pulse_kern_test_bucket: $(KERN_SRCS) ../../../kernel/include/ascension/sched/pulse.h ../../../kernel/include/ascension/sched/eevdf.h ../../../kernel/include/ascension/sched/eevdf_math.h
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_BUCKET=1 -o $@ $(KERN_SRCS) $(LDFLAGS)

pulse_diff_driver_rb.o: pulse_diff_driver.c pulse_diff_ops.h ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/include/ascension/sched/pulse.h
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -c -o $@ $<

pulse_diff_driver_bkt.o: pulse_diff_driver.c pulse_diff_ops.h ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/include/ascension/sched/pulse.h
	$(CC) $(KERN_CFLAGS) -DDIFF_BACKEND_BUCKET=1 -c -o $@ $<

pulse_diff_test: pulse_diff_test.c pulse_diff_driver_rb.o pulse_diff_driver_bkt.o ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -o $@ $^ $(LDFLAGS)

pulse_bench_rbtree: pulse_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -o $@ $^ $(LDFLAGS)

pulse_bench_bucket: pulse_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_BUCKET=1 -o $@ $^ $(LDFLAGS)

test: pulse_sim pulse_kern_test pulse_kern_test_bucket pulse_diff_test
	./pulse_sim
	./pulse_kern_test
	./pulse_kern_test_bucket
	./pulse_diff_test

bench: pulse_bench_rbtree pulse_bench_bucket
	./pulse_bench_rbtree
	./pulse_bench_bucket

# Phase 7: EEVDF vs PULSE host microbench (rb / bucket x window on/off)
pulse7_bench_rb: pulse7_host_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/eevdf/eevdf.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -DPULSE_WINDOW_ENABLED=1 -o $@ pulse7_host_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/eevdf/eevdf.c ../../../kernel/src/lib/rbtree.c $(LDFLAGS)

pulse7_bench_rb_win0: pulse7_host_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/eevdf/eevdf.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -DPULSE_WINDOW_ENABLED=0 -o $@ pulse7_host_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/eevdf/eevdf.c ../../../kernel/src/lib/rbtree.c $(LDFLAGS)

pulse7_bench_bucket: pulse7_host_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/eevdf/eevdf.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_BUCKET=1 -DPULSE_WINDOW_ENABLED=1 -o $@ pulse7_host_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/eevdf/eevdf.c ../../../kernel/src/lib/rbtree.c $(LDFLAGS)

pulse7_bench_bucket_win0: pulse7_host_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/eevdf/eevdf.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_BUCKET=1 -DPULSE_WINDOW_ENABLED=0 -o $@ pulse7_host_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/eevdf/eevdf.c ../../../kernel/src/lib/rbtree.c $(LDFLAGS)

bench7: pulse7_bench_rb pulse7_bench_rb_win0 pulse7_bench_bucket pulse7_bench_bucket_win0
	./pulse7_bench_rb
	./pulse7_bench_rb_win0
	./pulse7_bench_bucket
	./pulse7_bench_bucket_win0

clean:
	rm -f pulse_sim pulse_kern_test pulse_kern_test_bucket pulse_diff_test pulse_diff_driver_rb.o pulse_diff_driver_bkt.o pulse_bench_rbtree pulse_bench_bucket pulse7_bench_rb pulse7_bench_rb_win0 pulse7_bench_bucket pulse7_bench_bucket_win0
