#include <ascension/sched/user_namespace.h>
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

bool user_namespace_setgroups_denied(struct thread *t) {
  struct user_namespace *ns = user_namespace_from_thread(t);
  if (!ns) return false;
  spinlock_acquire(&ns->lock);
  bool denied = ns->setgroups_denied;
  spinlock_release(&ns->lock);
  user_namespace_put(ns);
  return denied;
}

/* Translate an initial-namespace id into the view of `ns`. Returns false if
 * the id has no mapping in that namespace. Each namespace records one extent;
 * nested namespaces chain the translation through their parent. */
static bool map_id_into_ns(const struct user_namespace *ns, bool gid,
                           uint32_t raw, uint32_t *out) {
  if (!ns) {
    *out = raw;
    return true;
  }
  uint32_t parent_id;
  if (!map_id_into_ns(ns->parent, gid, raw, &parent_id)) return false;
  spinlock_acquire((spinlock_t *)&ns->lock);
  bool set = gid ? ns->gid_map_set : ns->uid_map_set;
  uint32_t inside = gid ? ns->gid_inside : ns->uid_inside;
  uint32_t outside = gid ? ns->gid_outside : ns->uid_outside;
  spinlock_release((spinlock_t *)&ns->lock);
  if (!set || parent_id != outside) return false;
  *out = inside;
  return true;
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

/* Accepts one "<inside> <outside> <count>" line. Only a single extent is
 * supported, and an unprivileged writer may map only its own id, as Linux
 * requires. */
int64_t user_namespace_write_map(struct thread *t, bool gid, const char *buf, uint32_t len) {
  struct user_namespace *ns = user_namespace_from_thread(t);
  /* The initial namespace is not writable. */
  if (!ns) return -1;
  if (len == 0 || len >= USER_NS_MAP_TEXT) { user_namespace_put(ns); return -22; }

  char text[USER_NS_MAP_TEXT];
  memcpy(text, buf, len);
  text[len] = '\0';
  for (uint32_t i = 0; i + 1 < len; i++)
    if (text[i] == '\n') { user_namespace_put(ns); return -22; }

  const char *p = text;
  uint32_t inside, outside, count;
  if (!parse_u32(&p, &inside) || !skip_blank(&p) || !parse_u32(&p, &outside) ||
      !skip_blank(&p) || !parse_u32(&p, &count)) {
    user_namespace_put(ns);
    return -22;
  }
  if (*p == '\n') p++;
  if (*p || count != 1) { user_namespace_put(ns); return -22; }

  uint32_t own_raw = gid ? t->egid : t->euid;
  uint32_t own_in_parent = 0;
  if (!map_id_into_ns(ns->parent, gid, own_raw, &own_in_parent) ||
      outside != own_in_parent) {
    user_namespace_put(ns);
    return -1;
  }

  spinlock_acquire(&ns->lock);
  bool already_set = gid ? ns->gid_map_set : ns->uid_map_set;
  bool needs_setgroups_deny = gid && !ns->setgroups_denied && own_in_parent != 0;
  if (already_set || needs_setgroups_deny) {
    spinlock_release(&ns->lock);
    user_namespace_put(ns);
    return -1;
  }
  memcpy(gid ? ns->gid_map : ns->uid_map, text, len);
  if (gid) {
    ns->gid_inside = inside;
    ns->gid_outside = outside;
    ns->gid_map_set = true;
  } else {
    ns->uid_inside = inside;
    ns->uid_outside = outside;
    ns->uid_map_set = true;
  }
  spinlock_release(&ns->lock);
  user_namespace_put(ns);
  return (int64_t)len;
}

/* "deny" is final once a gid map exists, and "allow" is refused after
 * "deny", as in Linux. */
int64_t user_namespace_write_setgroups(struct thread *t, const char *buf, uint32_t len) {
  if (!t) return -1;
  uint32_t n = len;
  if (n && buf[n - 1] == '\n') n--;
  bool deny = n == 4 && memcmp(buf, "deny", 4) == 0;
  bool allow = n == 5 && memcmp(buf, "allow", 5) == 0;
  if (!deny && !allow) return -22;

  struct user_namespace *ns = user_namespace_from_thread(t);
  if (!ns) return -1;
  spinlock_acquire(&ns->lock);
  int64_t result = (int64_t)len;
  if (deny) {
    if (ns->gid_map_set && !ns->setgroups_denied) result = -1;
    else ns->setgroups_denied = true;
  } else if (ns->setgroups_denied) {
    result = -1;
  }
  spinlock_release(&ns->lock);
  user_namespace_put(ns);
  return result;
}

uint32_t user_namespace_map_text(struct thread *t, bool gid, char *out, uint32_t cap) {
  if (!t || !out || !cap) return 0;
  struct user_namespace *ns = user_namespace_from_thread(t);
  if (!ns) return 0;
  spinlock_acquire(&ns->lock);
  const char *src = gid ? ns->gid_map : ns->uid_map;
  uint32_t len = 0;
  while (len + 1 < cap && len < USER_NS_MAP_TEXT && src[len]) {
    out[len] = src[len];
    len++;
  }
  spinlock_release(&ns->lock);
  user_namespace_put(ns);
  return len;
}
