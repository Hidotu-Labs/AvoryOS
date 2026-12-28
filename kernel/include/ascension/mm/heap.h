#ifndef HEAP_H
#define HEAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Initialize the kernel heap allocator
void heap_init(void);

// Allocate 'size' bytes of memory
void *kmalloc(size_t size);

// Like kmalloc, but when no physically contiguous run is available it falls
// back to vmalloc (order-0 pages mapped in the VMAP window). Use only for
// CPU-only buffers that are never handed to a device. kfree() releases both.
void *kmalloc_fallback(size_t size);

// Like kmalloc, but one attempt only: no cache is dropped to make room and a
// failure is not logged. For optional big buffers whose caller has another way.
void *kmalloc_try(size_t size);

// Free an allocated block of memory
void kfree(void *ptr);

// Allocate 'num' elements of 'size' bytes and zero-initialize them
void *kcalloc(size_t num, size_t size);

// Reallocate a block to a 'new_size'. If 'ptr' is NULL, acts as kmalloc.
// If 'new_size' is 0, acts as kfree.
void *krealloc(void *ptr, size_t new_size);

// Usable capacity of an allocation (Linux ksize() semantics).  Returns 0 for
// pointers the heap does not own.
size_t heap_ksize(const void *ptr);

// Debug aid: the most recent kfree() call site for `ptr`, if it is still in
// the bounded free log.  Used by the page-cache corruption report to say
// whether a bad tree entry was freed (double free / use after free) and from
// where.  Returns false when the pointer has no recorded free.
bool heap_last_free_caller(const void *ptr, uint64_t *caller);

// Get heap statistics formatted as a string
void heap_get_info(char *buf, size_t buf_size);

#endif
