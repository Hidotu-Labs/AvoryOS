#ifndef DRIVERS_STORAGE_LOOP_H
#define DRIVERS_STORAGE_LOOP_H

/* Publish /dev/loop0..loopN and /dev/loop-control.  Called after the root
 * filesystem and devfs are mounted. */
void loop_init(void);

#endif /* DRIVERS_STORAGE_LOOP_H */
