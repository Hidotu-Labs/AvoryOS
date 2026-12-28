#include "boot_prof.h"
#include "kinit.h"

#include "console/klog.h"
#include "drivers/storage/ramdisk.h"
#include <ascension/fs/ramfs.h>
#include <ascension/fs/vfs.h>
#include <ascension/fs/vfs_rcu.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/slab_cache.h>
#include <ascension/mm/shm.h>
#include <ascension/mm/tlb_shootdown.h>
#include <limine.h>

extern kmem_cache_t *vfs_node_cache;
extern void test_pmm_pcp(void);
extern void test_dma_cache(void);
extern void tlb_bench_maybe_run(void);

extern uint64_t kernel_boot_image_phys, kernel_boot_image_unused;
extern char __kernel_start[], __kernel_end[];

/* Free the bootloader's copy of the kernel file, about 24 MB. If it was in
 * bootloader memory, pmm_reclaim_bootloader() has freed it already and this
 * finds nothing left. */
static void free_boot_image(uint64_t kernel_physical_base) {
  uint64_t base = kernel_boot_image_phys, size = kernel_boot_image_unused;
  uint64_t kernel_size = (uint64_t)(__kernel_end - __kernel_start);
  if (!size || !base || (base < kernel_physical_base + kernel_size &&
                         kernel_physical_base < base + size))
    return; /* none, or it is the running kernel itself */
  uint64_t freed = pmm_release_boot_range(base, size);
  kprintf("[PMM] Boot copy of the kernel: %llu KB, %llu KB freed here\n",
          (unsigned long long)(size / 1024), (unsigned long long)(freed / 1024));
}

void kinit_post_smp_memory(uint64_t kernel_physical_base,
                           struct limine_module_response *modules,
                           bool run_selftests) {
  ramdisk_init(modules);
  pmm_reclaim_bootloader(kernel_physical_base);
  free_boot_image(kernel_physical_base);
  pmm_pcp_init();
  boot_prof_mark("pmm_reclaim_pcp_done");

  if (run_selftests) {
    test_pmm_pcp();
    test_dma_cache();
  }
  tlb_bench_maybe_run();

  kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                           " Initializing RamFS & Virtual Filesystem (VFS)...\n"));
  ramfs_init();
  vfs_node_cache =
      kmem_cache_create("vfs_node", sizeof(vfs_node_t), 8, NULL, NULL);

  vfs_rcu_init();
  vfs_pc_trim_init();
  vfs_pc_kswapd_init();
  shm_init();
  boot_prof_mark("post_smp_vfs_shm_done");
}