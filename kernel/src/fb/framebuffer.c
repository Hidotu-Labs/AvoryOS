#include "framebuffer_internal.h"

struct fb_info fb_global;
vfs_node_t tty_vt_nodes[VT_COUNT];
static volatile int active_vt = 1;
static struct termios vt_termios_extra[VT_COUNT - 1]; /* tty2..tty12 */
static bool vt_termios_inited = false;

static int vt_for_node(const struct vfs_node *node) {
    if (!node)
        return 0;
    for (int i = 0; i < VT_COUNT; i++) {
        if (node == &tty_vt_nodes[i])
            return i + 1;
    }
    return 0;
}

static bool vt_is_active(const struct vfs_node *node) {
    int vt = vt_for_node(node);
    return vt == 0 || vt == __atomic_load_n(&active_vt, __ATOMIC_ACQUIRE);
}

static void vt_wait_active_step(const struct vfs_node *node) {
    struct thread *thread = sched_get_current();
    if (!thread) {
        sched_yield();
        return;
    }
    wait_queue_entry_t entry = {.thread = thread};
    hal_irq_state_t flags = hal_irq_save();
    thread->state = THREAD_BLOCKED;
    wait_queue_add(&keyboard_wait_queue, &entry);
    if (vt_is_active(node)) {
        thread->state = THREAD_RUNNING;
        wait_queue_remove(&keyboard_wait_queue, &entry);
        hal_irq_restore(flags);
        return;
    }
    hal_irq_restore(flags);
    sched_yield();
    flags = hal_irq_save();
    wait_queue_remove(&keyboard_wait_queue, &entry);
    hal_irq_restore(flags);
}

static struct termios *vt_termios_for_node(const struct vfs_node *node) {
    if (!vt_termios_inited) {
        for (int i = 0; i < VT_COUNT - 1; i++)
            vt_termios_extra[i] = console_termios;
        vt_termios_inited = true;
    }
    int vt = vt_for_node(node);
    if (vt >= 2 && vt <= VT_COUNT)
        return &vt_termios_extra[vt - 2];
    return &console_termios;
}

static bool console_signal_char(char c, bool echo) {
    extern void signal_send_pgid(uint32_t pgid, int sig);
    if (!c || !(console_termios.c_lflag & 1))
        return false;
    int signal = c == console_termios.c_cc[0] ? SIGINT :
                 c == console_termios.c_cc[1] ? SIGQUIT :
                 c == console_termios.c_cc[10] ? SIGTSTP : 0;
    if (!signal)
        return false;
    struct thread *current = sched_get_current();
    uint32_t group = __atomic_load_n(&console_foreground_pgid, __ATOMIC_ACQUIRE);
    if (!group && current)
        group = current->pgid;
    if (echo) {
        char message[] = {'^', c + '@', '\r', '\n'};
        console_write_batch(message, sizeof(message));
    }
    if (group)
        signal_send_pgid(group, signal);
    return true;
}

uint32_t console_dev_read(struct vfs_node *node, uint32_t offset, uint32_t size, uint8_t *buffer) {
    (void)offset;
    if (!buffer || !size)
        return 0;

    /* A background job reading its controlling console is stopped. */
    int job_access = jobctl_tty_check(
        node, __atomic_load_n(&console_foreground_pgid, __ATOMIC_ACQUIRE), SIGTTIN);
    if (job_access)
        return (uint32_t)job_access;

    /* Prompts and the last newline may still be in the deferred backbuffer.
     * Present them before waiting for input, without depending on a later
     * key/mouse event to trigger another console write. */
    if (fb_get_kd_mode() == KD_TEXT)
        console_tick(); /* in bands: writers must not wait for the frame */

    while (!vt_is_active(node)) {
        if (thread_has_pending_signal(sched_get_current()))
            return (uint32_t)-512; /* ERESTARTSYS */
        vt_wait_active_step(node);
    }

    struct termios *tio = vt_termios_for_node(node);
    bool canonical = (tio->c_lflag & 0x00000002) != 0; // ICANON
    bool echo = (tio->c_lflag & 0x00000008) != 0;      // ECHO
    bool icrnl = (tio->c_iflag & 0x00000100) != 0;    // ICRNL

    if (!canonical) {
        /* Non-canonical (raw) mode. With VMIN=0 a read that sees no input
         * within VTIME returns 0 instead of blocking. */
        if (tio->c_cc[VMIN] == 0 &&
            !keyboard_wait_char((uint64_t)tio->c_cc[VTIME] * VTIME_UNIT_MS))
            return 0;
        char c = keyboard_get_char();
        if (console_signal_char(c, echo))
            return (uint32_t)-512; // ERESTARTSYS: restarted unless a handler says otherwise
        if (c == '\r' && icrnl)
            c = '\n';

        buffer[0] = (uint8_t)c;
        if (echo) {
            char ech[1] = {c};
            console_write_batch(ech, 1);
        }
        return 1;
    }

    /* Canonical (line-buffered) mode */
    uint32_t count = 0;
    while (count < size) {
        while (!vt_is_active(node)) {
            if (thread_has_pending_signal(sched_get_current()))
                return count ? count : (uint32_t)-512;
            vt_wait_active_step(node);
        }
        char c = keyboard_get_char();
        if (console_signal_char(c, echo))
            return (uint32_t)-512; // ERESTARTSYS: restarted unless a handler says otherwise

        if (c == '\r' && icrnl)
            c = '\n';

        if (c == '\b' || c == 0x7F) {
            if (count > 0) {
                count--;
                if (echo) {
                    console_write_batch("\b \b", 3);
                }
            }
            continue;
        }

        if (c && c == tio->c_cc[4]) { // VEOF
            if (count == 0)
                return 0; // EOF
            break;
        }

        buffer[count++] = (uint8_t)c;

        if (echo) {
            if (c == '\n') {
                console_write_batch("\r\n", 2);
            } else {
                char ech[1] = {c};
                console_write_batch(ech, 1);
            }
        }

        if (c == '\n')
            break;
    }

    return count;
}

uint32_t console_dev_write(struct vfs_node *node, uint32_t offset, uint32_t size, uint8_t *buffer) {
    (void)offset;
    if (!buffer || !size)
        return 0;

    if (console_termios.c_lflag & TOSTOP) {
        int job_access = jobctl_tty_check(
            node, __atomic_load_n(&console_foreground_pgid, __ATOMIC_ACQUIRE), SIGTTOU);
        if (job_access)
            return (uint32_t)job_access;
    }

    console_write_batch((const char *)buffer, size);
    return size;
}

int console_dev_poll(struct vfs_node *node, int events) {
    int revents = 0x0004 | 0x0100; // POLLOUT | POLLWRNORM
    if (vt_is_active(node) && keyboard_has_char())
        revents |= 0x0001 | 0x0040; // POLLIN | POLLRDNORM
    return (events & revents);
}

int console_dev_ioctl(struct vfs_node *node, uint32_t cmd, uint64_t arg) {
    /* Terminal-changing requests from a background job raise SIGTTOU. */
    switch (cmd) {
    case TCSETS: case TCSETSW: case TCSETSF:
    case TCSETS2: case TCSETSW2: case TCSETSF2:
    case TIOCSPGRP: case TCFLSH: {
        int job_access = jobctl_tty_check(
            node, __atomic_load_n(&console_foreground_pgid, __ATOMIC_ACQUIRE), SIGTTOU);
        if (job_access)
            return job_access;
        break;
    }
    default:
        break;
    }

    switch (cmd) {
    case 0x540C: // TIOCEXCL
    case 0x540D: // TIOCNXCL — exclusive mode is advisory; systemd clears it
        return 0;
    case 0x540E: { // TIOCSCTTY — attach the session's virtual console
        struct thread *t = sched_get_current();
        if (!t)
            return -3; // ESRCH
        if (t->sid != t->tgid || (t->ctty && t->ctty != node))
            return -1; // EPERM: requires a session leader without another ctty
        t->ctty = node;
        /* As on Linux, acquiring the terminal makes the caller's process
         * group its foreground group. */
        __atomic_store_n(&console_foreground_pgid, t->pgid, __ATOMIC_RELEASE);
        return 0;
    }
    case 0x5422: { // TIOCNOTTY — detach this controlling console
        struct thread *t = sched_get_current();
        if (t && t->ctty == node)
            t->ctty = NULL;
        return 0;
    }
    case 0x5413: { // TIOCGWINSZ
        if (!arg || !is_user_range((const void *)arg, sizeof(struct winsize)))
            return -14; // -EFAULT
        uint32_t w = fb_get_width();
        uint32_t h = fb_get_height();
        struct winsize ws = {0};
        ws.ws_col = (unsigned short)(w ? w / 8 : 80);
        ws.ws_row = (unsigned short)(h ? h / 16 : 25);
        ws.ws_xpixel = (unsigned short)w;
        ws.ws_ypixel = (unsigned short)h;
        return copy_to_user((void *)arg, &ws, sizeof(ws)) ? -14 : 0;
    }
    case 0x5414: { // TIOCSWINSZ
        if (!arg || !is_user_range((const void *)arg, sizeof(struct winsize)))
            return -14; // -EFAULT
        return 0;
    }
    case TCGETS: {
        if (!arg || !is_user_range((const void *)arg, sizeof(struct kernel_termios)))
            return -14;
        struct termios *tio = vt_termios_for_node(node);
        struct kernel_termios kt = {0};
        kt.c_iflag = tio->c_iflag;
        kt.c_oflag = tio->c_oflag;
        kt.c_cflag = tio->c_cflag;
        kt.c_lflag = tio->c_lflag;
        kt.c_line = tio->c_line;
        memcpy(kt.c_cc, tio->c_cc, KERNEL_NCCS);
        return copy_to_user((void *)arg, &kt, sizeof(kt)) ? -14 : 0;
    }
    case TCGETS2: {
        if (!arg || !is_user_range((const void *)arg, sizeof(struct termios2)))
            return -14;
        struct termios *tio = vt_termios_for_node(node);
        struct termios2 t2 = {0};
        t2.c_iflag = tio->c_iflag;
        t2.c_oflag = tio->c_oflag;
        t2.c_cflag = tio->c_cflag;
        t2.c_lflag = tio->c_lflag;
        t2.c_line = tio->c_line;
        memcpy(t2.c_cc, tio->c_cc, KERNEL_NCCS);
        t2.c_ispeed = 38400;
        t2.c_ospeed = 38400;
        return copy_to_user((void *)arg, &t2, sizeof(t2)) ? -14 : 0;
    }
    case TCSETS:
    case TCSETSW:
    case TCSETSF: {
        struct kernel_termios kt;
        if (!arg || !is_user_range((const void *)arg, sizeof(kt)) ||
            copy_from_user(&kt, (const void *)arg, sizeof(kt)) != 0)
            return -14;
        struct termios *tio = vt_termios_for_node(node);
        tio->c_iflag = kt.c_iflag;
        tio->c_oflag = kt.c_oflag;
        tio->c_cflag = kt.c_cflag;
        tio->c_lflag = kt.c_lflag;
        tio->c_line = kt.c_line;
        memcpy(tio->c_cc, kt.c_cc, KERNEL_NCCS);
        return 0;
    }
    case TCSETS2:
    case TCSETSW2:
    case TCSETSF2: {
        struct termios2 t2;
        if (!arg || !is_user_range((const void *)arg, sizeof(t2)) ||
            copy_from_user(&t2, (const void *)arg, sizeof(t2)) != 0)
            return -14;
        struct termios *tio = vt_termios_for_node(node);
        tio->c_iflag = t2.c_iflag;
        tio->c_oflag = t2.c_oflag;
        tio->c_cflag = t2.c_cflag;
        tio->c_lflag = t2.c_lflag;
        tio->c_line = t2.c_line;
        memcpy(tio->c_cc, t2.c_cc, KERNEL_NCCS);
        return 0;
    }
    case TCFLSH: {
        /* arg is a queue selector by value: TCIFLUSH (0), TCOFLUSH (1),
         * TCIOFLUSH (2). The kernel console has no queued input to drop,
         * so any valid selector succeeds as a no-op. */
        if (arg > TCIOFLUSH)
            return -22; // EINVAL
        return 0;
    }
    case TIOCGPGRP: {
        if (!arg || !is_user_range((const void *)arg, sizeof(int)))
            return -14;
        struct thread *t = sched_get_current();
        uint32_t fg = __atomic_load_n(&console_foreground_pgid, __ATOMIC_ACQUIRE);
        if (!fg)
            fg = t ? t->pgid : 1;
        int pgrp = (int)pid_namespace_visible(t, fg);
        return copy_to_user((void *)arg, &pgrp, sizeof(pgrp)) ? -14 : 0;
    }
    case TIOCSPGRP: {
        int requested;
        if (!arg || copy_from_user(&requested, (const void *)arg, sizeof(requested)))
            return -14;
        uint32_t pgid;
        int valid = jobctl_tty_validate_pgrp(requested, &pgid);
        if (valid)
            return valid;
        __atomic_store_n(&console_foreground_pgid, pgid, __ATOMIC_RELEASE);
        return 0;
    }
    case KDSETMODE: {
        fb_set_kd_mode((int)arg);
        return 0;
    }
    case KDGETMODE: {
        if (!arg || !is_user_range((const void *)arg, sizeof(int)))
            return -14;
        int mode_out = fb_get_kd_mode();
        return copy_to_user((void *)arg, &mode_out, sizeof(mode_out)) ? -14 : 0;
    }
    case VT_OPENQRY:
    case VT_GETMODE:
    case VT_GETSTATE:
        /* Let sys_ioctl fill the query output. Returning success here
         * without writing VT_OPENQRY leaves Xorg with no usable VT. */
        return -25;
    case VT_ACTIVATE: {
        if (arg >= 1 && arg <= VT_COUNT) {
            __atomic_store_n(&active_vt, (int)arg, __ATOMIC_RELEASE);
            wait_queue_wake_all(&keyboard_wait_queue);
            /* Unread input now belongs to the terminal just switched to. */
            if (keyboard_has_char())
                console_input_ready();
        }
        return 0;
    }
    case VT_SETMODE:
    case VT_WAITACTIVE:
    case VT_RELDISP:
    case VT_DISALLOCATE:
    case 0x541D: // TIOCCONS
    case 0x5456: // TIOCGLCKTRMIOS
    case 0x5457: // TIOCSLCKTRMIOS
    case 0x4B70: // GIO_CMAP
    case 0x4B71: // PIO_CMAP
        return 0;
    default:
        return -25; // -ENOTTY
    }
}
