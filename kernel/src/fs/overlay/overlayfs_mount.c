#include "overlayfs_internal.h"

#define OVL_EPERM 1
#define OVL_EXDEV 18
#define OVL_ENOTDIR 20
#define OVL_EISDIR 21
#define OVL_ENOTEMPTY 39

static bool ovl_same_node(vfs_node_t *a, vfs_node_t *b) {
  if (!a || !b)
    return false;
  a = vfs_backing_node(a);
  b = vfs_backing_node(b);
  return a == b || (a->inode == b->inode && a->inode != 0 &&
                    a->device == b->device &&
                    (a->mount_id == b->mount_id || !a->mount_id ||
                     !b->mount_id));
}

static int ovl_create_whiteout(vfs_node_t *upper_dir, const char *name) {
  if (strlen(name) > OVL_WH_MAX_NAME)
    return -OVL_ENAMETOOLONG;
  char wh[VFS_NAME_MAX + 1];
  snprintf(wh, sizeof(wh), "%s%s", OVL_WHITEOUT_PREFIX, name);
  vfs_node_t *existing = ovl_backend_finddir(upper_dir, wh);
  if (existing) {
    vfs_close(existing);
    return 0;
  }
  int rc = vfs_create(upper_dir, wh, 0);
  return rc == 0 ? 0 : (rc < -1 ? rc : -OVL_EIO);
}

int ovl_op_unlink(vfs_node_t *node, char *name) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return -OVL_EINVAL;
  if (ovl_is_reserved(name))
    return -OVL_ENOENT;
  ovl_lookup_t lk;
  if (!ovl_lookup_child(ino, name, &lk))
    return -OVL_ENOENT;
  vfs_node_t *eff = lk.upper;
  if (!eff) {
    for (int i = 0; i < ino->sb->n_lower; i++)
      if (lk.lowers[i]) {
        eff = lk.lowers[i];
        break;
      }
  }
  uint32_t type = ovl_type_of(eff);
  bool has_upper = lk.upper != NULL;
  bool has_lower = lk.has_lower;
  ovl_lookup_close(&lk, ino->sb->n_lower);
  if (type == FS_DIRECTORY)
    return -OVL_EISDIR;

  vfs_node_t *uparent = NULL;
  int rc = ovl_dir_upper(node, &uparent);
  if (rc)
    return rc;
  if (has_upper) {
    rc = vfs_unlink(uparent, name);
    if (rc) {
      vfs_close(uparent);
      return rc;
    }
  }
  if (has_lower)
    rc = ovl_create_whiteout(uparent, name);
  vfs_close(uparent);
  if (!rc)
    ovl_bump_gen(ino);
  return rc;
}

int ovl_op_rmdir(vfs_node_t *node, char *name) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return -OVL_EINVAL;
  if (ovl_is_reserved(name))
    return -OVL_ENOENT;
  vfs_node_t *child = ovl_op_finddir(node, name);
  if (!child)
    return -OVL_ENOENT;
  overlay_inode_t *cino = (overlay_inode_t *)child->device;
  uint32_t type = child->flags & FS_TYPE_MASK;
  bool has_upper = cino->upper != NULL;
  bool has_lower = ovl_top_lower(cino) != NULL;
  int rc = 0;
  if (type != FS_DIRECTORY) {
    rc = -OVL_ENOTDIR;
  } else {
    if (ovl_build_snapshot(cino) != 0)
      rc = -OVL_ENOMEM;
    else if (cino->snap_count != 0)
      rc = -OVL_ENOTEMPTY;
  }
  vfs_close(child);
  if (rc)
    return rc;

  vfs_node_t *uparent = NULL;
  rc = ovl_dir_upper(node, &uparent);
  if (rc)
    return rc;
  if (has_upper) {
    rc = vfs_rmdir(uparent, name);
    if (rc) {
      vfs_close(uparent);
      return rc;
    }
  }
  if (has_lower)
    rc = ovl_create_whiteout(uparent, name);
  vfs_close(uparent);
  if (!rc)
    ovl_bump_gen(ino);
  return rc;
}

int ovl_op_link(vfs_node_t *dir, char *name, vfs_node_t *target) {
  overlay_inode_t *ino = dir ? (overlay_inode_t *)dir->device : NULL;
  vfs_node_t *tback = target ? vfs_backing_node(target) : NULL;
  overlay_inode_t *tino =
      tback && tback->device ? (overlay_inode_t *)tback->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC || !tino ||
      tino->magic != OVL_MAGIC || tino->sb != ino->sb)
    return -OVL_EXDEV;
  if (ovl_is_reserved(name))
    return -OVL_EINVAL;
  uint32_t type = tback->flags & FS_TYPE_MASK;
  if (type == FS_DIRECTORY)
    return -OVL_EPERM;

  vfs_node_t *existing = ovl_op_finddir(dir, name);
  if (existing) {
    vfs_close(existing);
    return -OVL_EEXIST;
  }
  vfs_node_t *uparent = NULL;
  int rc = ovl_dir_upper(dir, &uparent);
  if (rc)
    return rc;
  ovl_remove_whiteout(uparent, name);

  if (tino->upper && VFS_OP(uparent, link)) {
    rc = uparent->ops->link(uparent, name, tino->upper);
    if (!rc) {
      vfs_close(uparent);
      ovl_bump_gen(ino);
      return 0;
    }
    if (rc == -OVL_EEXIST) {
      vfs_close(uparent);
      return rc;
    }
  }
  /* Fallback (and the lower-only case): materialise a copy in the upper
   * layer. Hard-link identity is not preserved for lower-only targets. */
  vfs_node_t *top = ovl_eff(tino);
  rc = top ? ovl_copy_leaf(top, uparent, name) : -OVL_ENOENT;
  vfs_close(uparent);
  if (!rc)
    ovl_bump_gen(ino);
  return rc;
}

/* ------------------------------------------------------------------ */
/* rename                                                              */
/* ------------------------------------------------------------------ */

static int ovl_rename_common(vfs_node_t *old_parent, const char *old_name,
                             vfs_node_t *new_parent, const char *new_name) {
  vfs_node_t *opar = vfs_backing_node(old_parent);
  vfs_node_t *npar = vfs_backing_node(new_parent);
  overlay_inode_t *oino = opar ? (overlay_inode_t *)opar->device : NULL;
  overlay_inode_t *nino = npar ? (overlay_inode_t *)npar->device : NULL;
  if (!oino || oino->magic != OVL_MAGIC || !nino || nino->magic != OVL_MAGIC)
    return -OVL_EXDEV;
  if (oino->sb != nino->sb)
    return -OVL_EXDEV;
  if (opar == npar && !strcmp(old_name, new_name))
    return 0;
  if (ovl_is_reserved(old_name) || ovl_is_reserved(new_name))
    return -OVL_EINVAL;

  vfs_node_t *src = ovl_op_finddir(opar, (char *)old_name);
  if (!src)
    return -OVL_ENOENT;
  overlay_inode_t *sino = (overlay_inode_t *)src->device;
  uint32_t src_type = src->flags & FS_TYPE_MASK;
  bool src_has_lower = ovl_top_lower(sino) != NULL;
  char *src_path = ovl_strdup(sino->path);

  vfs_node_t *dst = ovl_op_finddir(npar, (char *)new_name);
  uint32_t dst_type = 0;
  bool dst_has_upper = false;
  uint16_t dst_perm = 0755;
  if (dst) {
    overlay_inode_t *dino = (overlay_inode_t *)dst->device;
    dst_type = dst->flags & FS_TYPE_MASK;
    dst_has_upper = dino->upper != NULL;
    dst_perm = (uint16_t)(dst->mask & 07777);
  }

  int rc = 0;
  if (!src_path) {
    rc = -OVL_ENOMEM;
    goto out;
  }
  if (dst) {
    if (src_type == FS_DIRECTORY && dst_type != FS_DIRECTORY)
      rc = -OVL_ENOTDIR;
    else if (src_type != FS_DIRECTORY && dst_type == FS_DIRECTORY)
      rc = -OVL_EISDIR;
    else if (src_type == FS_DIRECTORY && dst_type == FS_DIRECTORY) {
      overlay_inode_t *dino = (overlay_inode_t *)dst->device;
      if (ovl_build_snapshot(dino) != 0)
        rc = -OVL_ENOMEM;
      else if (dino->snap_count != 0)
        rc = -OVL_ENOTEMPTY;
    }
  }
  if (!rc && src_type == FS_DIRECTORY) {
    char *dst_path = ovl_join_path(nino->path, new_name);
    if (!dst_path) {
      rc = -OVL_ENOMEM;
    } else {
      size_t slen = strlen(src_path);
      if (!strcmp(dst_path, src_path) ||
          (strncmp(dst_path, src_path, slen) == 0 && dst_path[slen] == '/'))
        rc = -OVL_EINVAL; /* into own subtree */
      kfree(dst_path);
    }
  }
  if (rc)
    goto out;

  /* Move only upper entries: copy the source up in full first. */
  rc = ovl_copy_up_tree(src);
  if (rc)
    goto out;

  vfs_node_t *old_uparent = NULL, *new_uparent = NULL;
  rc = ovl_dir_upper(opar, &old_uparent);
  if (!rc)
    rc = ovl_dir_upper(npar, &new_uparent);
  if (rc)
    goto out_uparents;

  if (dst && !dst_has_upper && dst_type == FS_DIRECTORY) {
    /* Give the backend rename an (empty, opaque) upper directory to
     * replace; it shadows the empty lower destination. */
    int mrc = vfs_mkdir(new_uparent, (char *)new_name, dst_perm);
    if (!mrc) {
      vfs_node_t *created = ovl_backend_finddir(new_uparent, new_name);
      if (created) {
        ovl_create_opaque_marker(created);
        vfs_close(created);
      }
    }
  }

  if (ovl_same_node(old_uparent, new_uparent))
    rc = vfs_rename(old_uparent, (char *)old_name, (char *)new_name);
  else
    rc = vfs_rename_cross(old_uparent, (char *)old_name, new_uparent,
                          (char *)new_name);
  if (rc == -OVL_EXDEV) {
    /* Fallback for backends without cross-directory rename: copy the
     * (already copied-up) source tree across, then delete the source. */
    vfs_node_t *src_upper = ovl_backend_finddir(old_uparent, old_name);
    if (!src_upper) {
      rc = -OVL_ENOENT;
    } else {
      rc = ovl_copy_tree(src_upper, new_uparent, new_name);
      vfs_close(src_upper);
      if (!rc)
        rc = ovl_delete_tree(old_uparent, old_name);
    }
  }
  if (!rc && src_has_lower)
    ovl_create_whiteout(old_uparent, old_name);

out_uparents:
  if (old_uparent)
    vfs_close(old_uparent);
  if (new_uparent)
    vfs_close(new_uparent);
out:
  if (dst)
    vfs_close(dst);
  vfs_close(src);
  kfree(src_path);
  if (!rc) {
    ovl_bump_gen(oino);
    ovl_bump_gen(nino);
  }
  return rc;
}

int ovl_op_rename(vfs_node_t *node, char *old_name, char *new_name) {
  return ovl_rename_common(node, old_name, node, new_name);
}

int overlay_rename_cross(vfs_node_t *old_parent, char *old_name,
                         vfs_node_t *new_parent, char *new_name) {
  return ovl_rename_common(old_parent, old_name, new_parent, new_name);
}

/* ------------------------------------------------------------------ */
/* identity predicates                                                 */
/* ------------------------------------------------------------------ */

bool overlay_is_inode(vfs_node_t *node) {
  vfs_node_t *b = node ? vfs_backing_node(node) : NULL;
  if (!b || b->finddir != ovl_op_finddir || !b->device)
    return false;
  overlay_inode_t *ino = (overlay_inode_t *)b->device;
  return ino->magic == OVL_MAGIC && ino->sb && ino->sb->magic == OVL_SB_MAGIC;
}

bool overlay_is_mount_root(vfs_node_t *node) {
  vfs_node_t *b = node ? vfs_backing_node(node) : NULL;
  if (!overlay_is_inode(b))
    return false;
  overlay_inode_t *ino = (overlay_inode_t *)b->device;
  return ino->path && ino->path[0] == '\0';
}

/* ------------------------------------------------------------------ */
/* mounting                                                            */
/* ------------------------------------------------------------------ */

/* Resolve an option path to a backing directory node (reference owned by
 * the caller). */
static vfs_node_t *ovl_resolve_dir(vfs_node_t *base, const char *path) {
  if (!path || !path[0])
    return NULL;
  vfs_node_t *resolved = vfs_resolve_path_at(base ? base : fs_root, path);
  if (!resolved)
    return NULL;
  vfs_node_t *backing = vfs_backing_node(resolved);
  if (backing != resolved) {
    vfs_open(backing);
    vfs_close(resolved);
    resolved = backing;
  }
  if ((resolved->flags & FS_TYPE_MASK) != FS_DIRECTORY) {
    vfs_close(resolved);
    return NULL;
  }
  return resolved;
}

static void ovl_close_many(vfs_node_t *upper, vfs_node_t **lowers, int n,
                           vfs_node_t *work) {
  if (upper)
    vfs_close(upper);
  for (int i = 0; i < n; i++)
    if (lowers[i])
      vfs_close(lowers[i]);
  if (work)
    vfs_close(work);
}

int overlay_mount_at(vfs_node_t *point, const char *target,
                     const char *source, const char *data, uint64_t flags,
                     vfs_node_t *base) {
  if (!point || (point->flags & FS_TYPE_MASK) != FS_DIRECTORY)
    return -OVL_ENOTDIR;
  if (!data || !data[0])
    return -OVL_EINVAL;

  char *opts = ovl_strdup(data);
  if (!opts)
    return -OVL_ENOMEM;

  char lower_paths[OVERLAY_MAX_LOWER][512] = {0};
  int n_lower_paths = 0;
  char upper_path[512] = "";
  char work_path[512] = "";
  bool have_upper = false, have_work = false;

  char *cursor = opts;
  while (cursor && *cursor) {
    char *comma = strchr(cursor, '=');
    char *token_end = strchr(cursor, ',');
    /* key runs to '=' (or ',' for value-less flags, which we ignore) */
    char *value = NULL;
    char *next = token_end ? token_end + 1 : NULL;
    if (comma && (!token_end || comma < token_end)) {
      value = comma + 1;
      *comma = '\0';
      if (token_end)
        *token_end = '\0';
    } else if (token_end) {
      *token_end = '\0';
    }
    const char *key = cursor;
    if (value) {
      if (strlen(value) >= 512) {
        kfree(opts);
        return -OVL_ENAMETOOLONG;
      }
      if (!strcmp(key, "lowerdir")) {
        char *layers = value;
        while (layers && *layers && n_lower_paths < OVERLAY_MAX_LOWER) {
          char *colon = strchr(layers, ':');
          if (colon)
            *colon = '\0';
          if (layers[0] && strlen(layers) < 512)
            strncpy(lower_paths[n_lower_paths++], layers, 511);
          layers = colon ? colon + 1 : NULL;
        }
      } else if (!strcmp(key, "upperdir")) {
        strncpy(upper_path, value, sizeof(upper_path) - 1);
        have_upper = true;
      } else if (!strcmp(key, "workdir")) {
        strncpy(work_path, value, sizeof(work_path) - 1);
        have_work = true;
      }
      /* index=, metacopy=, userxattr, ... and anything else: accepted
       * and ignored for now rather than failing the mount. */
    }
    cursor = next;
  }
  if (!have_upper || !have_work) {
    kfree(opts);
    return -OVL_EINVAL;
  }
  if (n_lower_paths == 0 && source && source[0] &&
      strcmp(source, "overlay") != 0 && strlen(source) < 512) {
    strncpy(lower_paths[0], source, 511);
    n_lower_paths = 1;
  }
  if (n_lower_paths == 0) {
    kfree(opts);
    return -OVL_EINVAL;
  }

  vfs_node_t *upper = ovl_resolve_dir(base, upper_path);
  vfs_node_t *work = ovl_resolve_dir(base, work_path);
  vfs_node_t *lowers[OVERLAY_MAX_LOWER] = {0};
  int rc = -OVL_ENOENT;
  if (!upper || !work)
    goto out;
  for (int i = 0; i < n_lower_paths; i++) {
    lowers[i] = ovl_resolve_dir(base, lower_paths[i]);
    if (!lowers[i])
      goto out;
  }

  /* The upper layer receives writes: it cannot be an overlay itself, nor
   * share a node with a lower layer or with the work directory. */
  if (overlay_is_inode(upper) || ovl_same_node(upper, work))
    goto out_einval;
  for (int i = 0; i < n_lower_paths; i++)
    if (ovl_same_node(upper, lowers[i]))
      goto out_einval;
  if (upper->mount_id && work->mount_id && upper->mount_id != work->mount_id)
    goto out_einval; /* workdir must share the upper layer's filesystem */

  {
    ovl_entry_list_t work_entries;
    int crc = ovl_collect_dir(work, &work_entries);
    uint32_t wcount = work_entries.count;
    kfree(work_entries.items);
    if (crc || wcount != 0)
      goto out_einval; /* workdir must exist and be empty */
  }

  overlay_sb_t *sb = kcalloc(1, sizeof(*sb));
  if (!sb) {
    rc = -OVL_ENOMEM;
    goto out;
  }
  sb->magic = OVL_SB_MAGIC;
  sb->refs = 1; /* released when the root inode dies */
  sb->upper_root = upper;
  upper = NULL; /* sb owns it now */
  sb->n_lower = n_lower_paths;
  for (int i = 0; i < n_lower_paths; i++) {
    sb->lowers[i] = lowers[i];
    lowers[i] = NULL;
  }
  sb->mount_flags = flags & 0xf;

  /* The root inode holds its own references on the layer roots. */
  vfs_node_t *root_lowers[OVERLAY_MAX_LOWER] = {0};
  vfs_open(sb->upper_root);
  for (int i = 0; i < sb->n_lower; i++) {
    root_lowers[i] = sb->lowers[i];
    vfs_open(root_lowers[i]);
  }
  const char *root_name = "overlay";
  char name_buf[VFS_NAME_MAX + 1];
  if (target && target[0]) {
    const char *slash = strrchr(target, '/');
    const char *base_name = slash ? slash + 1 : target;
    if (base_name[0]) {
      strncpy(name_buf, base_name, sizeof(name_buf) - 1);
      name_buf[sizeof(name_buf) - 1] = '\0';
      root_name = name_buf;
    }
  }
  vfs_node_t *root = ovl_make_node(sb, root_name, "", sb->upper_root,
                                   root_lowers, 0, true);
  if (!root) {
    rc = -OVL_ENOMEM;
    ovl_sb_put(sb);
    goto out;
  }
  rc = vfs_mount_ex(point, root, source && source[0] ? source : "overlay",
                    "overlay", target);
  if (rc) {
    /* Mount failed: our root reference is the only one left. */
    vfs_close(root);
    ovl_sb_put(sb);
    goto out;
  }
  /* vfs_mount_ex() consumed the root reference; drop the creator's
   * superblock reference too, leaving the root inode's own reference as
   * the one released when the mount root is finally destroyed. */
  ovl_sb_put(sb);
  kfree(opts);
  vfs_close(work);
  return 0;

out_einval:
  rc = -OVL_EINVAL;
out:
  ovl_close_many(upper, lowers, n_lower_paths, work);
  kfree(opts);
  return rc;
}
