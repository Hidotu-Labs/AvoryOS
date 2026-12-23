/* Host tests for kernel/src/fs/fat: the real driver sources run over a
 * mkfs.fat image, and run.py checks the result with fsck.fat.
 *
 *   fat_host_test IMAGE SCENARIO
 *
 * Only the kernel headers are included; libc prototypes are declared here. */
#include <ascension/fs/fat_internal.h>
#include <ascension/sched/sched.h>
#include "smp/smp.h"

extern void *malloc(size_t), *calloc(size_t, size_t);
extern void free(void *), exit(int) __attribute__((noreturn));
extern int printf(const char *, ...), open(const char *, int, ...);
extern long pread(int, void *, size_t, long), pwrite(int, const void *, size_t, long);
extern long lseek(int, long, int);
extern unsigned alarm(unsigned);

/* ---- kernel services the driver links against ---- */
volatile bool cpu_gs_installed = false;
static struct cpu_info host_cpu;
struct cpu_info *cpu_get_current_slow(void) { return &host_cpu; }
hal_irq_state_t hal_irq_save(void) { return 0; }
void hal_irq_restore(hal_irq_state_t s) { (void)s; }
void hal_irq_enable(void) {}
void hal_irq_disable(void) {}
void tlb_shootdown_poll(void) {}
void vfs_rcu_poll(void) {}
void lockdiag_spin_begin(const void *l, uint64_t ip) { (void)l; (void)ip; }
void lockdiag_spin_end(const void *l) { (void)l; }
static void (*on_yield)(void);
void sched_yield(void) {
  if (on_yield)
    on_yield();
}
void wait_queue_init(wait_queue_t *q) { memset(q, 0, sizeof(*q)); }
void wait_queue_add(wait_queue_t *q, wait_queue_entry_t *e) { (void)q; (void)e; }
void wait_queue_remove(wait_queue_t *q, wait_queue_entry_t *e) { (void)q; (void)e; }
void wait_queue_wake_all(wait_queue_t *q) { (void)q; }
uint64_t lapic_timer_get_ms(void) { return 0; }
uint64_t rtc_get_boot_timestamp(void) { return 1766400000; }
int kprintf(const char *f, ...) { (void)f; return 0; }
void *kmalloc(size_t n) { return malloc(n); }
void kfree(void *p) { free(p); }
int block_flush(struct block_device *d) { (void)d; return 0; }
void block_put(struct block_device *d) { (void)d; }
vfs_node_t *fs_root;
void vfs_node_init(vfs_node_t *n) {
  memset(n, 0, sizeof(*n));
  n->refcount = 1;
}
struct dirent *vfs_readdir_buffer(void) {
  static struct dirent d;
  d.d_off = 0;
  return &d;
}
void vfs_close(vfs_node_t *n) {
  if (__atomic_sub_fetch(&n->refcount, 1, __ATOMIC_ACQ_REL))
    return;
  if (n->destroy)
    n->destroy(n);
  free(n);
}

/* ---- file-backed device with fault injection ---- */
static int img;
static uint64_t bad_read = ~0ull, bad_write = ~0ull; /* failing sector */
static int dev_read(struct block_device *d, uint64_t lba, uint32_t n, void *b) {
  (void)d;
  if (bad_read >= lba && bad_read < lba + n)
    return -1;
  return pread(img, b, n * 512ul, lba * 512) == (long)(n * 512ul) ? 0 : -1;
}
static int dev_write(struct block_device *d, uint64_t lba, uint32_t n,
                     const void *b) {
  static uint8_t old[65536];
  if (bad_write >= lba && bad_write < lba + n)
    return -1;
  /* Leave holes in the sparse image alone: the 4 GiB test writes zeros. */
  if (n * 512ul <= sizeof(old) && !dev_read(d, lba, n, old) &&
      !memcmp(old, b, n * 512ul))
    return 0;
  return pwrite(img, b, n * 512ul, lba * 512) == (long)(n * 512ul) ? 0 : -1;
}
static struct block_device dev = {.name = "host", .sector_size = 512,
                                  .read_sectors = dev_read,
                                  .write_sectors = dev_write};
static vfs_node_t root;
static fat_mount_t *mnt;

#define CHECK(c)                                                               \
  do {                                                                         \
    if (!(c)) {                                                                \
      printf("FAIL line %d: %s\n", __LINE__, #c);                              \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

static vfs_node_t *look(vfs_node_t *d, const char *n) {
  return fat_finddir_impl(d, (char *)n);
}
static vfs_node_t *make(vfs_node_t *d, const char *n) {
  CHECK(fat_create_impl(d, (char *)n, 0644) == 0);
  vfs_node_t *f = look(d, n);
  CHECK(f);
  return f;
}
static bool exists(vfs_node_t *d, const char *n) {
  vfs_node_t *f = look(d, n);
  if (f)
    vfs_close(f);
  return f != NULL;
}
static uint64_t cluster_lba(uint32_t c) {
  return mnt->data_start_sector + (uint64_t)(c - 2) * mnt->sectors_per_cluster;
}
static uint64_t free_count(void) {
  struct statfs_buf b;
  CHECK(!fat_statfs_impl(&root, &b));
  return b.f_bfree;
}
/* Directory big enough to need a second cluster; returns that cluster. */
static uint32_t two_cluster_dir(vfs_node_t *d) {
  char name[16];
  uint32_t per = mnt->bytes_per_cluster / 32, next = 0;
  for (uint32_t i = 0; i < per; i++) {
    snprintf(name, sizeof(name), "F%u", i);
    CHECK(!fat_create_impl(d, name, 0644));
  }
  CHECK(!fat_follow(mnt, d->impl, &next));
  return next;
}

/* ---- scenarios ---- */
static uint8_t buf[1 << 17], buf2[1 << 17];

/* A gap between the old EOF and a later write must read as zeros even when
 * the cluster slack holds another system's leftovers. */
static void t_slack(void) {
  vfs_node_t *f = make(&root, "SLACK");
  CHECK(fat_write_impl(f, 0, 10, (uint8_t *)"0123456789") == 10);
  memset(buf, 0x5A, 512);
  memcpy(buf, "0123456789", 10);
  CHECK(!dev_write(&dev, cluster_lba(f->impl), 1, buf));
  CHECK(fat_write_impl(f, 100, 1, (uint8_t *)"x") == 1);
  CHECK(fat_read_impl(f, 0, 101, buf2) == 101);
  for (int i = 10; i < 100; i++)
    CHECK(buf2[i] == 0);
  vfs_close(f);
}

/* An unreadable directory cluster is not the end of the directory. */
static void t_eio_create(void) {
  CHECK(!fat_mkdir_impl(&root, "D", 0755));
  vfs_node_t *d = look(&root, "D");
  uint32_t second = two_cluster_dir(d);
  char last[16];
  snprintf(last, sizeof(last), "F%u", mnt->bytes_per_cluster / 32 - 1);
  CHECK(!fat_unlink_impl(d, "F0")); /* free slot in the first cluster */
  bad_read = cluster_lba(second);
  int rc = fat_create_impl(d, last, 0644);
  bad_read = ~0ull;
  CHECK(rc != 0);
  vfs_close(d);
}
static void t_eio_rmdir(void) {
  CHECK(!fat_mkdir_impl(&root, "D", 0755));
  vfs_node_t *d = look(&root, "D");
  uint32_t second = two_cluster_dir(d);
  char name[16];
  for (uint32_t i = 0; i < mnt->bytes_per_cluster / 32 - 2; i++) {
    snprintf(name, sizeof(name), "F%u", i);
    CHECK(!fat_unlink_impl(d, name));
  }
  bad_read = cluster_lba(second);
  int rc = fat_rmdir_impl(&root, "D");
  bad_read = ~0ull;
  CHECK(rc != 0);
  vfs_close(d);
}

/* Entries after the 0x00 end marker are undefined, not zero. */
static void t_endmark(void) {
  CHECK(!fat_mkdir_impl(&root, "D", 0755));
  vfs_node_t *d = look(&root, "D");
  CHECK(!dev_read(&dev, cluster_lba(d->impl), 1, buf));
  memset(buf + 3 * 32, 'Z', 512 - 3 * 32);
  CHECK(!dev_write(&dev, cluster_lba(d->impl), 1, buf));
  CHECK(!fat_create_impl(d, "a long name.txt", 0644));
  CHECK(exists(d, "a long name.txt"));
  CHECK(fat_readdir_impl(d, 2) && !fat_readdir_impl(d, 3));
  vfs_close(d);
}

/* A case-only rename that needs more slots must not lose the file when the
 * directory cannot grow (fixed root full). */
static void t_caserename(void) {
  char name[16];
  vfs_node_t *f = make(&root, "README");
  CHECK(fat_write_impl(f, 0, 4, (uint8_t *)"data") == 4);
  for (uint32_t i = 0;; i++) {
    snprintf(name, sizeof(name), "F%u", i);
    if (fat_create_impl(&root, name, 0644))
      break;
  }
  CHECK(fat_rename_impl(&root, "README", "readme") != 0);
  CHECK(exists(&root, "README"));
  vfs_close(f);
}
static void t_caserename_ok(void) {
  vfs_node_t *f = make(&root, "README");
  CHECK(fat_write_impl(f, 0, 4, (uint8_t *)"data") == 4);
  CHECK(!fat_rename_impl(&root, "README", "ReadMe"));
  CHECK(!strcmp(fat_readdir_impl(&root, 0)->name, "ReadMe"));
  CHECK(!fat_readdir_impl(&root, 1));
  CHECK(fat_write_impl(f, 4, 1, (uint8_t *)"!") == 1);
  vfs_close(f);
  f = look(&root, "README");
  CHECK(f && f->length == 5);
  vfs_close(f);
}

/* A name another system wrote: U+0141 ".txt".  Its low byte is 'A', so
 * dropping the high one made it indistinguishable from "A.txt". */
static void t_unicode(void) {
  fat_dir_slot_t s0 = {mnt->root_cluster, 0, true}, s1 = s0;
  s1.index = 1;
  fat_dir_entry_t sfn = {.name = "_~1     TXT", .attr = FAT_ATTR_ARCHIVE};
  uint8_t sum = 0;
  for (int i = 0; i < 11; i++)
    sum = (uint8_t)((sum << 7 | sum >> 1) + sfn.name[i]);
  fat_lfn_entry_t lfn = {.seq = 0x41, .name1 = {0x141, '.', 't', 'x', 't'},
                         .attr = FAT_ATTR_LFN, .checksum = sum,
                         .name2 = {0, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF},
                         .name3 = {0xFFFF, 0xFFFF}};
  CHECK(!fat_write_dir_slot(mnt, s0, (fat_dir_entry_t *)&lfn));
  CHECK(!fat_write_dir_slot(mnt, s1, &sfn));
  CHECK(!fat_create_impl(&root, "A.txt", 0644));
  int n = 0, seen = 0;
  for (struct dirent *e; (e = fat_readdir_impl(&root, n)); n++)
    seen += !strcmp(e->name, "\xC5\x81.txt");
  CHECK(n == 2 && seen == 1);
  CHECK(!fat_unlink_impl(&root, "A.txt"));
  CHECK(!exists(&root, "A.txt") && exists(&root, "\xC5\x81.txt"));
  vfs_node_t *f = make(&root, "\xF0\x9F\x98\x80 \xE6\x97\xA5\xE6\x9C\xAC.txt");
  CHECK(fat_write_impl(f, 0, 2, (uint8_t *)"ok") == 2);
  fat_dir_slot_t at = ((fat_node_t *)f)->dir_slot;
  at.index--;
  CHECK(!fat_read_dir_slot(mnt, at, (fat_dir_entry_t *)&lfn));
  CHECK(lfn.name1[0] == 0xD83D && lfn.name1[1] == 0xDE00 &&
        lfn.name1[2] == ' ' && lfn.name1[3] == 0x65E5 &&
        lfn.name1[4] == 0x672C && lfn.name2[0] == '.');
  vfs_close(f);
}

/* Whatever length a name has, what readdir reports must open. */
static void t_longname(void) {
  char name[800], shown[sizeof(((struct dirent *)0)->name)];
  memset(name, 'n', 200);
  name[200] = 0;
  CHECK(!fat_create_impl(&root, name, 0644));
  strncpy(shown, fat_readdir_impl(&root, 0)->name, sizeof(shown));
  CHECK(exists(&root, shown));
  CHECK(!fat_unlink_impl(&root, shown) && !exists(&root, name));
  /* 255 bytes, two names that differ at the very end */
  memset(name, 'n', 255);
  name[255] = 0;
  CHECK(!fat_create_impl(&root, name, 0644));
  CHECK(!strcmp(fat_readdir_impl(&root, 0)->name, name));
  name[254] = 'm';
  CHECK(!exists(&root, name) && !fat_create_impl(&root, name, 0644));
  CHECK(!strcmp(fat_readdir_impl(&root, 1)->name, name));
  CHECK(!fat_unlink_impl(&root, name));
  name[254] = 'n';
  CHECK(exists(&root, name) && !fat_unlink_impl(&root, name));
  /* The limit counts bytes: 85 characters of three fit, 86 do not. */
  for (int i = 0; i < 86; i++) memcpy(name + 3 * i, "\xE6\x97\xA5", 3);
  name[258] = 0;
  CHECK(fat_create_impl(&root, name, 0644));
  name[255] = 0;
  CHECK(!fat_create_impl(&root, name, 0644));
  CHECK(!strcmp(fat_readdir_impl(&root, 0)->name, name));
  CHECK(exists(&root, name) && !fat_unlink_impl(&root, name));
}

/* A directory chain that loops must fail, not hang holding the lock. */
static void t_cycle(void) {
  CHECK(!fat_mkdir_impl(&root, "D", 0755));
  vfs_node_t *d = look(&root, "D");
  two_cluster_dir(d);
  /* fill to the last slot, then loop the chain */
  for (uint32_t i = 0; i < mnt->bytes_per_cluster / 32 - 2; i++) {
    char name[16];
    snprintf(name, sizeof(name), "G%u", i);
    CHECK(!fat_create_impl(d, name, 0644));
  }
  uint32_t second;
  CHECK(!fat_follow(mnt, d->impl, &second));
  CHECK(!fat_set_fat_entry(mnt, second, d->impl));
  alarm(20);
  CHECK(!exists(d, "MISSING"));
  CHECK(fat_create_impl(d, "NEW", 0644) != 0);
  CHECK(!fat_set_fat_entry(mnt, second, fat_eof_marker(mnt)));
  vfs_close(d);
}

/* Out of space part way through must leave no clusters past EOF. */
static void t_enospc(void) {
  vfs_node_t *f = make(&root, "BIG");
  CHECK(fat_write_impl(f, 0, 3, (uint8_t *)"abc") == 3);
  uint64_t before = free_count();
  uint32_t far = (uint32_t)(before + 4) * mnt->bytes_per_cluster;
  CHECK((int32_t)fat_write_impl(f, far, 1, (uint8_t *)"x") == -28);
  CHECK(f->length == 3 && free_count() == before);
  vfs_close(f);
}

/* Failing to update the directory entry must be reported. */
static void t_eio_dirent(void) {
  vfs_node_t *f = make(&root, "NEW");
  fat_node_t *fn = (fat_node_t *)f;
  bad_write = fn->dir_slot.cluster ? cluster_lba(fn->dir_slot.cluster)
                                   : mnt->root_dir_start;
  uint64_t before = free_count();
  uint32_t rc = fat_write_impl(f, 0, 3, (uint8_t *)"abc");
  bad_write = ~0ull;
  CHECK((int32_t)rc == -5);
  CHECK(free_count() == before);
  vfs_close(f);
}

/* If linking a new cluster fails, the old tail must not point at a cluster
 * that is then handed to another file. */
static void t_eio_link(void) {
  vfs_node_t *a = make(&root, "A");
  uint32_t cs = mnt->bytes_per_cluster;
  /* Put A's tail in one FAT sector and the next free cluster in another. */
  uint32_t per = 512 / mnt->variant->entry_width;
  uint32_t n = per - 1;
  for (uint32_t i = 0; i < n; i++) {
    memset(buf, 'a', cs);
    if (fat_write_impl(a, i * cs, cs, buf) != cs)
      CHECK(0);
    uint32_t c = a->impl, nx;
    while (!fat_follow(mnt, c, &nx))
      c = nx;
    if (c % per == per - 1)
      break;
  }
  uint32_t tail = a->impl, nx;
  while (!fat_follow(mnt, tail, &nx))
    tail = nx;
  CHECK(tail % per == per - 1);
  /* second FAT copy of the tail's sector is bad: copy 0 already changed */
  bad_write = mnt->fat_start_sector + mnt->fat_size_sectors +
              tail * mnt->variant->entry_width / 512;
  uint32_t rc = fat_write_impl(a, a->length, 1, (uint8_t *)"z");
  bad_write = ~0ull;
  CHECK((int32_t)rc < 0);
  uint32_t v = 0;
  CHECK(!fat_read_entry(mnt, tail, &v));
  CHECK(fat_is_eof_cluster(mnt, v));
  CHECK(!fat_set_fat_entry(mnt, tail, v)); /* resync the copies for fsck */
  vfs_close(a);
}

/* ftruncate() may grow a file; the new range reads as zeros. */
static void t_grow(void) {
  vfs_node_t *f = make(&root, "GROW");
  uint32_t size = mnt->bytes_per_cluster * 3 + 7;
  CHECK(fat_write_impl(f, 0, 3, (uint8_t *)"abc") == 3);
  CHECK(!fat_truncate_impl(f, size));
  CHECK(f->length == size);
  CHECK(fat_read_impl(f, 0, size, buf) == size);
  CHECK(!memcmp(buf, "abc", 3));
  for (uint32_t i = 3; i < size; i++)
    CHECK(!buf[i]);
  vfs_close(f);
}

/* Around the 4 GiB - 1 size limit (FAT32, 64 KiB clusters, sparse image). */
static void t_limit(void) {
  alarm(300);
  vfs_node_t *f = make(&root, "HUGE");
  CHECK(fat_write_impl(f, 0, 5, (uint8_t *)"start") == 5);
  memset(buf, 'e', 0x4000);
  CHECK(fat_write_impl(f, 0xFFFFE000u, 0x4000, buf) == 0x1FFF);
  CHECK(f->length == 0xFFFFFFFFu);
  CHECK((int32_t)fat_write_impl(f, 0xFFFFFFFFu, 1, buf) == -27);
  CHECK(fat_read_impl(f, 0, 5, buf2) == 5 && !memcmp(buf2, "start", 5));
  CHECK(fat_read_impl(f, 0xFFFFE000u, 0x4000, buf2) == 0x1FFF);
  CHECK(!memcmp(buf2, buf, 0x1FFF));
  CHECK(!fat_truncate_impl(f, 0xFFFFFFF0u));
  CHECK(f->length == 0xFFFFFFF0u);
  /* fsck.fat computes the full 65536 * 64 KiB chain length as 0. */
  CHECK(!fat_truncate_impl(f, 0xFFFE0000u));
  vfs_close(f);
}

/* Another thread is in the last close of a node, which can still write back
 * mapped pages, while this one looks the file up or deletes it. */
static vfs_node_t *closing;
static void finish_close(void) {
  vfs_node_t *f = closing;
  closing = NULL;
  CHECK(fat_write_impl(f, 0, 4, (uint8_t *)"late") == 4);
  f->destroy(f);
  free(f);
}
static void t_closing(void) {
  vfs_node_t *f = make(&root, "MAPPED");
  CHECK(fat_write_impl(f, 0, 4, (uint8_t *)"data") == 4);
  f->refcount = 0;
  closing = f;
  on_yield = finish_close;
  f = look(&root, "MAPPED");
  CHECK(!closing && f && f->length == 4);
  CHECK(fat_read_impl(f, 0, 4, buf) == 4 && !memcmp(buf, "late", 4));
  f->refcount = 0;
  closing = f;
  CHECK(!fat_unlink_impl(&root, "MAPPED"));
  CHECK(!closing && !exists(&root, "MAPPED"));
  on_yield = NULL;
}

/* run.py switched mirroring off and made FAT 1 the active copy. */
static void t_activefat(void) {
  vfs_node_t *f = make(&root, "F");
  CHECK(fat_write_impl(f, 0, 4, (uint8_t *)"data") == 4);
  CHECK(!dev_read(&dev, mnt->boot.bpb.reserved_sectors, 1, buf));
  CHECK(fat_le32(buf + f->impl * 4) == 0); /* stale FAT 0 left alone */
  CHECK(!dev_read(&dev, mnt->boot.bpb.reserved_sectors + mnt->fat_size_sectors,
                  1, buf));
  CHECK(fat_le32(buf + f->impl * 4) != 0);
  vfs_close(f);
}

/* Random operations against an in-memory model. */
#define NF 24
#define MAXSZ 90000
static uint32_t rng = 12345;
static uint32_t rnd(uint32_t n) {
  rng = rng * 1103515245u + 12345u;
  return (rng >> 8) % n;
}
static void t_stress(void) {
  static const char *const fmt[] = {"FILE%u", "file %u with a long name.data",
                                    "\xC3\xBC%u.txt", "mixedCase%u.c"};
  struct { bool live; uint32_t size, name; uint8_t *data; } m[NF] = {0};
  char name[64], name2[64];
  uint32_t serial = 0;
  CHECK(!fat_mkdir_impl(&root, "stress", 0755));
  vfs_node_t *d = look(&root, "stress");
  for (int i = 0; i < NF; i++)
    m[i].data = calloc(1, MAXSZ);
#define NAME(b, id) snprintf(b, sizeof(b), fmt[(id) % 4], id)
  for (int step = 0; step < 20000; step++) {
    int i = rnd(NF);
    NAME(name, m[i].name);
    if (!m[i].live) {
      m[i].name = serial++;
      NAME(name, m[i].name);
      CHECK(!fat_create_impl(d, name, 0644));
      m[i].live = true;
      m[i].size = 0;
      memset(m[i].data, 0, MAXSZ);
      continue;
    }
    vfs_node_t *f = look(d, name);
    CHECK(f && f->length == m[i].size);
    uint32_t off = rnd(MAXSZ), len = rnd(MAXSZ - off) + 1;
    switch (rnd(8)) {
    case 0: case 1: case 2: {
      if (len > 20000) len = 20000;
      for (uint32_t k = 0; k < len; k++) buf[k] = (uint8_t)rnd(255) + 1;
      uint32_t w = fat_write_impl(f, off, len, buf);
      if ((int32_t)w == -28) break;
      CHECK(w <= len && w);
      memcpy(m[i].data + off, buf, w);
      if (off + w > m[i].size) m[i].size = off + w;
      break;
    }
    case 3: case 4: {
      uint32_t want = off >= m[i].size ? 0 : m[i].size - off;
      if (want > len) want = len;
      CHECK(fat_read_impl(f, off, len, buf) == want);
      CHECK(!memcmp(buf, m[i].data + off, want));
      break;
    }
    case 5:
      if (off < m[i].size) {
        CHECK(!fat_truncate_impl(f, off));
        memset(m[i].data + off, 0, MAXSZ - off);
        m[i].size = off;
      }
      break;
    case 6:
      CHECK(!fat_unlink_impl(d, name));
      m[i].live = false;
      break;
    case 7: {
      int j = rnd(NF); /* rename, sometimes over another live file */
      if (j != i && m[j].live) {
        NAME(name2, m[j].name);
        CHECK(!fat_rename_impl(d, name, name2));
        uint8_t *t = m[j].data;
        m[j].data = m[i].data;
        m[j].size = m[i].size;
        m[i].data = t;
        m[i].live = false;
      } else if (j == i) {
        m[i].name = serial++;
        NAME(name2, m[i].name);
        CHECK(!fat_rename_impl(d, name, name2));
      }
      break;
    }
    }
    vfs_close(f);
  }
  for (int i = 0; i < NF; i++) {
    if (!m[i].live)
      continue;
    NAME(name, m[i].name);
    vfs_node_t *f = look(d, name);
    CHECK(f && f->length == m[i].size);
    CHECK(fat_read_impl(f, 0, MAXSZ, buf) == m[i].size);
    CHECK(!memcmp(buf, m[i].data, m[i].size));
    vfs_close(f);
  }
  for (int i = 0; i < NF; i++)
    free(m[i].data);
  vfs_close(d);
}

static const struct { const char *name; void (*fn)(void); } tests[] = {
    {"slack", t_slack},           {"eio_create", t_eio_create},
    {"eio_rmdir", t_eio_rmdir},   {"endmark", t_endmark},
    {"caserename", t_caserename}, {"caserename_ok", t_caserename_ok},
    {"unicode", t_unicode},       {"longname", t_longname},
    {"cycle", t_cycle},           {"enospc", t_enospc},
    {"eio_dirent", t_eio_dirent}, {"eio_link", t_eio_link},
    {"grow", t_grow},             {"limit", t_limit},
    {"stress", t_stress},         {"closing", t_closing},
    {"activefat", t_activefat},
};

int main(int argc, char **argv) {
  CHECK(argc == 3);
  host_cpu.current_thread = calloc(1, sizeof(struct thread));
  img = open(argv[1], 2);
  CHECK(img >= 0);
  dev.total_sectors = (uint64_t)lseek(img, 0, 2) / 512;
  vfs_node_init(&root);
  CHECK(!fat_mount(&dev, &root));
  mnt = root.device;
  for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
    if (strcmp(argv[2], tests[i].name))
      continue;
    tests[i].fn();
    CHECK(fat_live_nodes(&root) == 0);
    fat_unmount(&root);
    return 0;
  }
  CHECK(!"unknown scenario");
}
