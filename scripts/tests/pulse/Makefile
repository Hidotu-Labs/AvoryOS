CC := cc
CFLAGS := -O2 -Wall -Wextra -Werror -std=gnu11 -I. -I../../../kernel/src -I../../../kernel/include
# Shims must precede kernel/include: ascension/lib/kernel_address.h there
# defines KERNEL_ADDRESS_MIN=0xFFFF8000..., which makes pulse_ptr_sane()
# reject every host heap entity and silently no-op all enqueues in the
# host harness (this was the root cause of the stale pulse_diff_test /
# pulse_bench failures).  The shim header defines the host-safe minimum.
KERN_CFLAGS := -Ishims $(CFLAGS)
LDFLAGS := -lm

SRCS := pulse_sim.c ../../../kernel/src/lib/rbtree.c
KERN_SRCS := pulse_kern_test.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/sched/eevdf/eevdf.c ../../../kernel/src/lib/rbtree.c

.PHONY: all test bench clean

all: pulse_sim pulse_kern_test pulse_kern_test_bucket pulse_kern_test_vane pulse_diff_test pulse_vane_test pulse_bench_rbtree pulse_bench_bucket pulse_bench_vane


pulse_sim: $(SRCS) pulse_model.h
	$(CC) $(CFLAGS) -o $@ $(SRCS) $(LDFLAGS)

pulse_kern_test: $(KERN_SRCS) ../../../kernel/include/ascension/sched/pulse.h ../../../kernel/include/ascension/sched/eevdf.h ../../../kernel/include/ascension/sched/eevdf_math.h
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -o $@ $(KERN_SRCS) $(LDFLAGS)

pulse_kern_test_bucket: $(KERN_SRCS) ../../../kernel/include/ascension/sched/pulse.h ../../../kernel/include/ascension/sched/eevdf.h ../../../kernel/include/ascension/sched/eevdf_math.h
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_BUCKET=1 -o $@ $(KERN_SRCS) $(LDFLAGS)

pulse_kern_test_vane: $(KERN_SRCS) ../../../kernel/include/ascension/sched/pulse.h ../../../kernel/include/ascension/sched/eevdf.h ../../../kernel/include/ascension/sched/eevdf_math.h
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_VANE=1 -o $@ $(KERN_SRCS) $(LDFLAGS)




pulse_diff_driver_rb.o: pulse_diff_driver.c pulse_diff_ops.h ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/include/ascension/sched/pulse.h
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -c -o $@ $<

pulse_diff_driver_bkt.o: pulse_diff_driver.c pulse_diff_ops.h ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/include/ascension/sched/pulse.h
	$(CC) $(KERN_CFLAGS) -DDIFF_BACKEND_BUCKET=1 -c -o $@ $<

pulse_diff_driver_vane.o: pulse_diff_driver.c pulse_diff_ops.h ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/include/ascension/sched/pulse.h
	$(CC) $(KERN_CFLAGS) -DDIFF_BACKEND_VANE=1 -c -o $@ $<

pulse_diff_test: pulse_diff_test.c pulse_diff_driver_rb.o pulse_diff_driver_bkt.o pulse_diff_driver_vane.o ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -o $@ $^ $(LDFLAGS)

pulse_vane_test: pulse_vane_test.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_VANE=1 -o $@ pulse_vane_test.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/lib/rbtree.c $(LDFLAGS)










pulse_bench_rbtree: pulse_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -o $@ $^ $(LDFLAGS)

pulse_bench_bucket: pulse_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_BUCKET=1 -o $@ $^ $(LDFLAGS)

pulse_bench_vane: pulse_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_VANE=1 -o $@ $^ $(LDFLAGS)


test: pulse_sim pulse_kern_test pulse_kern_test_bucket pulse_kern_test_vane pulse_diff_test pulse_vane_test
	./pulse_sim
	./pulse_kern_test
	./pulse_kern_test_bucket
	./pulse_kern_test_vane
	./pulse_diff_test
	./pulse_vane_test

bench: pulse_bench_rbtree pulse_bench_bucket pulse_bench_vane
	./pulse_bench_rbtree
	./pulse_bench_bucket
	./pulse_bench_vane

# Phase 7: EEVDF vs PULSE host microbench (rb / bucket x window on/off)
pulse7_bench_rb: pulse7_host_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/sched/eevdf/eevdf.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -DPULSE_WINDOW_ENABLED=1 -o $@ pulse7_host_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/sched/eevdf/eevdf.c ../../../kernel/src/lib/rbtree.c $(LDFLAGS)

pulse7_bench_rb_win0: pulse7_host_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/sched/eevdf/eevdf.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -DPULSE_WINDOW_ENABLED=0 -o $@ pulse7_host_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/sched/eevdf/eevdf.c ../../../kernel/src/lib/rbtree.c $(LDFLAGS)

pulse7_bench_bucket: pulse7_host_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/sched/eevdf/eevdf.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_BUCKET=1 -DPULSE_WINDOW_ENABLED=1 -o $@ pulse7_host_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/sched/eevdf/eevdf.c ../../../kernel/src/lib/rbtree.c $(LDFLAGS)

pulse7_bench_bucket_win0: pulse7_host_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/sched/eevdf/eevdf.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_BUCKET=1 -DPULSE_WINDOW_ENABLED=0 -o $@ pulse7_host_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/sched/eevdf/eevdf.c ../../../kernel/src/lib/rbtree.c $(LDFLAGS)

pulse7_bench_vane: pulse7_host_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/sched/eevdf/eevdf.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_VANE=1 -DPULSE_WINDOW_ENABLED=1 -o $@ pulse7_host_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/sched/eevdf/eevdf.c ../../../kernel/src/lib/rbtree.c $(LDFLAGS)

pulse7_bench_vane_win0: pulse7_host_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/sched/eevdf/eevdf.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_VANE=1 -DPULSE_WINDOW_ENABLED=0 -o $@ pulse7_host_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/sched/eevdf/eevdf.c ../../../kernel/src/lib/rbtree.c $(LDFLAGS)





pulse_fair_rb: pulse_fair_ratio.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -o $@ pulse_fair_ratio.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/lib/rbtree.c $(LDFLAGS)

pulse_fair_vane: pulse_fair_ratio.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_VANE=1 -o $@ pulse_fair_ratio.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/lib/rbtree.c $(LDFLAGS)

pulse_fair_bucket: pulse_fair_ratio.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_BUCKET=1 -o $@ pulse_fair_ratio.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/lib/rbtree.c $(LDFLAGS)


.PHONY: fair
fair: pulse_fair_rb pulse_fair_vane pulse_fair_bucket
	./pulse_fair_rb
	./pulse_fair_vane
	./pulse_fair_bucket

pulse_rq_bench_rb: pulse_rq_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -DPULSE_WINDOW_ENABLED=1 -o $@ pulse_rq_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/lib/rbtree.c $(LDFLAGS)

pulse_rq_bench_vane: pulse_rq_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_VANE=1 -DPULSE_WINDOW_ENABLED=1 -o $@ pulse_rq_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/lib/rbtree.c $(LDFLAGS)

pulse_rq_bench_bucket: pulse_rq_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_BUCKET=1 -DPULSE_WINDOW_ENABLED=1 -o $@ pulse_rq_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/lib/rbtree.c $(LDFLAGS)




bench7: pulse7_bench_rb pulse7_bench_rb_win0 pulse7_bench_bucket pulse7_bench_bucket_win0 pulse7_bench_vane pulse7_bench_vane_win0 pulse_rq_bench_rb pulse_rq_bench_vane pulse_rq_bench_bucket pulse_fair_rb pulse_fair_vane pulse_fair_bucket
	./pulse7_bench_rb
	./pulse7_bench_rb_win0
	./pulse7_bench_bucket
	./pulse7_bench_bucket_win0
	./pulse7_bench_vane
	./pulse7_bench_vane_win0
	./pulse_rq_bench_rb
	./pulse_rq_bench_vane
	./pulse_rq_bench_bucket
	./pulse_fair_rb
	./pulse_fair_vane
	./pulse_fair_bucket

clean:
	rm -f pulse_sim pulse_kern_test pulse_kern_test_bucket pulse_kern_test_vane pulse_kern_test_vane72 pulse_kern_test_rbprime pulse_kern_test_rb48 pulse_diff_test pulse_vane_test pulse_vane72_diff_test pulse_diff_driver_rb.o pulse_diff_driver_bkt.o pulse_diff_driver_vane.o pulse_diff_driver_vane72.o pulse_bench_rbtree pulse_bench_bucket pulse_bench_vane pulse7_bench_rb pulse7_bench_rb_win0 pulse7_bench_bucket pulse7_bench_bucket_win0 pulse7_bench_vane pulse7_bench_vane_win0 pulse_rq_bench_rb pulse_rq_bench_vane pulse_rq_bench_bucket pulse_rq_bench_rb48 pulse_rq_bench_rbprime pulse_fair_rb pulse_fair_vane pulse_fair_bucket pulse_scatter_rb pulse_scatter_vane pulse_scatter_rb48 pulse_scatter_rbprime pulse_audit_rb pulse_audit_rbprime pulse_audit_rb48 pulse_audit_vane pulse_audit_vane72 pulse_smp_bench_rb48 pulse_smp_bench_vane72







pulse_scatter_rb: pulse_scatter_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -o $@ pulse_scatter_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/lib/rbtree.c $(LDFLAGS)

pulse_scatter_vane: pulse_scatter_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_VANE=1 -o $@ pulse_scatter_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/lib/rbtree.c $(LDFLAGS)

# --- Layout audit + RB slim configurations (compact/slim entity) ---
# Audit prints pulse_entity/pulse_rq/vane_tree layouts as JSON for the
# configuration selected by the command-line macros.
PULSE_SRCS := ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/lib/rbtree.c
BENCH_SRCS := pulse_rq_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/lib/rbtree.c
P7_SRCS := pulse7_host_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/sched/eevdf/eevdf.c ../../../kernel/src/lib/rbtree.c
SCATTER_SRCS := pulse_scatter_bench.c ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/src/lib/rbtree.c
VANE72_FLAGS := -DPULSE_RQ_SLIM48=1 -DPULSE_ENTITY_COMPACT=1 -DPULSE_ENTITY_BITPACK=1 -DPULSE_ENTITY_SLICE32=1

pulse_audit_rb: pulse_audit.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -o $@ pulse_audit.c ../../../kernel/src/lib/rbtree.c $(LDFLAGS)
pulse_audit_rbprime: pulse_audit.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -DPULSE_ENTITY_COMPACT=1 -DPULSE_RQ_SLIM=1 -o $@ pulse_audit.c ../../../kernel/src/lib/rbtree.c $(LDFLAGS)
pulse_audit_rb48: pulse_audit.c ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -DPULSE_ENTITY_COMPACT=1 -DPULSE_ENTITY_BITPACK=1 -DPULSE_RQ_SLIM48=1 -o $@ pulse_audit.c ../../../kernel/src/lib/rbtree.c $(LDFLAGS)
pulse_audit_vane: pulse_audit.c $(PULSE_SRCS)
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_VANE=1 -o $@ pulse_audit.c $(PULSE_SRCS) $(LDFLAGS)
pulse_audit_vane72: pulse_audit.c $(PULSE_SRCS)
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_VANE=1 $(VANE72_FLAGS) -o $@ pulse_audit.c $(PULSE_SRCS) $(LDFLAGS)

pulse_rq_bench_rbprime: $(BENCH_SRCS)
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -DPULSE_ENTITY_COMPACT=1 -DPULSE_RQ_SLIM=1 -DPULSE_WINDOW_ENABLED=1 -o $@ $(BENCH_SRCS) $(LDFLAGS)
pulse_rq_bench_rb48: $(BENCH_SRCS)
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -DPULSE_ENTITY_COMPACT=1 -DPULSE_ENTITY_BITPACK=1 -DPULSE_RQ_SLIM48=1 -DPULSE_WINDOW_ENABLED=1 -o $@ $(BENCH_SRCS) $(LDFLAGS)

pulse7_bench_rbprime: $(P7_SRCS)
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -DPULSE_ENTITY_COMPACT=1 -DPULSE_RQ_SLIM=1 -DPULSE_WINDOW_ENABLED=1 -o $@ $(P7_SRCS) $(LDFLAGS)
pulse7_bench_rb48: $(P7_SRCS)
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -DPULSE_ENTITY_COMPACT=1 -DPULSE_ENTITY_BITPACK=1 -DPULSE_RQ_SLIM48=1 -DPULSE_WINDOW_ENABLED=1 -o $@ $(P7_SRCS) $(LDFLAGS)

pulse_scatter_rbprime: $(SCATTER_SRCS)
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -DPULSE_ENTITY_COMPACT=1 -DPULSE_RQ_SLIM=1 -o $@ $(SCATTER_SRCS) $(LDFLAGS)
pulse_scatter_rb48: $(SCATTER_SRCS)
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -DPULSE_ENTITY_COMPACT=1 -DPULSE_ENTITY_BITPACK=1 -DPULSE_RQ_SLIM48=1 -o $@ $(SCATTER_SRCS) $(LDFLAGS)

pulse_kern_test_rbprime: $(KERN_SRCS)
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -DPULSE_ENTITY_COMPACT=1 -DPULSE_RQ_SLIM=1 -o $@ $(KERN_SRCS) $(LDFLAGS)
pulse_kern_test_rb48: $(KERN_SRCS)
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -DPULSE_ENTITY_COMPACT=1 -DPULSE_ENTITY_BITPACK=1 -DPULSE_RQ_SLIM48=1 -o $@ $(KERN_SRCS) $(LDFLAGS)

pulse_smp_bench_rb48: pulse_smp_bench.c $(PULSE_SRCS)
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_RBTREE=1 -DPULSE_ENTITY_COMPACT=1 -DPULSE_ENTITY_BITPACK=1 -DPULSE_RQ_SLIM48=1 -o $@ pulse_smp_bench.c $(PULSE_SRCS) $(LDFLAGS) -pthread

.PHONY: audit
audit: pulse_audit_rb pulse_audit_rbprime pulse_audit_rb48 pulse_audit_vane pulse_audit_vane72
	./pulse_audit_rb
	./pulse_audit_rbprime
	./pulse_audit_rb48
	./pulse_audit_vane
	./pulse_audit_vane72

# --- VANE tree, shipped 72B configuration ---
# (slice32 + compact + bitpacked entity, slim48 pulse block; the plain
# pulse_kern_test_vane / pulse_bench_vane targets above build the same
# core with the stock entity layout)
pulse_diff_driver_vane72.o: pulse_diff_driver.c pulse_diff_ops.h ../../../kernel/src/sched/pulse/pulse.c ../../../kernel/src/sched/pulse/pulse_pick.c ../../../kernel/src/sched/pulse/pulse_vane.c ../../../kernel/src/lib/vane_tree.c ../../../kernel/include/ascension/sched/pulse.h
	$(CC) $(KERN_CFLAGS) -DDIFF_BACKEND_VANE=1 $(VANE72_FLAGS) -c -o $@ $<
pulse_vane72_diff_test: pulse_diff_test.c pulse_diff_driver_rb.o pulse_diff_driver_bkt.o pulse_diff_driver_vane72.o ../../../kernel/src/lib/rbtree.c
	$(CC) $(KERN_CFLAGS) -DPULSE_ENTITY_COMPACT=1 -DPULSE_RQ_SLIM48=1 -o $@ pulse_diff_test.c pulse_diff_driver_rb.o pulse_diff_driver_bkt.o pulse_diff_driver_vane72.o ../../../kernel/src/lib/rbtree.c $(LDFLAGS)
pulse_rq_bench_vane72: $(BENCH_SRCS)
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_VANE=1 $(VANE72_FLAGS) -DPULSE_WINDOW_ENABLED=1 -o $@ $(BENCH_SRCS) $(LDFLAGS)
pulse_kern_test_vane72: $(KERN_SRCS)
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_VANE=1 $(VANE72_FLAGS) -o $@ $(KERN_SRCS) $(LDFLAGS)
pulse_smp_bench_vane72: pulse_smp_bench.c $(PULSE_SRCS)
	$(CC) $(KERN_CFLAGS) -DPULSE_RQ_BACKEND_VANE=1 $(VANE72_FLAGS) -o $@ pulse_smp_bench.c $(PULSE_SRCS) $(LDFLAGS) -pthread
.PHONY: vane72test
vane72test: pulse_vane72_diff_test pulse_kern_test_vane72
	./pulse_vane72_diff_test
	./pulse_kern_test_vane72
