#ifndef AVORY_FUSE_PROTOCOL_H
#define AVORY_FUSE_PROTOCOL_H
/* Linux FUSE wire ABI, protocol 7.9 through 7.26. No Linux internal headers. */
#include <stdint.h>
#define AFUSE_LOOKUP 1
#define AFUSE_FORGET 2
#define AFUSE_GETATTR 3
#define AFUSE_SETATTR 4
#define AFUSE_READLINK 5
#define AFUSE_SYMLINK 6
#define AFUSE_MKNOD 8
#define AFUSE_MKDIR 9
#define AFUSE_UNLINK 10
#define AFUSE_RMDIR 11
#define AFUSE_RENAME 12
#define AFUSE_LINK 13
#define AFUSE_OPEN 14
#define AFUSE_READ 15
#define AFUSE_WRITE 16
#define AFUSE_STATFS 17
#define AFUSE_RELEASE 18
#define AFUSE_FSYNC 20
#define AFUSE_FLUSH 25
#define AFUSE_INIT 26
#define AFUSE_OPENDIR 27
#define AFUSE_READDIR 28
#define AFUSE_RELEASEDIR 29
#define AFUSE_CREATE 35
#define AFUSE_DESTROY 38
/* INIT flags offered by the kernel. */
#define AFUSE_ATOMIC_O_TRUNC (1u << 3)
#define AFUSE_BIG_WRITES (1u << 5)
#define AFUSE_OPEN_TRUNC 0x200u
/* SETATTR valid bits. */
#define AFATTR_MODE (1u << 0)
#define AFATTR_UID (1u << 1)
#define AFATTR_GID (1u << 2)
#define AFATTR_SIZE (1u << 3)
#define AFATTR_ATIME (1u << 4)
#define AFATTR_MTIME (1u << 5)
#define AFATTR_FH (1u << 6)
struct afuse_in_header {
  uint32_t len, opcode;
  uint64_t unique, nodeid;
  uint32_t uid, gid, pid, padding;
};
struct afuse_out_header { uint32_t len; int32_t error; uint64_t unique; };
struct afuse_init_in { uint32_t major, minor, max_readahead, flags; };
struct afuse_init_out {
  uint32_t major, minor, max_readahead, flags;
  uint16_t max_background, congestion_threshold;
  uint32_t max_write, time_gran;
  uint16_t max_pages, map_alignment;
  uint32_t flags2, unused[7];
};
struct afuse_attr {
  uint64_t ino, size, blocks, atime, mtime, ctime;
  uint32_t atimensec, mtimensec, ctimensec, mode, nlink, uid, gid, rdev,
           blksize, flags;
};
struct afuse_entry_out {
  uint64_t nodeid, generation, entry_valid, attr_valid;
  uint32_t entry_valid_nsec, attr_valid_nsec;
  struct afuse_attr attr;
};
struct afuse_attr_out {
  uint64_t attr_valid; uint32_t attr_valid_nsec, dummy;
  struct afuse_attr attr;
};
struct afuse_getattr_in { uint32_t flags, dummy; uint64_t fh; };
struct afuse_open_in { uint32_t flags, open_flags; };
struct afuse_open_out { uint64_t fh; uint32_t open_flags, padding; };
struct afuse_read_in {
  uint64_t fh, offset; uint32_t size, read_flags;
  uint64_t lock_owner; uint32_t flags, padding;
};
struct afuse_release_in {
  uint64_t fh; uint32_t flags, release_flags; uint64_t lock_owner;
};
struct afuse_forget_in { uint64_t nlookup; };
struct afuse_write_in {
  uint64_t fh, offset; uint32_t size, write_flags;
  uint64_t lock_owner; uint32_t flags, padding;
};
struct afuse_write_out { uint32_t size, padding; };
struct afuse_setattr_in {
  uint32_t valid, padding;
  uint64_t fh, size, lock_owner, atime, mtime, ctime;
  uint32_t atimensec, mtimensec, ctimensec, mode, unused4, uid, gid, unused5;
};
/* Protocol < 7.12 omits umask/open_flags (create) and umask/padding (mknod). */
struct afuse_create_in { uint32_t flags, mode, umask, open_flags; };
struct afuse_mknod_in { uint32_t mode, rdev, umask, padding; };
struct afuse_mkdir_in { uint32_t mode, umask; };
struct afuse_rename_in { uint64_t newdir; };
struct afuse_link_in { uint64_t oldnodeid; };
struct afuse_flush_in { uint64_t fh; uint32_t unused, padding; uint64_t lock_owner; };
struct afuse_fsync_in { uint64_t fh; uint32_t fsync_flags, padding; };
struct afuse_kstatfs {
  uint64_t blocks, bfree, bavail, files, ffree;
  uint32_t bsize, namelen, frsize, padding, spare[6];
};
struct afuse_dirent {
  uint64_t ino, off; uint32_t namelen, type; char name[];
};
_Static_assert(sizeof(struct afuse_in_header) == 40, "FUSE request ABI");
_Static_assert(sizeof(struct afuse_out_header) == 16, "FUSE response ABI");
_Static_assert(sizeof(struct afuse_attr) == 88, "FUSE attribute ABI");
_Static_assert(sizeof(struct afuse_entry_out) == 128, "FUSE entry ABI");
_Static_assert(sizeof(struct afuse_write_in) == 40, "FUSE write ABI");
_Static_assert(sizeof(struct afuse_setattr_in) == 88, "FUSE setattr ABI");
#endif
