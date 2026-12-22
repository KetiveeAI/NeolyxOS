/*
 * NeolyxOS virtio protocol logic (no hardware access)
 *
 * The parts of the virtio 1.x PCI transport and the virtio-gpu 2D protocol
 * that do not touch hardware: vendor-capability parsing and bounds checks,
 * feature negotiation, split-virtqueue layout and ring arithmetic, and
 * virtio-gpu command encoding and response validation. Everything the device
 * writes (capabilities, feature bits, used-ring entries, responses) is
 * treated as hostile and checked before use.
 *
 * Used by the kernel driver (src/drivers/graphics/virtio_pci.c and
 * virtio_gpu.c) and by the host test tests/host/virtio_proto_test.c, which
 * runs it against a fake device. This file must stay free of kernel headers.
 *
 * virtio is little-endian; NeolyxOS runs only on little-endian x86_64, so
 * fields are read and written directly (checked at compile time).
 *
 * Reference: OASIS "Virtual I/O Device (VIRTIO) Version 1.2", sections 2.7
 * (split virtqueues), 4.1.4 (PCI capabilities), 5.7 (GPU device).
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#ifndef NEOLYX_VIRTIO_PROTO_H
#define NEOLYX_VIRTIO_PROTO_H

#include <stdint.h>
#include <stddef.h>

#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "virtio_proto assumes a little-endian CPU (virtio is little-endian)"
#endif

/* ============ Error codes (all negative) ============ */

#define VIRTIO_OK              0
#define VIRTIO_E_INVAL        -1   /* bad argument from the caller */
#define VIRTIO_E_CAP          -2   /* malformed or out-of-range capability */
#define VIRTIO_E_FEATURES     -3   /* device lacks VIRTIO_F_VERSION_1 */
#define VIRTIO_E_QSIZE        -4   /* unusable queue size */
#define VIRTIO_E_USED_IDX     -5   /* used index moved by an impossible amount */
#define VIRTIO_E_USED_ID      -6   /* used entry names a descriptor not in flight */
#define VIRTIO_E_USED_LEN     -7   /* used length larger than the buffer given */
#define VIRTIO_E_RESP_SHORT   -8   /* response shorter than its type requires */
#define VIRTIO_E_RESP_TYPE    -9   /* unexpected response type */
#define VIRTIO_E_RESP_ERR    -10   /* device answered with an error response */
#define VIRTIO_E_RESP_DATA   -11   /* response fields out of range */
#define VIRTIO_E_BUSY        -12   /* a request is already in flight */

/* ============ PCI transport (spec 4.1.4) ============ */

#define VIRTIO_PCI_VENDOR_ID        0x1AF4
#define VIRTIO_PCI_DEVICE_GPU       0x1050   /* 0x1040 + device type 16 */

#define VIRTIO_PCI_CAP_COMMON_CFG   1
#define VIRTIO_PCI_CAP_NOTIFY_CFG   2
#define VIRTIO_PCI_CAP_ISR_CFG      3
#define VIRTIO_PCI_CAP_DEVICE_CFG   4
#define VIRTIO_PCI_CAP_PCI_CFG      5

/* struct virtio_pci_cap is 16 bytes; the notify cap adds a 4-byte multiplier */
#define VIRTIO_PCI_CAP_LEN          16
#define VIRTIO_PCI_NOTIFY_CAP_LEN   20

/* Common configuration structure offsets (struct virtio_pci_common_cfg) */
#define VIRTIO_COMMON_DFSELECT      0x00   /* le32 device_feature_select */
#define VIRTIO_COMMON_DF            0x04   /* le32 device_feature (RO) */
#define VIRTIO_COMMON_GFSELECT      0x08   /* le32 driver_feature_select */
#define VIRTIO_COMMON_GF            0x0C   /* le32 driver_feature */
#define VIRTIO_COMMON_MSIX          0x10   /* le16 config_msix_vector */
#define VIRTIO_COMMON_NUMQ          0x12   /* le16 num_queues (RO) */
#define VIRTIO_COMMON_STATUS        0x14   /* u8   device_status */
#define VIRTIO_COMMON_CFGGEN        0x15   /* u8   config_generation (RO) */
#define VIRTIO_COMMON_Q_SELECT      0x16   /* le16 queue_select */
#define VIRTIO_COMMON_Q_SIZE        0x18   /* le16 queue_size */
#define VIRTIO_COMMON_Q_MSIX        0x1A   /* le16 queue_msix_vector */
#define VIRTIO_COMMON_Q_ENABLE      0x1C   /* le16 queue_enable */
#define VIRTIO_COMMON_Q_NOFF        0x1E   /* le16 queue_notify_off (RO) */
#define VIRTIO_COMMON_Q_DESCLO      0x20   /* le64 queue_desc */
#define VIRTIO_COMMON_Q_DESCHI      0x24
#define VIRTIO_COMMON_Q_AVAILLO     0x28   /* le64 queue_driver */
#define VIRTIO_COMMON_Q_AVAILHI     0x2C
#define VIRTIO_COMMON_Q_USEDLO      0x30   /* le64 queue_device */
#define VIRTIO_COMMON_Q_USEDHI      0x34
#define VIRTIO_COMMON_CFG_MIN_LEN   0x38

#define VIRTIO_MSI_NO_VECTOR        0xFFFF

/* Device status bits (spec 2.1) */
#define VIRTIO_STATUS_ACKNOWLEDGE   0x01
#define VIRTIO_STATUS_DRIVER        0x02
#define VIRTIO_STATUS_DRIVER_OK     0x04
#define VIRTIO_STATUS_FEATURES_OK   0x08
#define VIRTIO_STATUS_NEEDS_RESET   0x40
#define VIRTIO_STATUS_FAILED        0x80

/* Feature bits */
#define VIRTIO_F_VERSION_1          32

/**
 * virtio_cap_t - One parsed virtio vendor capability.
 */
typedef struct {
    uint8_t  cfg_type;      /* VIRTIO_PCI_CAP_* */
    uint8_t  bar;           /* BAR number 0-5 */
    uint32_t offset;        /* offset of the structure inside the BAR */
    uint32_t length;        /* length of the structure */
    uint32_t notify_mult;   /* notify_off_multiplier (notify cap only, else 0) */
} virtio_cap_t;

/**
 * virtio_parse_cap - Parse a virtio vendor capability.
 * @raw:     bytes of the capability as read from config space, starting at
 *           the capability ID byte
 * @raw_len: number of bytes in @raw (at least VIRTIO_PCI_CAP_LEN; 20 for a
 *           notify capability)
 * @out:     receives the parsed fields
 *
 * Checks the vendor ID byte (0x09), the cap_len the device claims, the BAR
 * number (0-5) and, for a notify capability, that the multiplier is present.
 * Unknown cfg_type values parse successfully (the caller skips them).
 *
 * Returns VIRTIO_OK, VIRTIO_E_INVAL for bad arguments or VIRTIO_E_CAP.
 */
int virtio_parse_cap(const uint8_t *raw, size_t raw_len, virtio_cap_t *out);

/**
 * virtio_cap_fits_bar - Check that a capability's structure lies in its BAR.
 * @cap:      parsed capability
 * @bar_size: size of the BAR it names (0 = BAR missing)
 * @min_len:  minimum structure length the driver needs
 *
 * All arithmetic is 64-bit. Returns VIRTIO_OK or VIRTIO_E_CAP.
 */
int virtio_cap_fits_bar(const virtio_cap_t *cap, uint64_t bar_size, uint32_t min_len);

/**
 * virtio_notify_offset - Offset of a queue's notify register.
 * @notify:           the parsed notify capability
 * @queue_notify_off: value the device reported for the queue
 * @off_out:          receives the byte offset inside the notify structure
 *
 * offset = queue_notify_off * notify_off_multiplier; the 16-bit register
 * there must lie inside the notify structure. Returns VIRTIO_OK or
 * VIRTIO_E_CAP.
 */
int virtio_notify_offset(const virtio_cap_t *notify, uint16_t queue_notify_off,
                         uint32_t *off_out);

/**
 * virtio_negotiate - Choose the driver features.
 * @device_features: the device's 64 feature bits
 * @driver_out:      receives the bits the driver accepts
 *
 * NeolyxOS accepts VIRTIO_F_VERSION_1 and nothing else. Returns VIRTIO_OK, or
 * VIRTIO_E_FEATURES when the device does not offer VERSION_1 (a legacy-only
 * device, which NeolyxOS does not drive).
 */
int virtio_negotiate(uint64_t device_features, uint64_t *driver_out);

/* ============ Split virtqueue (spec 2.7) ============ */

#define VIRTQ_DESC_F_NEXT           1
#define VIRTQ_DESC_F_WRITE          2
#define VIRTQ_AVAIL_F_NO_INTERRUPT  1

/* Largest queue the driver uses: the whole queue fits in one 4 KiB page. */
#define VIRTQ_MAX_SIZE              64
#define VIRTQ_PAGE_SIZE             4096u

typedef struct {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed)) virtq_desc_t;

typedef struct {
    uint32_t id;
    uint32_t len;
} __attribute__((packed)) virtq_used_elem_t;

/**
 * virtq_layout_t - Byte offsets of the three ring parts in one buffer.
 */
typedef struct {
    uint32_t desc_off;      /* descriptor table, 16-byte aligned */
    uint32_t avail_off;     /* driver (available) ring, 2-byte aligned */
    uint32_t used_off;      /* device (used) ring, 4-byte aligned */
    uint32_t total;         /* bytes used */
} virtq_layout_t;

/**
 * virtq_pick_size - Choose the queue size.
 * @device_max: queue_size the device reports (its maximum; 0 = no queue)
 * @wanted:     size the driver would like
 *
 * Returns the largest power of two that is <= @device_max, <= @wanted and
 * <= VIRTQ_MAX_SIZE, or 0 when there is none (device_max or wanted is 0).
 */
uint16_t virtq_pick_size(uint16_t device_max, uint16_t wanted);

/**
 * virtq_layout - Lay out a split queue of @qsize entries in one page.
 * Returns VIRTIO_OK, or VIRTIO_E_QSIZE if @qsize is not a power of two in
 * 1..VIRTQ_MAX_SIZE or the queue does not fit in VIRTQ_PAGE_SIZE.
 */
int virtq_layout(uint16_t qsize, virtq_layout_t *out);

/**
 * virtq_t - Driver-side state of one split virtqueue.
 *
 * This driver keeps at most one request in flight per queue (a chain of
 * two descriptors, 0 and 1), which keeps the validation of the used ring
 * exact: one completion, naming descriptor 0, no more.
 */
typedef struct {
    uint16_t size;
    volatile virtq_desc_t *desc;
    volatile uint16_t *avail;           /* [0] flags, [1] idx, [2..] ring */
    volatile uint16_t *used_hdr;        /* [0] flags, [1] idx */
    volatile virtq_used_elem_t *used_ring;
    uint16_t avail_idx;                 /* next value of avail idx */
    uint16_t last_used;                 /* used idx seen so far */
    int      in_flight;                 /* 1 while a request is outstanding */
    uint16_t head;                      /* descriptor of the request in flight */
    uint32_t resp_cap;                  /* writable bytes of that request */
} virtq_t;

/**
 * virtq_init - Initialise queue state over zeroed-on-init memory.
 * @vq:    state to fill
 * @mem:   the queue memory (VIRTQ_PAGE_SIZE bytes, page aligned); it is
 *         cleared here
 * @qsize: queue size (already validated with virtq_layout)
 *
 * Sets VIRTQ_AVAIL_F_NO_INTERRUPT: the driver polls.
 * Returns VIRTIO_OK, or VIRTIO_E_INVAL / VIRTIO_E_QSIZE.
 */
int virtq_init(virtq_t *vq, void *mem, uint16_t qsize);

/**
 * virtq_submit - Queue one request: a device-readable buffer followed by a
 * device-writable buffer.
 * @vq:        queue
 * @req_addr:  bus address of the request (identity mapped)
 * @req_len:   request length, > 0
 * @resp_addr: bus address of the response buffer
 * @resp_len:  response buffer length, > 0
 *
 * Fills descriptors 0 and 1, publishes the chain in the available ring with
 * a full memory barrier before the index update. The caller then notifies.
 * Returns VIRTIO_OK, VIRTIO_E_INVAL or VIRTIO_E_BUSY.
 */
int virtq_submit(virtq_t *vq, uint64_t req_addr, uint32_t req_len,
                 uint64_t resp_addr, uint32_t resp_len);

/**
 * virtq_poll - Check whether the request in flight has completed.
 * @vq:      queue
 * @len_out: receives the number of bytes the device wrote (on 1)
 *
 * Returns 0 while nothing has completed, 1 when the request completed with a
 * valid used entry, or a negative error when the device wrote something
 * impossible: the used index moved by more than the one request in flight
 * (VIRTIO_E_USED_IDX), the entry names another descriptor
 * (VIRTIO_E_USED_ID), or claims more bytes than the buffer had
 * (VIRTIO_E_USED_LEN). After an error the queue must be discarded by
 * resetting the device. VIRTIO_E_INVAL when no request is in flight.
 */
int virtq_poll(virtq_t *vq, uint32_t *len_out);

/* ============ virtio-gpu (spec 5.7) ============ */

#define VIRTIO_GPU_CMD_GET_DISPLAY_INFO     0x0100
#define VIRTIO_GPU_RESP_OK_NODATA           0x1100
#define VIRTIO_GPU_RESP_OK_DISPLAY_INFO     0x1101
#define VIRTIO_GPU_RESP_ERR_UNSPEC          0x1200
#define VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY   0x1201
#define VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID   0x1202
#define VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID  0x1203
#define VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID   0x1204
#define VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER    0x1205

#define VIRTIO_GPU_MAX_SCANOUTS     16
#define VIRTIO_GPU_MAX_DIM          16384u   /* largest width/height accepted */

#define VIRTIO_GPU_QUEUE_CONTROL    0
#define VIRTIO_GPU_QUEUE_CURSOR     1

/* Device configuration (struct virtio_gpu_config) */
#define VIRTIO_GPU_CFG_EVENTS_READ  0x00
#define VIRTIO_GPU_CFG_EVENTS_CLEAR 0x04
#define VIRTIO_GPU_CFG_NUM_SCANOUTS 0x08
#define VIRTIO_GPU_CFG_NUM_CAPSETS  0x0C
#define VIRTIO_GPU_CFG_LEN          0x10

typedef struct {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint8_t  ring_idx;
    uint8_t  padding[3];
} __attribute__((packed)) virtio_gpu_ctrl_hdr_t;

typedef struct {
    uint32_t x, y, width, height;
} __attribute__((packed)) virtio_gpu_rect_t;

typedef struct {
    virtio_gpu_ctrl_hdr_t hdr;
    struct {
        virtio_gpu_rect_t r;
        uint32_t enabled;
        uint32_t flags;
    } __attribute__((packed)) pmodes[VIRTIO_GPU_MAX_SCANOUTS];
} __attribute__((packed)) virtio_gpu_resp_display_info_t;

/**
 * virtio_gpu_display_t - Validated result of GET_DISPLAY_INFO.
 */
typedef struct {
    uint32_t enabled_count;                     /* scanouts reported enabled */
    uint32_t enabled_mask;                      /* bit n = scanout n enabled */
    virtio_gpu_rect_t rect[VIRTIO_GPU_MAX_SCANOUTS];   /* only enabled ones are valid */
} virtio_gpu_display_t;

/**
 * virtio_gpu_encode_get_display_info - Write a GET_DISPLAY_INFO request.
 * @buf: destination
 * @cap: bytes available in @buf
 *
 * Returns the request length, or 0 if @buf is NULL or @cap is too small.
 */
uint32_t virtio_gpu_encode_get_display_info(void *buf, uint32_t cap);

/**
 * virtio_gpu_check_display_info - Validate a GET_DISPLAY_INFO response.
 * @resp:        response buffer
 * @len:         bytes the device says it wrote (from the used ring, already
 *               checked to be <= the buffer size)
 * @num_scanouts: scanout count from the device configuration (1..16);
 *               an enabled scanout at or above it is rejected
 * @out:         receives the enabled scanouts
 *
 * Checks the length, the response type (error responses give
 * VIRTIO_E_RESP_ERR), that each enabled scanout has a size in
 * 1..VIRTIO_GPU_MAX_DIM and that x + width and y + height do not overflow
 * 32 bits. Returns VIRTIO_OK or a negative VIRTIO_E_* code.
 */
int virtio_gpu_check_display_info(const void *resp, uint32_t len, uint32_t num_scanouts,
                                  virtio_gpu_display_t *out);

/**
 * virtio_gpu_resp_type - Response type of a buffer, or 0 if @len is too
 * short to hold a header.
 */
uint32_t virtio_gpu_resp_type(const void *resp, uint32_t len);

/**
 * virtio_gpu_resp_name - Short name of a response type for logs
 * (never NULL).
 */
const char *virtio_gpu_resp_name(uint32_t type);

/* ============ virtio-gpu 2D (spec 5.7.6.7, phase G3.2) ============ */

#define VIRTIO_GPU_CMD_RESOURCE_CREATE_2D       0x0101
#define VIRTIO_GPU_CMD_RESOURCE_UNREF           0x0102
#define VIRTIO_GPU_CMD_SET_SCANOUT              0x0103
#define VIRTIO_GPU_CMD_RESOURCE_FLUSH           0x0104
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D      0x0105
#define VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING  0x0106

/* B8G8R8X8: bytes B, G, R, X in memory = the 0xXXRRGGBB words the desktop draws */
#define VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM        2

/* Proposal section 6: one resource is at most 64 MiB */
#define VIRTIO_GPU_MAX_RESOURCE_BYTES   (64ull * 1024ull * 1024ull)

typedef struct {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t resource_id;
    uint32_t format;
    uint32_t width;
    uint32_t height;
} __attribute__((packed)) virtio_gpu_resource_create_2d_t;

typedef struct {
    uint64_t addr;
    uint32_t length;
    uint32_t padding;
} __attribute__((packed)) virtio_gpu_mem_entry_t;

typedef struct {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t resource_id;
    uint32_t nr_entries;
    virtio_gpu_mem_entry_t entry;   /* this driver attaches one contiguous run */
} __attribute__((packed)) virtio_gpu_attach_backing_1_t;

typedef struct {
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_rect_t r;
    uint32_t scanout_id;
    uint32_t resource_id;
} __attribute__((packed)) virtio_gpu_set_scanout_t;

typedef struct {
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_rect_t r;
    uint32_t resource_id;
    uint32_t padding;
} __attribute__((packed)) virtio_gpu_resource_flush_t;

typedef struct {
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_rect_t r;
    uint64_t offset;
    uint32_t resource_id;
    uint32_t padding;
} __attribute__((packed)) virtio_gpu_transfer_to_host_2d_t;

/**
 * virtio_gpu_resource_bytes - Bytes of a B8G8R8X8 resource of @w x @h.
 * Returns 0 when either side is 0 or above VIRTIO_GPU_MAX_DIM, or the
 * result is above VIRTIO_GPU_MAX_RESOURCE_BYTES (64-bit arithmetic).
 */
uint64_t virtio_gpu_resource_bytes(uint32_t w, uint32_t h);

/**
 * virtio_gpu_rect_in_resource - Check @r lies inside a @w x @h resource and
 * is not empty (64-bit arithmetic). Returns 1 or 0.
 */
int virtio_gpu_rect_in_resource(const virtio_gpu_rect_t *r, uint32_t w, uint32_t h);

/*
 * Encoders. Each writes one request into @buf (@cap bytes) and returns its
 * length, or 0 when an argument is invalid: NULL buffer, @cap too small,
 * resource id 0, a size virtio_gpu_resource_bytes rejects, or a rectangle
 * outside the resource (@res_w x @res_h). Nothing invalid reaches the device.
 */
uint32_t virtio_gpu_encode_resource_create_2d(void *buf, uint32_t cap, uint32_t resource_id,
                                              uint32_t w, uint32_t h);
/* @addr, @length: one contiguous, page-aligned run of at least the resource size */
uint32_t virtio_gpu_encode_attach_backing(void *buf, uint32_t cap, uint32_t resource_id,
                                          uint64_t addr, uint32_t length,
                                          uint32_t res_w, uint32_t res_h);
uint32_t virtio_gpu_encode_set_scanout(void *buf, uint32_t cap, uint32_t scanout_id,
                                       uint32_t resource_id, const virtio_gpu_rect_t *r,
                                       uint32_t res_w, uint32_t res_h);
/* The backing has a stride of res_w * 4, so offset = (y * res_w + x) * 4 */
uint32_t virtio_gpu_encode_transfer_to_host_2d(void *buf, uint32_t cap, uint32_t resource_id,
                                               const virtio_gpu_rect_t *r,
                                               uint32_t res_w, uint32_t res_h);
uint32_t virtio_gpu_encode_resource_flush(void *buf, uint32_t cap, uint32_t resource_id,
                                          const virtio_gpu_rect_t *r,
                                          uint32_t res_w, uint32_t res_h);

/**
 * virtio_gpu_check_nodata - Validate the response to a 2D command.
 * Returns VIRTIO_OK for OK_NODATA, VIRTIO_E_RESP_SHORT, VIRTIO_E_RESP_ERR
 * for an error response, or VIRTIO_E_RESP_TYPE for anything else.
 */
int virtio_gpu_check_nodata(const void *resp, uint32_t len);

/**
 * virtio_gpu_bbox_t - Bounding box of damaged rectangles, [x0,x1) x [y0,y1).
 */
typedef struct {
    uint32_t x0, y0, x1, y1;
    int      empty;
} virtio_gpu_bbox_t;

void virtio_gpu_bbox_reset(virtio_gpu_bbox_t *b);
/* Adds [x0,x1) x [y0,y1); ignores empty or inverted input */
void virtio_gpu_bbox_add(virtio_gpu_bbox_t *b, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1);
/* Returns 1 and fills @r when the box is not empty, else 0 */
int virtio_gpu_bbox_rect(const virtio_gpu_bbox_t *b, virtio_gpu_rect_t *r);

/* ============ virtio-gpu cursor (spec 5.7.6.10, phase G3.3) ============ */

#define VIRTIO_GPU_CMD_UPDATE_CURSOR            0x0300
#define VIRTIO_GPU_CMD_MOVE_CURSOR              0x0301

/* B8G8R8A8: bytes B, G, R, A = 0xAARRGGBB words, straight (not premultiplied) alpha */
#define VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM        1

/* Cursor resources are 64 x 64 (QEMU's cursor plane is exactly that size) */
#define VIRTIO_GPU_CURSOR_DIM                   64u

typedef struct {
    uint32_t scanout_id;
    uint32_t x;
    uint32_t y;
    uint32_t padding;
} __attribute__((packed)) virtio_gpu_cursor_pos_t;

typedef struct {
    virtio_gpu_ctrl_hdr_t   hdr;
    virtio_gpu_cursor_pos_t pos;
    uint32_t resource_id;   /* 0 = hide */
    uint32_t hot_x;
    uint32_t hot_y;
    uint32_t padding;
} __attribute__((packed)) virtio_gpu_update_cursor_t;

/**
 * virtio_gpu_encode_resource_create_2d_format - RESOURCE_CREATE_2D with an
 * explicit @format (B8G8R8X8 or B8G8R8A8 only). Same checks as
 * virtio_gpu_encode_resource_create_2d, which uses B8G8R8X8.
 */
uint32_t virtio_gpu_encode_resource_create_2d_format(void *buf, uint32_t cap, uint32_t resource_id,
                                                     uint32_t format, uint32_t w, uint32_t h);

/**
 * virtio_gpu_encode_cursor - One cursor-queue request.
 * @type:        VIRTIO_GPU_CMD_UPDATE_CURSOR or VIRTIO_GPU_CMD_MOVE_CURSOR
 * @x, @y:       pointer position on the scanout (the hot spot goes there)
 * @resource_id: the cursor resource, or 0 to hide it. MOVE_CURSOR carries it
 *               too: QEMU takes visibility from it on every command.
 * @hot_x/hot_y: hot spot inside the 64 x 64 resource (UPDATE_CURSOR; must be
 *               below VIRTIO_GPU_CURSOR_DIM for either type)
 * Returns the request length, or 0 for a NULL buffer, @cap too small, an
 * unknown type, @scanout_id >= VIRTIO_GPU_MAX_SCANOUTS, a position above
 * VIRTIO_GPU_MAX_DIM, or a hot spot outside the resource.
 */
uint32_t virtio_gpu_encode_cursor(void *buf, uint32_t cap, uint32_t type, uint32_t scanout_id,
                                  uint32_t x, uint32_t y, uint32_t resource_id,
                                  uint32_t hot_x, uint32_t hot_y);

/**
 * virtio_strerror - Short description of a VIRTIO_E_* code (never NULL).
 */
const char *virtio_strerror(int err);

#endif /* NEOLYX_VIRTIO_PROTO_H */
