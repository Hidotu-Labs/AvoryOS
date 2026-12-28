#include <ascension/sched/user_namespace.h>
#include <ascension/sched/capability.h>
#include <ascension/sched/sched.h>
#include <ascension/mm/heap.h>
#include "../../lib/string.h"

_Static_assert(NS_OWN_COUNT == 4, "thread ns_owner[] must match NS_OWN_COUNT");

struct user_namespace *user_namespace_get(struct user_namespace *ns) {
  if (ns) __atomic_add_fetch(&ns->refs, 1, __ATOMIC_ACQ_REL);
  return ns;
}

void user_namespace_put(struct user_namespace *ns) {
  if (!ns || __atomic_sub_fetch(&ns->refs, 1, __ATOMIC_ACQ_REL)) return;
  user_namespace_put(ns->parent);
  kfree(ns);
}

/* The parent reference keeps every ancestor alive, so a thread's namespace
 * owner pointers (compared, never dereferenced) stay valid as long as its
 * user_ns does. */
struct user_namespace *user_namespace_create(struct user_namespace *parent) {
  uint32_t level = parent ? parent->level + 1 : 1;
  if (level > USER_NS_MAX_LEVEL) return NULL;
  struct user_namespace *ns = kmalloc(sizeof(*ns));
  if (!ns) return NULL;
  memset(ns, 0, sizeof(*ns));
  ns->refs = 1;
  spinlock_init(&ns->lock);
  ns->level = level;
  ns->parent = user_namespace_get(parent);
  ns->owner_uid = sched_get_current()->euid;
  return ns;
}

static struct user_namespace *user_namespace_from_thread(struct thread *t) {
  if (!t) return NULL;
  spinlock_acquire(&t->namespace_lock);
  struct user_namespace *ns = user_namespace_get(t->user_ns);
  spinlock_release(&t->namespace_lock);
  return ns;
}

/* Takes over the caller's reference to ns. */
void user_namespace_install(struct thread *t, struct user_namespace *ns) {
  spinlock_acquire(&t->namespace_lock);
  struct user_namespace *old = t->user_ns;
  t->user_ns = ns;
  spinlock_release(&t->namespace_lock);
  user_namespace_put(old);
}

void user_namespace_inherit(struct thread *child, struct thread *parent) {
  spinlock_acquire(&parent->namespace_lock);
  child->user_ns = user_namespace_get(parent->user_ns);
  for (unsigned i = 0; i < NS_OWN_COUNT; i++)
    child->ns_owner[i] = parent->ns_owner[i];
  spinlock_release(&parent->namespace_lock);
}

void user_namespace_release(struct thread *t) { user_namespace_install(t, NULL); }

void user_namespace_mark_owned(struct thread *t, unsigned kind) {
  if (kind >= NS_OWN_COUNT) return;
  spinlock_acquire(&t->namespace_lock);
  t->ns_owner[kind] = t->user_ns;
  spinlock_release(&t->namespace_lock);
}

bool user_namespace_setgroups_denied(struct user_namespace *ns) {
  spinlock_acquire(&ns->lock);
  bool denied = ns->setgroups_denied;
  spinlock_release(&ns->lock);
  return denied;
}

/* Copied out, so callers never format or recurse with the lock held. */
static struct user_ns_map read_map(struct user_namespace *ns, bool gid) {
  spinlock_acquire(&ns->lock);
  struct user_ns_map map = gid ? ns->gid_map : ns->uid_map;
  spinlock_release(&ns->lock);
  return map;
}

/* Translate an initial-namespace id into the view of `ns`, from the outermost
 * namespace inwards. Returns false if any level has no mapping for it. */
static bool map_id_into_ns(struct user_namespace *ns, bool gid, uint32_t raw,
                           uint32_t *out) {
  if (!ns) {
    *out = raw;
    return true;
  }
  uint32_t id;
  if (!map_id_into_ns(ns->parent, gid, raw, &id)) return false;
  struct user_ns_map map = read_map(ns, gid);
  for (uint32_t i = 0; i < map.extents; i++) {
    const struct user_ns_extent *e = &map.extent[i];
    if (id >= e->outside && id - e->outside < e->count) {
      *out = e->inside + (id - e->outside);
      return true;
    }
  }
  return false;
}

/* Whether every id of [first, first + count) exists in `ns`. */
static bool range_mapped_in(struct user_namespace *ns, bool gid, uint32_t first,
                            uint32_t count) {
  if (!ns) return true;
  struct user_ns_map map = read_map(ns, gid);
  for (uint32_t i = 0; i < map.extents; i++) {
    const struct user_ns_extent *e = &map.extent[i];
    if (first >= e->inside && first - e->inside < e->count &&
        count <= e->count - (first - e->inside))
      return true;
  }
  return false;
}

bool user_namespace_uid_is_root(struct thread *t, uint32_t uid) {
  struct user_namespace *ns = user_namespace_from_thread(t);
  if (!ns) return false;
  uint32_t inside;
  bool mapped = map_id_into_ns(ns, false, uid, &inside);
  user_namespace_put(ns);
  return mapped && inside == 0;
}

static bool parse_u32(const char **p, uint32_t *out) {
  uint64_t value = 0;
  unsigned digits = 0;
  while (**p >= '0' && **p <= '9') {
    value = value * 10 + (uint64_t)(**p - '0');
    if (value > 0xFFFFFFFFu) return false;
    (*p)++;
    digits++;
  }
  if (!digits) return false;
  *out = (uint32_t)value;
  return true;
}

static bool skip_blank(const char **p) {
  if (**p != ' ') return false;
  while (**p == ' ') (*p)++;
  return true;
}

static bool ranges_overlap(uint32_t a, uint32_t an, uint32_t b, uint32_t bn) {
  return a < (uint64_t)b + bn && b < (uint64_t)a + an;
}

/* One "<inside> <outside> <count>" line per extent. */
static bool parse_map(const char *p, struct user_ns_map *map) {
  memset(map, 0, sizeof(*map));
  while (*p) {
    struct user_ns_extent e;
    while (*p == ' ') p++;
    if (map->extents == USER_NS_MAX_EXTENTS || !parse_u32(&p, &e.inside) ||
        !skip_blank(&p) || !parse_u32(&p, &e.outside) || !skip_blank(&p) ||
        !parse_u32(&p, &e.count))
      return false;
    while (*p == ' ') p++;
    if (*p == '\n') p++;
    else if (*p) return false;
    /* The last id is reserved: (uid_t)-1 means "no id". */
    if (!e.count || (uint64_t)e.inside + e.count > 0xFFFFFFFFu ||
        (uint64_t)e.outside + e.count > 0xFFFFFFFFu)
      return false;
    for (uint32_t i = 0; i < map->extents; i++) {
      const struct user_ns_extent *o = &map->extent[i];
      if (ranges_overlap(e.inside, e.count, o->inside, o->count) ||
          ranges_overlap(e.outside, e.count, o->outside, o->count))
        return false;
    }
    map->extent[map->extents++] = e;
  }
  return map->extents != 0;
}

/* Whether `writer` may configure `ns` at all: from inside it, or from its
 * parent as the namespace's creator or with CAP_SYS_ADMIN there. */
static bool may_configure(struct user_namespace *ns, struct thread *writer) {
  if (writer->user_ns == ns) return true;
  return writer->user_ns == ns->parent &&
         (writer->euid == ns->owner_uid || capability_ns_has(writer, CAP_SYS_ADMIN));
}

int64_t user_namespace_write_map(struct user_namespace *ns, struct thread *writer,
                                 bool gid, const char *buf, uint32_t len) {
  /* The initial namespace is not writable. */
  if (!ns || !writer || !may_configure(ns, writer)) return -1;
  if (len == 0 || len >= USER_NS_MAP_TEXT) return -22;

  char text[USER_NS_MAP_TEXT];
  memcpy(text, buf, len);
  text[len] = '\0';
  struct user_ns_map map;
  if (strlen(text) != len || !parse_map(text, &map)) return -22;

  for (uint32_t i = 0; i < map.extents; i++)
    if (!range_mapped_in(ns->parent, gid, map.extent[i].outside, map.extent[i].count))
      return -1;

  /* Mapping anything but one's own id needs CAP_SETUID/CAP_SETGID in the
   * parent namespace, which a writer inside `ns` does not have. */
  bool privileged = writer->user_ns == ns->parent &&
                    capability_ns_has(writer, gid ? CAP_SETGID : CAP_SETUID);
  uint32_t own = 0;
  if (!privileged &&
      (map.extents != 1 || map.extent[0].count != 1 ||
       !map_id_into_ns(ns->parent, gid, gid ? writer->egid : writer->euid, &own) ||
       map.extent[0].outside != own))
    return -1;

  spinlock_acquire(&ns->lock);
  struct user_ns_map *slot = gid ? &ns->gid_map : &ns->uid_map;
  /* Otherwise an unprivileged user could drop a group that denies access. */
  bool needs_setgroups_deny = gid && !privileged && !ns->setgroups_denied && own != 0;
  if (slot->extents || needs_setgroups_deny) {
    spinlock_release(&ns->lock);
    return -1;
  }
  *slot = map;
  spinlock_release(&ns->lock);
  return (int64_t)len;
}

/* "deny" is final once a gid map exists, and "allow" is refused after
 * "deny", as in Linux. */
int64_t user_namespace_write_setgroups(struct user_namespace *ns, struct thread *writer,
                                       const char *buf, uint32_t len) {
  if (!ns || !writer || !may_configure(ns, writer)) return -1;
  uint32_t n = len;
  if (n && buf[n - 1] == '\n') n--;
  bool deny = n == 4 && memcmp(buf, "deny", 4) == 0;
  bool allow = n == 5 && memcmp(buf, "allow", 5) == 0;
  if (!deny && !allow) return -22;

  spinlock_acquire(&ns->lock);
  int64_t result = (int64_t)len;
  if (deny) {
    if (ns->gid_map.extents && !ns->setgroups_denied) result = -1;
    else ns->setgroups_denied = true;
  } else if (ns->setgroups_denied) {
    result = -1;
  }
  spinlock_release(&ns->lock);
  return result;
}

uint32_t user_namespace_map_text(struct user_namespace *ns, bool gid, char *out, uint32_t cap) {
  if (!ns || !out || !cap) return 0;
  struct user_ns_map map = read_map(ns, gid);
  uint32_t len = 0;
  out[0] = '\0';
  for (uint32_t i = 0; i < map.extents && cap - len > 33; i++)
    len += (uint32_t)snprintf(out + len, cap - len, "%10u %10u %10u\n",
                              map.extent[i].inside, map.extent[i].outside,
                              map.extent[i].count);
  return len;
}
