/* Shared by lockdiag.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_LOCK_LOCKDIAG_INTERNAL_H
#define SRC_LOCK_LOCKDIAG_INTERNAL_H

#include "lockdiag.h"

#if LOCKDIAG

#include <ascension/mm/vmm.h>
#include "../apic/lapic.h"
#include "../apic/lapic_timer.h"
#include "../console/klog.h"
#include "../lib/string.h"
#include <ascension/cpu/isr.h>
#include "../drivers/serial.h"
#include "../drivers/storage/ahci.h"
#include "../drivers/gpu/virtio_gpu/virtio_gpu.h"
#include "../fb/framebuffer.h"
#include "../font/font.h"
#include "../hal/hal.h"
#include "linuxkpi/drm_console.h"
#include "../lib/tsc.h"
#include <ascension/mm/pmm.h>
#include <ascension/sched/sched.h>
#include "../smp/smp.h"
#include "spinlock.h"
#include <stddef.h>
#include <ascension/fs/ext4/ext4.h>

/* NOTE on units: tsc_get_mhz() returns *megahertz*, i.e. TSC ticks per
 * MICROSECOND, so one millisecond is mhz * 1000 ticks.  mm/tlb_shootdown.c
 * multiplies its timeout by mhz alone, which makes its "10 s" watchdog fire
 * after 10 ms; the arithmetic here is written with that in mind. */
#define LOCKDIAG_TICKS_PER_MS(mhz) ((mhz) * 1000ULL)

/* --- contended-acquire tracking ----------------------------------------- */

typedef struct {
  volatile uint64_t lock;
  volatile uint64_t ip;
  volatile uint64_t since_tsc;
  volatile uint32_t active;
  uint32_t _pad;
  uint64_t _reserved[4]; /* keep each slot on its own cache line */
} spin_wait_t __attribute__((aligned(64)));

/* Per-CPU and cache-line isolated, so the reporting core never shares a line
 * with the cores it is describing. */
typedef struct __attribute__((aligned(64))) {
  const void *locks[6];
  uint64_t ips[6];
  volatile int depth;
} holds_t;

/* --- tiny lock-free output layer ---------------------------------------- */
/* serial_write_sync() bypasses the ring buffer and serial_lock: it is the only
 * writer that still works when a CPU is parked holding the serial lock. */

#define LD_SCR_MAX_ROWS 64u
#define LD_SCR_MAX_COLS 200u

/* One block for each CPU: every sleep and wake-up counts here. */
struct g_stats_def {
  lockdiag_stats_t s;
} __attribute__((aligned(64)));

extern char __kernel_text_start[], __kernel_text_end[];

extern spinlock_t tid_lock;            /* sched/sched_thread.c */
extern struct thread *global_thread_list; /* sched/sched_thread.c */

/* mm/tlb_shootdown.c: per-call-site shootdown accounting. */
uint64_t tlb_shootdown_caller_info(int slot, uint64_t *ip, uint64_t *total,
                                   uint64_t *under_vmm_lock);

/* Bucket-wide wake traffic; collisions and normal no-waiter wakes mean these
 * totals alone cannot establish that a particular thread lost a wakeup. */
uint64_t futex_bucket_stats(uint32_t bucket, uint64_t *wakes,
                            uint64_t *no_match);

/* syscalls/syscall.c */
const char *syscall_get_name(uint64_t num);

/* drivers/serial.c: queued-but-unsent bytes, to tell a dead log from a dead
 * kernel. */
uint32_t serial_pending_bytes(void);
static uint64_t cycles_to_ms(uint64_t cycles, uint64_t mhz);

extern lockdiag_spot_t g_spots[LOCKDIAG_SPOT_COUNT];
const char *lockdiag_spot_name(int id);
extern struct g_stats_def g_stats[MAX_CPUS];
lockdiag_stats_t *lockdiag_stats(void);
extern spin_wait_t g_spin_wait[MAX_CPUS];
void dump_wq_holds(uint64_t now_tsc, uint64_t mhz);
extern volatile uint64_t hb_tsc[MAX_CPUS];
extern volatile uint64_t hb_ticks[MAX_CPUS];
extern volatile uint8_t probe_vector_state;
extern uint64_t g_init_tsc;
extern holds_t g_holds[MAX_CPUS];
extern uint16_t ld_scr_len[LD_SCR_MAX_ROWS];
extern uint32_t ld_scr_row;
extern uint32_t ld_scr_col;
extern uint32_t ld_scr_dropped;
extern uint32_t ld_scr_max_rows;
extern uint32_t ld_scr_max_cols;
extern bool ld_scr_capturing;
extern bool ld_scr_fresh;
extern volatile uint32_t ld_scr_overlay_active;
extern volatile uint32_t ld_scr_rendering;
extern volatile uint64_t ld_scr_last_refresh_tsc;
void ld_emit(const char *s, size_t n);
void ld_scr_render(void);

/* The output helpers are defined further down with the rest of the report
 * machinery; declare what is needed here so this section can sit with the
 * tracking state. */
void ld_str(const char *s);
void ld_hex(uint64_t v);
void ld_dec(uint64_t v);
void ld_comm(const char *comm);
const char *state_name(thread_state_t s);
void probe_isr(struct registers *regs);
uint64_t lockdiag_probe_cpus(uint32_t timeout_ms);
void dump_parked_stack(const struct thread *t);
void dump_user_wait(const struct thread *t);
void dump_poll_wait(const struct thread *t);
void dump_fd_wait(const struct thread *t);
void dump_thread(const struct thread *t);
void dump_cpu(uint32_t id, uint64_t ack_mask, uint64_t now_tsc,
                     uint64_t mhz);
extern uint32_t report_active;
void lockdiag_dump_all(const char *reason);

static inline uint64_t cycles_to_ms(uint64_t cycles, uint64_t mhz) {
  return mhz ? cycles / LOCKDIAG_TICKS_PER_MS(mhz) : 0;
}

#endif /* LOCKDIAG */

#endif
