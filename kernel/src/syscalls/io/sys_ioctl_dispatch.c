#include "sys_ioctl_internal.h"

#ifndef IOCTL_DEBUG_LOGGING
#define IOCTL_DEBUG_LOGGING 0
#endif

static uint64_t sys_ioctl(uint64_t fd, uint64_t request, uint64_t arg,
                          uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;

  struct thread *t = sched_get_current();
  vfs_node_t *ioctl_node = NULL;
  bool ioctl_handler_called = false;

#if IOCTL_DEBUG_LOGGING
  if (t) {
    kprintf("%s", ("[IOCTL] tid="));
    kprintf("%llu", (unsigned long long)(t->tid));
    kprintf("%s", (" fd="));
    kprintf("%llu", (unsigned long long)(fd));
    kprintf("%s", (" request="));
    kprintf("0x%08X", (unsigned)(request));
    kprintf("%s", (" arg=0x"));
    kprintf("%llu", (unsigned long long)(arg));
    kprintf("%s", ("\n"));
  }

  kprintf("%s", ("[SYSCALL] sys_ioctl ENTER fd="));
  kprintf("%llu", (unsigned long long)(fd));
  kprintf("%s", (" request="));
  kprintf("0x%08X", (unsigned)((uint32_t)request));
  kprintf("%s", (" arg="));
  kprintf("0x%016llX", (unsigned long long)(arg));
  kprintf("%s", ("\n"));
#endif

  if (arg > USER_ADDR_MAX)
    return (uint64_t)-14;

  uint32_t fd_flags = 0;
  vfs_node_t *node __attribute__((cleanup(fd_node_put))) =
      fd_node_get_with_flags(t, fd, &fd_flags);
  if (!node)
    return (uint64_t)-9;
  ioctl_node = node;
#if IOCTL_DEBUG_LOGGING
    kprintf("%s", ("[SYSCALL] ioctl: node name="));
    kprintf("%s", (node->name));
    kprintf("%s", (" has_ioctl="));
    kprintf("%llu", (unsigned long long)(node->ioctl ? 1 : 0));
    kprintf("%s", ("\n"));
#endif

    /* Linux TIOCGPTPEER opens the slave associated with a PTY master.
     * VTE uses this race-free interface and treats ENOTTY as PTY failure. */
    if ((uint32_t)request == 0x5441 && strcmp(node->name, "ptmx") == 0) {
      pty_pair_t *pty = (pty_pair_t *)node->device;
      if (!pty)
        return (uint64_t)-9;
      char peer_path[32] = "/dev/pts/";
      int index = pty->index;
      size_t pos = 9;
      if (index == 0) {
        peer_path[pos++] = '0';
      } else {
        char rev[16];
        int rlen = 0;
        int tmp = index;
        while (tmp > 0) {
          rev[rlen++] = (char)('0' + (tmp % 10));
          tmp /= 10;
        }
        while (rlen > 0) {
          peer_path[pos++] = rev[--rlen];
        }
      }
      peer_path[pos] = 0;
      return sys_open_path(-100, peer_path, arg, 0);
    }

    if (node->ioctl) {
      ioctl_handler_called = true;
      /* For handlers that wait, such as VIDIOC_DQBUF: O_NONBLOCK applies. */
      t->current_io_flags = fd_flags | IO_FLAGS_VALID;
      user_access_begin();
      uint64_t res = (uint64_t)node->ioctl(node, (uint32_t)request, arg);
      user_access_end();
      t->current_io_flags = 0;
      if (res != (uint64_t)-25)
        return res;
    }

  /* Only console devices may use the global termios fallback. PTYs handled
   * these requests above. Reporting success for pipes or ordinary files
   * makes isatty() lie; PAM's unix_chkpwd then rejects its password pipe and
   * sleeps ten seconds as protection against interactive misuse. */
  switch ((uint32_t)request) {
  case TCGETS:
  case TCGETS2:
  case TCSETS:
  case TCSETSW:
  case TCSETSF:
  case TCSETS2:
  case TCSETSW2:
  case TCSETSF2:
    if (!fb_is_console_node(node))
      return (uint64_t)-25; // ENOTTY
    break;
  }

  uint64_t ret = 0;
  switch ((uint32_t)request) {
  case 0x82307201: // VFAT_IOCTL_READDIR_BOTH
  case 0x82307202: { // VFAT_IOCTL_READDIR_SHORT
    struct fat_ioctl_dirent entries[2];
    if (fd_offset_get(t, fd) > UINT32_MAX)
      return (uint64_t)-22;
    int result = fat_read_aliases(node, (uint32_t)fd_offset_get(t, fd),
                                    (uint32_t)request == 0x82307202, entries);
    if (result < 0)
      return (uint64_t)result;
    if (!arg || copy_to_user((void *)arg, entries, sizeof(entries)))
      return (uint64_t)-14;
    if (result > 0)
      fd_offset_set(t, fd, fd_offset_get(t, fd) + 1);
    return (uint64_t)result;
  }
  case TIOCGWINSZ: {
    if (!arg || !is_user_range((const void *)arg, sizeof(struct winsize))) {
      ret = (uint64_t)-14;
      break;
    }
    struct winsize ws;
    ws.ws_row = (unsigned short)(fb_get_height() / FONT_HEIGHT);
    ws.ws_col = (unsigned short)(fb_get_width() / FONT_WIDTH);
    ws.ws_xpixel = (unsigned short)fb_get_width();
    ws.ws_ypixel = (unsigned short)fb_get_height();
    ret = copy_to_user((void *)arg, &ws, sizeof(ws)) ? (uint64_t)-14 : 0;
    break;
  }
  case TIOCSWINSZ: {
    if (!arg || !is_user_range((const void *)arg, sizeof(struct winsize))) {
      ret = (uint64_t)-14;
      break;
    }
    struct winsize ws;
    ret = copy_from_user(&ws, (const void *)arg, sizeof(ws)) ? (uint64_t)-14 : 0;
    break;
  }
  case TCGETS: {
    if (!arg || !is_user_range((const void *)arg, sizeof(struct kernel_termios))) {
      ret = (uint64_t)-14;
      break;
    }
    struct kernel_termios kt;
    kt.c_iflag = console_termios.c_iflag;
    kt.c_oflag = console_termios.c_oflag;
    kt.c_cflag = console_termios.c_cflag;
    kt.c_lflag = console_termios.c_lflag;
    kt.c_line = console_termios.c_line;
    memcpy(kt.c_cc, console_termios.c_cc, KERNEL_NCCS);
    ret = copy_to_user((void *)arg, &kt, sizeof(kt)) ? (uint64_t)-14 : 0;
    break;
  }
  case TCGETS2: {
    if (!arg || !is_user_range((const void *)arg, sizeof(struct termios2))) {
      ret = (uint64_t)-14;
      break;
    }
    struct termios2 t2;
    t2.c_iflag = console_termios.c_iflag;
    t2.c_oflag = console_termios.c_oflag;
    t2.c_cflag = console_termios.c_cflag;
    t2.c_lflag = console_termios.c_lflag;
    t2.c_line = console_termios.c_line;
    memcpy(t2.c_cc, console_termios.c_cc, KERNEL_NCCS);
    t2.c_ispeed = 38400;
    t2.c_ospeed = 38400;
    ret = copy_to_user((void *)arg, &t2, sizeof(t2)) ? (uint64_t)-14 : 0;
    break;
  }
  case TCSETS:
  case TCSETSW:
  case TCSETSF: {
    if (!arg || !is_user_range((const void *)arg, sizeof(struct kernel_termios))) {
      ret = (uint64_t)-14;
      break;
    }
    struct kernel_termios kt;
    if (copy_from_user(&kt, (const void *)arg, sizeof(kt)) != 0) {
      ret = (uint64_t)-14;
      break;
    }
    console_termios.c_iflag = kt.c_iflag;
    console_termios.c_oflag = kt.c_oflag;
    console_termios.c_cflag = kt.c_cflag;
    console_termios.c_lflag = kt.c_lflag;
    console_termios.c_line = kt.c_line;
    memcpy(console_termios.c_cc, kt.c_cc, KERNEL_NCCS);
    ret = 0;
    break;
  }
  case TCSETS2:
  case TCSETSW2:
  case TCSETSF2: {
    if (!arg || !is_user_range((const void *)arg, sizeof(struct termios2))) {
      ret = (uint64_t)-14;
      break;
    }
    struct termios2 t2;
    if (copy_from_user(&t2, (const void *)arg, sizeof(t2)) != 0) {
      ret = (uint64_t)-14;
      break;
    }
    console_termios.c_iflag = t2.c_iflag;
    console_termios.c_oflag = t2.c_oflag;
    console_termios.c_cflag = t2.c_cflag;
    console_termios.c_lflag = t2.c_lflag;
    console_termios.c_line = t2.c_line;
    memcpy(console_termios.c_cc, t2.c_cc, KERNEL_NCCS);
    ret = 0;
    break;
  }
  case TIOCGPGRP: {
    if (!arg || !is_user_range((const void *)arg, sizeof(int))) {
      ret = (uint64_t)-14;
      break;
    }
    struct thread *curr = sched_get_current();
    uint32_t fg = __atomic_load_n(&console_foreground_pgid, __ATOMIC_ACQUIRE);
    if (!fg)
      fg = curr ? curr->pgid : 1;
    int pgrp = (int)pid_namespace_visible(curr, fg);
    ret = copy_to_user((void *)arg, &pgrp, sizeof(pgrp)) ? (uint64_t)-14 : 0;
    break;
  }
  case TIOCSPGRP: {
    int group;
    if (copy_from_user(&group, (const void *)arg, sizeof(group)) != 0) {
      ret = (uint64_t)-14;
      break;
    }
    uint32_t pgid;
    int valid = jobctl_tty_validate_pgrp(group, &pgid);
    if (!valid)
      __atomic_store_n(&console_foreground_pgid, pgid, __ATOMIC_RELEASE);
    ret = (uint64_t)(int64_t)valid;
    break;
  }
  case 0x5470: { // KBDSCANMODE_GET
    if (!arg || !is_user_range((const void *)arg, sizeof(int))) {
      ret = (uint64_t)-14;
      break;
    }
    extern bool keyboard_is_scancode_mode(void);
    int mode = keyboard_is_scancode_mode() ? 1 : 0;
    ret = copy_to_user((void *)arg, &mode, sizeof(mode)) ? (uint64_t)-14 : 0;
    break;
  }
  case 0x5471: { // KBDSCANMODE_SET
    int mode = (int)arg;
    extern void keyboard_set_scancode_mode(bool enabled);
    keyboard_set_scancode_mode(mode != 0);
    ret = 0;
    break;
  }
  case 0x5472: { // KBDSCANCODE_READ
    unsigned char *event = (unsigned char *)arg;
    if (!event) {
      ret = (uint64_t)-14;
      break;
    }
    extern bool keyboard_has_scancode(void);
    extern bool keyboard_get_scancode(void *event_ptr);
    if (keyboard_has_scancode()) {
      if (keyboard_get_scancode((void *)event)) {
        ret = 1;
        break;
      }
    }
    ret = 0;
    break;
  }
  case VT_OPENQRY: {
    int vt = 1;
    ret = (!arg || copy_to_user((void *)arg, &vt, sizeof(vt)))
              ? (uint64_t)-14 : 0;
    break;
  }
  case VT_GETMODE: {
    struct vt_mode vtm = {0};
    ret = (!arg || copy_to_user((void *)arg, &vtm, sizeof(vtm)))
              ? (uint64_t)-14 : 0;
    break;
  }
  case VT_SETMODE:
    ret = 0;
    break;
  case VT_GETSTATE: {
    struct vt_stat vts = {.v_active = 1, .v_state = 0x02};
    ret = (!arg || copy_to_user((void *)arg, &vts, sizeof(vts)))
              ? (uint64_t)-14 : 0;
    break;
  }
  case VT_RELDISP:
  case VT_ACTIVATE:
  case VT_WAITACTIVE:
  case VT_DISALLOCATE:
    ret = 0;
    break;
  case KDSETMODE:
  case KDSKBMODE:
    ret = 0;
    break;
  case KDGETMODE: {
    int mode = KD_TEXT;
    if (!arg || !is_user_range((const void *)arg, sizeof(mode)) ||
        copy_to_user((void *)arg, &mode, sizeof(mode)) != 0) {
      ret = (uint64_t)-14;
      break;
    }
    ret = 0;
    break;
  }
  case KDGKBMODE: {
    int mode = (fb_get_kd_mode() == KD_TEXT) ? 3 /* K_UNICODE */ : 0 /* K_RAW */;
    if (!arg || !is_user_range((const void *)arg, sizeof(mode)) ||
        copy_to_user((void *)arg, &mode, sizeof(mode)) != 0) {
      ret = (uint64_t)-14;
      break;
    }
    ret = 0;
    break;
  }
  case 0x4B33: { // KDGKBTYPE — report standard 101-key PC keyboard (KB_101)
    if (!fb_is_console_node(node)) {
      ret = (uint64_t)-25;
      break;
    }
    unsigned char kbtype = 0x02;
    if (!arg || !is_user_range((const void *)arg, sizeof(kbtype)) ||
        copy_to_user((void *)arg, &kbtype, sizeof(kbtype)) != 0) {
      ret = (uint64_t)-14;
      break;
    }
    ret = 0;
    break;
  }
  case 0x4B47: // KDSKBENT — set keymap entry (accept on console)
  case 0x4B49: // KDSKBSENT — set function key string
  case 0x4B4B: // KDSKBDIACR — set diacritic table
  case 0x4BFB: // KDSKBDIACRUC — set unicode diacritic table
    ret = fb_is_console_node(node) ? 0 : (uint64_t)-25;
    break;
  case 0x4B64: { // KDGKBLED — report current keyboard LED flags
    if (!fb_is_console_node(node)) {
      ret = (uint64_t)-25;
      break;
    }
    unsigned char leds = 0;
    if (!arg || !is_user_range((const void *)arg, sizeof(leds)) ||
        copy_to_user((void *)arg, &leds, sizeof(leds)) != 0) {
      ret = (uint64_t)-14;
      break;
    }
    ret = 0;
    break;
  }
  case 0x5429: { // TIOCGSID — return controlling session ID
    struct thread *cur = sched_get_current();
    int sid = cur ? (int)(cur->sid ? cur->sid : cur->tgid) : 0;
    if (!arg || !is_user_range((const void *)arg, sizeof(sid)) ||
        copy_to_user((void *)arg, &sid, sizeof(sid)) != 0) {
      ret = (uint64_t)-14;
      break;
    }
    ret = 0;
    break;
  }
  case 0x5451:
    ret = 0;
    break; // FIOCLEX
  case 0x4B4E: // KDSIGACCEPT: systemd asks for SIGWINCH on Alt+ArrowUp
    ret = fb_is_console_node(node) ? 0 : (uint64_t)-25;
    break;
  case 0x541D:
    ret = 0;
    break; // TIOCCONS
  case 0x5422: { // TIOCNOTTY — detach controlling terminal
    struct thread *cur = sched_get_current();
    if (cur)
      cur->ctty = NULL;
    ret = 0;
    break;
  }
  case 0x5456: // TIOCGLCKTRMIOS
  case 0x5457: // TIOCSLCKTRMIOS
  case 0x4B70: // GIO_CMAP
  case 0x4B71: // PIO_CMAP
    ret = 0;
    break;
  case TIOCGETD: {
    if (!arg || !is_user_range((const void *)arg, sizeof(int))) {
      ret = (uint64_t)-14;
      break;
    }
    int ldisc = 0;
    ret = copy_to_user((void *)arg, &ldisc, sizeof(ldisc)) ? (uint64_t)-14 : 0;
    break;
  }
  case 0x541B: { // FIONREAD / TIOCINQ
    if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(int))) {
      ret = (uint64_t)-14;
      break;
    }
    int unread = 0;
    if (ioctl_node && (ioctl_node->flags & FS_TYPE_MASK) == FS_FILE) {
      uint64_t off = FD_IN_RANGE(t, fd) ? fd_offset_get(t, fd) : 0;
      uint64_t len = ioctl_node->length;
      if (len > off) {
        unread = (int)(len - off);
      } else {
        unread = 0;
      }
      if (copy_to_user((void *)arg, &unread, sizeof(int)) != 0) {
        ret = (uint64_t)-14;
        break;
      }
      ret = 0;
      break;
    } else if (ioctl_node && ((ioctl_node->flags & FS_TYPE_MASK) == FS_PIPE ||
                              (ioctl_node->flags & FS_TYPE_MASK) == FS_SOCKET)) {
      if (ioctl_node->ioctl) {
        user_access_begin();
        ret = (uint64_t)ioctl_node->ioctl(ioctl_node, 0x541B, arg);
        user_access_end();
        break;
      }
    }
    ret = (uint64_t)-25; // ENOTTY
    break;
  }
  case 0x5421: { // FIONBIO
    int nonblocking = 0;
    if (!arg || !is_user_range((const void *)arg, sizeof(int)) ||
        copy_from_user(&nonblocking, (const void *)arg, sizeof(int)) != 0) {
      ret = (uint64_t)-14;
      break;
    }
    if (nonblocking)
      t->files->fd_flags[fd] |= O_NONBLOCK;
    else
      t->files->fd_flags[fd] &= ~O_NONBLOCK;
    /* Drivers test FS_NONBLOCK on the node, as fcntl(F_SETFL) sets it. */
    if (t->files->fds[fd] && (t->files->fds[fd]->flags & FS_TYPE_MASK) != FS_SOCKET)
      vfs_node_set_nonblock(t->files->fds[fd], nonblocking != 0);
    ret = 0;
    break;
  }
  case 0x40049409: { // FICLONE / BTRFS_IOC_CLONE
    int src_fd = (int)arg;
    if (!FD_IN_RANGE(t, src_fd) || !t->files->fds[src_fd]) {
      ret = (uint64_t)-9; // EBADF
      break;
    }
    if (src_fd == (int)fd) {
      ret = (uint64_t)-22; // EINVAL
      break;
    }
    vfs_node_t *dst_node = ioctl_node;
    vfs_node_t *src_node = t->files->fds[src_fd];
    if (!dst_node || !src_node) {
      ret = (uint64_t)-9; // EBADF
      break;
    }
    if ((dst_node->flags & FS_TYPE_MASK) != FS_FILE ||
        (src_node->flags & FS_TYPE_MASK) != FS_FILE) {
      ret = (uint64_t)-22; // EINVAL: FICLONE requires regular files
      break;
    }
    uint64_t dst_acc = t->files->fd_flags[fd] & O_ACCMODE;
    if (dst_acc != O_WRONLY && dst_acc != O_RDWR) {
      ret = (uint64_t)-9; // EBADF: destination not open for write
      break;
    }
    vfs_truncate(dst_node, 0);
    uint32_t total = src_node->length;
    if (total == 0) {
      ret = 0;
      break;
    }
    uint8_t *buf = kmalloc(65536);
    if (!buf) {
      ret = (uint64_t)-12; // ENOMEM
      break;
    }
    uint32_t offset = 0;
    bool err = false;
    while (offset < total) {
      uint32_t chunk = (total - offset > 65536) ? 65536 : (total - offset);
      int32_t r = (int32_t)vfs_read(src_node, offset, chunk, buf);
      if (r <= 0) {
        err = true;
        break;
      }
      int32_t w = (int32_t)vfs_write(dst_node, offset, (uint32_t)r, buf);
      if (w != r) {
        err = true;
        break;
      }
      offset += (uint32_t)r;
    }
    kfree(buf);
    if (err) {
      ret = (uint64_t)-5; // EIO
      break;
    }
    vfs_truncate(dst_node, total);
    ret = 0;
    break;
  }
  case 0x4020940D: { // FICLONERANGE
    struct {
      int64_t src_fd;
      uint64_t src_offset;
      uint64_t src_length;
      uint64_t dest_offset;
    } cr;
    if (!arg || !is_user_range((const void *)arg, sizeof(cr)) ||
        copy_from_user(&cr, (const void *)arg, sizeof(cr)) != 0) {
      ret = (uint64_t)-14; // EFAULT
      break;
    }
    if (!FD_IN_RANGE(t, cr.src_fd) || !t->files->fds[cr.src_fd]) {
      ret = (uint64_t)-9; // EBADF
      break;
    }
    if (cr.src_fd == (int64_t)fd) {
      ret = (uint64_t)-22; // EINVAL
      break;
    }
    vfs_node_t *dst_node = ioctl_node;
    vfs_node_t *src_node = t->files->fds[cr.src_fd];
    if (!dst_node || !src_node) {
      ret = (uint64_t)-9;
      break;
    }
    if ((dst_node->flags & FS_TYPE_MASK) != FS_FILE ||
        (src_node->flags & FS_TYPE_MASK) != FS_FILE) {
      ret = (uint64_t)-22;
      break;
    }
    uint64_t dst_acc = t->files->fd_flags[fd] & O_ACCMODE;
    if (dst_acc != O_WRONLY && dst_acc != O_RDWR) {
      ret = (uint64_t)-9;
      break;
    }
    uint64_t total = cr.src_length;
    if (total == 0) {
      if (cr.src_offset <= src_node->length)
        total = src_node->length - cr.src_offset;
      else
        total = 0;
    }
    if (total == 0) {
      ret = 0;
      break;
    }
    uint8_t *buf = kmalloc(65536);
    if (!buf) {
      ret = (uint64_t)-12;
      break;
    }
    uint64_t copied = 0;
    bool err = false;
    while (copied < total) {
      uint32_t chunk = (total - copied > 65536) ? 65536 : (uint32_t)(total - copied);
      int32_t r = (int32_t)vfs_read(src_node, cr.src_offset + copied, chunk, buf);
      if (r <= 0) {
        err = true;
        break;
      }
      int32_t w = (int32_t)vfs_write(dst_node, cr.dest_offset + copied, (uint32_t)r, buf);
      if (w != r) {
        err = true;
        break;
      }
      copied += (uint64_t)r;
    }
    kfree(buf);
    if (err) {
      ret = (uint64_t)-5;
      break;
    }
    ret = 0;
    break;
  }
  case 0x80086601: { // FS_IOC_GETFLAGS: _IOR('f', 1, long)
    // Baloo's database layer asks for extent flags on its index file/dir.
    // This VFS tracks no per-file flags, so report none.
    // Despite the `long` in the ioctl number, Linux reads and writes an int
    // here and userspace (systemd chattr_fd, e2fsprogs) passes an int: an
    // 8-byte store smashes the caller's stack (systemd PID 1 aborted).
    if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(int))) {
      ret = (uint64_t)-14; // EFAULT
      break;
    }
    if (ioctl_node) {
      uint32_t type = ioctl_node->flags & FS_TYPE_MASK;
      if (type != FS_FILE && type != FS_DIRECTORY) {
        ret = (uint64_t)-25; // ENOTTY
        break;
      }
    }
    int no_flags = 0;
    ret = copy_to_user((void *)arg, &no_flags, sizeof(no_flags)) ? (uint64_t)-14 : 0;
    break;
  }
  case 0x40086602: { // FS_IOC_SETFLAGS: _IOW('f', 2, long)
    // Paired with GETFLAGS above: no per-file flags are stored, so only
    // "no flags" can be honoured. Reject anything else with EOPNOTSUPP like
    // ext4 does for unsupported bits; silently accepting made systemd-tmpfiles
    // read back 0 and warn about NOCOW on /var/log/journal. Int-sized, as
    // with GETFLAGS.
    if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(int))) {
      ret = (uint64_t)-14; // EFAULT
      break;
    }
    if (ioctl_node) {
      uint32_t type = ioctl_node->flags & FS_TYPE_MASK;
      if (type != FS_FILE && type != FS_DIRECTORY) {
        ret = (uint64_t)-25; // ENOTTY
        break;
      }
    }
    int req_flags = 0;
    if (copy_from_user(&req_flags, (const void *)arg, sizeof(req_flags)) != 0) {
      ret = (uint64_t)-14; // EFAULT
      break;
    }
    ret = req_flags ? (uint64_t)-95 /* EOPNOTSUPP */ : 0;
    break;
  }
  case 0x81009431: { // BTRFS_IOC_GET_FSLABEL: _IOR(0x94, 49, char[256])
    // kded6 and other desktop tools probe the label of "/" on startup.
    // AvoryOS root is not btrfs, so report an empty (unlabeled) label.
    if (!arg || !is_user_range((const void *)arg, 256) ||
        clear_user((void *)arg, 256) != 0) {
      ret = (uint64_t)-14; // EFAULT
      break;
    }
    ret = 0;
    break;
  }
  case 0x41009432: { // BTRFS_IOC_SET_FSLABEL: _IOW(0x94, 50, char[256])
    // No btrfs label store; accept-and-ignore so formatting tools succeed.
    if (!arg || !vmm_is_user_addr_range_valid(arg, 256)) {
      ret = (uint64_t)-14; // EFAULT
      break;
    }
    ret = 0;
    break;
  }
  default:
    ret = (uint64_t)-25; // ENOTTY
    break;
  }

  if (ret == (uint64_t)-25 && (uint32_t)request != 0)
    ioctl_log_unhandled(t, fd, (uint32_t)request, arg, ioctl_node,
                        ioctl_handler_called);

#if IOCTL_DEBUG_LOGGING
  kprintf("%s", ("[SYSCALL] sys_ioctl RETURN "));
  kprintf("0x%016llX", (unsigned long long)(ret));
  kprintf("%s", ("\n"));
#endif
  return ret;
}

void syscall_register_ioctl(void) { syscall_register(SYS_IOCTL, sys_ioctl); }
