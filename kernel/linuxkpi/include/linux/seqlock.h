#ifndef __AVORY_LINUXKPI_SEQLOCK_H
#define __AVORY_LINUXKPI_SEQLOCK_H

/* Sequence locks on top of the native-backed spinlock.  The sequence is even
 * outside a writer and odd inside; readers re-check it after copying data. */

#include <linux/spinlock_types.h>
#include <linux/spinlock.h>
#include <linux/preempt.h>

#define DEFINE_SEQLOCK(x) seqlock_t x = __SEQLOCK_UNLOCKED(x)

static inline void seqlock_init(seqlock_t *sl) {
  spin_lock_init(&sl->lock);
  sl->sequence = 0;
}

static inline unsigned int read_seqbegin(const seqlock_t *sl) {
  unsigned int seq;
  do {
    seq = __atomic_load_n(&sl->sequence, __ATOMIC_ACQUIRE);
    if (seq & 1)
      __asm__ volatile("pause" ::: "memory");
  } while (seq & 1);
  return seq;
}

static inline bool read_seqretry(const seqlock_t *sl, unsigned int start) {
  __atomic_thread_fence(__ATOMIC_ACQUIRE);
  return __atomic_load_n(&sl->sequence, __ATOMIC_RELAXED) != start;
}

static inline void write_seqlock(seqlock_t *sl) {
  spin_lock(&sl->lock);
  unsigned int seq = __atomic_load_n(&sl->sequence, __ATOMIC_RELAXED);
  __atomic_store_n(&sl->sequence, seq + 1, __ATOMIC_RELAXED);
  __atomic_thread_fence(__ATOMIC_RELEASE);
}

static inline void write_sequnlock(seqlock_t *sl) {
  __atomic_thread_fence(__ATOMIC_RELEASE);
  unsigned int seq = __atomic_load_n(&sl->sequence, __ATOMIC_RELAXED);
  __atomic_store_n(&sl->sequence, seq + 1, __ATOMIC_RELAXED);
  spin_unlock(&sl->lock);
}

#define write_seqlock_irqsave(sl, flags)                                      \
  do {                                                                        \
    spin_lock_irqsave(&(sl)->lock, flags);                                    \
    unsigned int __seq = __atomic_load_n(&(sl)->sequence, __ATOMIC_RELAXED);  \
    __atomic_store_n(&(sl)->sequence, __seq + 1, __ATOMIC_RELAXED);           \
    __atomic_thread_fence(__ATOMIC_RELEASE);                                  \
  } while (0)
#define write_sequnlock_irqrestore(sl, flags)                                 \
  do {                                                                        \
    __atomic_thread_fence(__ATOMIC_RELEASE);                                  \
    unsigned int __seq = __atomic_load_n(&(sl)->sequence, __ATOMIC_RELAXED);  \
    __atomic_store_n(&(sl)->sequence, __seq + 1, __ATOMIC_RELAXED);           \
    spin_unlock_irqrestore(&(sl)->lock, flags);                               \
  } while (0)

/* Raw seqcount API used by a few structures. */
static inline void __kpi_write_seqcount_begin(seqcount_t *s) {
  unsigned int seq = __atomic_load_n(&s->sequence, __ATOMIC_RELAXED);
  __atomic_store_n(&s->sequence, seq + 1, __ATOMIC_RELAXED);
  __atomic_thread_fence(__ATOMIC_RELEASE);
}
static inline void __kpi_write_seqcount_end(seqcount_t *s) {
  __atomic_thread_fence(__ATOMIC_RELEASE);
  unsigned int seq = __atomic_load_n(&s->sequence, __ATOMIC_RELAXED);
  __atomic_store_n(&s->sequence, seq + 1, __ATOMIC_RELAXED);
}
static inline unsigned int __kpi_read_seqcount_begin(const seqcount_t *s) {
  unsigned int seq;
  do {
    seq = __atomic_load_n(&s->sequence, __ATOMIC_ACQUIRE);
    if (seq & 1)
      __asm__ volatile("pause" ::: "memory");
  } while (seq & 1);
  return seq;
}
static inline bool __kpi_read_seqcount_retry(const seqcount_t *s,
                                       unsigned int start) {
  __atomic_thread_fence(__ATOMIC_ACQUIRE);
  return __atomic_load_n(&s->sequence, __ATOMIC_RELAXED) != start;
}

struct mutex;

typedef struct {
  seqcount_t seqcount;
} seqcount_mutex_t;

static inline void seqcount_init(seqcount_t *s) {
  s->sequence = 0;
}

/* Callers hold the associated mutex for writes. Disable preemption for the
 * odd sequence interval so a reader cannot preempt a writer on this CPU. */
static inline void seqcount_mutex_init(seqcount_mutex_t *s, struct mutex *lock) {
  (void)lock;
  seqcount_init(&s->seqcount);
}

static inline void __kpi_mutex_seqcount_begin(seqcount_mutex_t *s) {
  preempt_disable();
  __kpi_write_seqcount_begin(&s->seqcount);
}

static inline void __kpi_mutex_seqcount_end(seqcount_mutex_t *s) {
  __kpi_write_seqcount_end(&s->seqcount);
  preempt_enable();
}

static inline const seqcount_t *__kpi_seqcount_mutex_ptr(const seqcount_mutex_t *s) {
  return &s->seqcount;
}

static inline const seqcount_t *__kpi_seqcount_ptr(const seqcount_t *s) {
  return s;
}

#define __kpi_read_seqcount_ptr(s) _Generic((s),                               \
  seqcount_mutex_t *: __kpi_seqcount_mutex_ptr,                                 \
  const seqcount_mutex_t *: __kpi_seqcount_mutex_ptr,                           \
  default: __kpi_seqcount_ptr)(s)

#define write_seqcount_begin(s) _Generic((s),                                  \
  seqcount_mutex_t *: __kpi_mutex_seqcount_begin,                               \
  default: __kpi_write_seqcount_begin)(s)
#define write_seqcount_end(s) _Generic((s),                                    \
  seqcount_mutex_t *: __kpi_mutex_seqcount_end,                                 \
  default: __kpi_write_seqcount_end)(s)
#define read_seqcount_begin(s) __kpi_read_seqcount_begin(__kpi_read_seqcount_ptr(s))
#define read_seqcount_retry(s, start)                                         \
  __kpi_read_seqcount_retry(__kpi_read_seqcount_ptr(s), start)
#define seqprop_sequence(s)                                                  \
  __atomic_load_n(&__kpi_read_seqcount_ptr(s)->sequence, __ATOMIC_ACQUIRE)

static inline void __kpi_seqcount_invalidate(seqcount_t *s) {
  __atomic_thread_fence(__ATOMIC_RELEASE);
  __atomic_add_fetch(&s->sequence, 2, __ATOMIC_RELEASE);
}

static inline void __kpi_seqcount_mutex_invalidate(seqcount_mutex_t *s) {
  __kpi_seqcount_invalidate(&s->seqcount);
}

#define write_seqcount_invalidate(s) _Generic((s),                             \
  seqcount_mutex_t *: __kpi_seqcount_mutex_invalidate,                          \
  default: __kpi_seqcount_invalidate)(s)

#endif /* __AVORY_LINUXKPI_SEQLOCK_H */
