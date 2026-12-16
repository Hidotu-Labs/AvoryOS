#include <ascension/fs/fat_internal.h>
#include "console/klog.h"

// Self-Test for Phases 1-6

void fat_self_test(void) {
  kprintf("%s", ("\n[FAT] ═══ FAT Driver Self-Test (Phases 1-6) ═══\n"));

  int passed = 0;
  int failed = 0;

  // Get the boot device (assumes AHCI already registered it)
  struct block_device *dev = block_get(0);
  if (!dev) {
    kprintf("%s", ("[FAT] TEST SKIP: No block device available.\n"));
    return;
  }

  kprintf("%s", ("[FAT] Using block device: "));
  kprintf("%s", (dev->name));
  kprintf("%s", ("\n"));

  // Test 1: Mount the filesystem
  kprintf("%s", ("\n[FAT] Test 1: Mount filesystem\n"));
  vfs_node_t *mountpoint = kmalloc(sizeof(vfs_node_t));
  if (!mountpoint) {
    kprintf("%s", ("[FAT] TEST FAIL: Out of memory\n"));
    block_put(dev);
    return;
  }
  vfs_node_init(mountpoint);
  memcpy(mountpoint->name, "test", 5);

  int mount_result = fat_mount(dev, mountpoint);
  if (mount_result == 0) {
    kprintf("%s", ("[FAT] TEST PASS: Mount succeeded\n"));
    passed++;
  } else {
    kprintf("%s", ("[FAT] TEST FAIL: Mount failed (not a FAT volume?)\n"));
    failed++;
    kfree(mountpoint);
    goto summary;
  }

  // Test 2: Read root directory
  kprintf("%s", ("\n[FAT] Test 2: Read root directory\n"));
  uint32_t entry_count = 0;
  struct dirent *dent;
  while ((dent = fat_readdir_impl(mountpoint, entry_count)) != NULL) {
    kprintf("%s", ("  - "));
    kprintf("%s", (dent->name));
    kprintf("%s", ("\n"));
    kfree(dent);
    entry_count++;
  }

  if (entry_count > 0) {
    kprintf("%s", ("[FAT] TEST PASS: Found "));
    kprintf("%llu", (unsigned long long)(entry_count));
    kprintf("%s", (" entries in root directory\n"));
    passed++;
  } else {
    kprintf("%s", ("[FAT] TEST FAIL: Root directory is empty\n"));
    failed++;
  }

  // Test 3: Find and read a file
  kprintf("%s", ("\n[FAT] Test 3: Find and read file 'hello.txt'\n"));
  vfs_node_t *hello = fat_finddir_impl(mountpoint, "hello.txt");
  if (hello) {
    kprintf("%s", ("[FAT] Found file: "));
    kprintf("%s", (hello->name));
    kprintf("%s", (" (size: "));
    kprintf("%llu", (unsigned long long)(hello->length));
    kprintf("%s", (" bytes)\n"));

    if (hello->flags == FS_FILE && hello->read) {
      uint8_t *buf = kmalloc(hello->length + 1);
      if (buf) {
        memset(buf, 0, hello->length + 1);
        uint32_t read = hello->read(hello, 0, hello->length, buf);
        if (read > 0) {
          kprintf("%s", ("[FAT] File content: \""));
          kprintf("%s", ((char *)buf));
          kprintf("%s", ("\"\n"));
          kprintf("%s", ("[FAT] TEST PASS: Read "));
          kprintf("%llu", (unsigned long long)(read));
          kprintf("%s", (" bytes from file\n"));
          passed++;
        } else {
          kprintf("%s", ("[FAT] TEST FAIL: Could not read file content\n"));
          failed++;
        }
        kfree(buf);
      } else {
        kprintf("%s", ("[FAT] TEST FAIL: Out of memory\n"));
        failed++;
      }
    } else {
      kprintf("%s", ("[FAT] TEST FAIL: File has no read callback\n"));
      failed++;
    }
    kfree(hello);
  } else {
    kprintf("%s", ("[FAT] TEST SKIP: 'hello.txt' not found (need test image)\n"));
    // Don't count as failure if file doesn't exist
  }

  // Test 4: LFN support - find a long filename
  kprintf("%s", ("\n[FAT] Test 4: Long Filename (LFN) support\n"));
  vfs_node_t *lfn_file =
      fat_finddir_impl(mountpoint, "This Is A Very Long Filename.txt");
  if (lfn_file) {
    kprintf("%s", ("[FAT] Found LFN file: "));
    kprintf("%s", (lfn_file->name));
    kprintf("%s", ("\n"));
    kprintf("%s", ("[FAT] TEST PASS: LFN support working\n"));
    passed++;
    kfree(lfn_file);
  } else {
    kprintf("%s", ("[FAT] TEST SKIP: LFN test file not found\n"));
  }

  // Test 5: Subdirectory traversal
  kprintf("%s", ("\n[FAT] Test 5: Subdirectory traversal\n"));
  vfs_node_t *subdir = fat_finddir_impl(mountpoint, "subdir");
  if (subdir) {
    kprintf("%s", ("[FAT] Found subdirectory: "));
    kprintf("%s", (subdir->name));
    kprintf("%s", ("\n"));

    uint32_t sub_count = 0;
    struct dirent *sub_dent;
    while ((sub_dent = fat_readdir_impl(subdir, sub_count)) != NULL) {
      kprintf("%s", ("  - "));
      kprintf("%s", (sub_dent->name));
      kprintf("%s", ("\n"));
      kfree(sub_dent);
      sub_count++;
    }

    if (sub_count > 0) {
      kprintf("%s", ("[FAT] TEST PASS: Subdirectory contains "));
      kprintf("%llu", (unsigned long long)(sub_count));
      kprintf("%s", (" entries\n"));
      passed++;
    } else {
      kprintf("%s", ("[FAT] TEST FAIL: Subdirectory is empty\n"));
      failed++;
    }
    kfree(subdir);
  } else {
    kprintf("%s", ("[FAT] TEST SKIP: 'subdir' not found\n"));
  }

  // Test 6: Create a new file (delete first if exists from previous run)
  kprintf("%s", ("\n[FAT] Test 6: Create new file 'testfile.txt'\n"));
  // Delete if it exists from previous test run
  fat_unlink_impl(mountpoint, "testfile.txt");
  int create_result = fat_create_impl(mountpoint, "testfile.txt", 0644);
  if (create_result == 0) {
    kprintf("%s", ("[FAT] TEST PASS: File creation succeeded\n"));
    passed++;

    // Test 7: Find the created file
    kprintf("%s", ("\n[FAT] Test 7: Find created file\n"));
    vfs_node_t *new_file = fat_finddir_impl(mountpoint, "testfile.txt");
    if (new_file) {
      kprintf("%s", ("[FAT] Found file: "));
      kprintf("%s", (new_file->name));
      kprintf("%s", ("\n"));
      passed++;

      // Test 8: Write to the new file
      kprintf("%s", ("\n[FAT] Test 8: Write data to new file\n"));
      const char *test_data = "This is test data written by FAT driver!";
      uint32_t written = fat_write_impl(new_file, 0, strlen(test_data),
                                          (uint8_t *)test_data);
      if (written == strlen(test_data)) {
        kprintf("%s", ("[FAT] Wrote "));
        kprintf("%llu", (unsigned long long)(written));
        kprintf("%s", (" bytes\n"));
        kprintf("%s", ("[FAT] TEST PASS: Write succeeded\n"));
        passed++;

        // Test 9: Read back the data
        kprintf("%s", ("\n[FAT] Test 9: Read back written data\n"));
        uint8_t *read_buf = kmalloc(written + 1);
        if (read_buf) {
          memset(read_buf, 0, written + 1);
          uint32_t read_back = fat_read_impl(new_file, 0, written, read_buf);
          if (read_back == written &&
              memcmp(read_buf, test_data, written) == 0) {
            kprintf("%s", ("[FAT] Read back: \""));
            kprintf("%s", ((char *)read_buf));
            kprintf("%s", ("\"\n"));
            kprintf("%s", ("[FAT] TEST PASS: Data verified correctly\n"));
            passed++;
          } else {
            kprintf("%s", ("[FAT] TEST FAIL: Data mismatch (read "));
            kprintf("%llu", (unsigned long long)(read_back));
            kprintf("%s", (" bytes)\n"));
            failed++;
          }
          kfree(read_buf);
        } else {
          kprintf("%s", ("[FAT] TEST FAIL: Out of memory\n"));
          failed++;
        }
      } else {
        kprintf("%s", ("[FAT] TEST FAIL: Write failed (wrote "));
        kprintf("%llu", (unsigned long long)(written));
        kprintf("%s", (" bytes)\n"));
        failed++;
      }
      kfree(new_file);
    } else {
      kprintf("%s", ("[FAT] TEST FAIL: Could not find created file\n"));
      failed++;
    }
  } else {
    kprintf("%s", ("[FAT] TEST FAIL: Could not create file\n"));
    failed++;
  }

  // Test 10: Truncate the file
  kprintf("%s", ("\n[FAT] Test 10: Truncate file to 10 bytes\n"));
  vfs_node_t *trunc_file = fat_finddir_impl(mountpoint, "testfile.txt");
  if (trunc_file) {
    uint32_t orig_size = trunc_file->length;
    int trunc_result = fat_truncate_impl(trunc_file, 10);
    if (trunc_result == 0 && trunc_file->length == 10) {
      kprintf("%s", ("[FAT] Truncated from "));
      kprintf("%llu", (unsigned long long)(orig_size));
      kprintf("%s", (" to "));
      kprintf("%llu", (unsigned long long)(trunc_file->length));
      kprintf("%s", (" bytes\n"));
      kprintf("%s", ("[FAT] TEST PASS: Truncate succeeded\n"));
      passed++;
    } else {
      kprintf("%s", ("[FAT] TEST FAIL: Truncate failed\n"));
      failed++;
    }
    kfree(trunc_file);
  } else {
    kprintf("%s", ("[FAT] TEST SKIP: testfile.txt not found\n"));
  }

  // Test 11: Delete the file
  kprintf("%s", ("\n[FAT] Test 11: Delete file 'testfile.txt'\n"));
  int unlink_result = fat_unlink_impl(mountpoint, "testfile.txt");
  if (unlink_result == 0) {
    kprintf("%s", ("[FAT] TEST PASS: File deleted\n"));
    passed++;

    // Verify it's gone
    vfs_node_t *gone = fat_finddir_impl(mountpoint, "testfile.txt");
    if (!gone) {
      kprintf("%s", ("[FAT] TEST PASS: File no longer in directory\n"));
      passed++;
    } else {
      kprintf("%s", ("[FAT] TEST FAIL: File still exists after unlink\n"));
      failed++;
      kfree(gone);
    }
  } else {
    kprintf("%s", ("[FAT] TEST FAIL: Unlink failed\n"));
    failed++;
  }

  // Cleanup.  The test frees its nodes with kfree(), bypassing the mount's
  // reference count, so free the mount state directly.
  fat_mount_t *mnt = (fat_mount_t *)mountpoint->device;
  if (mnt)
    fat_mount_free(mnt);
  kfree(mountpoint);

summary:
  block_put(dev);
  kprintf("%s", ("\n[FAT] ═══ Test Summary ═══\n"));
  kprintf("%s", ("Passed: "));
  kprintf("%llu", (unsigned long long)(passed));
  kprintf("%s", ("\nFailed: "));
  kprintf("%llu", (unsigned long long)(failed));
  kprintf("%s", ("\n"));

  if (failed == 0) {
    kprintf("%s", ("[FAT] All tests PASSED!\n"));
  } else {
    kprintf("%s", ("[FAT] Some tests FAILED.\n"));
  }
}
