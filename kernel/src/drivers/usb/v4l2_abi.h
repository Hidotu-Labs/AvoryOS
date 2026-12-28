#ifndef DRIVERS_USB_V4L2_ABI_H
#define DRIVERS_USB_V4L2_ABI_H

/* The part of Linux's V4L2 user interface that a camera needs (x86-64
 * layout). scripts/tests/usb_video compares it with the host's
 * <linux/videodev2.h>. */

#include <stdint.h>

#define V4L2_IOC(dir, nr, size)                                                \
  (((uint32_t)(dir) << 30) | ((uint32_t)(size) << 16) | ('V' << 8) | (nr))
#define V4L2_IOW(nr, t) V4L2_IOC(1, nr, sizeof(t))
#define V4L2_IOR(nr, t) V4L2_IOC(2, nr, sizeof(t))
#define V4L2_IOWR(nr, t) V4L2_IOC(3, nr, sizeof(t))

struct vl_fract {
  uint32_t numerator, denominator;
};

struct vl_capability {
  uint8_t driver[16];
  uint8_t card[32];
  uint8_t bus_info[32];
  uint32_t version;
  uint32_t capabilities;
  uint32_t device_caps;
  uint32_t reserved[3];
};

struct vl_fmtdesc {
  uint32_t index;
  uint32_t type;
  uint32_t flags;
  uint8_t description[32];
  uint32_t pixelformat;
  uint32_t mbus_code;
  uint32_t reserved[3];
};

struct vl_pix_format {
  uint32_t width, height, pixelformat, field, bytesperline, sizeimage;
  uint32_t colorspace, priv, flags, ycbcr_enc, quantization, xfer_func;
};

struct vl_format {
  uint32_t type;
  uint32_t pad;
  union {
    struct vl_pix_format pix;
    uint8_t raw[200];
  };
};

struct vl_requestbuffers {
  uint32_t count, type, memory, capabilities;
  uint32_t flags;
};

struct vl_buffer {
  uint32_t index, type, bytesused, flags, field;
  uint32_t pad;
  int64_t tv_sec, tv_usec;
  uint32_t timecode[4];
  uint32_t sequence, memory;
  uint64_t offset; /* union m */
  uint32_t length, reserved2;
  uint32_t request_fd;
  uint32_t pad2;
};

struct vl_create_buffers {
  uint32_t index, count, memory;
  uint32_t pad;
  struct vl_format format;
  uint32_t capabilities, flags, max_num_buffers;
  uint32_t reserved[5];
};

struct vl_streamparm {
  uint32_t type;
  uint32_t capability, capturemode;
  struct vl_fract timeperframe;
  uint32_t extendedmode, readbuffers;
  uint32_t reserved[4];
  uint8_t rest[160];
};

struct vl_input {
  uint32_t index;
  uint8_t name[32];
  uint32_t type, audioset, tuner;
  uint64_t std;
  uint32_t status, capabilities;
  uint32_t reserved[3];
  uint32_t pad;
};

struct vl_control {
  uint32_t id;
  int32_t value;
};

struct vl_queryctrl {
  uint32_t id, type;
  uint8_t name[32];
  int32_t minimum, maximum, step, default_value;
  uint32_t flags;
  uint32_t reserved[2];
};

struct vl_querymenu {
  uint32_t id, index;
  uint8_t name[32];
  uint32_t reserved;
};

struct vl_frmsizeenum {
  uint32_t index, pixel_format, type;
  uint32_t width, height;
  uint32_t rest[4];
  uint32_t reserved[2];
};

struct vl_frmivalenum {
  uint32_t index, pixel_format, width, height, type;
  struct vl_fract min; /* The interval itself when discrete */
  struct vl_fract max;
  struct vl_fract step;
  uint32_t reserved[2];
};

#define VL_QUERYCAP V4L2_IOR(0, struct vl_capability)
#define VL_ENUM_FMT V4L2_IOWR(2, struct vl_fmtdesc)
#define VL_G_FMT V4L2_IOWR(4, struct vl_format)
#define VL_S_FMT V4L2_IOWR(5, struct vl_format)
#define VL_REQBUFS V4L2_IOWR(8, struct vl_requestbuffers)
#define VL_QUERYBUF V4L2_IOWR(9, struct vl_buffer)
#define VL_QBUF V4L2_IOWR(15, struct vl_buffer)
#define VL_DQBUF V4L2_IOWR(17, struct vl_buffer)
#define VL_STREAMON V4L2_IOW(18, int32_t)
#define VL_STREAMOFF V4L2_IOW(19, int32_t)
#define VL_G_PARM V4L2_IOWR(21, struct vl_streamparm)
#define VL_S_PARM V4L2_IOWR(22, struct vl_streamparm)
#define VL_ENUMINPUT V4L2_IOWR(26, struct vl_input)
#define VL_G_CTRL V4L2_IOWR(27, struct vl_control)
#define VL_S_CTRL V4L2_IOWR(28, struct vl_control)
#define VL_QUERYCTRL V4L2_IOWR(36, struct vl_queryctrl)
#define VL_QUERYMENU V4L2_IOWR(37, struct vl_querymenu)
#define VL_G_INPUT V4L2_IOR(38, int32_t)
#define VL_S_INPUT V4L2_IOWR(39, int32_t)
#define VL_TRY_FMT V4L2_IOWR(64, struct vl_format)
#define VL_G_PRIORITY V4L2_IOR(67, uint32_t)
#define VL_S_PRIORITY V4L2_IOW(68, uint32_t)
#define VL_ENUM_FRAMESIZES V4L2_IOWR(74, struct vl_frmsizeenum)
#define VL_ENUM_FRAMEINTERVALS V4L2_IOWR(75, struct vl_frmivalenum)
#define VL_CREATE_BUFS V4L2_IOWR(92, struct vl_create_buffers)

#define VL_CAP_VIDEO_CAPTURE 0x00000001U
#define VL_CAP_EXT_PIX_FORMAT 0x00200000U
#define VL_CAP_STREAMING 0x04000000U
#define VL_CAP_DEVICE_CAPS 0x80000000U

#define VL_BUF_TYPE_CAPTURE 1U
#define VL_MEMORY_MMAP 1U
#define VL_FIELD_NONE 1U
#define VL_COLORSPACE_SRGB 8U
#define VL_PIX_PRIV_MAGIC 0xfeedcafeU
#define VL_FMT_FLAG_COMPRESSED 1U
#define VL_INPUT_TYPE_CAMERA 2U
#define VL_CAP_TIMEPERFRAME 0x1000U
#define VL_FRM_DISCRETE 1U
#define VL_FRM_CONTINUOUS 2U
#define VL_FRM_STEPWISE 3U

#define VL_BUF_FLAG_MAPPED 0x00000001U
#define VL_BUF_FLAG_QUEUED 0x00000002U
#define VL_BUF_FLAG_DONE 0x00000004U
#define VL_BUF_FLAG_TIMESTAMP_MONOTONIC 0x00002000U
#define VL_BUF_FLAG_TSTAMP_SRC_SOE 0x00010000U
#define VL_BUF_CAP_SUPPORTS_MMAP 0x01U
#define VL_BUF_CAP_SUPPORTS_ORPHANED 0x10U

#define VL_CTRL_TYPE_INTEGER 1U
#define VL_CTRL_TYPE_BOOLEAN 2U
#define VL_CTRL_TYPE_MENU 3U
#define VL_CTRL_FLAG_NEXT_CTRL 0x80000000U
#define VL_CTRL_FLAG_NEXT_COMPOUND 0x40000000U
#define VL_CTRL_FLAG_DISABLED 0x0001U
#define VL_PRIORITY_INTERACTIVE 2U

#endif
