#ifndef ASB_PROTOCOL_H
#define ASB_PROTOCOL_H

#include <stdint.h>

#define INPUT_MAGIC           0x4E495341u /* ASIN, little-endian */
#define INPUT_READY_MAGIC     0x59445249u /* IRDY */
#define INPUT_MOUSE_MOVE      0
#define INPUT_MOUSE_BUTTON    1
#define INPUT_MOUSE_WHEEL     2
#define INPUT_KEY             3
#define INPUT_KEYBOARD_QUERY  4
#define INPUT_KEYBOARD_REPLY  5
#define INPUT_KEY_PHYSICAL    6
#define INPUT_KEYBOARD_VERSION 2
#define INPUT_MOUSE_QUERY     7
#define INPUT_MOUSE_REPLY     8
#define INPUT_MOUSE_RELATIVE  9
#define INPUT_MOUSE_POSITION_QUERY 10
#define INPUT_MOUSE_POSITION_REPLY 11
#define INPUT_UNICODE          12
#define INPUT_MOUSE_CAPABILITIES 13 /* host to Windows helper, param1 = supported reply flags, no reply */
/* Viewer click starting capture. param1 is the zero based display index.
   An older helper ignores this hint and still receives the ordinary move. */
#define INPUT_MOUSE_FOCUS     14
#define INPUT_MOUSE_VERSION   1
#define INPUT_MOUSE_NORMALIZED_VERSION 2
#define INPUT_MOUSE_DISPLAY_VERSION 3
#define INPUT_MOUSE_DISPLAY_SHIFT 8
/* Bits of a MOUSE_QUERY id (param2) from the input router: the router's
   queries set the top bit; a hand over of control also sets HANDOFF, which a
   barrier after an automation action leaves clear. */
#define INPUT_MOUSE_QUERY_ROUTER  0x80000000u
#define INPUT_MOUSE_QUERY_HANDOFF 0x40000000u
#define INPUT_MOUSE_QUERY_SEQUENCE 0x3FFFFFFFu
/* Version 3 or a version 2 router advertising this capability understands this
   barrier reply flag in param3. A legacy router ignores it, so the helper
   ends that connection instead of acknowledging a withheld action. */
#define INPUT_MOUSE_REPLY_WITHHELD 1u
/* With WITHHELD, to a version 3 router or one advertising this capability:
   a button release the guest refused is still outstanding after the
   helper's retry, so the button may still be down. */
#define INPUT_MOUSE_REPLY_UNRELEASED 2u
#define INPUT_MOUSE_NORMALIZED 1u
/* POSITION_QUERY param3 (mouse version 3): the position on the asked display
   only, INT32_MIN when the helper cannot find that display, with no fallback
   to the desktop origin for display 1. */
#define INPUT_MOUSE_POSITION_EXACT 1u
#define INPUT_MOUSE_ABSOLUTE_MAX 65535u

#define INPUT_BTN_LEFT        0
#define INPUT_BTN_RIGHT       1
#define INPUT_BTN_MIDDLE      2
#define INPUT_KEY_EXTENDED    1
#define INPUT_KEY_UP          2

/* All packets are 20 little-endian bytes, following the IRDY greeting.
 * QUERY/REPLY: param1 = keyboard version, param2 = echoed request ID, param3 = 0.
 * Without a matching reply, senders retain INPUT_KEY's legacy VK semantics.
 * KEY_PHYSICAL: param2 = set-1 make byte, EXTENDED = E0, UP = release.
 * With scan zero only, param1 identifies a Windows VK non-text function key
 * (Pause/Break, Print Screen, Sleep, or browser/media/launch keys).
 * MOUSE_QUERY/REPLY: param1 = mouse version, param2 = echoed request ID, param3 = 0.
 * Without a matching mouse reply, senders retain absolute mouse movement.
 * MOUSE_RELATIVE: param1/param2 = signed int32 X/Y deltas, param3 = 0.
 * POSITION_QUERY: param1 = request ID, param2/param3 = 0 (see below for
 * version 3's display index and INPUT_MOUSE_POSITION_EXACT).
 * POSITION_REPLY: param1/param2 = physical guest-screen X/Y, param3 = request ID.
 * Both coordinates are INT32_MIN if the cursor position cannot be read.
 * Mouse version 3 (DISPLAY) adds the display index (0 is display 1): a
 * normalized MOUSE_MOVE carries it in param3 bits 8 to 15, and POSITION_QUERY
 * carries it in param2; POSITION_REPLY is then relative to that display's
 * top left corner. Every MOUSE_QUERY sets the version, so all of a host's
 * queries offer the same one.
 */
#pragma pack(push, 1)
typedef struct {
    uint32_t magic;
    uint32_t type;
    uint32_t param1;
    uint32_t param2;
    uint32_t param3;
} InputPacket;
#pragma pack(pop)

#define DISPLAY_GPU_MAGIC     0x50475341u
#define DISPLAY_GPU_VERSION   3
#define DISPLAY_GPU_QUERY     1
#define DISPLAY_GPU_CAPS      2
#define DISPLAY_GPU_OFFER     3
#define DISPLAY_GPU_READY     4
#define DISPLAY_GPU_RESIZE    5
#define DISPLAY_GPU_RESIZED   6
#define DISPLAY_GPU_SNAPSHOT  7
#define DISPLAY_GPU_SLOTS     3
#define DISPLAY_GPU_CAP_RESIZE 1u
#define DISPLAY_GPU_CAP_IVSHMEM 2u
#define DISPLAY_GPU_CAP_FENCE 4u
#define DISPLAY_GPU_CAP_REFRESH 8u
#define DISPLAY_GPU_CAP_SNAPSHOT 16u
#define DISPLAY_GPU_COLOR_PQ 32u
#define DISPLAY_GPU_CAP_SCRGB 64u
#define DISPLAY_GPU_FENCE_SLOTS (DISPLAY_GPU_SLOTS * 2)
#define DISPLAY_SIZE_GUEST    0u
#define DISPLAY_SIZE_WINDOW   1u
#define DISPLAY_MIN_WIDTH     1024u
#define DISPLAY_MIN_HEIGHT    768u
#define DISPLAY_MAX_WIDTH     7680u
#define DISPLAY_MAX_HEIGHT    4320u
#define DISPLAY_MIN_REFRESH   24u
#define DISPLAY_MAX_REFRESH   120u

static inline int display_size_valid(unsigned width, unsigned height)
{
    return (width == 1280 && height == 720) ||
        (width >= DISPLAY_MIN_WIDTH && width <= DISPLAY_MAX_WIDTH &&
         height >= DISPLAY_MIN_HEIGHT && height <= DISPLAY_MAX_HEIGHT);
}

/* Display control (Add Display): host <-> guest display driver on channel
 * ASB_CH_DISPLAY_CONTROL. The host sends HELLO on connecting; the driver
 * answers STATE (index = number of displays it supports, status = bit mask of
 * the display indexes that are plugged in, width = bit mask of the display
 * indexes it is asked to have, which differs from status while a plug or a
 * removal is still being retried). STATE height marks slots in transition:
 * keep tracking their presence but wait to open new windows for them.
 * PLUG asks for display `index`
 * including display 0 at width x height @ refresh. UNPLUG (extras only)
 * takes it away. RESULT reports creation or removal (0), adoption at the
 * existing mode (DISPLAY_CONTROL_ADOPTED), or a failing NTSTATUS,
 * and then a fresh STATE. The open connection is the host's presence: when it
 * closes, the driver unplugs every extra display after a short grace period. */
#define DISPLAY_CONTROL_MAGIC   0x43445341u /* ASDC */
#define DISPLAY_CONTROL_VERSION 2u
#define DISPLAY_CONTROL_HELLO   1u
#define DISPLAY_CONTROL_STATE   2u
#define DISPLAY_CONTROL_PLUG    3u
#define DISPLAY_CONTROL_UNPLUG  4u
#define DISPLAY_CONTROL_RESULT  5u
#define DISPLAY_CONTROL_BOOT    6u /* primary only, ignored after the first PLUG */
#define DISPLAY_CONTROL_ADOPTED 1u

#pragma pack(push, 1)
typedef struct {
    uint32_t magic;
    uint32_t type;
    uint32_t version;
    uint32_t index;
    uint32_t width;
    uint32_t height;
    uint32_t refresh;
    uint32_t status;
} DisplayControlPacket;
#pragma pack(pop)

#pragma pack(push, 1)
typedef struct {
    uint32_t magic;
    uint32_t type;
    uint64_t session;
    uint64_t handle;
    uint64_t reserved;
    uint32_t process_id;
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint32_t vendor_id;
    uint32_t device_id;
    uint32_t status;
    uint32_t version;
    uint32_t slot;
} DisplayGpuPacket;
#pragma pack(pop)

#endif
