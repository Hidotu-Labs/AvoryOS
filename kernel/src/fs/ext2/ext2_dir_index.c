/* In-memory name index of recently searched directories.
 *
 * Without it, proving that a name is absent reads every block of the
 * directory, and program start-up asks for many absent names. An index holds
 * the hash of every name in one directory, so a hash that is missing means the
 * name is absent. A hash that is present only suggests a block: the caller
 * reads the directory to confirm it, so removed names and entries moved by an
 * HTree split need no upkeep here.
 *
 * Building races with adding. dindex_gen advances after every add, under the
 * lock, so a table built from blocks read before the add is thrown away. */
#include "ext2_internal.h"

#define DINDEX_MAX_NAMES 32768u
#define DINDEX_MAX_BYTES (2u * 1024 * 1024) /* per mount */
#define DINDEX_BLOCK_UNKNOWN UINT32_MAX

struct ext2_dindex_slot {
  uint32_t hash;
  uint32_t block; /* logical block + 1; 0 marks a free slot */
};

uint32_t ext2_dindex_hash(const char *name, uint32_t len) {
  uint32_t hash = 2166136261u;
  for (uint32_t i = 0; i < len; i++)
    hash = (hash ^ (uint8_t)name[i]) * 16777619u;
  return hash ^ (hash >> 15);
}

static uint32_t dindex_bytes(uint32_t capacity) {
  return capacity * (uint32_t)sizeof(struct ext2_dindex_slot);
}

/* The slot holding `hash`, or the free slot that ends its probe run. Tables
 * always keep free slots. */
static struct ext2_dindex_slot *dindex_probe(struct ext2_dindex_slot *slots,
                                             uint32_t capacity, uint32_t hash) {
  uint32_t i = hash & (capacity - 1);
  while (slots[i].block && slots[i].hash != hash)
    i = (i + 1) & (capacity - 1);
  return &slots[i];
}

static ext2_dindex_t *dindex_find(ext2_mount_t *mnt, uint32_t ino) {
  for (uint32_t i = 0; i < EXT2_DINDEX_DIRS; i++)
    if (mnt->dindex[i].slots && mnt->dindex[i].ino == ino)
      return &mnt->dindex[i];
  return NULL;
}

/* Detach a table; the caller frees it after dropping the lock. */
static struct ext2_dindex_slot *dindex_detach(ext2_mount_t *mnt,
                                              ext2_dindex_t *index) {
  struct ext2_dindex_slot *slots = index->slots;
  mnt->dindex_bytes -= dindex_bytes(index->capacity);
  index->slots = NULL;
  return slots;
}

ext2_dindex_result_t ext2_dindex_lookup(ext2_mount_t *mnt, uint32_t ino,
                                        uint32_t hash, uint32_t *block) {
  ext2_dindex_result_t result = EXT2_DINDEX_NONE;
  spinlock_acquire(&mnt->dindex_lock);
  ext2_dindex_t *index = dindex_find(mnt, ino);
  if (index) {
    index->last_used = ++mnt->dindex_clock;
    struct ext2_dindex_slot *slot =
        dindex_probe(index->slots, index->capacity, hash);
    result = slot->block ? EXT2_DINDEX_MAYBE : EXT2_DINDEX_ABSENT;
    if (slot->block && slot->block != DINDEX_BLOCK_UNKNOWN)
      *block = slot->block - 1;
  }
  spinlock_release(&mnt->dindex_lock);
  return result;
}

/* Remember where a scan found a name whose recorded block was wrong. */
void ext2_dindex_found(ext2_mount_t *mnt, uint32_t ino, uint32_t hash,
                       uint32_t block) {
  spinlock_acquire(&mnt->dindex_lock);
  ext2_dindex_t *index = dindex_find(mnt, ino);
  if (index) {
    struct ext2_dindex_slot *slot =
        dindex_probe(index->slots, index->capacity, hash);
    if (slot->block)
      slot->block = block + 1;
  }
  spinlock_release(&mnt->dindex_lock);
}

/* Call after the directory block holding the new name was written, also when
 * that failed part-way: an extra hash costs a scan, a missing one hides a
 * file. */
void ext2_dindex_add(ext2_mount_t *mnt, uint32_t ino, const char *name) {
  uint32_t hash = ext2_dindex_hash(name, strlen(name));
  struct ext2_dindex_slot *dead = NULL;
  spinlock_acquire(&mnt->dindex_lock);
  mnt->dindex_gen++;
  ext2_dindex_t *index = dindex_find(mnt, ino);
  if (index) {
    struct ext2_dindex_slot *slot =
        dindex_probe(index->slots, index->capacity, hash);
    if (slot->block) {
      slot->block = DINDEX_BLOCK_UNKNOWN;
    } else if (index->used + 1 > index->capacity / 4 * 3) {
      dead = dindex_detach(mnt, index); /* the next miss builds a larger one */
    } else {
      slot->hash = hash;
      slot->block = DINDEX_BLOCK_UNKNOWN;
      index->used++;
    }
  }
  spinlock_release(&mnt->dindex_lock);
  kfree(dead);
}

/* The inode number was freed and may come back as another directory. */
void ext2_dindex_drop(ext2_mount_t *mnt, uint32_t ino) {
  struct ext2_dindex_slot *dead = NULL;
  spinlock_acquire(&mnt->dindex_lock);
  mnt->dindex_gen++;
  ext2_dindex_t *index = dindex_find(mnt, ino);
  if (index)
    dead = dindex_detach(mnt, index);
  spinlock_release(&mnt->dindex_lock);
  kfree(dead);
}

static void dindex_publish(ext2_mount_t *mnt, uint32_t ino, uint64_t gen,
                           struct ext2_dindex_slot *slots, uint32_t capacity,
                           uint32_t used) {
  struct ext2_dindex_slot *dead[EXT2_DINDEX_DIRS + 1];
  uint32_t dead_count = 0;

  spinlock_acquire(&mnt->dindex_lock);
  if (mnt->dindex_gen != gen || dindex_find(mnt, ino)) {
    dead[dead_count++] = slots;
  } else {
    ext2_dindex_t *home;
    for (;;) {
      ext2_dindex_t *oldest = NULL;
      home = NULL;
      for (uint32_t i = 0; i < EXT2_DINDEX_DIRS; i++) {
        ext2_dindex_t *index = &mnt->dindex[i];
        if (!index->slots)
          home = index;
        else if (!oldest || index->last_used < oldest->last_used)
          oldest = index;
      }
      if (!oldest ||
          (home && mnt->dindex_bytes + dindex_bytes(capacity) <= DINDEX_MAX_BYTES))
        break;
      dead[dead_count++] = dindex_detach(mnt, oldest);
    }
    home->ino = ino;
    home->capacity = capacity;
    home->used = used;
    home->last_used = ++mnt->dindex_clock;
    home->slots = slots;
    mnt->dindex_bytes += dindex_bytes(capacity);
  }
  spinlock_release(&mnt->dindex_lock);
  while (dead_count)
    kfree(dead[--dead_count]);
}

/* Index a directory that was just searched in full, so its blocks are cached.
 * Any doubt about its contents leaves it without an index. */
void ext2_dindex_build(ext2_mount_t *mnt, uint32_t ino) {
  spinlock_acquire(&mnt->dindex_lock);
  uint64_t gen = mnt->dindex_gen;
  spinlock_release(&mnt->dindex_lock);

  ext2_inode_t dir;
  if (ext2_read_inode(mnt, ino, &dir))
    return;
  uint32_t blocks = dir.i_size / mnt->block_size;
  uint8_t *buf = kmalloc(mnt->block_size);
  struct ext2_dindex_slot *slots = NULL;
  uint32_t names = 0, used = 0, capacity = 0;
  if (!buf)
    return;

  /* Pass 0 counts the names, pass 1 records them. */
  for (int pass = 0; pass < 2; pass++) {
    uint32_t seen = 0;
    for (uint32_t block = 0; block < blocks; block++) {
      uint64_t disk_block = ext2_get_block_num(mnt, &dir, block);
      if (!disk_block || ext2_read_block(mnt, disk_block, buf))
        goto fail;
      for (uint32_t offset = 0; offset < mnt->block_size;) {
        if (!ext2_dirent_valid(mnt, buf, offset))
          goto fail;
        const ext2_dirent_t *entry = (const ext2_dirent_t *)(buf + offset);
        offset += entry->rec_len;
        if (!entry->inode)
          continue;
        seen++;
        if (pass == 0)
          continue;
        if (seen > names)
          goto fail; /* grew between the passes */
        uint32_t hash = ext2_dindex_hash(entry->name, entry->name_len);
        struct ext2_dindex_slot *slot = dindex_probe(slots, capacity, hash);
        if (!slot->block)
          used++;
        slot->hash = hash;
        slot->block = block + 1;
      }
    }
    if (pass == 0) {
      names = seen;
      if (names > DINDEX_MAX_NAMES)
        goto fail;
      for (capacity = 64; capacity < names * 2; capacity *= 2)
        ;
      slots = kcalloc(1, dindex_bytes(capacity));
      if (!slots)
        goto fail;
    }
  }
  kfree(buf);
  dindex_publish(mnt, ino, gen, slots, capacity, used);
  return;

fail:
  kfree(buf);
  kfree(slots);
}
