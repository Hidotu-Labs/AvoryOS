#include "file_internal.h"

/* ── native node callbacks ──────────────────────────────────────────────── */

static struct file *kpi_node_file(void *node) {
  return asc_vfs_node_device(node);
}

int linuxkpi_file_ioctl(void *node, unsigned int request, unsigned long arg) {
  struct file *file = kpi_node_file(node);

  if (!file || !file->f_op || !file->f_op->unlocked_ioctl)
    return -ENOTTY;
  bool trace=gpu_diag_level() && ((request>>8)&255)=='d';
  bool cs=false;
  union drm_amdgpu_cs input;
  unsigned long long start=trace ? linuxkpi_monotonic_ms() : 0;
  if (trace && request==DRM_IOCTL_AMDGPU_CS &&
      (file->f_op->unlocked_ioctl==drm_ioctl ||
       (amdgpu_drm_ioctl && file->f_op->unlocked_ioctl==amdgpu_drm_ioctl))) {
    struct drm_file *df=file->private_data;
    cs=df && df->minor && df->minor->dev && df->minor->dev->driver &&
       !strcmp(df->minor->dev->driver->name,"amdgpu") &&
       !copy_from_user(&input,(void __user *)arg,sizeof input);
    if (cs) gpu_diag_record(GPU_DIAG_CS_IN,file,input.in.ctx_id,input.in.bo_list_handle,
                            input.in.num_chunks,input.in.flags,0);
  }
  /* 32-bit programs pass smaller structs for DRM_IOCTL_VERSION, i915 GETPARAM
   * and others; the driver's compat entry converts them. Drivers without one
   * use fixed-width structs here, so they share the native handler. */
  long (*handler)(struct file *, unsigned int, unsigned long) =
      file->f_op->compat_ioctl && linuxkpi_current_is_compat32()
          ? file->f_op->compat_ioctl
          : file->f_op->unlocked_ioctl;
  int ret=(int)handler(file,request,arg);
  if (trace) gpu_diag_record(GPU_DIAG_IOCTL,file,request,arg,
                             linuxkpi_monotonic_ms()-start,0,ret);
  if (trace && ret < 0) {
    if (request == DRM_IOCTL_AMDGPU_GEM_CREATE)
      gpu_diag_prime_error(GPU_PRIME_SOURCE_ALLOC, file, request, 0, ret);
    else if (request == DRM_IOCTL_PRIME_HANDLE_TO_FD)
      gpu_diag_prime_error(GPU_PRIME_SOURCE_EXPORT, file, request, 0, ret);
  }
  if (cs && !ret) {
    union drm_amdgpu_cs output;
    if (!copy_from_user(&output,(void __user *)arg,sizeof output))
      gpu_diag_record(GPU_DIAG_CS_OUT,file,input.in.ctx_id,output.out.handle,0,0,0);
  }
  return ret;
}

static unsigned int kpi_poll_mask_to_native(unsigned int mask) {
  /* Native POLLIN=0x1, POLLOUT=0x4; Linux POLLIN=0x1, POLLOUT=0x4. */
  return mask & 0xFFFF;
}

/* Subscribe each polled VFS node, including separate dma-buf exports. The
 * bridge detaches these before node close or the Linux release callback. */
struct kpi_poll_table {
  struct poll_table_struct pt;
  struct file *owner;
  void *node;
  int error;
};

static void kpi_poll_qproc(struct file *file, wait_queue_head_t *wq,
                           struct poll_table_struct *pt) {
  struct kpi_poll_table *kpt = container_of(pt, struct kpi_poll_table, pt);
  (void)file;
  if (wq && linuxkpi_poll_register(&kpt->owner->f_poll_links, wq,
                                  kpt->node, kpt->owner->f_poll_wq))
    kpt->error = 1;
}

int linuxkpi_file_poll(void *node, int events) {
  struct file *file = kpi_node_file(node);
  struct kpi_poll_table kpt = {0};

  if (!file || !file->f_op || !file->f_op->poll)
    return 0;
  kpt.pt._qproc = kpi_poll_qproc;
  /* dma_buf_poll uses this mask to arm its fence callbacks. */
  kpt.pt._key = (unsigned int)events | POLLERR | POLLHUP;
  kpt.owner = file;
  kpt.node = node;
  unsigned int mask = file->f_op->poll(file, &kpt.pt);
  return (int)kpi_poll_mask_to_native(mask) | (kpt.error ? 0x8 : 0);
}

unsigned int linuxkpi_file_read(void *node, unsigned int offset,
                                unsigned int size, unsigned char *buffer) {
  struct file *file = kpi_node_file(node);
  ssize_t ret;

  (void)offset;
  if (!file || !file->f_op || !file->f_op->read)
    return 0;
  /* F_SETFL updates the native open file. DRM's read loop checks the Linux
   * file flags: leaving those at O_RDWR can park Xorg while draining events
   * from a descriptor it explicitly made nonblocking. */
  if (asc_vfs_node_nonblocking(node))
    file->f_flags |= O_NONBLOCK;
  else
    file->f_flags &= ~O_NONBLOCK;
  ret = file->f_op->read(file, (char __user *)buffer, size, &file->f_pos);
  return (unsigned int)ret;
}

unsigned int linuxkpi_file_write(void *node, unsigned int offset,
                                 unsigned int size, unsigned char *buffer) {
  struct file *file = kpi_node_file(node);
  ssize_t ret;

  (void)offset;
  if (!file || !file->f_op || !file->f_op->write)
    return 0;
  if (asc_vfs_node_nonblocking(node))
    file->f_flags |= O_NONBLOCK;
  else
    file->f_flags &= ~O_NONBLOCK;
  ret = file->f_op->write(file, (const char __user *)buffer, size,
                          &file->f_pos);
  return (unsigned int)ret;
}

/* ── mmap bridge ────────────────────────────────────────────────────────── */

struct kpi_mmap_bridge {
  struct vm_area_struct vma;
  int refs;
  bool closed;
  /* mremap rebase vs sleeping driver fault (TTM waits on dma-fence):
   * triple (vm_start, vm_end, vm_pgoff) must be consistent. Seqcount:
   * rebase marks odd, writes fields, marks even; fault rejects + zaps if
   * the sequence moved across the driver call, so a torn pgoff never backs
   * a texture page (sparse purple/green texels until refault). */
  volatile unsigned seq;
  struct work_struct close_work;
};

void linuxkpi_vma_ref(void *w) {
  struct kpi_mmap_bridge *b = w;

  if (b)
    __atomic_add_fetch(&b->refs, 1, __ATOMIC_ACQ_REL);
}

static void kpi_vma_close_work(struct work_struct *w) {
  struct kpi_mmap_bridge *b =
      container_of(w, struct kpi_mmap_bridge, close_work);

  if (!b->closed) {
    b->closed = true;
    if (b->vma.vm_ops && b->vma.vm_ops->close)
      b->vma.vm_ops->close(&b->vma);
  }
  if (b->vma.vm_file)
    fput(b->vma.vm_file);
  kfree(b);
}

void linuxkpi_vma_unref(void *w) {
  struct kpi_mmap_bridge *b = w;

  if (!b)
    return;
  if (__atomic_sub_fetch(&b->refs, 1, __ATOMIC_ACQ_REL) != 0)
    return;

  /* Final VMA unrefs happen from cpu->idle_thread (deferred mm teardown),
   * with IRQs disabled (#PF), or while holding current->mm->lock.  Run
   * sleeping TTM/GEM teardown and DRM fput() in system_wq process context. */
  if (system_wq) {
    INIT_WORK(&b->close_work, kpi_vma_close_work);
    schedule_work(&b->close_work);
    return;
  }
  kpi_vma_close_work(&b->close_work);
}

/* VM_DONTEXPAND lives only in the Linux-facing vm_area_struct; native mremap
 * asks through here so GEM/dma-buf mappings reject with -EINVAL like upstream
 * instead of going through the native remove/re-add paths. */
bool linuxkpi_vma_no_expand(void *w) {
  struct kpi_mmap_bridge *b = w;

  return b && (b->vma.vm_flags & VM_DONTEXPAND);
}

/* After mremap grew or moved the native VMA, the wrapper created for the new
 * pages only covers that sub-range.  Rebase it onto the whole native node and
 * restore the original file offset so fault-time pgoff stays correct. */
void linuxkpi_vma_rebase(void *w, unsigned long start, unsigned long end,
                         unsigned long pgoff) {
  struct kpi_mmap_bridge *b = w;

  if (!b)
    return;
  __atomic_add_fetch(&b->seq, 1, __ATOMIC_RELEASE);
  __atomic_thread_fence(__ATOMIC_RELEASE);
  b->vma.vm_start = start;
  b->vma.vm_end = end;
  b->vma.vm_pgoff = pgoff >> PAGE_SHIFT;
  __atomic_thread_fence(__ATOMIC_RELEASE);
  __atomic_add_fetch(&b->seq, 1, __ATOMIC_RELEASE);
}

void linuxkpi_vma_set_prot(void *w, uint64_t prot) {
  struct kpi_mmap_bridge *b = w;

  if (!b)
    return;
  __atomic_add_fetch(&b->seq, 1, __ATOMIC_RELEASE);
  __atomic_thread_fence(__ATOMIC_RELEASE);
  b->vma.vm_flags &= ~(VM_READ | VM_WRITE | VM_EXEC);
  if (prot & PROT_READ)
    b->vma.vm_flags |= VM_READ;
  if (prot & PROT_WRITE)
    b->vma.vm_flags |= VM_WRITE;
  if (prot & PROT_EXEC)
    b->vma.vm_flags |= VM_EXEC;
  __atomic_thread_fence(__ATOMIC_RELEASE);
  __atomic_add_fetch(&b->seq, 1, __ATOMIC_RELEASE);
}

/* Address-space matching for unmap_mapping_range(): the VMA's file mapping
 * (NULL when the backing file has no inode mapping yet). */
void *linuxkpi_vma_mapping(void *w) {
  struct kpi_mmap_bridge *b = w;

  return (b && b->vma.vm_file) ? b->vma.vm_file->f_mapping : NULL;
}

bool linuxkpi_vma_is_shared(void *w) {
  struct kpi_mmap_bridge *b = w;

  return b && (b->vma.vm_flags & VM_SHARED);
}

static unsigned long kpi_prot_to_vm_flags(uint64_t prot, uint64_t flags) {
  unsigned long vm = 0;

  if (prot & PROT_READ)
    vm |= VM_READ | VM_MAYREAD;
  if (prot & PROT_WRITE)
    vm |= VM_WRITE | VM_MAYWRITE;
  if (prot & PROT_EXEC)
    vm |= VM_EXEC | VM_MAYEXEC;
  if (flags & MAP_SHARED)
    vm |= VM_SHARED | VM_MAYSHARE;
  return vm;
}

unsigned long linuxkpi_file_mmap(void *node, unsigned long addr,
                                 unsigned long length, unsigned long prot,
                                 unsigned long flags, unsigned long offset) {
  return linuxkpi_file_mmap_file(kpi_node_file(node), addr, length, prot, flags, offset);
}

unsigned long linuxkpi_file_mmap_file(void *opaque_file, unsigned long addr,
                                      unsigned long length, unsigned long prot,
                                      unsigned long flags, unsigned long offset) {
  struct file *file = opaque_file;
  struct kpi_mmap_bridge *bridge;
  int ret;

  if (!file || !file->f_op || !file->f_op->mmap)
    return (unsigned long)-ENODEV;

  bridge = kzalloc(sizeof(*bridge), GFP_KERNEL);
  if (!bridge)
    return (unsigned long)-ENOMEM;

  bridge->refs = 1;
  bridge->closed = false;
  bridge->vma.vm_start = addr;
  bridge->vma.vm_end = addr + length;
  bridge->vma.vm_pgoff = offset >> PAGE_SHIFT;
  bridge->vma.vm_flags = kpi_prot_to_vm_flags(prot, flags);
  bridge->vma.vm_page_prot = __pgprot(0);
  bridge->vma.vm_file = get_file(file);

  ret = file->f_op->mmap(file, &bridge->vma);
  if (ret) {
    fput(bridge->vma.vm_file);
    kfree(bridge);
    return (unsigned long)(ret < 0 ? ret : -EINVAL);
  }

  linuxkpi_vma_set_pending(bridge);
  return addr;
}

void linuxkpi_file_close(void *node) {
  struct file *file = kpi_node_file(node);

  if (file) {
    linuxkpi_poll_detach(&file->f_poll_links, node);
    /* vfs_close() is tearing the node down: the file must not release it
     * again when its own refcount reaches zero. */
    if (file->f_asc_node == node)
      file->f_asc_node = NULL;
    fput(file);
  }
}

/* ── fault bridge (called from the native page-fault path) ──────────────── */

#define KPI_VM_FAULT_HANDLED 0
#define KPI_VM_FAULT_REJECT (-1)

int linuxkpi_vma_fault(void *w, unsigned long addr, unsigned long error) {
  struct kpi_mmap_bridge *b = w;
  struct vm_fault vmf;
  unsigned long aligned;
  unsigned seq0, seq1;
  int spins, ret;
  extern void zap_vma_ptes(struct vm_area_struct *vma, unsigned long address,
                           unsigned long size);

  if (!b)
    return KPI_VM_FAULT_REJECT;
  if (!b->vma.vm_ops || !b->vma.vm_ops->fault)
    return KPI_VM_FAULT_REJECT;

  /* Wait out a concurrent rebase (3 stores, no sleep) so the triple below
   * is consistent. Bounded: a stuck writer must not hang the fault. */
  for (spins = 0; spins < 10000; spins++) {
    seq0 = __atomic_load_n(&b->seq, __ATOMIC_ACQUIRE);
    if (!(seq0 & 1))
      break;
    __asm__ volatile("pause");
  }
  seq0 = __atomic_load_n(&b->seq, __ATOMIC_ACQUIRE);
  if (seq0 & 1)
    return KPI_VM_FAULT_REJECT; /* never consume an unfinished rebase */

  /* Linux's handle_mm_fault() passes a page-aligned address to
   * vm_ops->fault(); hardware CR2 carries the exact faulting offset.  A
   * handler that inserts a PTE for the page (TTM's does) rejects the
   * unaligned address when it is in the last page of the VMA
   * (addr + PAGE_SIZE > vm_end -> SIGBUS -> NOPAGE -> re-fault livelock). */
  aligned = addr & PAGE_MASK;
  if (aligned < b->vma.vm_start || aligned >= b->vma.vm_end)
    return KPI_VM_FAULT_REJECT;

  __builtin_memset(&vmf, 0, sizeof(vmf));
  vmf.vma = &b->vma;
  vmf.address = aligned;
  vmf.pgoff = b->vma.vm_pgoff +
              ((aligned - b->vma.vm_start) >> PAGE_SHIFT);
  vmf.flags = (error & 0x2) ? FAULT_FLAG_WRITE : 0;

  ret = b->vma.vm_ops->fault(&vmf);
  gpu_diag_record(GPU_DIAG_FAULT,b,aligned,vmf.pgoff,seq0,error,ret);
  if (gpu_diag_resource_enabled())
    gpu_diag_record(GPU_DIAG_CPU_VMA, b, (uintptr_t)b->vma.vm_private_data,
                    aligned, vmf.pgoff, error, ret);
  if (ret & (VM_FAULT_ERROR))
    return KPI_VM_FAULT_REJECT;
  /* The driver slept (TTM dma-fence wait) with IRQs open; a concurrent
   * mremap rebase in that window leaves a PTE for the wrong texture page
   * behind (sparse purple/green texels until a later refault corrects it).
   * Drop that translation and refault with the new triple instead. */
  seq1 = __atomic_load_n(&b->seq, __ATOMIC_ACQUIRE);
  if (seq0 != seq1) {
    zap_vma_ptes(&b->vma, aligned, PAGE_SIZE);
    return KPI_VM_FAULT_REJECT;
  }
  return KPI_VM_FAULT_HANDLED;
}
