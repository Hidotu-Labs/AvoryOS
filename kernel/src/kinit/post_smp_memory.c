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

void kinit_post_smp_memory(uint64_t kernel_physical_base,
                           struct limine_module_response *modules,
                           bool run_selftests) {
  ramdisk_init(modules);
  pmm_reclaim_bootloader(kernel_physical_base);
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