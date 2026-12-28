#ifndef AVORY_USER_NAMESPACE_H
#define AVORY_USER_NAMESPACE_H
#include <stdbool.h>
#include <stdint.h>
#include "lock/spinlock.h"

struct thread;

/* User namespaces, enough for unprivileged sandboxes such as bubblewrap.
 *
 * A thread whose user_ns is NULL is in the initial user namespace. Any other
 * user namespace grants capabilities only through capability_has(), which
 * restricts them to what the namespace can contain (see capability.c).
 *
 * uid_map and gid_map are validated and recorded for read-back, but they are
 * not applied to credentials: inside uid 0 is not translated to the outside
 * uid. Nothing in this kernel depends on that translation yet. */

#define USER_NS_MAX_LEVEL 32
#define USER_NS_MAX_EXTENTS 8
/* Each extent prints as three "%10u" columns and a newline. */
#define USER_NS_MAP_TEXT (USER_NS_MAX_EXTENTS * 33 + 1)

/* Ids [inside, inside + count) correspond to [outside, outside + count) in
 * the parent namespace. */
struct user_ns_extent {
  uint32_t inside, outside, count;
};

struct user_ns_map {
  uint32_t extents; /* 0: not written yet */
  struct user_ns_extent extent[USER_NS_MAX_EXTENTS];
};

/* Namespace kinds whose ownership is tracked per thread. */
enum user_ns_owned_kind {
  NS_OWN_MNT,
  NS_OWN_UTS,
  NS_OWN_IPC,
  NS_OWN_NET,
  NS_OWN_COUNT
};

struct user_namespace {
  uint64_t refs;
  spinlock_t lock;
  struct user_namespace *parent; /* NULL: the initial user namespace. */
  uint32_t level;
  bool setgroups_denied;
  uint32_t owner_uid; /* creator's euid, as an initial-namespace id */
  struct user_ns_map uid_map; /* Each is written once, then immutable. */
  struct user_ns_map gid_map;
};

struct user_namespace *user_namespace_create(struct user_namespace *parent);
struct user_namespace *user_namespace_get(struct user_namespace *ns);
void user_namespace_put(struct user_namespace *ns);
void user_namespace_install(struct thread *t, struct user_namespace *ns);
void user_namespace_inherit(struct thread *child, struct thread *parent);
void user_namespace_release(struct thread *t);
void user_namespace_mark_owned(struct thread *t, unsigned kind);

/* The user namespace of thread `tid` with a reference, or NULL when the thread
 * is gone or in the initial namespace. */
struct user_namespace *user_namespace_get_by_tid(uint32_t tid);

/* Writes to /proc/<pid>/{uid_map,gid_map,setgroups}: `ns` is that process's
 * namespace and `writer` the calling thread. Return bytes consumed or a
 * negative errno. */
int64_t user_namespace_write_map(struct user_namespace *ns, struct thread *writer,
                                 bool gid, const char *buf, uint32_t len);
int64_t user_namespace_write_setgroups(struct user_namespace *ns, struct thread *writer,
                                       const char *buf, uint32_t len);
/* Formats a map as /proc shows it. Returns the length, 0 if not written. */
uint32_t user_namespace_map_text(struct user_namespace *ns, bool gid, char *out, uint32_t cap);
bool user_namespace_setgroups_denied(struct user_namespace *ns);
/* True when t's user namespace maps outside uid `uid` to inside uid 0, so
 * exec should treat the thread as root there (credentials stay untranslated). */
bool user_namespace_uid_is_root(struct thread *t, uint32_t uid);

static inline void user_namespace_cleanup(struct user_namespace **ns) {
  user_namespace_put(*ns);
}

#endif
