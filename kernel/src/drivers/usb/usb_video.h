#ifndef DRIVERS_USB_USB_VIDEO_H
#define DRIVERS_USB_USB_VIDEO_H

#include <stdbool.h>
#include <stdint.h>

struct usb_device;
struct usb_diag;

/* USB Video Class cameras, published as V4L2 devices (/dev/videoN).
 *
 * Fetch and parse the configuration. Returns true and queues the device for
 * the worker when it is a camera this driver can stream from. */
bool usb_video_discover(struct usb_device *dev);
/* Records the removal; the worker tears the camera down. */
void usb_video_device_removed(struct usb_device *dev);
bool usb_video_device_reusable(struct usb_device *dev);
void usb_video_start_worker(void);
/* Collect finished packets. Safe in interrupt context. */
void usb_video_poll(void);
void usb_video_diag(struct usb_diag *d);

#endif
