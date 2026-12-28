#include "uvc.h"
#include "v4l2_abi.h"
#include <linux/videodev2.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c)                                                               \
  do {                                                                         \
    if (!(c)) {                                                                \
      printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                      \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

/* ---- user interface layout ---- */
#define SAME(a, b) _Static_assert((a) == (b), #a)
SAME(VL_QUERYCAP, VIDIOC_QUERYCAP);
SAME(VL_ENUM_FMT, VIDIOC_ENUM_FMT);
SAME(VL_G_FMT, VIDIOC_G_FMT);
SAME(VL_S_FMT, VIDIOC_S_FMT);
SAME(VL_TRY_FMT, VIDIOC_TRY_FMT);
SAME(VL_REQBUFS, VIDIOC_REQBUFS);
SAME(VL_QUERYBUF, VIDIOC_QUERYBUF);
SAME(VL_QBUF, VIDIOC_QBUF);
SAME(VL_DQBUF, VIDIOC_DQBUF);
SAME(VL_STREAMON, VIDIOC_STREAMON);
SAME(VL_STREAMOFF, VIDIOC_STREAMOFF);
SAME(VL_G_PARM, VIDIOC_G_PARM);
SAME(VL_S_PARM, VIDIOC_S_PARM);
SAME(VL_ENUMINPUT, VIDIOC_ENUMINPUT);
SAME(VL_G_CTRL, VIDIOC_G_CTRL);
SAME(VL_S_CTRL, VIDIOC_S_CTRL);
SAME(VL_QUERYCTRL, VIDIOC_QUERYCTRL);
SAME(VL_QUERYMENU, VIDIOC_QUERYMENU);
SAME(VL_G_INPUT, VIDIOC_G_INPUT);
SAME(VL_S_INPUT, VIDIOC_S_INPUT);
SAME(VL_G_PRIORITY, VIDIOC_G_PRIORITY);
SAME(VL_S_PRIORITY, VIDIOC_S_PRIORITY);
SAME(VL_ENUM_FRAMESIZES, VIDIOC_ENUM_FRAMESIZES);
SAME(VL_ENUM_FRAMEINTERVALS, VIDIOC_ENUM_FRAMEINTERVALS);
SAME(VL_CREATE_BUFS, VIDIOC_CREATE_BUFS);
#define AT(a, m, b, n) SAME(offsetof(struct a, m), offsetof(struct b, n))
AT(vl_buffer, tv_sec, v4l2_buffer, timestamp);
AT(vl_buffer, sequence, v4l2_buffer, sequence);
AT(vl_buffer, memory, v4l2_buffer, memory);
AT(vl_buffer, offset, v4l2_buffer, m);
AT(vl_buffer, length, v4l2_buffer, length);
AT(vl_buffer, field, v4l2_buffer, field);
AT(vl_format, pix, v4l2_format, fmt);
AT(vl_format, pix.sizeimage, v4l2_format, fmt.pix.sizeimage);
AT(vl_format, pix.xfer_func, v4l2_format, fmt.pix.xfer_func);
AT(vl_create_buffers, format, v4l2_create_buffers, format);
AT(vl_create_buffers, capabilities, v4l2_create_buffers, capabilities);
AT(vl_streamparm, timeperframe, v4l2_streamparm, parm.capture.timeperframe);
AT(vl_streamparm, capability, v4l2_streamparm, parm.capture.capability);
AT(vl_input, std, v4l2_input, std);
AT(vl_input, capabilities, v4l2_input, capabilities);
AT(vl_capability, device_caps, v4l2_capability, device_caps);
AT(vl_fmtdesc, pixelformat, v4l2_fmtdesc, pixelformat);
AT(vl_queryctrl, flags, v4l2_queryctrl, flags);
AT(vl_querymenu, name, v4l2_querymenu, name);
AT(vl_frmsizeenum, width, v4l2_frmsizeenum, discrete);
AT(vl_frmsizeenum, reserved, v4l2_frmsizeenum, reserved);
AT(vl_frmivalenum, min, v4l2_frmivalenum, discrete);
AT(vl_frmivalenum, step, v4l2_frmivalenum, stepwise.step);
SAME(VL_BUF_FLAG_TIMESTAMP_MONOTONIC, V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC);
SAME(VL_BUF_FLAG_TSTAMP_SRC_SOE, V4L2_BUF_FLAG_TSTAMP_SRC_SOE);
SAME(VL_PIX_PRIV_MAGIC, V4L2_PIX_FMT_PRIV_MAGIC);
SAME(UVC_FOURCC('Y', 'U', 'Y', 'V'), V4L2_PIX_FMT_YUYV);
SAME(UVC_FOURCC('M', 'J', 'P', 'G'), V4L2_PIX_FMT_MJPEG);
SAME(UVC_FOURCC('Y', 'U', '1', '2'), V4L2_PIX_FMT_YUV420);
SAME(UVC_FOURCC('H', 'E', 'V', 'C'), V4L2_PIX_FMT_HEVC);

/* ---- descriptors ---- */
static uint8_t cfg[4096];
static uint32_t len;
static void put(int n, const int *b) {
  for (int i = 0; i < n; i++)
    cfg[len++] = (uint8_t)b[i];
}
#define D(...)                                                                 \
  put((int)(sizeof((int[]){__VA_ARGS__}) / sizeof(int)), (int[]){__VA_ARGS__})
#define W(x) (x) & 255, ((x) >> 8) & 255
#define L(x) W(x), W((x) >> 16)
#define TAIL 0, 0, 0x10, 0, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71

static void build(int super, int bulk) {
  len = 0;
  D(9, 2, 0, 0, 4, 1, 0, 0x80, 250);
  D(8, 11, 0, 2, 0x0e, 3, 0, 0);
  D(9, 4, 0, 0, 1, 0x0e, 1, 0, 0);
  D(13, 0x24, 1, W(0x100), W(50), L(48000000), 1, 1);
  D(18, 0x24, 2, 1, W(0x201), 0, 0, 0, 0, 0, 0, 0, 0, 3, 0, 0, 0);
  D(11, 0x24, 5, 2, 1, 0, 0, 2, 0x3f, 0x15, 0);
  D(9, 0x24, 3, 3, W(0x101), 0, 2, 0);
  D(7, 5, 0x83, 3, W(16), 6);
  D(9, 4, 1, 0, bulk, 0x0e, 2, 0, 0);
  D(14, 0x24, 1, 2, W(0), 0x81, 0, 3, 0, 0, 0, 1, 0);
  D(11, 0x24, 6, 1, 2, 1, 2, 0, 0, 0, 0);
  D(30, 0x24, 7, 1, 0, W(640), W(480), L(1000), L(1000), L(614400), L(333333),
    1, L(333333));
  D(38, 0x24, 7, 2, 0, W(1280), W(720), L(1000), L(1000), L(100), L(333333), 0,
    L(333333), L(1000000), L(333333));
  /* Unknown format: skipped together with its frame. */
  D(27, 0x24, 4, 2, 1, 'X', 'X', 'X', 'X', TAIL, 16, 1, 0, 0, 0, 0);
  D(30, 0x24, 5, 1, 0, W(111), W(111), L(1000), L(1000), L(1), L(333333), 1,
    L(333333));
  D(27, 0x24, 4, 3, 1, 'Y', 'U', 'Y', '2', TAIL, 16, 1, 0, 0, 0, 0);
  D(34, 0x24, 5, 1, 0, W(320), W(240), L(1000), L(1000), L(153600), L(666666),
    2, L(333333), L(666666));
  D(6, 0x24, 13, 1, 1, 4);
  if (bulk) {
    D(7, 5, 0x81, 2, W(512), 0);
  } else if (super) {
    D(9, 4, 1, 1, 1, 0x0e, 2, 0, 0);
    D(7, 5, 0x81, 1, W(1024), 1);
    D(6, 0x30, 3, 2, W(12288));
  } else {
    D(9, 4, 1, 1, 1, 0x0e, 2, 0, 0);
    D(7, 5, 0x81, 1, W(128), 1);
    D(9, 4, 1, 2, 1, 0x0e, 2, 0, 0);
    D(7, 5, 0x81, 1, W(1024 | 2 << 11), 1);
    D(9, 4, 1, 3, 1, 0x0e, 2, 0, 0);
    D(7, 5, 0x81, 1, W(800 | 1 << 11), 1);
  }
  /* Another camera's streaming interface must not be mixed in. */
  D(9, 4, 5, 0, 0, 0x0e, 2, 0, 0);
  D(14, 0x24, 1, 1, W(0), 0x84, 0, 3, 0, 0, 0, 1, 0);
  D(11, 0x24, 6, 1, 1, 1, 1, 0, 0, 0, 0);
  D(9, 4, 5, 1, 1, 0x0e, 2, 0, 0);
  D(7, 5, 0x84, 1, W(1024 | 2 << 11), 1);
  cfg[2] = (uint8_t)len;
  cfg[3] = (uint8_t)(len >> 8);
}

static struct uvc_config c;
static void test_parse(void) {
  build(0, 0);
  CHECK(uvc_parse_config(cfg, len, true, false, &c));
  CHECK(c.uvc_version == 0x100 && c.stream_interface == 1 && !c.bulk);
  CHECK(c.processing_unit == 2 && c.processing_controls == 0x153f);
  CHECK(c.format_count == 2 && c.alt_count == 3);
  struct uvc_format *m = &c.formats[0], *y = &c.formats[1];
  CHECK(m->fourcc == V4L2_PIX_FMT_MJPEG && m->compressed && m->index == 1);
  CHECK(m->frame_count == 2 && m->frames[1].continuous);
  CHECK(y->fourcc == V4L2_PIX_FMT_YUYV && y->index == 3 && y->frame_count == 1);
  CHECK(y->frames[0].interval_count == 2 && y->frames[0].width == 320);
  CHECK(uvc_image_size(y, &y->frames[0]) == 153600);
  CHECK(uvc_bytes_per_line(y, 320) == 640);
  CHECK(uvc_image_size(m, &m->frames[0]) == 614400);
  CHECK(uvc_image_size(m, &m->frames[1]) == 1280 * 720); /* 100 is a lie */
  CHECK(uvc_choose_alt(&c, 100)->number == 1);
  CHECK(uvc_choose_alt(&c, 1600)->number == 3);
  CHECK(uvc_choose_alt(&c, 1601)->number == 2);
  CHECK(uvc_choose_alt(&c, 9999)->number == 2);
  CHECK(uvc_choose_alt(&c, 0)->number == 2);
  CHECK(c.alts[1].interval_bytes == 3072 && c.alts[1].transactions == 3);

  build(1, 0);
  CHECK(uvc_parse_config(cfg, len, false, true, &c));
  CHECK(c.alts[0].max_burst == 3 && c.alts[0].transactions == 3 &&
        c.alts[0].interval_bytes == 12288);
  build(0, 1);
  CHECK(uvc_parse_config(cfg, len, true, false, &c));
  CHECK(c.bulk && c.alts[0].max_packet == 512 && c.alts[0].number == 0);
}

/* Damaged descriptors: heap copies of exact size let ASan see overreads. */
static void test_fuzz(void) {
  srand(1);
  for (int round = 0; round < 300000; round++) {
    build(round & 1, round & 2);
    uint32_t n = rand() % 4 ? len : (uint32_t)rand() % (len + 1);
    uint8_t *copy = malloc(n ? n : 1);
    memcpy(copy, cfg, n);
    for (int k = rand() % 6; k && n; k--)
      copy[(uint32_t)rand() % n] = (uint8_t)(rand() % 3 ? rand() % 40 : rand());
    if (uvc_parse_config(copy, n, round & 4, round & 8, &c)) {
      CHECK(c.format_count && c.format_count <= UVC_MAX_FORMATS && c.alt_count);
      for (int f = 0; f < c.format_count; f++) {
        CHECK(c.formats[f].frame_count);
        for (int i = 0; i < c.formats[f].frame_count; i++) {
          CHECK(c.formats[f].frames[i].interval_count);
          CHECK(c.formats[f].frames[i].intervals[0]);
          (void)uvc_image_size(&c.formats[f], &c.formats[f].frames[i]);
        }
      }
      CHECK(uvc_choose_alt(&c, (uint32_t)rand())->interval_bytes);
    }
    free(copy);
  }
}

/* ---- reassembly ---- */
static uint8_t frame[1000];
static int have_buffer = 1, ended, good_frames;
static uint32_t end_bytes, end_sequence;
static uint32_t begin(void *x) {
  (void)x;
  return have_buffer ? sizeof(frame) : 0;
}
static void append(void *x, uint32_t at, const uint8_t *d, uint32_t n) {
  (void)x;
  CHECK(at + n <= sizeof(frame));
  memcpy(frame + at, d, n);
}
static void end(void *x, uint32_t bytes, uint32_t sequence, bool good) {
  (void)x;
  ended++;
  good_frames += good;
  end_bytes = bytes;
  end_sequence = sequence;
}
static const struct uvc_assembler_ops ops = {begin, append, end};
static struct uvc_assembler a;
static void send(int info, int n, int fill) {
  uint8_t p[1100] = {12, (uint8_t)info};
  memset(p + 12, fill, sizeof(p) - 12);
  uvc_assembler_payload(&a, p, 12 + (uint32_t)n);
}
static void reset(uint32_t expected) {
  uvc_assembler_init(&a, &ops, NULL, expected);
  ended = good_frames = 0;
  have_buffer = 1;
}

static void test_assembler(void) {
  reset(300);
  for (int i = 0; i < 3; i++)
    send(i == 2 ? 2 : 0, 100, i + 1);
  CHECK(good_frames == 1 && end_bytes == 300 && end_sequence == 0);
  CHECK(frame[0] == 1 && frame[150] == 2 && frame[299] == 3);
  send(0, 100, 9); /* Stray data of the finished frame */
  CHECK(ended == 1 && !a.open);

  send(1, 0, 0); /* Header-only payloads are normal */
  send(1, 300, 4);
  send(0, 100, 5); /* The end mark was lost: the toggle ends the frame */
  CHECK(good_frames == 2 && end_sequence == 1);
  send(0, 100, 5);
  send(1, 100, 6); /* Short frame: dropped */
  CHECK(ended == 3 && good_frames == 2 && a.dropped == 1);

  uvc_assembler_lost(&a);
  send(1 | 2, 200, 6);
  CHECK(ended == 4 && good_frames == 2);
  send(0x40, 100, 7); /* The camera reports an error */
  send(2, 200, 7);
  CHECK(ended == 5 && good_frames == 2);

  have_buffer = 0;
  send(1, 100, 8);
  have_buffer = 1; /* A buffer that comes late waits for the next frame */
  send(1, 100, 8);
  send(1 | 2, 100, 8);
  CHECK(ended == 5 && a.starved == 1);
  for (int i = 0; i < 3; i++)
    send(i == 2 ? 2 : 0, 100, 9);
  CHECK(good_frames == 3 && end_sequence == 6);

  reset(0); /* Compressed: any size, but not more than fits */
  send(0, 77, 1);
  send(2, 0, 1);
  CHECK(good_frames == 1 && end_bytes == 77);
  send(1, 900, 1);
  send(1 | 2, 200, 1);
  CHECK(ended == 2 && good_frames == 1 && end_bytes == 1000);

  /* A loss between frames may have been the start of the next one. */
  reset(0);
  send(2, 50, 1);
  uvc_assembler_lost(&a);
  send(1 | 2, 50, 1);
  CHECK(ended == 2 && good_frames == 1);
  send(0, 50, 1);
  uvc_assembler_lost(&a); /* The end of this one and the start of the next */
  send(1 | 2, 50, 1);
  CHECK(ended == 4 && good_frames == 1);
  uvc_assembler_lost(&a);
  send(1, 0, 1); /* Still the old frame, so the next start was not lost */
  send(2, 50, 1);
  CHECK(ended == 5 && good_frames == 2);

  uint8_t bad[3] = {13, 0, 0};
  uvc_assembler_payload(&a, bad, 3);
  bad[0] = 1;
  uvc_assembler_payload(&a, bad, 3);
  uvc_assembler_payload(&a, bad, 1);
  CHECK(a.bad_headers == 3);

  /* Random traffic never writes outside the buffer. */
  srand(2);
  for (int i = 0; i < 1000000; i++) {
    if (rand() % 50 == 0)
      uvc_assembler_lost(&a);
    have_buffer = rand() % 10 != 0;
    send(rand() & 0x43, rand() % 500, i);
  }
}

int main(void) {
  test_parse();
  test_fuzz();
  test_assembler();
  puts("usb_video: PASS");
  return 0;
}
