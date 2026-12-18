/*++

Module Name:

    vdd.h

Abstract:

    AppSandbox Virtual Display Driver. Each Hyper-V connector advertises
    the resolution supplied by the host and streams its own framebuffer.

Environment:

    Windows User-Mode Driver Framework 2

--*/

#pragma once

#include <winsock2.h>   /* must precede windows.h */
#define NOMINMAX
#include <windows.h>
#include <bugcodes.h>
#include <wudfwdm.h>
#include <wdf.h>
#include <IddCx.h>

#include <dxgi1_5.h>
#include <d3d11_2.h>
#include <avrt.h>
#include "screenshot.h"

#include "Trace.h"
#include "../transport/asb_transport.h"   /* AsbConn — host connection (AF_HYPERV on PC, ivshmem on Mac) */
#include "../../src/core/protocol.h"
#include "../transport/asb_automation.h"

/* ============================================================================
 *  Display constants
 * ============================================================================ */
#define VDD_WIDTH            1920
#define VDD_HEIGHT           1080
#define VDD_BPP              4          /* BGRA 8-bit */
#define VDD_STRIDE           (VDD_WIDTH * VDD_BPP)
#define VDD_PIXEL_BYTES      (VDD_STRIDE * VDD_HEIGHT)
#define VDD_MAX_DIRTY_RECTS  64

/* ============================================================================
 *  Wire protocol: ASFR frame header (sent over HvSocket to host)
 *  Must match FrameHeader in vm_display_idd.c
 * ============================================================================ */
#define VDD_FRAME_MAGIC     0x52465341  /* "ASFR" little-endian */

#pragma pack(push, 1)
typedef struct _VDD_WIRE_FRAME_HEADER {
    UINT32  magic;              /* VDD_FRAME_MAGIC */
    UINT32  width;
    UINT32  height;
    UINT32  stride;
    UINT64  frame_seq;
    UINT32  dirty_rect_count;   /* 0 = full frame */
} VDD_WIRE_FRAME_HEADER;

/* Wire protocol: ASCR cursor update (sent over HvSocket to host)
 * Must match CursorHeader in vm_display_idd.c */
#define VDD_CURSOR_MAGIC    0x52435341  /* "ASCR" little-endian */

typedef struct _VDD_WIRE_CURSOR_HEADER {
    UINT32  magic;              /* VDD_CURSOR_MAGIC */
    INT32   x;                  /* cursor position X (can be negative) */
    INT32   y;                  /* cursor position Y (can be negative) */
    UINT32  visible;            /* 0 = hidden, 1 = visible */
    UINT32  shape_updated;      /* 0 = position only, 1 = shape data follows */
    UINT32  shape_id;           /* monotonic shape identifier */
    UINT32  width;              /* cursor width in pixels */
    UINT32  height;             /* cursor height in pixels */
    UINT32  pitch;              /* row pitch in bytes */
    UINT32  xhot;               /* hotspot X */
    UINT32  yhot;               /* hotspot Y */
    UINT32  cursor_type;        /* 1=MASKED_COLOR, 2=ALPHA */
    UINT32  shape_data_size;    /* bytes of shape data following header (0 if !shape_updated) */
} VDD_WIRE_CURSOR_HEADER;
#pragma pack(pop)

/* ============================================================================
 *  Supported resolutions and refresh rates (single mode for this driver)
 * ============================================================================ */
struct ResolutionEntry {
    UINT width = 0;
    UINT height = 0;
    UINT refresh = 60;
};

static const ResolutionEntry g_SupportedResolutions[] = {
    { 1920, 1080 },
    { 1024, 768 },
    { 1280, 720 },
    { 1280, 800 },
    { 1280, 1024 },
    { 1366, 768 },
    { 1440, 900 },
    { 1600, 900 },
    { 1680, 1050 },
    { 1920, 1200 },
    { 2560, 1440 },
    { 2560, 1600 },
    { 3440, 1440 },
    { 3840, 2160 },
    { 5120, 1440 },
    { 5120, 2880 },
    { 7680, 4320 },
    /* Portrait, for a display turned on its side. */
    { 1050, 1680 },
    { 1080, 1920 },
    { 1200, 1920 },
    { 1440, 2560 },
    { 1600, 2560 },
    { 2160, 3840 },
};

static const UINT g_NumResolutions = ARRAYSIZE(g_SupportedResolutions);
static const UINT VDD_MAX_MODES = 2 * g_NumResolutions + 3;
static const UINT VDD_EDID_BYTES = 128 * (2 + (VDD_MAX_MODES + 4) / 5);

struct RefreshRateEntry {
    UINT numerator;
    UINT denominator;
};

static const RefreshRateEntry g_SupportedRefreshRates[] = {
    { 60, 1 },
};

static const UINT g_NumRefreshRates = ARRAYSIZE(g_SupportedRefreshRates);

/* ============================================================================
 *  EDID - 128-byte block
 *
 *  Manufacturer: "ASB" (AppSandBox)
 *  Descriptor:   1920x1080 @ 60 Hz, 8-bit
 *  Checksum byte 127 is a placeholder - patched at runtime.
 * ============================================================================ */
static const BYTE VDD_EDID[] = {
    /* Header (bytes 0-7) */
    0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00,

    /* Manufacturer "ASB" = 0x06 0x62  (5-bit packed: A=1,S=19,B=2) */
    /* Product code 0x0001, serial 0x00000001 */
    0x06, 0x62, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00,

    /* Week 1, year 2024 (offset from 1990 = 34 = 0x22) */
    0x01, 0x22,

    /* EDID version 1.4 */
    0x01, 0x04,

    /* Digital input, 8-bit color depth, DisplayPort */
    0xA5,

    /* 53cm x 30cm (approx 24" diagonal for 1920x1080) */
    0x35, 0x1E,

    /* Gamma 2.2 (value = (gamma*100)-100 = 120 = 0x78) */
    0x78,

    /* Supported features: RGB color, preferred timing in DTD1 */
    0x22,

    /* Chromaticity coordinates (standard sRGB-ish values) */
    0xFC, 0x81, 0xA4, 0x55, 0x4D, 0x9D, 0x25, 0x12, 0x50, 0x54,

    /* Established timings */
    0x00, 0x00, 0x00,

    /* Standard timings (unused, filled with 0x01 0x01) */
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,

    /* Detailed Timing Descriptor #1: 1920x1080 @ 60Hz */
    0x02, 0x3A, 0x80, 0x18, 0x71, 0x38, 0x2D, 0x40,
    0x58, 0x2C, 0x45, 0x00, 0x12, 0x2C, 0x21, 0x00,
    0x00, 0x1E,

    /* Descriptor #2: Monitor name "AppSandboxVDD" */
    0x00, 0x00, 0x00, 0xFC, 0x00,
    'A', 'p', 'p', 'S', 'a', 'n', 'd', 'b', 'o', 'x', 'V', 'D', 'D',

    /* Descriptor #3: Monitor range limits */
    0x00, 0x00, 0x00, 0xFD, 0x00,
    0x38, 0x4C, 0x1E, 0x51, 0x11, 0x00, 0x0A,
    0x20, 0x20, 0x20, 0x20, 0x20, 0x20,

    /* Descriptor #4: Dummy (zero) */
    0x00, 0x00, 0x00, 0x10, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00,

    /* Extension block count */
    0x00,

    /* Checksum placeholder - computed at runtime */
    0x00
};

/* ============================================================================
 *  Swap chain processor state (heap-allocated per AssignSwapChain)
 * ============================================================================ */
typedef struct _VDD_GPU_SLOT {
    ID3D11Texture2D*     pTexture;
    IDXGIKeyedMutex*     pMutex;
    HANDLE              hTexture;
    BOOL                bOfferSeen;
    UINT64              sequence;
} VDD_GPU_SLOT;

typedef struct _VDD_SWAP_PROC {
    struct _VDD_DISPLAY* pOwner;
    UINT                width;
    UINT                height;
    UINT                stride;
    DXGI_FORMAT         format;
    UINT                outputRange;
    IDDCX_SWAPCHAIN     hSwapChain;
    HANDLE              hAvailableEvent;    /* from pInArgs->hNextSurfaceAvailable */
    HANDLE              hTerminateEvent;
    HANDLE              hThread;

    /* Non-owning pointers to cached D3D11 device (owned by VDD_DEVICE_CONTEXT).
       The device is cached across swap chain transitions to avoid destroying it
       during IddCx teardown to avoid re-creation overhead. */
    ID3D11Device*       pDevice;
    ID3D11DeviceContext* pDeviceContext;

    /* Staging texture for CPU readback (owned, per-swap-chain) */
    ID3D11Texture2D*    pStagingTex;

    /* Host connection via asb_transport — AF_HYPERV HvSocket on a Windows host, ivshmem stream
       slot on a macOS host. One emit path, two backends. */
    UINT64              desktopFrameSeq;
    AsbVddScreenshot    screenshot;

    HANDLE              hNetworkThread;     /* listener/accept thread */
    AsbConn * volatile  hClientConn;        /* active client, owned by swap chain thread */
    AsbConn * volatile  hPendingConn;       /* new client from network thread, picked up by swap chain */
    volatile BOOL       bStopNetwork;
    UINT64              frameSeq;

    VDD_GPU_SLOT        gpuSlots[DISPLAY_GPU_SLOTS];
    ID3D11Texture2D*     pGpuPendingTex;
    BOOL                bGpuPendingFrame;
    ULONGLONG           gpuBlockedSince;
    UINT64              gpuSession;
    UINT                gpuNextSlot;
    UINT                gpuLastSlot;
    BOOL                bGpuPoolReady;
    BOOL                bGpuPoolFailed;
    BOOL                bGpuCapsSent;
    BOOL                bGpuPresented;
    BOOL                bGpuHasFrame;
    BOOL                bGpuSourceKnown;
    BOOL                bGpuSourceCompatible;
    BOOL                gpuTextureSupported;
    BOOL                gpuResizeSupported;
    BOOL                gpuScreenshotSupported;
    BOOL                gpuModeNotified;
    DisplayGpuPacket    gpuControl;
    UINT                gpuControlBytes;
    HANDLE              hGpuIoThread;
    HANDLE              hGpuIoWake;
    HANDLE              hGpuIoStop;
    AsbConn*            hGpuIoConn;
    volatile LONG       gpuIoFailed;
    SRWLOCK             gpuCursorLock;
    BYTE*               pGpuCursorPacket;
    UINT                gpuCursorBytes;
    BOOL                bGpuCursorPending;

    /* Hardware cursor */
    IDDCX_MONITOR       hMonitor;           /* needed for QueryHardwareCursor */
    HANDLE              hCursorEvent;       /* signaled when cursor data changes */
    PBYTE               pCursorShapeBuffer; /* buffer for cursor bitmap */
    UINT                cursorBufSize;      /* size of pCursorShapeBuffer (2x for MASKED_COLOR) */
    DWORD               lastShapeId;        /* last received shape ID */
} VDD_SWAP_PROC;

/* ============================================================================
 *  Display: one monitor of the adapter. Display 0 stays after its first plug; the
 *  host plugs and unplugs displays 1 to VDD_MAX_DISPLAYS - 1 (Add Display).
 *  Each has its own monitor, swap chain processor, D3D device, frame channel,
 *  work item and recovery timer.
 * ============================================================================ */
#define VDD_MAX_DISPLAYS     ASB_DISPLAY_MAX

typedef struct _VDD_DISPLAY {
    struct _VDD_DEVICE_CONTEXT* pDevice;
    UINT                index;              /* 0 to VDD_MAX_DISPLAYS - 1; also the connector index */
    int                 channel;            /* frame channel: ASB_DISPLAY_CHANNEL(index) */
    volatile LONG       plugged;            /* wanted by the host; always 1 for display 0 */
    UINT                plugWidth;          /* requested width, zero until configured */
    UINT                plugHeight;
    UINT                plugRefresh;
    BOOL                plugReplyPending;   /* under swapLock: PLUG awaiting a stable monitor */
    BOOL                unplugReplyPending; /* under swapLock: UNPLUG of a monitor still arriving, awaiting its RESULT */
    UINT64              plugRevision;       /* invalidated by another request or connection */
    IDDCX_MONITOR       hMonitor;
    BOOL                departing;          /* under swapLock: its monitor's departure is under way; still present */
    BOOL                arriving;           /* under swapLock: its monitor is being attached; present already */
    VDD_SWAP_PROC*      pSwapProc;          /* Active swap chain processor */

    /* Cached D3D11 device — persists across swap chain transitions.
       Kept alive here so that WdfObjectDelete's IddCx teardown never triggers
       destruction of the D3D device (which crashes WUDFHost.exe). */
    ID3D11Device*       pCachedDevice;
    ID3D11DeviceContext* pCachedCtx;
    LUID                cachedDeviceLuid;

    GUID                monitorContainerId;
    SRWLOCK             swapLock;
    SRWLOCK             displayLock;
    SRWLOCK             displayWorkLock;
    WDFWORKITEM         hDisplayWork;
    DisplayGpuPacket    displayRequest;
    UINT64              gpuModeSession;
    volatile LONG       gpuModes;
    volatile LONG       fullModes;
    volatile LONG       reconfiguring;
    volatile LONG       directHdrSupported;
    volatile LONG       directRefreshSupported;
    BOOL                swapChanging;

    /* Recovery: if no AssignSwapChain arrives within 5s of Unassign,
       depart and re-arrive the monitor to force DWM re-engagement.
       Uses a WDF timer so the callback runs on a proper WDF thread
       (IddCx APIs crash when called from raw CreateThread threads). */
    WDFTIMER            hRecoveryTimer;
} VDD_DISPLAY;

/* ============================================================================
 *  Device context (heap-allocated, stored via IndirectDeviceContextWrapper)
 * ============================================================================ */
typedef struct _VDD_DEVICE_CONTEXT {
    WDFDEVICE           wdfDevice;
    IDDCX_ADAPTER       hAdapter;
    volatile LONG       stopping;
    BOOL                hdrSupported;
    VDD_DISPLAY         display[VDD_MAX_DISPLAYS];

    /* Display control (Add Display): a listener thread on
       ASB_CH_DISPLAY_CONTROL serves one host connection at a time. Plug and
       unplug run on each display's work item, a WDF thread. */
    HANDLE              hControlThread;
    volatile LONG       controlStop;
    AsbConn* volatile   hControlConn;
    SRWLOCK             controlSendLock;    /* held while sending on hControlConn */
    SRWLOCK             controlConnLock;    /* held exclusive while hControlConn is set or closed */
} VDD_DEVICE_CONTEXT;

/* ============================================================================
 *  WDF Context Wrappers
 * ============================================================================ */

struct IndirectDeviceContextWrapper
{
    VDD_DEVICE_CONTEXT* pContext;
};

WDF_DECLARE_CONTEXT_TYPE(IndirectDeviceContextWrapper);

struct MonitorContextWrapper
{
    VDD_DISPLAY* pContext;
    ResolutionEntry modes[VDD_MAX_MODES];
    UINT modeCount;
    BOOL matchWindow;
    BOOL hdr;
    volatile LONG outputRange;
    BOOL directRefresh;
};

WDF_DECLARE_CONTEXT_TYPE(MonitorContextWrapper);

struct RecoveryTimerContext
{
    VDD_DISPLAY* pContext;
};

WDF_DECLARE_CONTEXT_TYPE(RecoveryTimerContext);

/* Each display's work item carries its display. */
struct DisplayWorkContext
{
    VDD_DISPLAY* pContext;
};

WDF_DECLARE_CONTEXT_TYPE(DisplayWorkContext);

/* ============================================================================
 *  IddCx Callback declarations
 * ============================================================================ */

extern "C" DRIVER_INITIALIZE DriverEntry;

EVT_WDF_DRIVER_DEVICE_ADD           VddDeviceAdd;
EVT_WDF_DEVICE_D0_ENTRY            VddDeviceD0Entry;
EVT_WDF_DRIVER_UNLOAD              VddDriverUnload;

EVT_IDD_CX_ADAPTER_INIT_FINISHED                   VddAdapterInitFinished;
EVT_IDD_CX_ADAPTER_COMMIT_MODES                    VddAdapterCommitModes;
EVT_IDD_CX_ADAPTER_COMMIT_MODES2                   VddAdapterCommitModes2;

EVT_IDD_CX_PARSE_MONITOR_DESCRIPTION               VddParseMonitorDescription;
EVT_IDD_CX_PARSE_MONITOR_DESCRIPTION2              VddParseMonitorDescription2;
EVT_IDD_CX_MONITOR_GET_DEFAULT_DESCRIPTION_MODES   VddMonitorGetDefaultModes;
EVT_IDD_CX_MONITOR_QUERY_TARGET_MODES              VddMonitorQueryTargetModes;
EVT_IDD_CX_MONITOR_QUERY_TARGET_MODES2             VddMonitorQueryTargetModes2;

EVT_IDD_CX_MONITOR_ASSIGN_SWAPCHAIN                VddMonitorAssignSwapChain;
EVT_IDD_CX_MONITOR_UNASSIGN_SWAPCHAIN              VddMonitorUnassignSwapChain;

EVT_IDD_CX_ADAPTER_QUERY_TARGET_INFO               VddAdapterQueryTargetInfo;
EVT_IDD_CX_MONITOR_SET_DEFAULT_HDR_METADATA        VddMonitorSetDefaultHdrMetadata;
EVT_IDD_CX_MONITOR_SET_GAMMA_RAMP                  VddMonitorSetGammaRamp;
