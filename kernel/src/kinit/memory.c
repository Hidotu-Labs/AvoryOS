#include "kinit.h"

#include "console/klog.h"
#include "fb/framebuffer.h"
#include <ascension/fs/tmpfs.h>
#include <ascension/mm/heap.h>
#include <ascension/mm/pcid.h>
#include <ascension/mm/slab_cache.h>
#include <ascension/mm/vma.h>
#include <ascension/mm/vmm.h>

extern kmem_cache_t *vma_cache;
extern void linuxkpi_test_1a(void);
extern void linuxkpi_test_1b(void);
extern void test_pcid(void);
extern void test_vmm_clone(void);
extern void test_zero_alias(void);
extern void test_uaccess(void);
extern void test_page_ops(void);
extern void tmpfs_test(void);

void kinit_virtual_memory(bool run_selftests) {
  kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                           " Initializing Virtual Memory Manager (VMM)...\n"));
  vmm_init();
  vmm_init_vsyscall_page();
  kprintf("%s", ("     Active CR3 Page Map hooked.\n"));
  pcid_init();

  /* Keep the framebuffer aperture write-combining before console blits. */
  fb_map_wc();

  heap_init();

  if (run_selftests) {
    linuxkpi_test_1a();
    linuxkpi_test_1b();
    test_pcid();
    test_vmm_clone();
    test_zero_alias();
    test_uaccess();
    test_page_ops();
  }

  slab_cache_init();
  vma_cache = kmem_cache_create("vma", sizeof(struct vma), 8, NULL, NULL);

  if (run_selftests)
    tmpfs_test();
}