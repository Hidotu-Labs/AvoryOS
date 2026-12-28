#ifndef DRIVERS_USB_UVC_H
#define DRIVERS_USB_UVC_H

/* USB Video Class descriptors and payload reassembly. Nothing here touches a
 * device, so scripts/tests/usb_video can run it on the host. */

#include <stdbool.h>
#include <stdint.h>

#define UVC_MAX_FORMATS 8
#define UVC_MAX_FRAMES 32
#define UVC_MAX_INTERVALS 16
#define UVC_MAX_ALTS 16

#define UVC_FOURCC(a, b, c, d)                                                 \
  ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) |              \
   ((uint32_t)(d) << 24))

/* One picture size of a format. Intervals are in units of 100 ns. */
struct uvc_frame {
  uint8_t index;
  bool continuous; /* intervals[] holds minimum, maximum and step */
  uint8_t interval_count;
  uint16_t width;
  uint16_t height;
  uint32_t max_bytes; /* dwMaxVideoFrameBufferSize */
  uint32_t default_interval;
  uint32_t intervals[UVC_MAX_INTERVALS];
};

struct uvc_format {
  uint8_t index;
  uint8_t bits_per_pixel; /* 0 when compressed */
  uint8_t default_frame;  /* bDefaultFrameIndex */
  bool compressed;
  uint32_t fourcc;
  uint8_t frame_count;
  struct uvc_frame frames[UVC_MAX_FRAMES];
};

/* An alternate setting of the streaming interface with a video endpoint. */
struct uvc_alt {
  uint8_t number;
  uint8_t endpoint;
  uint8_t interval;
  uint8_t transactions;
  uint8_t max_burst;
  uint16_t max_packet;
  uint32_t interval_bytes;
};

struct uvc_config {
  uint8_t configuration;
  uint8_t control_interface;
  uint8_t stream_interface;
  uint8_t endpoint;
  uint16_t uvc_version; /* bcdUVC */
  uint8_t processing_unit; /* 0: none */
  uint32_t processing_controls;
  bool bulk; /* The endpoint is a bulk one, in alternate setting 0 */
  uint8_t format_count;
  uint8_t alt_count;
  struct uvc_format formats[UVC_MAX_FORMATS];
  struct uvc_alt alts[UVC_MAX_ALTS];
};

/* Reads what fits of a configuration descriptor, which may be cut short.
 * `speed_super` and `speed_high` select how endpoint sizes are read. */
bool uvc_parse_config(const uint8_t *bytes, uint32_t length, bool speed_high,
                      bool speed_super, struct uvc_config *out);

uint32_t uvc_bytes_per_line(const struct uvc_format *format, uint32_t width);
uint32_t uvc_image_size(const struct uvc_format *format,
                        const struct uvc_frame *frame);

/* The smallest alternate that carries `payload` bytes per interval, else the
 * largest one. */
const struct uvc_alt *uvc_choose_alt(const struct uvc_config *config,
                                     uint32_t payload);

/* Frame reassembly. The owner supplies buffers through the callbacks, all made
 * from uvc_assembler_payload(). */
struct uvc_assembler;
struct uvc_assembler_ops {
  /* Open the next buffer; its size in bytes, or 0 when none is queued. */
  uint32_t (*begin)(void *ctx);
  void (*append)(void *ctx, uint32_t offset, const uint8_t *data,
                 uint32_t length);
  /* Close it. A bad frame's buffer stays queued for the next one. */
  void (*end)(void *ctx, uint32_t bytes, uint32_t sequence, bool good);
};

struct uvc_assembler {
  const struct uvc_assembler_ops *ops;
  void *ctx;
  uint32_t expected; /* Exact size of an uncompressed frame, else 0 */
  bool open;
  bool bad;
  bool gap; /* Something was lost since the last payload */
  int8_t last_fid; /* -1 before the first payload */
  uint32_t capacity;
  uint32_t filled;
  uint32_t sequence;
  uint32_t frames;
  uint32_t dropped;    /* Bad frames */
  uint32_t starved;    /* Frames that found no buffer */
  uint32_t bad_headers;
};

void uvc_assembler_init(struct uvc_assembler *a,
                        const struct uvc_assembler_ops *ops, void *ctx,
                        uint32_t expected);
/* One whole payload: header and data. */
void uvc_assembler_payload(struct uvc_assembler *a, const uint8_t *data,
                           uint32_t length);
/* The same in pieces, for bulk endpoints: header first, then raw data, then
 * the end of the payload. begin() returns the header length, or 0 when the
 * payload has to be skipped. */
uint32_t uvc_assembler_begin(struct uvc_assembler *a, const uint8_t *data,
                             uint32_t length, uint8_t *info);
void uvc_assembler_data(struct uvc_assembler *a, const uint8_t *data,
                        uint32_t length);
void uvc_assembler_finish(struct uvc_assembler *a, uint8_t info);
/* Part of the stream was lost: the open frame cannot be complete. */
void uvc_assembler_lost(struct uvc_assembler *a);

#endif
