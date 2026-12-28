#include <ascension/fs/vfs.h>
#include <ascension/fs/mount_namespace.h>
#include <ascension/sched/capability.h>
#include <ascension/sched/sched.h>
#include "lib/string.h"
#include "lock/spinlock.h"
#include <ascension/mm/heap.h>
#include <stdint.h>

#define POSIX_ACL_XATTR_ACCESS "system.posix_acl_access"
#define POSIX_ACL_XATTR_VERSION 0x0002u

#define ACL_USER_OBJ 0x01u
#define ACL_USER 0x02u
#define ACL_GROUP_OBJ 0x04u
#define ACL_GROUP 0x08u
#define ACL_MASK 0x10u
#define ACL_OTHER 0x20u

struct posix_acl_xattr_header {
  uint32_t a_version;
};

struct posix_acl_xattr_entry {
  uint16_t e_tag;
  uint16_t e_perm;
  uint32_t e_id;
};

#define XATTR_MAX_VALUE_SIZE 65536
#define XATTR_MAX_NAME_LEN 255

#define XATTR_CREATE 0x1
#define XATTR_REPLACE 0x2

#define XATTR_E2BIG 7
#define XATTR_ENOMEM 12
#define XATTR_EEXIST 17
#define XATTR_EINVAL 22
#define XATTR_ERANGE 34
#define XATTR_ENODATA 61
#define XATTR_EOPNOTSUPP 95

typedef struct xattr_entry {
  char *name;
  uint8_t *value;
  uint32_t size;
  struct xattr_entry *next;
} xattr_entry_t;

static spinlock_t xattr_lock = SPINLOCK_INIT;

/* user.* and system.posix_acl_access are stored; security/trusted/other
 * system namespaces need LSM/privilege semantics this kernel doesn't
 * implement, so keep returning EOPNOTSUPP there. */
static bool xattr_namespace_ok(const char *name) {
  return strncmp(name, "user.", 5) == 0 ||
         strcmp(name, POSIX_ACL_XATTR_ACCESS) == 0;
}

static int posix_acl_validate_and_mode(const void *value, uint32_t size,
                                       uint16_t *mode_out) {
  if (!value || size < sizeof(struct posix_acl_xattr_header))
    return -XATTR_EINVAL;
  uint32_t rem = size - (uint32_t)sizeof(struct posix_acl_xattr_header);
  if (rem % (uint32_t)sizeof(struct posix_acl_xattr_entry) != 0)
    return -XATTR_EINVAL;

  struct posix_acl_xattr_header hdr;
  memcpy(&hdr, value, sizeof(hdr));
  if (hdr.a_version != POSIX_ACL_XATTR_VERSION)
    return -XATTR_EINVAL;

  uint32_t count = rem / (uint32_t)sizeof(struct posix_acl_xattr_entry);
  const uint8_t *p = (const uint8_t *)value + sizeof(hdr);

  bool has_user_obj = false, has_group_obj = false;
  bool has_mask = false, has_other = false, has_named = false;
  uint16_t u_perm = 0, g_perm = 0, m_perm = 0, o_perm = 0;

  for (uint32_t i = 0; i < count; i++) {
    struct posix_acl_xattr_entry e;
    memcpy(&e, p + i * sizeof(e), sizeof(e));
    if (e.e_perm > 7u)
      return -XATTR_EINVAL;
    switch (e.e_tag) {
    case ACL_USER_OBJ:
      if (has_user_obj)
        return -XATTR_EINVAL;
      has_user_obj = true;
      u_perm = e.e_perm;
      break;
    case ACL_GROUP_OBJ:
      if (has_group_obj)
        return -XATTR_EINVAL;
      has_group_obj = true;
      g_perm = e.e_perm;
      break;
    case ACL_MASK:
      if (has_mask)
        return -XATTR_EINVAL;
      has_mask = true;
      m_perm = e.e_perm;
      break;
    case ACL_OTHER:
      if (has_other)
        return -XATTR_EINVAL;
      has_other = true;
      o_perm = e.e_perm;
      break;
    case ACL_USER:
    case ACL_GROUP:
      has_named = true;
      break;
    default:
      return -XATTR_EINVAL;
    }
  }

  if (!has_user_obj || !has_group_obj || !has_other)
    return -XATTR_EINVAL;
  if (has_named && !has_mask)
    return -XATTR_EINVAL;

  if (mode_out)
    *mode_out = (uint16_t)((u_perm << 6) | ((has_mask ? m_perm : g_perm) << 3) |
                           o_perm);
  return 0;
}

static xattr_entry_t *xattr_find_locked(xattr_entry_t *head,
                                        const char *name) {
  for (xattr_entry_t *e = head; e; e = e->next) {
    if (strcmp(e->name, name) == 0)
      return e;
  }
  return NULL;
}

int vfs_setxattr(vfs_node_t *node, const char *name, const void *value,
                 uint32_t size, int flags) {
  if (vfs_mount_readonly(node)) return -30;
  node = vfs_backing_node(node);
  if (!node || !name || (!value && size != 0))
    return -XATTR_EINVAL;
  size_t name_len = strlen(name);
  if (name_len == 0 || name_len > XATTR_MAX_NAME_LEN)
    return -XATTR_EINVAL;
  if (!xattr_namespace_ok(name))
    return -XATTR_EOPNOTSUPP;
  if (size > XATTR_MAX_VALUE_SIZE)
    return -XATTR_E2BIG;
  if ((flags & ~(XATTR_CREATE | XATTR_REPLACE)) != 0)
    return -XATTR_EINVAL;

  bool is_posix_acl = strcmp(name, POSIX_ACL_XATTR_ACCESS) == 0;
  uint16_t acl_mode = 0;
  if (is_posix_acl) {
    struct thread *t = sched_get_current();
    if (t && t->fsuid != node->uid && !capability_has(t, CAP_FOWNER))
      return -1;
    int vrc = posix_acl_validate_and_mode(value, size, &acl_mode);
    if (vrc != 0)
      return vrc;
  }

  char *name_copy = kmalloc(name_len + 1);
  if (!name_copy)
    return -XATTR_ENOMEM;
  memcpy(name_copy, name, name_len + 1);

  uint8_t *value_copy = NULL;
  if (size > 0) {
    value_copy = kmalloc_fallback(size);
    if (!value_copy) {
      kfree(name_copy);
      return -XATTR_ENOMEM;
    }
    memcpy(value_copy, value, size);
  }

  spinlock_acquire(&xattr_lock);
  xattr_entry_t *head = (xattr_entry_t *)node->xattrs;
  xattr_entry_t *existing = xattr_find_locked(head, name);
  if ((flags & XATTR_CREATE) && existing) {
    spinlock_release(&xattr_lock);
    kfree(name_copy);
    if (value_copy)
      kfree(value_copy);
    return -XATTR_EEXIST;
  }
  if ((flags & XATTR_REPLACE) && !existing) {
    spinlock_release(&xattr_lock);
    kfree(name_copy);
    if (value_copy)
      kfree(value_copy);
    return -XATTR_ENODATA;
  }
  if (existing) {
    if (existing->value)
      kfree(existing->value);
    existing->value = value_copy;
    existing->size = size;
    if (is_posix_acl)
      node->mask = (node->mask & 07000u) | acl_mode;
    spinlock_release(&xattr_lock);
    kfree(name_copy);
    return 0;
  }
  xattr_entry_t *entry = kmalloc(sizeof(xattr_entry_t));
  if (!entry) {
    spinlock_release(&xattr_lock);
    kfree(name_copy);
    if (value_copy)
      kfree(value_copy);
    return -XATTR_ENOMEM;
  }
  entry->name = name_copy;
  entry->value = value_copy;
  entry->size = size;
  entry->next = head;
  node->xattrs = entry;
  if (is_posix_acl)
    node->mask = (node->mask & 07000u) | acl_mode;
  spinlock_release(&xattr_lock);
  return 0;
}

int vfs_getxattr(vfs_node_t *node, const char *name, void *value,
                 uint32_t size) {
  node = vfs_backing_node(node);
  if (!node || !name)
    return -XATTR_EINVAL;
  if (!xattr_namespace_ok(name))
    return -XATTR_EOPNOTSUPP;
  if (strcmp(name, POSIX_ACL_XATTR_ACCESS) == 0) {
    struct thread *t = sched_get_current();
    if (t && t->fsuid != node->uid && !capability_has(t, CAP_FOWNER))
      return -1;
  }

  spinlock_acquire(&xattr_lock);
  xattr_entry_t *e =
      xattr_find_locked((xattr_entry_t *)node->xattrs, name);
  if (!e) {
    spinlock_release(&xattr_lock);
    return -XATTR_ENODATA;
  }
  uint32_t needed = e->size;
  if (!value || size == 0) {
    spinlock_release(&xattr_lock);
    return (int)needed;
  }
  if (size < needed) {
    spinlock_release(&xattr_lock);
    return -XATTR_ERANGE;
  }
  if (needed > 0)
    memcpy(value, e->value, needed);
  spinlock_release(&xattr_lock);
  return (int)needed;
}

int vfs_listxattr(vfs_node_t *node, char *list, uint32_t size) {
  node = vfs_backing_node(node);
  if (!node)
    return -XATTR_EINVAL;

  spinlock_acquire(&xattr_lock);
  uint32_t total = 0;
  for (xattr_entry_t *e = (xattr_entry_t *)node->xattrs; e; e = e->next)
    total += (uint32_t)strlen(e->name) + 1;
  if (!list || size == 0) {
    spinlock_release(&xattr_lock);
    return (int)total;
  }
  if (size < total) {
    spinlock_release(&xattr_lock);
    return -XATTR_ERANGE;
  }
  uint32_t pos = 0;
  for (xattr_entry_t *e = (xattr_entry_t *)node->xattrs; e; e = e->next) {
    uint32_t len = (uint32_t)strlen(e->name) + 1;
    memcpy(list + pos, e->name, len);
    pos += len;
  }
  spinlock_release(&xattr_lock);
  return (int)total;
}

int vfs_removexattr(vfs_node_t *node, const char *name) {
  if (vfs_mount_readonly(node)) return -30;
  node = vfs_backing_node(node);
  if (!node || !name)
    return -XATTR_EINVAL;
  if (!xattr_namespace_ok(name))
    return -XATTR_EOPNOTSUPP;
  if (strcmp(name, POSIX_ACL_XATTR_ACCESS) == 0) {
    struct thread *t = sched_get_current();
    if (t && t->fsuid != node->uid && !capability_has(t, CAP_FOWNER))
      return -1;
  }

  spinlock_acquire(&xattr_lock);
  xattr_entry_t **link = (xattr_entry_t **)&node->xattrs;
  while (*link && strcmp((*link)->name, name) != 0)
    link = &(*link)->next;
  if (!*link) {
    spinlock_release(&xattr_lock);
    return -XATTR_ENODATA;
  }
  xattr_entry_t *dead = *link;
  *link = dead->next;
  spinlock_release(&xattr_lock);

  kfree(dead->name);
  if (dead->value)
    kfree(dead->value);
  kfree(dead);
  return 0;
}

void vfs_xattr_clear(vfs_node_t *node) {
  if (!node)
    return;
  if (__atomic_load_n(&node->xattrs, __ATOMIC_ACQUIRE) == NULL)
    return;

  spinlock_acquire(&xattr_lock);
  xattr_entry_t *head = (xattr_entry_t *)node->xattrs;
  node->xattrs = NULL;
  spinlock_release(&xattr_lock);

  while (head) {
    xattr_entry_t *next = head->next;
    kfree(head->name);
    if (head->value)
      kfree(head->value);
    kfree(head);
    head = next;
  }
}

/* Returns 1 to grant, 0 to deny, or -1 if no valid access ACL is present. */
int vfs_posix_acl_check(vfs_node_t *node, uint32_t uid, uint32_t requested) {
  node = vfs_backing_node(node);
  if (!node || !__atomic_load_n(&node->xattrs, __ATOMIC_ACQUIRE))
    return -1;

  spinlock_acquire(&xattr_lock);
  xattr_entry_t *e =
      xattr_find_locked((xattr_entry_t *)node->xattrs, POSIX_ACL_XATTR_ACCESS);
  if (!e || !e->value || e->size < sizeof(struct posix_acl_xattr_header)) {
    spinlock_release(&xattr_lock);
    return -1;
  }

  uint32_t rem = e->size - (uint32_t)sizeof(struct posix_acl_xattr_header);
  if (rem % (uint32_t)sizeof(struct posix_acl_xattr_entry) != 0) {
    spinlock_release(&xattr_lock);
    return -1;
  }

  struct posix_acl_xattr_header hdr;
  memcpy(&hdr, e->value, sizeof(hdr));
  if (hdr.a_version != POSIX_ACL_XATTR_VERSION) {
    spinlock_release(&xattr_lock);
    return -1;
  }

  uint32_t count = rem / (uint32_t)sizeof(struct posix_acl_xattr_entry);
  const uint8_t *p = e->value + sizeof(hdr);

  bool has_user_obj = false, has_group_obj = false, has_other = false;
  uint16_t u_perm = 0, g_perm = 0, m_perm = 7, o_perm = 0;

  for (uint32_t i = 0; i < count; i++) {
    struct posix_acl_xattr_entry ent;
    memcpy(&ent, p + i * sizeof(ent), sizeof(ent));
    switch (ent.e_tag) {
    case ACL_USER_OBJ:
      has_user_obj = true;
      u_perm = ent.e_perm;
      break;
    case ACL_GROUP_OBJ:
      has_group_obj = true;
      g_perm = ent.e_perm;
      break;
    case ACL_MASK:
      m_perm = ent.e_perm;
      break;
    case ACL_OTHER:
      has_other = true;
      o_perm = ent.e_perm;
      break;
    default:
      break;
    }
  }

  if (!has_user_obj || !has_group_obj || !has_other) {
    spinlock_release(&xattr_lock);
    return -1;
  }

  int result = 0;
  if (uid == node->uid) {
    result = ((u_perm & requested) == requested) ? 1 : 0;
    spinlock_release(&xattr_lock);
    return result;
  }

  for (uint32_t i = 0; i < count; i++) {
    struct posix_acl_xattr_entry ent;
    memcpy(&ent, p + i * sizeof(ent), sizeof(ent));
    if (ent.e_tag == ACL_USER && ent.e_id == uid) {
      result = (((ent.e_perm & m_perm) & requested) == requested) ? 1 : 0;
      spinlock_release(&xattr_lock);
      return result;
    }
  }

  bool group_matched = false;
  if (vfs_in_group(node->gid)) {
    group_matched = true;
    if (((g_perm & m_perm) & requested) == requested) {
      spinlock_release(&xattr_lock);
      return 1;
    }
  }
  for (uint32_t i = 0; i < count; i++) {
    struct posix_acl_xattr_entry ent;
    memcpy(&ent, p + i * sizeof(ent), sizeof(ent));
    if (ent.e_tag == ACL_GROUP && vfs_in_group(ent.e_id)) {
      group_matched = true;
      if (((ent.e_perm & m_perm) & requested) == requested) {
        spinlock_release(&xattr_lock);
        return 1;
      }
    }
  }
  if (group_matched) {
    spinlock_release(&xattr_lock);
    return 0;
  }

  result = ((o_perm & requested) == requested) ? 1 : 0;
  spinlock_release(&xattr_lock);
  return result;
}

void vfs_posix_acl_chmod(vfs_node_t *node, uint16_t mode) {
  node = vfs_backing_node(node);
  if (!node || !__atomic_load_n(&node->xattrs, __ATOMIC_ACQUIRE))
    return;

  spinlock_acquire(&xattr_lock);
  xattr_entry_t *e =
      xattr_find_locked((xattr_entry_t *)node->xattrs, POSIX_ACL_XATTR_ACCESS);
  if (!e || !e->value || e->size < sizeof(struct posix_acl_xattr_header)) {
    spinlock_release(&xattr_lock);
    return;
  }

  uint32_t rem = e->size - (uint32_t)sizeof(struct posix_acl_xattr_header);
  if (rem % (uint32_t)sizeof(struct posix_acl_xattr_entry) != 0) {
    spinlock_release(&xattr_lock);
    return;
  }

  uint32_t count = rem / (uint32_t)sizeof(struct posix_acl_xattr_entry);
  uint8_t *p = e->value + sizeof(struct posix_acl_xattr_header);
  bool has_mask = false;

  for (uint32_t i = 0; i < count; i++) {
    struct posix_acl_xattr_entry ent;
    memcpy(&ent, p + i * sizeof(ent), sizeof(ent));
    if (ent.e_tag == ACL_MASK) {
      has_mask = true;
      break;
    }
  }

  for (uint32_t i = 0; i < count; i++) {
    struct posix_acl_xattr_entry ent;
    memcpy(&ent, p + i * sizeof(ent), sizeof(ent));
    if (ent.e_tag == ACL_USER_OBJ)
      ent.e_perm = (uint16_t)((mode >> 6) & 7u);
    else if (ent.e_tag == (has_mask ? ACL_MASK : ACL_GROUP_OBJ))
      ent.e_perm = (uint16_t)((mode >> 3) & 7u);
    else if (ent.e_tag == ACL_OTHER)
      ent.e_perm = (uint16_t)(mode & 7u);
    else
      continue;
    memcpy(p + i * sizeof(ent), &ent, sizeof(ent));
  }
  spinlock_release(&xattr_lock);
}
