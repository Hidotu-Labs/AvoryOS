/* USB Video Class: descriptor parsing and payload reassembly (UVC 1.0-1.5). */
#include "uvc.h"
#include "../../lib/string.h"

#define DT_CONFIGURATION 0x02
#define DT_INTERFACE 0x04
#define DT_ENDPOINT 0x05
#define DT_CS_INTERFACE 0x24
#define DT_SS_COMPANION 0x30

#define CC_VIDEO 0x0E
#define SC_CONTROL 0x01
#define SC_STREAMING 0x02

#define VC_HEADER 0x01
#define VC_PROCESSING_UNIT 0x05

#define VS_INPUT_HEADER 0x01
#define VS_FORMAT_UNCOMPRESSED 0x04
#define VS_FRAME_UNCOMPRESSED 0x05
#define VS_FORMAT_MJPEG 0x06
#define VS_FRAME_MJPEG 0x07
#define VS_FORMAT_FRAME_BASED 0x10
#define VS_FRAME_FRAME_BASED 0x11

#define PAYLOAD_FID 0x01
#define PAYLOAD_EOF 0x02
#define PAYLOAD_ERR 0x40

static uint16_t le16(const uint8_t *p) {
  return (uint16_t)(p[0] | (uint16_t)p[1] << 8);
}

static uint32_t le32(const uint8_t *p) {
  return (uint32_t)le16(p) | (uint32_t)le16(p + 2) << 16;
}

/* Format GUIDs are a FourCC followed by a fixed tail. */
static const struct {
  char guid[5];
  uint32_t fourcc;
  uint8_t bits;
} uvc_guids[] = {
    {"YUY2", UVC_FOURCC('Y', 'U', 'Y', 'V'), 16},
    {"UYVY", UVC_FOURCC('U', 'Y', 'V', 'Y'), 16},
    {"NV12", UVC_FOURCC('N', 'V', '1', '2'), 12},
    {"I420", UVC_FOURCC('Y', 'U', '1', '2'), 12},
    {"YV12", UVC_FOURCC('Y', 'V', '1', '2'), 12},
    {"Y800", UVC_FOURCC('G', 'R', 'E', 'Y'), 8},
    {"MJPG", UVC_FOURCC('M', 'J', 'P', 'G'), 0},
    {"H264", UVC_FOURCC('H', '2', '6', '4'), 0},
    {"H265", UVC_FOURCC('H', 'E', 'V', 'C'), 0},
};

static bool uvc_guid_format(const uint8_t *guid, struct uvc_format *format) {
  static const uint8_t tail[12] = {0x00, 0x00, 0x10, 0x00, 0x80, 0x00,
                                   0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71};
  if (memcmp(guid + 4, tail, sizeof(tail)) != 0)
    return false;
  for (uint32_t i = 0; i < sizeof(uvc_guids) / sizeof(uvc_guids[0]); i++) {
    if (memcmp(guid, uvc_guids[i].guid, 4) != 0)
      continue;
    format->fourcc = uvc_guids[i].fourcc;
    format->bits_per_pixel = uvc_guids[i].bits;
    format->compressed = uvc_guids[i].bits == 0;
    return true;
  }
  return false;
}

static void uvc_parse_frame(struct uvc_format *format, const uint8_t *d) {
  uint8_t length = d[0];
  if (length < 26 || format->frame_count >= UVC_MAX_FRAMES)
    return;
  struct uvc_frame *frame = &format->frames[format->frame_count];
  memset(frame, 0, sizeof(*frame));
  frame->index = d[3];
  frame->width = le16(d + 5);
  frame->height = le16(d + 7);
  uint8_t count;
  if (d[2] == VS_FRAME_FRAME_BASED) {
    frame->default_interval = le32(d + 17);
    count = d[21];
  } else {
    frame->max_bytes = le32(d + 17);
    frame->default_interval = le32(d + 21);
    count = d[25];
  }
  frame->continuous = count == 0;
  if (!count)
    count = 3;
  for (uint8_t i = 0; i < count && i < UVC_MAX_INTERVALS; i++) {
    if (26U + 4U * i + 4U > length)
      break;
    uint32_t interval = le32(d + 26 + 4 * i);
    /* A zero step is legal; a zero interval would be divided by later. */
    if (!interval && !(frame->continuous && i == 2))
      break;
    frame->intervals[frame->interval_count++] = interval;
  }
  if (frame->continuous && frame->interval_count != 3) {
    frame->continuous = false;
    frame->interval_count = frame->interval_count ? 1 : 0;
  }
  if (!frame->interval_count) {
    frame->intervals[0] =
        frame->default_interval ? frame->default_interval : 333333;
    frame->interval_count = 1;
  }
  if (!frame->default_interval)
    frame->default_interval = frame->intervals[0];
  if (frame->width && frame->height)
    format->frame_count++;
}

/* NULL when the format is not one this driver knows; its frame descriptors
 * are then skipped. */
static struct uvc_format *uvc_parse_format(struct uvc_config *out,
                                           const uint8_t *d) {
  if (out->format_count >= UVC_MAX_FORMATS)
    return NULL;
  struct uvc_format *format = &out->formats[out->format_count];
  memset(format, 0, sizeof(*format));
  format->index = d[3];
  if (d[2] == VS_FORMAT_MJPEG) {
    if (d[0] < 11)
      return NULL;
    format->fourcc = UVC_FOURCC('M', 'J', 'P', 'G');
    format->compressed = true;
    format->default_frame = d[6];
  } else {
    if (d[0] < 27 || !uvc_guid_format(d + 5, format))
      return NULL;
    format->default_frame = d[22];
  }
  out->format_count++;
  return format;
}

static bool uvc_parse_endpoint(struct uvc_config *out, uint8_t alt_number,
                               const uint8_t *d, bool high, bool super) {
  uint8_t type = d[3] & 3U;
  if (!(d[2] & 0x80U) || (type != 1 && type != 2) ||
      (out->endpoint && d[2] != out->endpoint) ||
      out->alt_count >= UVC_MAX_ALTS)
    return false;
  uint16_t size = le16(d + 4);
  struct uvc_alt *alt = &out->alts[out->alt_count];
  memset(alt, 0, sizeof(*alt));
  alt->number = alt_number;
  alt->endpoint = d[2];
  alt->interval = d[6] ? d[6] : 1;
  alt->max_packet = size & 0x7FFU;
  alt->transactions = 1;
  if (type == 1 && high && !super) {
    alt->transactions = (uint8_t)(((size >> 11) & 3U) + 1U);
    if (alt->transactions > 3)
      return false;
  }
  alt->interval_bytes = (uint32_t)alt->max_packet * alt->transactions;
  if (!alt->max_packet)
    return false;
  if (type == 2)
    out->bulk = true;
  out->endpoint = d[2];
  out->alt_count++;
  return true;
}

bool uvc_parse_config(const uint8_t *bytes, uint32_t length, bool speed_high,
                      bool speed_super, struct uvc_config *out) {
  memset(out, 0, sizeof(*out));
  if (length < 9 || bytes[0] < 9 || bytes[1] != DT_CONFIGURATION)
    return false;
  out->configuration = bytes[5];

  bool control = false, streaming = false, have_control = false;
  bool have_header = false;
  uint8_t interface = 0, alternate = 0;
  struct uvc_format *format = NULL;
  struct uvc_alt *companion = NULL;

  uint32_t at = bytes[0];
  while (at + 2 <= length) {
    const uint8_t *d = bytes + at;
    if (d[0] < 2 || at + d[0] > length)
      break;
    at += d[0];
    if (d[1] == DT_INTERFACE) {
      companion = NULL;
      format = NULL;
      if (d[0] < 9)
        break;
      interface = d[2];
      alternate = d[3];
      control = d[5] == CC_VIDEO && d[6] == SC_CONTROL;
      streaming = d[5] == CC_VIDEO && d[6] == SC_STREAMING;
      if (control && !have_control) {
        out->control_interface = interface;
        have_control = true;
      }
    } else if (d[1] == DT_CS_INTERFACE && d[0] >= 3 && control &&
               interface == out->control_interface) {
      if (d[2] == VC_HEADER && d[0] >= 12) {
        out->uvc_version = le16(d + 3);
      } else if (d[2] == VC_PROCESSING_UNIT && d[0] >= 8 &&
                 !out->processing_unit) {
        out->processing_unit = d[3];
        for (uint8_t i = 0; i < d[7] && i < 4 && 8U + i < d[0]; i++)
          out->processing_controls |= (uint32_t)d[8 + i] << (8 * i);
      }
    } else if (d[1] == DT_CS_INTERFACE && d[0] >= 4 && streaming) {
      /* A second streaming interface belongs to another camera function. */
      if (d[2] == VS_INPUT_HEADER && d[0] >= 13 && !have_header) {
        have_header = true;
        out->stream_interface = interface;
        out->endpoint = d[6];
      }
      if (!have_header || interface != out->stream_interface)
        continue;
      if (d[2] == VS_FORMAT_UNCOMPRESSED || d[2] == VS_FORMAT_MJPEG ||
          d[2] == VS_FORMAT_FRAME_BASED)
        format = uvc_parse_format(out, d);
      else if (format &&
               (d[2] == VS_FRAME_UNCOMPRESSED || d[2] == VS_FRAME_MJPEG ||
                d[2] == VS_FRAME_FRAME_BASED))
        uvc_parse_frame(format, d);
    } else if (d[1] == DT_ENDPOINT && d[0] >= 7 && streaming && have_header &&
               interface == out->stream_interface) {
      companion = uvc_parse_endpoint(out, alternate, d, speed_high, speed_super)
                      ? &out->alts[out->alt_count - 1]
                      : NULL;
    } else if (d[1] == DT_SS_COMPANION && d[0] >= 6 && companion &&
               speed_super) {
      companion->max_burst = d[2] & 0x0FU;
      if (!out->bulk)
        companion->transactions = (uint8_t)((d[3] & 3U) + 1U);
      companion->interval_bytes = le16(d + 4);
      if (!companion->interval_bytes)
        companion->interval_bytes = (uint32_t)companion->max_packet *
                                    (companion->max_burst + 1U) *
                                    companion->transactions;
      companion = NULL;
    }
  }

  /* Formats whose frames were all unusable would confuse every client. */
  uint8_t kept = 0;
  for (uint8_t i = 0; i < out->format_count; i++) {
    if (!out->formats[i].frame_count)
      continue;
    if (kept != i)
      memcpy(&out->formats[kept], &out->formats[i], sizeof(out->formats[0]));
    kept++;
  }
  out->format_count = kept;
  return have_control && have_header && kept && out->alt_count;
}

uint32_t uvc_bytes_per_line(const struct uvc_format *format, uint32_t width) {
  if (format->compressed)
    return 0;
  /* Planar formats report the luma plane. */
  return format->bits_per_pixel == 12 ? width
                                      : width * format->bits_per_pixel / 8U;
}

uint32_t uvc_image_size(const struct uvc_format *format,
                        const struct uvc_frame *frame) {
  uint32_t pixels = (uint32_t)frame->width * frame->height;
  if (!format->compressed)
    return pixels / 8U * format->bits_per_pixel +
           (pixels % 8U) * format->bits_per_pixel / 8U;
  /* Some cameras understate this; a compressed frame practically never needs
   * more than a byte per pixel. */
  uint32_t size = frame->max_bytes > pixels ? frame->max_bytes : pixels;
  uint32_t limit = pixels * 4U > 65536U ? pixels * 4U : 65536U;
  return size < limit ? size : limit;
}

const struct uvc_alt *uvc_choose_alt(const struct uvc_config *config,
                                     uint32_t payload) {
  const struct uvc_alt *best = NULL, *largest = NULL;
  for (uint8_t i = 0; i < config->alt_count; i++) {
    const struct uvc_alt *alt = &config->alts[i];
    if (!largest || alt->interval_bytes > largest->interval_bytes)
      largest = alt;
    if (payload && alt->interval_bytes >= payload &&
        (!best || alt->interval_bytes < best->interval_bytes))
      best = alt;
  }
  return best ? best : largest;
}

/* ---- payload reassembly ---- */

void uvc_assembler_init(struct uvc_assembler *a,
                        const struct uvc_assembler_ops *ops, void *ctx,
                        uint32_t expected) {
  memset(a, 0, sizeof(*a));
  a->ops = ops;
  a->ctx = ctx;
  a->expected = expected;
  a->last_fid = -1;
}

static void uvc_assembler_close(struct uvc_assembler *a) {
  bool good = !a->bad && (!a->expected || a->filled == a->expected);
  if (good)
    a->frames++;
  else
    a->dropped++;
  a->open = false;
  a->ops->end(a->ctx, a->filled, a->sequence, good);
}

uint32_t uvc_assembler_begin(struct uvc_assembler *a, const uint8_t *data,
                             uint32_t length, uint8_t *info) {
  if (length < 2 || data[0] < 2 || data[0] > length) {
    a->bad_headers++;
    return 0;
  }
  *info = data[1];
  int8_t fid = (int8_t)(data[1] & PAYLOAD_FID);
  bool toggled = fid != a->last_fid;
  bool gap = a->gap;
  a->gap = false;
  /* A toggled frame ID starts a new frame even when the end-of-frame mark of
   * the previous one was lost. */
  if (a->open && toggled) {
    if (a->filled)
      uvc_assembler_close(a);
    else
      a->last_fid = fid; /* Only empty payloads so far: the frame goes on */
  }
  if (!a->open) {
    if (!toggled)
      return 0; /* Rest of a frame that is over or had no buffer */
    if (a->last_fid >= 0)
      a->sequence++;
    a->last_fid = fid;
    a->capacity = a->ops->begin(a->ctx);
    if (!a->capacity) {
      a->starved++;
      return 0;
    }
    a->open = true;
    /* What was lost just before may be the start of this frame. An exact
     * expected size settles that at the end. */
    a->bad = gap && !a->expected;
    a->filled = 0;
  }
  if (data[1] & PAYLOAD_ERR)
    a->bad = true;
  return data[0];
}

void uvc_assembler_data(struct uvc_assembler *a, const uint8_t *data,
                        uint32_t length) {
  if (!a->open || !length)
    return;
  uint32_t room = a->capacity - a->filled;
  if (length > room) {
    a->bad = true;
    length = room;
  }
  if (length)
    a->ops->append(a->ctx, a->filled, data, length);
  a->filled += length;
}

void uvc_assembler_finish(struct uvc_assembler *a, uint8_t info) {
  if (a->open && (info & PAYLOAD_EOF) && a->filled)
    uvc_assembler_close(a);
}

void uvc_assembler_payload(struct uvc_assembler *a, const uint8_t *data,
                           uint32_t length) {
  uint8_t info = 0;
  uint32_t header = uvc_assembler_begin(a, data, length, &info);
  if (!header)
    return;
  uvc_assembler_data(a, data + header, length - header);
  uvc_assembler_finish(a, info);
}

void uvc_assembler_lost(struct uvc_assembler *a) {
  a->gap = true;
  if (a->open)
    a->bad = true;
}
