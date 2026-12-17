/*++

Module Name:

    vdd.cpp

Abstract:

    AppSandbox Virtual Display Driver - virtual monitors with
    direct HvSocket frame transport to the host (no agent middleman).

    IddCx lifecycle:
    - DllMain
    - DriverEntry with WDF_OBJECT_ATTRIBUTES_INIT + EvtDriverUnload
    - DeviceAdd with PnP callbacks, IddCx config, EvtCleanupCallback,
      heap-allocated context (IndirectDeviceContextWrapper)
    - D0Entry -> InitAdapter (context type on adapter object)
    - AdapterInitFinished -> FinishInit -> display control
    - ParseMonitorDescription, GetDefaultModes, QueryTargetModes
    - AssignSwapChain with direct HvSocket frame transport to host
    - UnassignSwapChain with cleanup

Environment:

    Windows User-Mode Driver Framework 2

--*/

#include "vdd.h"
#include "../agent/display_settings.h"

#include <stdlib.h>  /* malloc, free */
#include <stdarg.h>  /* va_list, va_start, va_end */
#include <stdio.h>   /* _snprintf, _vsnprintf */
#include <cfgmgr32.h> /* CM_Locate_DevNode, CM_Disable_DevNode */
#include <d3dkmthk.h>  /* D3DKMTSetProcessSchedulingPriorityClass */
#include <setupapi.h>  /* SetupDiGetClassDevs, SetupDiEnumDeviceInfo */
#include "../transport/asb_transport.h"  /* ivshmem frame channel (Windows-VMs-on-Mac path only) */

/* ========================================================================= */
/*  File-based logging (persists across crashes, no debugger needed)         */
/* ========================================================================= */

#define VDD_LOG_PATH L"C:\\ProgramData\\AppSandboxVDD.log"

static void VddLog(const char* fmt, ...)
{
    HANDLE hFile = CreateFileW(VDD_LOG_PATH, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE)
        return;

    /* Timestamp */
    SYSTEMTIME sysTime;
    GetLocalTime(&sysTime);
    char buf[2048];
    int pos = sprintf_s(buf, sizeof(buf), "[%04d-%02d-%02d %02d:%02d:%02d.%03d] ",
                        sysTime.wYear, sysTime.wMonth, sysTime.wDay,
                        sysTime.wHour, sysTime.wMinute, sysTime.wSecond, sysTime.wMilliseconds);
    if (pos < 0) pos = 0;

    /* Format message */
    va_list args;
    va_start(args, fmt);
    int added = vsprintf_s(buf + pos, sizeof(buf) - (size_t)pos - 4, fmt, args);
    va_end(args);
    if (added > 0) pos += added;

    buf[pos++] = '\r';
    buf[pos++] = '\n';

    DWORD written;
    WriteFile(hFile, buf, (DWORD)pos, &written, NULL);
    FlushFileBuffers(hFile);
    CloseHandle(hFile);

    /* Also send to debug output for good measure */
    buf[pos - 2] = '\n';
    buf[pos - 1] = '\0';
    OutputDebugStringA(buf);
}

/* ========================================================================= */
/*  EDID with computed checksum                                              */
/* ========================================================================= */

static void VddChecksum(BYTE* data, UINT size)
{
    BYTE sum = 0;
    for (UINT i = 0; i + 1 < size; ++i) sum += data[i];
    data[size - 1] = (BYTE)(0 - sum);
}

static void VddWrite16(BYTE* data, UINT value)
{
    data[0] = (BYTE)value;
    data[1] = (BYTE)(value >> 8);
}

static UINT VddBuildEdid(BYTE* edid, const ResolutionEntry* modes, UINT count, BOOL hdr,
    UINT display = 0)
{
    UINT blocks = (count + 4) / 5;
    UINT width = modes[0].width, height = modes[0].height;
    UINT clock = (UINT)((UINT64)(width + 160) * (height + 30) * modes[0].refresh / 10000);
    ZeroMemory(edid, VDD_EDID_BYTES);
    memcpy(edid, VDD_EDID, sizeof(VDD_EDID));
    /* Display N (index N - 1) has product code N and serial number N, so the
       guest can tell the monitors apart; display 1 keeps 0x0001 and 1. */
    VddWrite16(edid + 10, 1 + display);
    VddWrite16(edid + 12, 1 + display);
    BYTE* dtd = edid + 54;
    ZeroMemory(dtd, 18);
    if (width <= 4095 && height <= 4095 && clock <= 65535) {
        VddWrite16(dtd, clock);
        dtd[2] = (BYTE)width;
        dtd[3] = 160;
        dtd[4] = (BYTE)((width >> 8) << 4);
        dtd[5] = (BYTE)height;
        dtd[6] = 30;
        dtd[7] = (BYTE)((height >> 8) << 4);
        dtd[8] = 48;
        dtd[9] = 32;
        dtd[10] = 0x35;
        dtd[17] = 0x1e;
    } else {
        dtd[3] = 0x10;
        edid[24] &= ~2;
    }
    if (hdr) {
        static const BYTE chromaticity[] = { 0x78, 0xb1, 181, 74, 43, 204, 33, 11, 80, 84 };
        static const BYTE cta[] = {
            0x02, 0x03, 18, 0,
            0xe2, 0x00, 0x40,
            0xe3, 0x05, 0x80, 0,
            0xe6, 0x06, 0x05, 0x01, 138, 96, 5
        };
        edid[20] = (edid[20] & 0x8f) | 0x30;
        edid[24] &= ~4;
        memcpy(edid + 25, chromaticity, sizeof(chromaticity));
        BYTE* ext = edid + (blocks + 1) * 128;
        memcpy(ext, cta, sizeof(cta));
        VddChecksum(ext, 128);
    }
    edid[126] = (BYTE)(blocks + (hdr ? 1 : 0));
    VddChecksum(edid, 128);
    for (UINT block = 0, index = 0; block < blocks; ++block) {
        BYTE* ext = edid + (block + 1) * 128;
        UINT entries = min(5u, count - index);
        ext[0] = 0x70;
        ext[1] = 0x13;
        ext[2] = (BYTE)(3 + entries * 20);
        ext[3] = block ? 0 : 3;
        ext[4] = block ? 0 : (BYTE)(blocks - 1);
        ext[5] = 3;
        ext[7] = (BYTE)(entries * 20);
        for (UINT n = 0; n < entries; ++n, ++index) {
            BYTE* timing = ext + 8 + n * 20;
            width = modes[index].width;
            height = modes[index].height;
            clock = (UINT)((UINT64)(width + 160) * (height + 30) * modes[index].refresh / 10000) - 1;
            VddWrite16(timing, clock);
            timing[2] = (BYTE)(clock >> 16);
            timing[3] = index ? 0 : 0x80;
            VddWrite16(timing + 4, width - 1);
            VddWrite16(timing + 6, 159);
            VddWrite16(timing + 8, 47);
            VddWrite16(timing + 10, 31);
            VddWrite16(timing + 12, height - 1);
            VddWrite16(timing + 14, 29);
            VddWrite16(timing + 16, 2);
            VddWrite16(timing + 18, 4);
        }
        VddChecksum(ext + 1, 5 + ext[2]);
        VddChecksum(ext, 128);
    }
    return (edid[126] + 1) * 128;
}

static UINT VddReadModes(const IDDCX_MONITOR_DESCRIPTION* description, ResolutionEntry* modes,
    BOOL* hdr = NULL)
{
    if (hdr) *hdr = FALSE;
    if (!description->pData || description->DataSize < 256) return 0;
    const BYTE* edid = (const BYTE*)description->pData;
    if ((UINT)(edid[126] + 1) * 128 > description->DataSize) return 0;
    UINT count = 0;
    for (UINT block = 0; block < edid[126]; ++block) {
        const BYTE* ext = edid + (block + 1) * 128;
        if (ext[0] == 0x02 && block + 1 == edid[126]) {
            if (hdr) *hdr = TRUE;
            continue;
        }
        if (ext[0] != 0x70 || ext[5] != 3 || ext[7] > 100 || ext[7] % 20) return 0;
        for (UINT offset = 8; offset < 8u + ext[7]; offset += 20) {
            if (count == VDD_MAX_MODES) return 0;
            UINT width = 1 + ext[offset + 4] + ((UINT)ext[offset + 5] << 8);
            UINT height = 1 + ext[offset + 12] + ((UINT)ext[offset + 13] << 8);
            if (width > DISPLAY_MAX_WIDTH || height > DISPLAY_MAX_HEIGHT) return 0;
            UINT64 clock = 1 + ext[offset] + ((UINT)ext[offset + 1] << 8) + ((UINT)ext[offset + 2] << 16);
            UINT64 pixels = (UINT64)(width + 160) * (height + 30);
            UINT refresh = (UINT)((clock * 10000 + pixels / 2) / pixels);
            if (refresh < DISPLAY_MIN_REFRESH || refresh > DISPLAY_MAX_REFRESH) return 0;
            modes[count++] = { width, height, refresh };
        }
    }
    return count;
}

/* ========================================================================= */
/*  Monitor mode helper                                                      */
/* ========================================================================= */

static void VddCreateMonitorMode(DISPLAYCONFIG_VIDEO_SIGNAL_INFO* sig, UINT vSyncDivider,
    UINT width, UINT height, UINT refresh)
{
    /* totalSize == activeSize, pixelRate = refresh * w * h.
       IddCx validates these relationships; using actual blanking values causes
       STATUS_INVALID_PARAMETER from IddCxMonitorArrival. */
    sig->totalSize.cx                           = width;
    sig->totalSize.cy                           = height;
    sig->activeSize.cx                          = width;
    sig->activeSize.cy                          = height;
    sig->AdditionalSignalInfo.vSyncFreqDivider  = vSyncDivider;
    sig->AdditionalSignalInfo.videoStandard     = 255;
    sig->vSyncFreq.Numerator                    = refresh;
    sig->vSyncFreq.Denominator                  = 1;
    sig->hSyncFreq.Numerator                    = refresh * height;
    sig->hSyncFreq.Denominator                  = 1;
    sig->scanLineOrdering                       = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
    sig->pixelRate                               = (UINT64)refresh * width * height;
}

/* Within the base size 1920x1080, landscape or turned to portrait. */
static BOOL VddBaseSize(UINT width, UINT height)
{
    return (width <= VDD_WIDTH && height <= VDD_HEIGHT) || (width <= VDD_HEIGHT && height <= VDD_WIDTH);
}

static UINT VddTargetResolutions(IDDCX_MONITOR monitor, ResolutionEntry* modes)
{
    MonitorContextWrapper* context = WdfObjectGet_MonitorContextWrapper(monitor);
    if (!asb_transport_is_ivshmem()) {
        modes[0] = context->modes[0];
        return 1;
    }
    BOOL full = InterlockedCompareExchange(&context->pContext->fullModes, 0, 0) != 0;
    BOOL gpu = InterlockedCompareExchange(&context->pContext->gpuModes, 0, 0) != 0 ||
        InterlockedCompareExchange(&context->pContext->directRefreshSupported, 0, 0) != 0;
    UINT count = 0;
    for (UINT i = 0; i < context->modeCount; ++i) {
        ResolutionEntry mode = context->modes[i];
        if (!gpu && mode.refresh > 60) continue;
        if (full || VddBaseSize(mode.width, mode.height))
            modes[count++] = mode;
    }
    if (!count) modes[count++] = { VDD_WIDTH, VDD_HEIGHT };
    return count;
}

static void VddNotifyGpuMode(VDD_SWAP_PROC* proc, BOOL available)
{
    VDD_DISPLAY* ctx = proc->pOwner;
    if (!ctx || !ctx->hDisplayWork || proc->bStopNetwork ||
        InterlockedCompareExchange(&ctx->pDevice->stopping, 0, 0)) return;
    if (!available && InterlockedCompareExchange(&ctx->reconfiguring, 0, 0)) return;
    if (available && !proc->gpuResizeSupported) return;
    if (available) InterlockedExchange(&ctx->reconfiguring, 0);
    AcquireSRWLockExclusive(&ctx->displayLock);
    if (available) ctx->gpuModeSession = proc->gpuSession;
    else if (ctx->gpuModeSession == proc->gpuSession) ctx->gpuModeSession = 0;
    ReleaseSRWLockExclusive(&ctx->displayLock);
    WdfWorkItemEnqueue(ctx->hDisplayWork);
}

/* ========================================================================= */
/*  Host frame transport                                                     */
/*                                                                           */
/*  The frame channel (listen/accept/send on the ch2 service a5b0cafe-0002)  */
/*  goes through asb_transport: asb_listen(ASB_CH_DISPLAY)/asb_accept/       */
/*  asb_send resolve to AF_HYPERV HvSocket on a Windows host and to the      */
/*  ivshmem ch2 stream slot on a macOS host.                                 */
/* ========================================================================= */

/* Send exactly len bytes over the transport. Returns 0 on success, -1 on failure
   (asb_send loops until all bytes are sent on both backends). */
static int VddSendAll(AsbConn* c, const char* data, int len)
{
    return asb_send(c, data, len) == len ? 0 : -1;
}

/* Close a client connection and clear *pc. PC: graceful shutdown(SD_BOTH) then closesocket; ivshmem:
   asb_close marks the slot CLOSING. */
static void VddCloseConn(AsbConn* volatile* pc)
{
    AsbConn* c = *pc;
    if (!c) return;
    {
        unsigned long long s = asb_conn_socket_u64(c);
        if (s != ~0ull) shutdown((SOCKET)s, SD_BOTH);   /* PC only; ivshmem returns ~0 */
    }
    asb_close(c);
    *pc = NULL;
}

/* ========================================================================= */
/*  Network listener thread (accepts host connections over HvSocket)         */
/* ========================================================================= */

/* One-shot transport backend selection (PC AF_HYPERV vs Mac ivshmem). Done off the loader lock
   (in the network thread, never in DllMain) since the ivshmem probe enumerates device interfaces. */
static INIT_ONCE g_transportInit = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK VddTransportInitOnce(PINIT_ONCE once, PVOID parameter, PVOID* context)
{
    UNREFERENCED_PARAMETER(once);
    UNREFERENCED_PARAMETER(parameter);
    UNREFERENCED_PARAMETER(context);
    asb_transport_init();   /* selects ivshmem if the host published the directory, else AF_HYPERV */
    return TRUE;
}
/* Every caller, the network and control threads alike, returns only once the
   backend is selected. */
static void VddEnsureTransportInit(void)
{
    InitOnceExecuteOnce(&g_transportInit, VddTransportInitOnce, NULL, NULL);
}

static DWORD WINAPI VddNetworkThread(LPVOID lpParameter)
{
    VDD_SWAP_PROC* proc = (VDD_SWAP_PROC*)lpParameter;
    AsbListener* l = NULL;

    VddLog("Network: starting");
    VddEnsureTransportInit();
    if (asb_transport_is_ivshmem() && proc->pOwner->hDisplayWork &&
        !InterlockedCompareExchange(&proc->pOwner->pDevice->stopping, 0, 0))
        WdfWorkItemEnqueue(proc->pOwner->hDisplayWork);

    while (!proc->bStopNetwork) {
        /* (Re)create the listener. PC: socket(AF_HYPERV)+bind(ch2 GUID, wildcard)+listen;
           Mac: bind the ivshmem ch2 slot. */
        l = asb_listen(proc->pOwner->channel);
        if (!l) {
            VddLog("Network: asb_listen(ch%d) failed, retrying in 3s (transport=%s)",
                   proc->pOwner->channel, asb_transport_is_ivshmem() ? "ivshmem" : "hyperv");
            for (int w = 0; w < 3000 && !proc->bStopNetwork; w += 500)
                Sleep(500);
            continue;
        }

        VddLog("Network: display %u listening for host connections on ch%d (transport=%s)",
               proc->pOwner->index, proc->pOwner->channel,
               asb_transport_is_ivshmem() ? "ivshmem" : "hyperv");

        int acceptTimeout = asb_transport_is_ivshmem() ? 100 : 1000;
        while (!proc->bStopNetwork) {
            AsbConn* nc = asb_accept(l, acceptTimeout);
            if (!nc)
                continue;

            VddLog("Network: host connected");

            /* If a previous pending connection wasn't picked up yet, close it. */
            {
                AsbConn* old = (AsbConn*)InterlockedExchangePointer(
                    (PVOID volatile*)&proc->hPendingConn, nc);
                if (old) {
                    VddCloseConn(&old);
                    VddLog("Network: replaced unclaimed pending connection");
                }
            }
        } /* end accept loop */

        asb_close_listener(l);
        l = NULL;
    } /* end retry loop */

    /* Close any pending connection. */
    {
        AsbConn* pending = (AsbConn*)InterlockedExchangePointer(
            (PVOID volatile*)&proc->hPendingConn, NULL);
        if (pending) VddCloseConn(&pending);
    }

    if (l) asb_close_listener(l);

    VddLog("Network: stopped");
    return 0;
}

/* ========================================================================= */
/*  D3D11 device — cached in VDD_DEVICE_CONTEXT across swap chain transitions
 *  to avoid destroying the D3D device during IddCx's WdfObjectDelete
 *  teardown (which crashes WUDFHost.exe).                                    */
/* ========================================================================= */

static void VddPreferSoftwareRenderAdapter(IDDCX_ADAPTER adapterObject)
{
#pragma warning(suppress: 4127)
    if (!IDD_IS_FUNCTION_AVAILABLE(IddCxAdapterSetRenderAdapter)) return;
    IDXGIFactory4* factory = NULL;
    IDXGIAdapter1* adapter = NULL;
    DXGI_ADAPTER_DESC1 desc = {};
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (hr == S_OK) hr = factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter));
    if (hr == S_OK) hr = adapter->GetDesc1(&desc);
    if (hr == S_OK) {
        IDARG_IN_ADAPTERSETRENDERADAPTER args = {};
        args.PreferredRenderAdapter = desc.AdapterLuid;
        IddCxAdapterSetRenderAdapter(adapterObject, &args);
    }
    if (adapter) adapter->Release();
    if (factory) factory->Release();
}

static HRESULT VddGetOrCreateD3DDevice(VDD_DISPLAY* ctx, LUID adapterLuid,
                                        ID3D11Device** ppDevice, ID3D11DeviceContext** ppCtx)
{
    /* Check if cached device matches the requested LUID and is still healthy */
    if (ctx->pCachedDevice &&
        ctx->cachedDeviceLuid.HighPart == adapterLuid.HighPart &&
        ctx->cachedDeviceLuid.LowPart == adapterLuid.LowPart)
    {
        HRESULT reason = ctx->pCachedDevice->GetDeviceRemovedReason();
        if (reason == S_OK)
        {
            VddLog("GetOrCreateD3DDevice: reusing cached device (LUID=%08X:%08X)",
                   adapterLuid.HighPart, adapterLuid.LowPart);
            *ppDevice = ctx->pCachedDevice;
            *ppCtx = ctx->pCachedCtx;
            return S_OK;
        }
        VddLog("GetOrCreateD3DDevice: cached device removed (reason=0x%08X), recreating",
               reason);
        ctx->pCachedCtx->Release();
        ctx->pCachedDevice->Release();
        ctx->pCachedDevice = nullptr;
        ctx->pCachedCtx = nullptr;
    }

    /* Release any stale cached device with a different LUID */
    if (ctx->pCachedDevice)
    {
        VddLog("GetOrCreateD3DDevice: releasing stale cached device (LUID mismatch)");
        ctx->pCachedCtx->Release();
        ctx->pCachedDevice->Release();
        ctx->pCachedDevice = nullptr;
        ctx->pCachedCtx = nullptr;
    }

    VddLog("GetOrCreateD3DDevice: creating new device (LUID=%08X:%08X)",
           adapterLuid.HighPart, adapterLuid.LowPart);

    IDXGIFactory5* pFactory = nullptr;
    HRESULT hr = CreateDXGIFactory2(0, __uuidof(IDXGIFactory5), (void**)&pFactory);
    if (FAILED(hr))
    {
        VddLog("GetOrCreateD3DDevice: CreateDXGIFactory2 FAILED hr=0x%08X", hr);
        return hr;
    }

    IDXGIAdapter1* pAdapter = nullptr;
    hr = pFactory->EnumAdapterByLuid(adapterLuid, __uuidof(IDXGIAdapter1), (void**)&pAdapter);
    pFactory->Release();

    if (FAILED(hr))
    {
        VddLog("GetOrCreateD3DDevice: EnumAdapterByLuid FAILED hr=0x%08X", hr);
        return hr;
    }

    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    ID3D11Device* pDevice = nullptr;
    ID3D11DeviceContext* pDevCtx = nullptr;

    hr = D3D11CreateDevice(
        pAdapter,
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        levels, ARRAYSIZE(levels),
        D3D11_SDK_VERSION,
        &pDevice,
        nullptr,
        &pDevCtx);

    pAdapter->Release();

    if (FAILED(hr))
    {
        VddLog("GetOrCreateD3DDevice: D3D11CreateDevice FAILED hr=0x%08X", hr);
        return hr;
    }

    VddLog("GetOrCreateD3DDevice: D3D11 device created successfully");

    /* Cache in device context */
    ctx->pCachedDevice = pDevice;
    ctx->pCachedCtx = pDevCtx;
    ctx->cachedDeviceLuid = adapterLuid;

    *ppDevice = pDevice;
    *ppCtx = pDevCtx;
    return S_OK;
}

static HRESULT VddCreateStagingTexture(VDD_SWAP_PROC* proc, UINT width, UINT height)
{
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width              = width;
    desc.Height             = height;
    desc.MipLevels          = 1;
    desc.ArraySize          = 1;
    desc.Format             = proc->format;
    desc.SampleDesc.Count   = 1;
    desc.Usage              = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags     = D3D11_CPU_ACCESS_READ;

    return proc->pDevice->CreateTexture2D(&desc, nullptr, &proc->pStagingTex);
}

static BOOL VddGpuTextureCompatible(VDD_SWAP_PROC* proc, ID3D11Texture2D* texture)
{
    static_assert(sizeof(DisplayGpuPacket) == 68, "GPU display packet layout");
    D3D11_TEXTURE2D_DESC desc = {};
    texture->GetDesc(&desc);
    return desc.Width == proc->width && desc.Height == proc->height &&
        desc.Format == proc->format && desc.SampleDesc.Count == 1 &&
        desc.SampleDesc.Quality == 0 && desc.ArraySize == 1 && desc.MipLevels == 1;
}

static BOOL VddHandleResize(VDD_SWAP_PROC* proc, AsbConn* connection, DisplayGpuPacket request)
{
    VDD_DISPLAY* ctx = proc->pOwner;
    HRESULT status = E_INVALIDARG;
    if (asb_transport_is_ivshmem() && request.session == proc->gpuSession && proc->gpuResizeSupported && ctx->hDisplayWork &&
        !InterlockedCompareExchange(&ctx->pDevice->stopping, 0, 0) &&
        request.slot <= DISPLAY_SIZE_WINDOW && request.width && request.height &&
        (!request.handle || ((!asb_transport_is_ivshmem() ||
                              InterlockedCompareExchange(&ctx->directRefreshSupported, 0, 0)) &&
                             request.handle >= DISPLAY_MIN_REFRESH && request.handle <= DISPLAY_MAX_REFRESH)) &&
        request.width <= DISPLAY_MAX_WIDTH && request.height <= DISPLAY_MAX_HEIGHT &&
        (request.slot == DISPLAY_SIZE_GUEST ||
         (request.width >= DISPLAY_MIN_WIDTH && request.height >= DISPLAY_MIN_HEIGHT))) {
        status = S_OK;
    }
    DisplayGpuPacket reply = request;
    reply.type = DISPLAY_GPU_RESIZED;
    reply.status = status;
    if (VddSendAll(connection, (const char*)&reply, sizeof(reply)) != 0) return FALSE;
    if (status == S_OK) {
        AcquireSRWLockExclusive(&ctx->displayLock);
        ctx->displayRequest = request;
        ReleaseSRWLockExclusive(&ctx->displayLock);
        WdfWorkItemEnqueue(ctx->hDisplayWork);
    }
    return TRUE;
}

static DWORD WINAPI VddGpuIoThread(LPVOID parameter)
{
    VDD_SWAP_PROC* proc = (VDD_SWAP_PROC*)parameter;
    const UINT capacity = sizeof(VDD_WIRE_CURSOR_HEADER) + 256 * 256 * 4 * 2;
    BYTE* packet = (BYTE*)malloc(capacity);
    HANDLE events[] = { proc->hGpuIoStop, proc->hGpuIoWake };
    if (!packet) {
        InterlockedExchange(&proc->gpuIoFailed, 1);
        return 1;
    }
    for (;;) {
        DWORD wait = WaitForMultipleObjects(2, events, FALSE, 100);
        if (wait == WAIT_OBJECT_0) break;
        if (wait != WAIT_OBJECT_0 + 1 && wait != WAIT_TIMEOUT) {
            InterlockedExchange(&proc->gpuIoFailed, 1);
            break;
        }
        UINT bytes = 0;
        AcquireSRWLockExclusive(&proc->gpuCursorLock);
        if (proc->bGpuCursorPending) {
            bytes = proc->gpuCursorBytes;
            memcpy(packet, proc->pGpuCursorPacket, bytes);
            proc->bGpuCursorPending = FALSE;
        }
        ReleaseSRWLockExclusive(&proc->gpuCursorLock);
        if (bytes && VddSendAll(proc->hGpuIoConn, (const char*)packet, bytes) != 0) {
            InterlockedExchange(&proc->gpuIoFailed, 1);
            break;
        }
        DisplayGpuPacket handoff = {};
        if (asb_vdd_screenshot_take_handoff(&proc->screenshot, &handoff) &&
            VddSendAll(proc->hGpuIoConn, (const char*)&handoff, sizeof(handoff)) != 0) {
            InterlockedExchange(&proc->gpuIoFailed, 1);
            break;
        }
        int ready = asb_poll(proc->hGpuIoConn, 0);
        if (ready < 0) {
            InterlockedExchange(&proc->gpuIoFailed, 1);
            break;
        }
        if (!ready) continue;
        int received = asb_recv(proc->hGpuIoConn, (char*)&proc->gpuControl + proc->gpuControlBytes,
            sizeof(proc->gpuControl) - proc->gpuControlBytes);
        if (received <= 0) {
            InterlockedExchange(&proc->gpuIoFailed, 1);
            break;
        }
        proc->gpuControlBytes += received;
        if (proc->gpuControlBytes != sizeof(proc->gpuControl)) continue;
        DisplayGpuPacket request = proc->gpuControl;
        proc->gpuControlBytes = 0;
        if (request.magic != DISPLAY_GPU_MAGIC || request.version != DISPLAY_GPU_VERSION ||
            request.session != proc->gpuSession) {
            InterlockedExchange(&proc->gpuIoFailed, 1);
            break;
        }
        if (request.type == DISPLAY_GPU_SNAPSHOT && proc->gpuScreenshotSupported &&
            asb_vdd_screenshot_reply(&proc->screenshot, &request)) continue;
        if (request.type != DISPLAY_GPU_RESIZE) {
            InterlockedExchange(&proc->gpuIoFailed, 1);
            break;
        }
        if (!VddHandleResize(proc, proc->hGpuIoConn, request)) {
            InterlockedExchange(&proc->gpuIoFailed, 1);
            break;
        }
    }
    free(packet);
    return 0;
}

static void VddStopGpuIo(VDD_SWAP_PROC* proc, BOOL keepConnection)
{
    if (proc->hGpuIoStop) SetEvent(proc->hGpuIoStop);
    if (!keepConnection && proc->hGpuIoConn) {
        unsigned long long socket = asb_conn_socket_u64(proc->hGpuIoConn);
        if (socket != ~0ull) shutdown((SOCKET)socket, SD_BOTH);
    }
    if (proc->hGpuIoThread) {
        WaitForSingleObject(proc->hGpuIoThread, INFINITE);
        CloseHandle(proc->hGpuIoThread);
    }
    proc->hGpuIoThread = NULL;
    if (proc->hGpuIoConn) {
        if (keepConnection && !InterlockedCompareExchange(&proc->gpuIoFailed, 0, 0))
            proc->hClientConn = proc->hGpuIoConn;
        else
            VddCloseConn(&proc->hGpuIoConn);
        proc->hGpuIoConn = NULL;
    }
    if (proc->hGpuIoStop) CloseHandle(proc->hGpuIoStop);
    if (proc->hGpuIoWake) CloseHandle(proc->hGpuIoWake);
    proc->hGpuIoStop = NULL;
    proc->hGpuIoWake = NULL;
    free(proc->pGpuCursorPacket);
    proc->pGpuCursorPacket = NULL;
    proc->bGpuCursorPending = FALSE;
}

static BOOL VddStartGpuIo(VDD_SWAP_PROC* proc)
{
    proc->hGpuIoStop = CreateEvent(NULL, TRUE, FALSE, NULL);
    proc->hGpuIoWake = CreateEvent(NULL, FALSE, FALSE, NULL);
    proc->pGpuCursorPacket = (BYTE*)malloc(sizeof(VDD_WIRE_CURSOR_HEADER) + 256 * 256 * 4 * 2);
    InterlockedExchange(&proc->gpuIoFailed, 0);
    if (!proc->hGpuIoStop || !proc->hGpuIoWake || !proc->pGpuCursorPacket) {
        VddStopGpuIo(proc, TRUE);
        return FALSE;
    }
    proc->hGpuIoConn = proc->hClientConn;
    proc->hClientConn = NULL;
    proc->hGpuIoThread = CreateThread(NULL, 0, VddGpuIoThread, proc, 0, NULL);
    if (!proc->hGpuIoThread) {
        VddStopGpuIo(proc, TRUE);
        return FALSE;
    }
    return TRUE;
}

static BOOL VddSendGpuPacket(VDD_SWAP_PROC* proc, UINT type, HRESULT status, UINT slot = 0)
{
    if (!proc->hClientConn) return FALSE;
    DisplayGpuPacket packet = {};
    packet.magic = DISPLAY_GPU_MAGIC;
    packet.type = type;
    packet.session = proc->gpuSession;
    packet.process_id = GetCurrentProcessId();
    packet.width = proc->width;
    packet.height = proc->height;
    packet.format = proc->format;
    packet.status = (UINT32)status;
    packet.version = DISPLAY_GPU_VERSION;
    packet.slot = slot;
    if (type == DISPLAY_GPU_CAPS) {
        packet.reserved = proc->pOwner->hDisplayWork ? DISPLAY_GPU_CAP_RESIZE : 0;
        packet.reserved |= DISPLAY_GPU_CAP_SNAPSHOT;
        if (proc->pOwner->hDisplayWork && (!asb_transport_is_ivshmem() ||
            InterlockedCompareExchange(&proc->pOwner->directRefreshSupported, 0, 0))) {
            packet.reserved |= DISPLAY_GPU_CAP_REFRESH;
            packet.handle = WdfObjectGet_MonitorContextWrapper(proc->hMonitor)->modes[0].refresh;
        }
        packet.slot = WdfObjectGet_MonitorContextWrapper(proc->hMonitor)->matchWindow
            ? DISPLAY_SIZE_WINDOW : DISPLAY_SIZE_GUEST;
        if (asb_transport_is_ivshmem()) {
            packet.reserved |= DISPLAY_GPU_CAP_IVSHMEM;
        } else {
            IDXGIDevice* device = NULL;
            IDXGIAdapter* adapter = NULL;
            DXGI_ADAPTER_DESC desc = {};
            HRESULT hr = proc->pDevice->QueryInterface(IID_PPV_ARGS(&device));
            if (hr == S_OK) hr = device->GetAdapter(&adapter);
            if (hr == S_OK) hr = adapter->GetDesc(&desc);
            if (hr == S_OK) {
                packet.vendor_id = desc.VendorId;
                packet.device_id = desc.DeviceId;
                if (desc.VendorId == 0x1414 && desc.DeviceId == 0x008c)
                    packet.status = (UINT32)DXGI_ERROR_UNSUPPORTED;
            } else packet.status = (UINT32)hr;
            if (adapter) adapter->Release();
            if (device) device->Release();
        }
    }
    if (VddSendAll(proc->hClientConn, (const char*)&packet, sizeof(packet)) == 0)
        return TRUE;
    VddCloseConn(&proc->hClientConn);
    return FALSE;
}

static BOOL VddReleaseGpuTexture(VDD_SWAP_PROC* proc, BOOL preserve)
{
    if (proc->gpuModeNotified) VddNotifyGpuMode(proc, FALSE);
    proc->gpuModeNotified = FALSE;
    BOOL captured = FALSE;
    VDD_GPU_SLOT* last = &proc->gpuSlots[proc->gpuLastSlot];
    if (preserve && proc->bGpuPendingFrame && proc->pGpuPendingTex && proc->pStagingTex) {
        proc->pDeviceContext->CopyResource(proc->pStagingTex, proc->pGpuPendingTex);
        proc->pDeviceContext->Flush();
        captured = proc->pDevice->GetDeviceRemovedReason() == S_OK;
    }
    if (preserve && !captured && proc->bGpuHasFrame && last->pMutex && proc->pStagingTex) {
        ULONGLONG deadline = GetTickCount64() + 100;
        do {
            if (proc->bStopNetwork) break;
            UINT64 key = 0;
            HRESULT hr = last->pMutex->AcquireSync(key, 0);
            if (hr == (HRESULT)WAIT_TIMEOUT) {
                key = 1;
                hr = last->pMutex->AcquireSync(key, 0);
            }
            if (hr == (HRESULT)WAIT_TIMEOUT && proc->gpuScreenshotSupported) {
                key = 2;
                hr = last->pMutex->AcquireSync(key, 0);
            }
            if (hr == S_OK) {
                proc->pDeviceContext->CopyResource(proc->pStagingTex, last->pTexture);
                proc->pDeviceContext->Flush();
                last->pMutex->ReleaseSync(key);
                captured = TRUE;
                break;
            }
            if (hr != (HRESULT)WAIT_TIMEOUT) break;
            if (WaitForSingleObject(proc->hTerminateEvent, 10) == WAIT_OBJECT_0) break;
        } while (GetTickCount64() < deadline);
        if (!captured) VddLog("GPU: could not preserve disconnected viewer's last frame");
    }
    for (UINT i = 0; i < DISPLAY_GPU_SLOTS; ++i) {
        VDD_GPU_SLOT* slot = &proc->gpuSlots[i];
        if (slot->pMutex) slot->pMutex->Release();
        if (slot->pTexture) slot->pTexture->Release();
        if (slot->hTexture) CloseHandle(slot->hTexture);
        slot->pMutex = NULL;
        slot->pTexture = NULL;
        slot->hTexture = NULL;
    }
    proc->bGpuPoolReady = FALSE;
    InterlockedExchange(&proc->screenshot.handoffState, ASB_SCREENSHOT_HANDOFF_IDLE);
    proc->gpuNextSlot = 0;
    proc->gpuLastSlot = 0;
    proc->bGpuHasFrame = FALSE;
    if (proc->pGpuPendingTex) proc->pGpuPendingTex->Release();
    proc->pGpuPendingTex = NULL;
    proc->bGpuPendingFrame = FALSE;
    proc->gpuBlockedSince = 0;
    return captured;
}

static void VddPollGpuControl(VDD_SWAP_PROC* proc)
{
    if (!proc->hClientConn) return;
    BOOL memory = asb_transport_is_ivshmem();
    for (UINT count = 0; count < 8 && proc->hClientConn; ++count) {
        int ready = asb_poll(proc->hClientConn, 0);
        if (ready == 0) break;
        if (ready < 0) { VddCloseConn(&proc->hClientConn); break; }
        int received = asb_recv(proc->hClientConn,
            (char*)&proc->gpuControl + proc->gpuControlBytes,
            (int)(sizeof(proc->gpuControl) - proc->gpuControlBytes));
        if (received <= 0) { VddCloseConn(&proc->hClientConn); break; }
        proc->gpuControlBytes += (UINT)received;
        if (proc->gpuControlBytes < sizeof(proc->gpuControl)) continue;
        DisplayGpuPacket packet = proc->gpuControl;
        proc->gpuControlBytes = 0;
        if (packet.magic != DISPLAY_GPU_MAGIC) {
            VddCloseConn(&proc->hClientConn);
            break;
        }
        if (packet.version != DISPLAY_GPU_VERSION) continue;
        if (packet.type == DISPLAY_GPU_QUERY && packet.session && !proc->gpuSession) {
            proc->gpuSession = packet.session;
            proc->gpuScreenshotSupported = (packet.reserved & DISPLAY_GPU_CAP_SNAPSHOT) != 0;
            proc->gpuResizeSupported = (packet.reserved & DISPLAY_GPU_CAP_RESIZE) != 0 &&
                (!memory || (packet.reserved & DISPLAY_GPU_CAP_IVSHMEM) != 0);
            if (memory) {
                VDD_DISPLAY* ctx = proc->pOwner;
                LONG hdr = (packet.reserved & DISPLAY_GPU_CAP_SCRGB) != 0;
                LONG refresh = (packet.reserved & DISPLAY_GPU_CAP_REFRESH) != 0;
                BOOL changed = InterlockedExchange(&ctx->directHdrSupported, hdr) != hdr;
                changed |= InterlockedExchange(&ctx->directRefreshSupported, refresh) != refresh;
                if (changed && ctx->hDisplayWork && !InterlockedCompareExchange(&ctx->pDevice->stopping, 0, 0))
                    WdfWorkItemEnqueue(ctx->hDisplayWork);
            }
        } else if (memory && packet.type == DISPLAY_GPU_RESIZE && proc->bGpuCapsSent) {
            if (!VddHandleResize(proc, proc->hClientConn, packet)) {
                VddCloseConn(&proc->hClientConn);
                break;
            }
        } else if (!memory && packet.type == DISPLAY_GPU_OFFER && proc->bGpuCapsSent &&
                   packet.session == proc->gpuSession && packet.slot < DISPLAY_GPU_SLOTS &&
                   !proc->gpuSlots[packet.slot].bOfferSeen) {
            VDD_GPU_SLOT* slot = &proc->gpuSlots[packet.slot];
            slot->bOfferSeen = TRUE;
            HRESULT hr = E_INVALIDARG;
            ID3D11Device1* device = NULL;
            HANDLE handle = (HANDLE)(ULONG_PTR)packet.handle;
            BOOL validTarget = handle && handle != INVALID_HANDLE_VALUE &&
                packet.process_id == GetCurrentProcessId();
            for (UINT i = 0; i < DISPLAY_GPU_SLOTS; ++i) {
                if (i != packet.slot && proc->gpuSlots[i].hTexture == handle)
                    validTarget = FALSE;
            }
            if (validTarget) slot->hTexture = handle;
            if (validTarget && packet.status == S_OK && !proc->bGpuPoolFailed &&
                packet.width == proc->width && packet.height == proc->height &&
                packet.format == (UINT32)proc->format &&
                proc->bGpuSourceCompatible) {
                hr = proc->pDevice->QueryInterface(IID_PPV_ARGS(&device));
                if (hr == S_OK)
                    hr = device->OpenSharedResource1(handle, IID_PPV_ARGS(&slot->pTexture));
            }
            if (device) device->Release();
            if (hr == S_OK && !VddGpuTextureCompatible(proc, slot->pTexture)) hr = E_INVALIDARG;
            if (hr == S_OK) hr = slot->pTexture->QueryInterface(IID_PPV_ARGS(&slot->pMutex));
            if (hr != S_OK) {
                proc->bGpuPoolFailed = TRUE;
                VddReleaseGpuTexture(proc, FALSE);
            } else {
                proc->bGpuPoolReady = TRUE;
                for (UINT i = 0; i < DISPLAY_GPU_SLOTS; ++i) {
                    if (!proc->gpuSlots[i].pTexture || !proc->gpuSlots[i].pMutex)
                        proc->bGpuPoolReady = FALSE;
                }
            }
            if (!VddSendGpuPacket(proc, DISPLAY_GPU_READY, hr, packet.slot)) {
                VddReleaseGpuTexture(proc, FALSE);
                break;
            }
            if (proc->bGpuPoolReady) {
                if (!VddStartGpuIo(proc)) {
                    VddReleaseGpuTexture(proc, FALSE);
                    proc->bGpuPoolFailed = TRUE;
                    VddSendGpuPacket(proc, DISPLAY_GPU_READY, E_OUTOFMEMORY, packet.slot);
                }
                break;
            }
        }
    }
    if (proc->hClientConn && proc->gpuSession && !proc->bGpuCapsSent && proc->bGpuSourceKnown) {
        proc->bGpuCapsSent = TRUE;
        VddSendGpuPacket(proc, DISPLAY_GPU_CAPS,
            proc->bGpuSourceCompatible ? S_OK : DXGI_ERROR_UNSUPPORTED);
    }
}

static BOOL VddPublishGpuFrame(VDD_SWAP_PROC* proc, ID3D11Texture2D* source)
{
    if (!proc->bGpuPoolReady) return FALSE;
    if (proc->bStopNetwork || WaitForSingleObject(proc->hTerminateEvent, 0) == WAIT_OBJECT_0)
        return TRUE;
    HRESULT hr = E_INVALIDARG;
    UINT failedSlot = proc->gpuNextSlot;
    if (VddGpuTextureCompatible(proc, source)) {
        do {
            UINT index = proc->gpuNextSlot;
            VDD_GPU_SLOT* slot = &proc->gpuSlots[index];
            hr = slot->pMutex->AcquireSync(0, 0);
            failedSlot = index;
            if (hr != S_OK) break;
            proc->pDeviceContext->CopyResource(slot->pTexture, source);
            proc->pDeviceContext->Flush();
            hr = slot->pMutex->ReleaseSync(1);
            if (hr != S_OK) break;
            proc->gpuLastSlot = index;
            slot->sequence = proc->desktopFrameSeq;
            proc->gpuNextSlot = (index + 1) % DISPLAY_GPU_SLOTS;
            proc->gpuBlockedSince = 0;
            ++proc->frameSeq;
            proc->bGpuHasFrame = TRUE;
            proc->bGpuPendingFrame = FALSE;
            if (!proc->gpuModeNotified) {
                proc->gpuModeNotified = TRUE;
                VddNotifyGpuMode(proc, TRUE);
            }
            return TRUE;
        } while (FALSE);
        if (hr == (HRESULT)WAIT_TIMEOUT) {
            ULONGLONG now = GetTickCount64();
            if (!proc->gpuBlockedSince) proc->gpuBlockedSince = now;
            if (now - proc->gpuBlockedSince >= 2000) goto failed;
            if (source == proc->pGpuPendingTex) return TRUE;
            hr = S_OK;
            if (!proc->pGpuPendingTex) {
                D3D11_TEXTURE2D_DESC desc = {};
                source->GetDesc(&desc);
                desc.Usage = D3D11_USAGE_DEFAULT;
                desc.BindFlags = 0;
                desc.CPUAccessFlags = 0;
                desc.MiscFlags = 0;
                hr = proc->pDevice->CreateTexture2D(&desc, NULL, &proc->pGpuPendingTex);
            }
            if (hr == S_OK) {
                proc->pDeviceContext->CopyResource(proc->pGpuPendingTex, source);
                proc->pDeviceContext->Flush();
                hr = proc->pDevice->GetDeviceRemovedReason();
                if (hr == S_OK) {
                    proc->bGpuPendingFrame = TRUE;
                    return TRUE;
                }
            }
        }
    }
failed:
    VddLog("GPU: handoff failed slot=%u status=0x%08X; resuming full CPU frame", failedSlot, hr);
    proc->bGpuPoolFailed = TRUE;
    VddStopGpuIo(proc, TRUE);
    VddReleaseGpuTexture(proc, FALSE);
    VddSendGpuPacket(proc, DISPLAY_GPU_READY,
        hr == (HRESULT)WAIT_ABANDONED || hr == (HRESULT)WAIT_TIMEOUT ? E_FAIL : hr, failedSlot);
    return FALSE;
}

/* ========================================================================= */
/*  Swap chain processor thread                                              */
/* ========================================================================= */

static void VddSwapChainRunCore(VDD_SWAP_PROC* proc);

static DWORD WINAPI VddSwapChainThread(LPVOID lpParameter)
{
    VDD_SWAP_PROC* proc = (VDD_SWAP_PROC*)lpParameter;
    DWORD taskIndex = 0;
    HANDLE hAvrt;
    IDXGIDevice* pDxgiDevice = NULL;
    HRESULT hr;

    hAvrt = AvSetMmThreadCharacteristicsW(L"Distribution", &taskIndex);

    VddLog("SwapChain thread started");

    /* Raise GPU priority (IddCx 1.9+) */
#pragma warning(suppress: 4127)
    if (IDD_IS_FUNCTION_AVAILABLE(IddCxSetRealtimeGPUPriority) && proc->pDevice) {
        hr = proc->pDevice->QueryInterface(IID_PPV_ARGS(&pDxgiDevice));
        if (SUCCEEDED(hr)) {
            IDARG_IN_SETREALTIMEGPUPRIORITY priorityArgs = { 0 };
            priorityArgs.pDevice = pDxgiDevice;
            IddCxSetRealtimeGPUPriority(proc->hSwapChain, &priorityArgs);
            pDxgiDevice->Release();
            pDxgiDevice = NULL;
        }
    }

    VddSwapChainRunCore(proc);

    /* Always delete the swap chain when the processing loop terminates, to
       kick the system to provide a new swap chain if necessary.  The D3D
       device is NOT released here — it's cached in VDD_DEVICE_CONTEXT to
       survive IddCx teardown. */
    if (proc->hSwapChain) {
        VddLog("SwapChain thread: deleting swap chain (WdfObjectDelete)");
        WdfObjectDelete((WDFOBJECT)proc->hSwapChain);
        proc->hSwapChain = NULL;
    }

    if (hAvrt)
        AvRevertMmThreadCharacteristics(hAvrt);

    VddLog("SwapChain thread exiting");
    return 0;
}

/* Query hardware cursor and send update to host if connected */
static void VddSendCursorUpdate(VDD_SWAP_PROC* proc)
{
    IDARG_IN_QUERY_HWCURSOR inArgs = {};
    IDARG_OUT_QUERY_HWCURSOR3 outArgs = {};
    VDD_WIRE_CURSOR_HEADER chdr;
    AsbConn* s;

    if (!proc->hCursorEvent || !proc->pCursorShapeBuffer || !proc->hMonitor)
        return;

    s = proc->hClientConn;
    if (s == NULL && !proc->hGpuIoThread)
        return;

    inArgs.LastShapeId = proc->lastShapeId;
    inArgs.ShapeBufferSizeInBytes = proc->cursorBufSize;
    inArgs.pShapeBuffer = proc->pCursorShapeBuffer;

    HRESULT hr = IddCxMonitorQueryHardwareCursor3(proc->hMonitor, &inArgs, &outArgs);
    if (FAILED(hr)) {
        VddLog("Cursor: QueryHardwareCursor3 FAILED 0x%08X", hr);
        return;
    }

    chdr.magic          = VDD_CURSOR_MAGIC;
    chdr.x              = outArgs.X;
    chdr.y              = outArgs.Y;
    chdr.visible        = outArgs.IsCursorVisible ? 1 : 0;
    chdr.shape_updated  = outArgs.IsCursorShapeUpdated ? 1 : 0;
    chdr.shape_id       = outArgs.CursorShapeInfo.ShapeId;
    chdr.width          = outArgs.CursorShapeInfo.Width;
    chdr.height         = outArgs.CursorShapeInfo.Height;
    chdr.pitch          = outArgs.CursorShapeInfo.Pitch;
    chdr.xhot           = outArgs.CursorShapeInfo.XHot;
    chdr.yhot           = outArgs.CursorShapeInfo.YHot;
    chdr.cursor_type    = (UINT32)outArgs.CursorShapeInfo.CursorType;

    if (outArgs.IsCursorShapeUpdated) {
        UINT32 data_size = outArgs.CursorShapeInfo.Pitch * outArgs.CursorShapeInfo.Height;
        if (data_size > proc->cursorBufSize) {
            VddLog("Cursor: shape data %u exceeds buffer %u, skipping",
                   data_size, proc->cursorBufSize);
            chdr.shape_updated = 0;
            chdr.shape_data_size = 0;
        } else {
            chdr.shape_data_size = data_size;
            proc->lastShapeId = outArgs.CursorShapeInfo.ShapeId;
        }
    } else {
        chdr.shape_data_size = 0;
    }

    if (proc->hGpuIoThread) {
        AcquireSRWLockExclusive(&proc->gpuCursorLock);
        VDD_WIRE_CURSOR_HEADER* queued = (VDD_WIRE_CURSOR_HEADER*)proc->pGpuCursorPacket;
        if (proc->bGpuCursorPending && queued->shape_updated && !chdr.shape_updated) {
            queued->x = chdr.x;
            queued->y = chdr.y;
            queued->visible = chdr.visible;
        } else {
            memcpy(queued, &chdr, sizeof(chdr));
            if (chdr.shape_data_size)
                memcpy(queued + 1, proc->pCursorShapeBuffer, chdr.shape_data_size);
            proc->gpuCursorBytes = sizeof(chdr) + chdr.shape_data_size;
        }
        proc->bGpuCursorPending = TRUE;
        ReleaseSRWLockExclusive(&proc->gpuCursorLock);
        SetEvent(proc->hGpuIoWake);
        return;
    }

    /* Send cursor header */
    if (VddSendAll(s, (const char*)&chdr, sizeof(chdr)) != 0) {
        VddLog("Cursor: send header failed, disconnecting");
        VddCloseConn(&proc->hClientConn);
        return;
    }

    /* Send shape bitmap if updated */
    if (chdr.shape_data_size > 0) {
        if (VddSendAll(s, (const char*)proc->pCursorShapeBuffer, (int)chdr.shape_data_size) != 0) {
            VddLog("Cursor: send shape data failed, disconnecting");
            VddCloseConn(&proc->hClientConn);
            return;
        }
    }
}


static void VddSwapChainRunCore(VDD_SWAP_PROC* proc)
{
    IDXGIDevice* pDxgiDevice = NULL;
    IDARG_IN_SWAPCHAINSETDEVICE setDevice;
    HRESULT hr;
    HANDLE waitHandles[3];  /* swap chain, terminate, cursor */
    DWORD waitCount;

    /* Retry limits — on persistent failure, exit RunCore so the caller can
       WdfObjectDelete the swap chain, which tells IddCx to reassign a fresh one. */
    const int MAX_RETRIES = 5;
    const DWORD RETRY_DELAY_INIT = 1;
    const DWORD RETRY_DELAY_MAX = 100;
    DWORD retryDelay = RETRY_DELAY_INIT;
    int retryCount = 0;

    VddLog("SwapChainRunCore: entered");

    hr = proc->pDevice->QueryInterface(IID_PPV_ARGS(&pDxgiDevice));
    if (FAILED(hr)) {
        VddLog("SwapChainRunCore: QueryInterface for IDXGIDevice FAILED hr=0x%08X", hr);
        return;
    }

    memset(&setDevice, 0, sizeof(setDevice));
    setDevice.pDevice = pDxgiDevice;

    hr = IddCxSwapChainSetDevice(proc->hSwapChain, &setDevice);
    pDxgiDevice->Release();
    if (FAILED(hr)) {
        VddLog("SwapChainRunCore: IddCxSwapChainSetDevice FAILED hr=0x%08X, exiting for reassignment", hr);
        return;
    }
    VddLog("SwapChainRunCore: swap chain device set, entering frame loop");

    waitHandles[0] = proc->hAvailableEvent;
    waitHandles[1] = proc->hTerminateEvent;
    waitCount = 2;
    if (proc->hCursorEvent) {
        waitHandles[2] = proc->hCursorEvent;
        waitCount = 3;
    }

    BOOL bHasFrame = FALSE;
    BOOL bSentFullFrame = FALSE;   /* TRUE after first full frame sent to current client */


    /* Main frame acquisition loop */
    for (;;)
    {
        IDXGIResource* pSurface = NULL;
        DXGI_COLOR_SPACE_TYPE colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        if (proc->bStopNetwork || WaitForSingleObject(proc->hTerminateEvent, 0) == WAIT_OBJECT_0)
            break;
        if (FAILED(proc->pDevice->GetDeviceRemovedReason())) break;

        if (proc->hGpuIoThread && proc->screenshot.handoffState &&
            GetTickCount64() >= proc->screenshot.handoffDeadline)
            InterlockedExchange(&proc->gpuIoFailed, 1);
        if (proc->hGpuIoThread && InterlockedCompareExchange(&proc->gpuIoFailed, 0, 0)) {
            VddStopGpuIo(proc, FALSE);
            bHasFrame = VddReleaseGpuTexture(proc, TRUE);
            bSentFullFrame = FALSE;
        }
        if (!proc->hClientConn && proc->gpuSession && !proc->bGpuPoolReady) {
            if (proc->bGpuHasFrame || proc->bGpuPendingFrame) bHasFrame = VddReleaseGpuTexture(proc, TRUE);
            else VddReleaseGpuTexture(proc, FALSE);
            proc->gpuSession = 0;
            bSentFullFrame = FALSE;
        }

        /* Check for pending new connection from network thread */
        {
            AsbConn* pending = (AsbConn*)InterlockedExchangePointer(
                (PVOID volatile*)&proc->hPendingConn, NULL);
            if (pending) {
                VddStopGpuIo(proc, FALSE);
                /* Drop the previous client. On PC the old socket is distinct -> close it. On ivshmem
                   the pending connection is the SAME single slot the host just re-armed, so closing
                   the old wrapper would mark the shared slot CLOSING and kill the new one — abandon
                   the stale wrapper instead. */
                if (proc->hClientConn) {
                    if (asb_conn_socket_u64(proc->hClientConn) != ~0ull)
                        VddCloseConn(&proc->hClientConn);          /* PC: real close */
                    else { asb_abandon(proc->hClientConn); proc->hClientConn = NULL; }  /* ivshmem */
                    VddLog("Frame: replaced previous client connection");
                }
                if (proc->bGpuHasFrame || proc->bGpuPendingFrame) bHasFrame = VddReleaseGpuTexture(proc, TRUE);
                else VddReleaseGpuTexture(proc, FALSE);
                asb_stream_reset(pending);   /* ivshmem: align the fresh full frame at ring offset 0 (no-op on PC) */
                proc->hClientConn = pending;
                asb_set_timeout(pending, 1000, 1000);
                proc->frameSeq = 0;
                proc->gpuSession = 0;
                proc->gpuResizeSupported = FALSE;
                proc->gpuScreenshotSupported = FALSE;
                proc->bGpuCapsSent = FALSE;
                proc->bGpuPoolFailed = FALSE;
                ZeroMemory(proc->gpuSlots, sizeof(proc->gpuSlots));
                proc->gpuControlBytes = 0;
                bSentFullFrame = FALSE;   /* new connection -> first frame is full (the reconnect trigger) */
                VddLog("Frame: new client connection active");
            }
        }

        if (!proc->bGpuPoolReady) VddPollGpuControl(proc);
        if (proc->bGpuPoolReady &&
            InterlockedCompareExchange(&proc->screenshot.handoffState, 0, 0) == ASB_SCREENSHOT_HANDOFF_READY &&
            proc->screenshot.handoff.slot < DISPLAY_GPU_SLOTS) {
            VDD_GPU_SLOT* slot = &proc->gpuSlots[proc->screenshot.handoff.slot];
            asb_vdd_screenshot_handoff(&proc->screenshot, slot->pMutex, slot->pTexture, slot->sequence);
        }
        if (proc->bGpuPoolReady && proc->bGpuPendingFrame) {
            ID3D11Texture2D* pending = proc->pGpuPendingTex;
            pending->AddRef();
            if (!VddPublishGpuFrame(proc, pending)) {
                if (proc->pStagingTex) {
                    proc->pDeviceContext->CopyResource(proc->pStagingTex, pending);
                    proc->pDeviceContext->Flush();
                    bHasFrame = proc->pDevice->GetDeviceRemovedReason() == S_OK;
                }
                VddReleaseGpuTexture(proc, FALSE);
                bSentFullFrame = FALSE;
            }
            pending->Release();
        }
        if (proc->bGpuPoolReady && !proc->bGpuHasFrame && bHasFrame) {
            if (!VddPublishGpuFrame(proc, proc->pStagingTex)) {
                VddReleaseGpuTexture(proc, FALSE);
                bSentFullFrame = FALSE;
            }
        }

        /* Use v2 acquire when available */
#pragma warning(suppress: 4127)
        if (IDD_IS_FUNCTION_AVAILABLE(IddCxSwapChainReleaseAndAcquireBuffer2)) {
            IDARG_IN_RELEASEANDACQUIREBUFFER2 bufferInArgs = { 0 };
            IDARG_OUT_RELEASEANDACQUIREBUFFER2 buffer = { 0 };
            bufferInArgs.Size = sizeof(bufferInArgs);
            hr = IddCxSwapChainReleaseAndAcquireBuffer2(proc->hSwapChain, &bufferInArgs, &buffer);
            pSurface = buffer.MetaData.pSurface;
            colorSpace = buffer.MetaData.SurfaceColorSpace;
        } else {
            IDARG_OUT_RELEASEANDACQUIREBUFFER buffer = { 0 };
            hr = IddCxSwapChainReleaseAndAcquireBuffer(proc->hSwapChain, &buffer);
            pSurface = buffer.MetaData.pSurface;
        }

        if (hr == E_PENDING) {
            VDD_GPU_SLOT* cached = &proc->gpuSlots[proc->gpuLastSlot];
            asb_vdd_screenshot_poll(&proc->screenshot, proc->pStagingTex,
                proc->bGpuPendingFrame ? proc->pGpuPendingTex : NULL,
                proc->bGpuHasFrame ? cached->pMutex : NULL,
                proc->bGpuHasFrame ? cached->pTexture : NULL,
                proc->desktopFrameSeq, proc->bGpuPoolReady,
                proc->gpuScreenshotSupported ? proc->gpuSession : 0, proc->gpuLastSlot);
            if (proc->hGpuIoWake && proc->screenshot.handoffState == ASB_SCREENSHOT_HANDOFF_QUEUED)
                SetEvent(proc->hGpuIoWake);
            DWORD waitResult = WaitForMultipleObjects(waitCount, waitHandles, FALSE,
                proc->bGpuPendingFrame || proc->screenshot.handoffState ? 1 : 100);
            if (waitResult == WAIT_OBJECT_0 + 1) {
                break;  /* Terminate */
            }
            if (waitResult == WAIT_OBJECT_0 + 2) {
                /* Cursor event — query and send cursor update over the transport */
                VddSendCursorUpdate(proc);
                continue;
            }
            if (waitResult != WAIT_OBJECT_0 && waitResult != WAIT_TIMEOUT) {
                VddLog("SwapChainRunCore: unexpected wait result 0x%lX, exiting for reassignment", waitResult);
                break;
            }

            /* On timeout with a connected client and a cached frame, resend
               the staging texture contents to keep the connection alive. */
            if (waitResult == WAIT_TIMEOUT && !proc->bGpuPoolReady && bHasFrame &&
                proc->hClientConn != NULL && proc->pStagingTex)
            {
                D3D11_MAPPED_SUBRESOURCE mapped = {};
                hr = proc->pDeviceContext->Map(proc->pStagingTex, 0, D3D11_MAP_READ, 0, &mapped);
                if (SUCCEEDED(hr))
                {
                    VDD_WIRE_FRAME_HEADER whdr;
                    UINT32 data_size = proc->stride * proc->height;
                    BOOL send_ok = TRUE;
                    AsbConn* s = proc->hClientConn;

                    proc->frameSeq++;
                    whdr.magic            = VDD_FRAME_MAGIC;
                    whdr.width            = proc->width;
                    whdr.height           = proc->height;
                    whdr.stride           = proc->stride;
                    whdr.frame_seq        = proc->frameSeq;
                    whdr.dirty_rect_count = 0;

                    if (VddSendAll(s, (const char*)&whdr, sizeof(whdr)) != 0 ||
                        VddSendAll(s, (const char*)&data_size, sizeof(data_size)) != 0) {
                        send_ok = FALSE;
                    }
                    if (send_ok) {
                        for (UINT row = 0; row < proc->height; row++) {
                            if (VddSendAll(s, (const char*)((const BYTE*)mapped.pData + row * mapped.RowPitch),
                                           proc->stride) != 0) {
                                send_ok = FALSE;
                                break;
                            }
                        }
                    }

                    proc->pDeviceContext->Unmap(proc->pStagingTex, 0);

                    if (!send_ok) {
                        VddLog("Frame: resend failed, disconnecting (seq=%llu)", proc->frameSeq);
                        VddCloseConn(&proc->hClientConn);
                        bSentFullFrame = FALSE;
                    }
                }
            }

            continue;
        } else if (SUCCEEDED(hr)) {
            /* Reset retry state on successful acquisition */
            retryDelay = RETRY_DELAY_INIT;
            retryCount = 0;

            /* New frame from IddCx — capture and send to host if connected */
            if (pSurface)
            {
                ID3D11Texture2D* pTexture = nullptr;
                hr = pSurface->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&pTexture);
                if (SUCCEEDED(hr) && pTexture)
                {
                    D3D11_TEXTURE2D_DESC desc = {};
                    pTexture->GetDesc(&desc);
                    BOOL scrgb = WdfObjectGet_MonitorContextWrapper(proc->hMonitor)->hdr &&
                        desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT &&
                        colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
                    if (!desc.Width || !desc.Height || desc.Width > DISPLAY_MAX_WIDTH ||
                        desc.Height > DISPLAY_MAX_HEIGHT || (!scrgb && desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) ||
                        (proc->width && (desc.Width != proc->width || desc.Height != proc->height))) {
                        pTexture->Release();
                        pSurface->Release();
                        break;
                    }
                    if (proc->format != desc.Format) {
                        if (proc->bGpuSourceKnown) {
                            VddStopGpuIo(proc, FALSE);
                            VddCloseConn(&proc->hClientConn);
                            VddReleaseGpuTexture(proc, FALSE);
                            if (proc->pStagingTex) proc->pStagingTex->Release();
                            proc->pStagingTex = NULL;
                            InterlockedExchange(&proc->screenshot.width, 0);
                            bHasFrame = bSentFullFrame = FALSE;
                        }
                        proc->width = desc.Width;
                        proc->height = desc.Height;
                        proc->stride = desc.Width * 4;
                        proc->format = desc.Format;
                        VddLog("Frame: source %ux%u format=%u colorSpace=%u", desc.Width, desc.Height,
                            (UINT)desc.Format, (UINT)colorSpace);
                        if (!scrgb || asb_transport_is_ivshmem()) {
                            hr = VddCreateStagingTexture(proc, desc.Width, desc.Height);
                            if (FAILED(hr)) {
                                pTexture->Release();
                                pSurface->Release();
                                break;
                            }
                        }
                    }
                    proc->bGpuSourceKnown = TRUE;
                    proc->bGpuSourceCompatible = VddGpuTextureCompatible(proc, pTexture);
                    ++proc->desktopFrameSeq;
                    BOOL hadGpuTexture = proc->bGpuPoolReady;
                    if (VddPublishGpuFrame(proc, pTexture)) {
                        asb_vdd_screenshot_frame(&proc->screenshot, pTexture,
                            proc->desktopFrameSeq, TRUE, 0);
                        bHasFrame = FALSE;
                        pTexture->Release();
                        pTexture = nullptr;
                    } else if (hadGpuTexture) {
                        VddReleaseGpuTexture(proc, FALSE);
                        bSentFullFrame = FALSE;
                    }
                    if (pTexture && scrgb) {
                        if (asb_transport_is_ivshmem() && proc->pStagingTex) {
                            proc->pDeviceContext->CopyResource(proc->pStagingTex, pTexture);
                            proc->pDeviceContext->Flush();
                        }
                        asb_vdd_screenshot_frame(&proc->screenshot, pTexture,
                            proc->desktopFrameSeq, FALSE, 0);
                        bHasFrame = FALSE;
                        pTexture->Release();
                        pTexture = nullptr;
                    }
                }
                if (pTexture)
                {
                    if (!proc->pStagingTex) {
                        pTexture->Release();
                        pSurface->Release();
                        break;
                    }
                    proc->pDeviceContext->CopyResource(proc->pStagingTex, pTexture);

                    D3D11_MAPPED_SUBRESOURCE mapped = {};
                    hr = proc->pDeviceContext->Map(proc->pStagingTex, 0, D3D11_MAP_READ, 0, &mapped);
                    if (SUCCEEDED(hr))
                    {
                        bHasFrame = TRUE;

                        if (proc->hClientConn != NULL)
                        {
                            RECT dirtyRects[VDD_MAX_DIRTY_RECTS];
                            UINT32 rectCount = 0;
                            BOOL sendFull = !bSentFullFrame;  /* first frame must be full */

                            /* Query dirty rects from IddCx.  If GetDirtyRects returns
                               0 rects OR fails, fall back to sending a full frame.
                               0 rects does NOT reliably mean "identical" — during early
                               boot the presenter may not supply dirty rect metadata,
                               and skipping would stall updates until the E_PENDING
                               timeout resend path fires ~100ms later. */
                            if (!sendFull) {
                                IDARG_IN_GETDIRTYRECTS drIn = {};
                                IDARG_OUT_GETDIRTYRECTS drOut = {};
                                drIn.DirtyRectInCount = VDD_MAX_DIRTY_RECTS;
                                drIn.pDirtyRects = dirtyRects;
                                HRESULT drHr = IddCxSwapChainGetDirtyRects(proc->hSwapChain, &drIn, &drOut);
                                if (SUCCEEDED(drHr) && drOut.DirtyRectOutCount > 0) {
                                    rectCount = drOut.DirtyRectOutCount;
                                } else {
                                    sendFull = TRUE;
                                }
                            }

                            VDD_WIRE_FRAME_HEADER whdr;
                            BOOL send_ok = TRUE;
                            AsbConn* s = proc->hClientConn;

                            proc->frameSeq++;
                            whdr.magic            = VDD_FRAME_MAGIC;
                            whdr.width            = proc->width;
                            whdr.height           = proc->height;
                            whdr.stride           = proc->stride;
                            whdr.frame_seq        = proc->frameSeq;

                            if (sendFull) {
                                /* Full frame */
                                UINT32 data_size = proc->stride * proc->height;
                                whdr.dirty_rect_count = 0;

                                if (VddSendAll(s, (const char*)&whdr, sizeof(whdr)) != 0 ||
                                    VddSendAll(s, (const char*)&data_size, sizeof(data_size)) != 0)
                                    send_ok = FALSE;

                                if (send_ok) {
                                    for (UINT row = 0; row < proc->height; row++) {
                                        if (VddSendAll(s, (const char*)((const BYTE*)mapped.pData + row * mapped.RowPitch),
                                                       proc->stride) != 0) {
                                            send_ok = FALSE;
                                            break;
                                        }
                                    }
                                }
                                if (send_ok) bSentFullFrame = TRUE;
                            } else {
                                /* Dirty rects only */
                                UINT32 data_size = 0;
                                UINT32 i;

                                /* Clamp rects to frame bounds and calculate total data size */
                                for (i = 0; i < rectCount; i++) {
                                    if (dirtyRects[i].left < 0) dirtyRects[i].left = 0;
                                    if (dirtyRects[i].top  < 0) dirtyRects[i].top  = 0;
                                    if (dirtyRects[i].right  > (LONG)proc->width)  dirtyRects[i].right  = proc->width;
                                    if (dirtyRects[i].bottom > (LONG)proc->height) dirtyRects[i].bottom = proc->height;
                                    if (dirtyRects[i].left < dirtyRects[i].right &&
                                        dirtyRects[i].top < dirtyRects[i].bottom) {
                                        UINT rw = (UINT)(dirtyRects[i].right - dirtyRects[i].left);
                                        UINT rh = (UINT)(dirtyRects[i].bottom - dirtyRects[i].top);
                                        data_size += rw * 4 * rh;
                                    }
                                }

                                /* All rects zero area after clamping — skip send */
                                if (data_size == 0) goto skip_send;

                                whdr.dirty_rect_count = rectCount;

                                if (VddSendAll(s, (const char*)&whdr, sizeof(whdr)) != 0 ||
                                    VddSendAll(s, (const char*)dirtyRects, rectCount * sizeof(RECT)) != 0 ||
                                    VddSendAll(s, (const char*)&data_size, sizeof(data_size)) != 0)
                                    send_ok = FALSE;

                                /* Send per-rect pixel rows */
                                if (send_ok) {
                                    for (i = 0; i < rectCount && send_ok; i++) {
                                        LONG left = dirtyRects[i].left;
                                        LONG top  = dirtyRects[i].top;
                                        UINT rw   = (UINT)(dirtyRects[i].right - left);
                                        UINT rh   = (UINT)(dirtyRects[i].bottom - top);
                                        if (rw == 0 || rh == 0) continue;
                                        for (UINT row = 0; row < rh; row++) {
                                            const BYTE *src = (const BYTE*)mapped.pData
                                                              + ((UINT)top + row) * mapped.RowPitch
                                                              + (UINT)left * 4;
                                            if (VddSendAll(s, (const char*)src, rw * 4) != 0) {
                                                send_ok = FALSE;
                                                break;
                                            }
                                        }
                                    }
                                }
                            }

                            if (!send_ok) {
                                VddLog("Frame: send failed, disconnecting (seq=%llu)", proc->frameSeq);
                                VddCloseConn(&proc->hClientConn);
                                bSentFullFrame = FALSE;
                            } else if (proc->frameSeq == 1) {
                                VddLog("Frame: first frame sent (%ux%u, %u bytes)",
                                       proc->width, proc->height, proc->stride * proc->height);
                            }
                        skip_send:;
                        }

                        proc->pDeviceContext->Unmap(proc->pStagingTex, 0);
                    }

                    asb_vdd_screenshot_frame(&proc->screenshot, pTexture,
                        proc->desktopFrameSeq, FALSE, 0);
                    pTexture->Release();
                }
            }

            if (pSurface) {
                pSurface->Release();
            }

            /* Check for cursor update alongside frame */
            if (proc->hCursorEvent &&
                WaitForSingleObject(proc->hCursorEvent, 0) == WAIT_OBJECT_0) {
                VddSendCursorUpdate(proc);
            }


            hr = IddCxSwapChainFinishedProcessingFrame(proc->hSwapChain);
            if (FAILED(hr)) {
                VddLog("SwapChainRunCore: FinishedProcessingFrame FAILED hr=0x%08X, exiting for reassignment", hr);
                break;
            }
            if (proc->bGpuPoolReady) proc->pDeviceContext->Flush();
        } else {
            /* ACCESS_LOST can be transient (display mode change) — retry with
               exponential backoff up to MAX_RETRIES.  All other errors: exit
               immediately so WdfObjectDelete triggers IddCx reassignment. */
            if (hr == (HRESULT)0x887A0026 /* DXGI_ERROR_ACCESS_LOST */ && retryCount < MAX_RETRIES) {
                retryCount++;
                VddLog("SwapChainRunCore: DXGI_ERROR_ACCESS_LOST, retry %d/%d after %lums",
                       retryCount, MAX_RETRIES, retryDelay);
                if (WaitForSingleObject(proc->hTerminateEvent, retryDelay) == WAIT_OBJECT_0)
                    break;
                retryDelay = min(retryDelay * 2, RETRY_DELAY_MAX);
                continue;
            }
            VddLog("SwapChainRunCore: AcquireBuffer FAILED hr=0x%08X (retries=%d), exiting for reassignment",
                   hr, retryCount);
            break;
        }
    }
    VddStopGpuIo(proc, FALSE);
    VddReleaseGpuTexture(proc, FALSE);
}

/* ========================================================================= */
/*  Swap chain cleanup helper                                                */
/* ========================================================================= */

static void VddDestroySwapProc(VDD_SWAP_PROC* proc)
{
    if (!proc) return;

    /* Stop network first */
    proc->bStopNetwork = TRUE;

    VddLog("DestroySwapProc: signaling terminate event");
    if (proc->hTerminateEvent)
        SetEvent(proc->hTerminateEvent);

    if (proc->hThread)
    {
        VddLog("DestroySwapProc: waiting for swap chain thread...");
        WaitForSingleObject(proc->hThread, INFINITE);
        VddLog("DestroySwapProc: swap chain thread exited");
        CloseHandle(proc->hThread);
    }

    /* Wait for network thread to exit */
    if (proc->hNetworkThread)
    {
        VddLog("DestroySwapProc: waiting for network thread...");
        WaitForSingleObject(proc->hNetworkThread, INFINITE);
        VddLog("DestroySwapProc: network thread exited");
        CloseHandle(proc->hNetworkThread);
    }

    asb_vdd_screenshot_destroy(&proc->screenshot);

    /* Close any remaining client connection */
    VddLog("DestroySwapProc: closing client connection (%p)", (void*)proc->hClientConn);
    VddCloseConn(&proc->hClientConn);
    VddLog("DestroySwapProc: closing pending connection");
    {
        AsbConn* pending = (AsbConn*)InterlockedExchangePointer(
            (PVOID volatile*)&proc->hPendingConn, NULL);
        if (pending) VddCloseConn(&pending);
    }

    VddLog("DestroySwapProc: closing terminate event");
    if (proc->hTerminateEvent)
        CloseHandle(proc->hTerminateEvent);

    VddLog("DestroySwapProc: closing cursor resources");
    if (proc->hCursorEvent)
        CloseHandle(proc->hCursorEvent);
    if (proc->pCursorShapeBuffer)
        free(proc->pCursorShapeBuffer);

    /* Only release the per-swap-chain staging texture.  The D3D device and
       context are cached in VDD_DEVICE_CONTEXT and intentionally NOT released
       here — this is the fix for the pDevice->Release() crash after session
       logoff.  Destroying the D3D device after WdfObjectDelete triggers IddCx
       teardown corrupts DXGI internal state. */
    VddLog("DestroySwapProc: releasing staging texture (staging=%p, device=%p cached)",
           (void*)proc->pStagingTex, (void*)proc->pDevice);
    if (proc->pStagingTex)
        proc->pStagingTex->Release();
    VddLog("DestroySwapProc: staging texture released");

    free(proc);
    VddLog("DestroySwapProc: COMPLETE");
}

/* ========================================================================= */
/*  Device context init/cleanup                                              */
/* ========================================================================= */

static void VddContextInit(VDD_DEVICE_CONTEXT* ctx, WDFDEVICE device)
{
    memset(ctx, 0, sizeof(*ctx));
    ctx->wdfDevice = device;
    InitializeSRWLock(&ctx->controlSendLock);
    InitializeSRWLock(&ctx->controlConnLock);

    for (UINT i = 0; i < VDD_MAX_DISPLAYS; ++i) {
        VDD_DISPLAY* display = &ctx->display[i];
        display->pDevice = ctx;
        display->index = i;
        display->channel = ASB_DISPLAY_CHANNEL(i);
        display->plugged = i == 0;
        InitializeSRWLock(&display->swapLock);
        InitializeSRWLock(&display->displayLock);
        InitializeSRWLock(&display->displayWorkLock);
        CoCreateGuid(&display->monitorContainerId);
    }
}

static void VddStopControl(VDD_DEVICE_CONTEXT* ctx);

static void VddDisplayCleanup(VDD_DISPLAY* ctx)
{
    if (ctx->hDisplayWork) WdfWorkItemFlush(ctx->hDisplayWork);

    /* Stop recovery timer (wait for any in-progress callback to finish) */
    if (ctx->hRecoveryTimer) {
        WdfTimerStop(ctx->hRecoveryTimer, TRUE);
    }

    if (ctx->pSwapProc)
    {
        VddDestroySwapProc(ctx->pSwapProc);
        ctx->pSwapProc = nullptr;
    }
    if (ctx->hDisplayWork) WdfWorkItemFlush(ctx->hDisplayWork);

    /* Release cached D3D device (safe here — no IddCx teardown in progress) */
    if (ctx->pCachedCtx) {
        ctx->pCachedCtx->Release();
        ctx->pCachedCtx = nullptr;
    }
    if (ctx->pCachedDevice) {
        VddLog("Context cleanup: releasing display %u's cached D3D device", ctx->index);
        ctx->pCachedDevice->Release();
        ctx->pCachedDevice = nullptr;
    }
}

static void VddContextCleanup(VDD_DEVICE_CONTEXT* ctx)
{
    VddLog("Context cleanup starting");
    InterlockedExchange(&ctx->stopping, 1);
    VddStopControl(ctx);
    for (UINT i = 0; i < VDD_MAX_DISPLAYS; ++i)
        VddDisplayCleanup(&ctx->display[i]);
    VddLog("Context cleanup done");
}

/* ========================================================================= */
/*  InitAdapter (called from D0Entry)                                        */
/* ========================================================================= */

static void VddInitAdapter(VDD_DEVICE_CONTEXT* ctx)
{
    VddLog("InitAdapter: entered (ctx=%p, wdfDevice=%p)", (void*)ctx, (void*)ctx->wdfDevice);

    IDDCX_ADAPTER_CAPS adapterCaps = {};
    adapterCaps.Size = sizeof(adapterCaps);
    VddLog("InitAdapter: IDDCX_ADAPTER_CAPS.Size=%u", (unsigned)adapterCaps.Size);

    adapterCaps.MaxMonitorsSupported = VDD_MAX_DISPLAYS;
    adapterCaps.Flags = IDDCX_ADAPTER_FLAGS_USE_SMALLEST_MODE;
    ctx->hdrSupported = IDD_IS_FIELD_AVAILABLE(IDD_CX_CLIENT_CONFIG, EvtIddCxMonitorSetGammaRamp) &&
        IDD_IS_FUNCTION_AVAILABLE(IddCxSwapChainReleaseAndAcquireBuffer2) &&
        IDD_IS_FUNCTION_AVAILABLE(IddCxMonitorQueryHardwareCursor3) &&
        IDD_IS_FUNCTION_AVAILABLE(IddCxMonitorUpdateModes2);
    if (ctx->hdrSupported)
        adapterCaps.Flags = (IDDCX_ADAPTER_FLAGS)(adapterCaps.Flags | IDDCX_ADAPTER_FLAGS_CAN_PROCESS_FP16);

    adapterCaps.EndPointDiagnostics.Size = sizeof(adapterCaps.EndPointDiagnostics);
    adapterCaps.EndPointDiagnostics.GammaSupport = IDDCX_FEATURE_IMPLEMENTATION_NONE;
    adapterCaps.EndPointDiagnostics.TransmissionType = IDDCX_TRANSMISSION_TYPE_WIRED_OTHER;

    adapterCaps.EndPointDiagnostics.pEndPointFriendlyName      = L"AppSandbox Virtual Display";
    adapterCaps.EndPointDiagnostics.pEndPointManufacturerName   = L"AppSandbox";
    adapterCaps.EndPointDiagnostics.pEndPointModelName          = L"VDD";

    IDDCX_ENDPOINT_VERSION version = {};
    version.Size = sizeof(version);
    version.MajorVer = 1;
    adapterCaps.EndPointDiagnostics.pFirmwareVersion = &version;
    adapterCaps.EndPointDiagnostics.pHardwareVersion = &version;

    VddLog("InitAdapter: adapter caps configured, calling IddCxAdapterInitAsync...");

    /* Put IndirectDeviceContextWrapper on the adapter object so we can
       retrieve our context in AdapterInitFinished */
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, IndirectDeviceContextWrapper);

    IDARG_IN_ADAPTER_INIT adapterInit = {};
    adapterInit.WdfDevice = ctx->wdfDevice;
    adapterInit.pCaps     = &adapterCaps;
    adapterInit.ObjectAttributes = &attr;

    IDARG_OUT_ADAPTER_INIT adapterInitOut = {};
    NTSTATUS st = IddCxAdapterInitAsync(&adapterInit, &adapterInitOut);

    if (NT_SUCCESS(st))
    {
        ctx->hAdapter = adapterInitOut.AdapterObject;

        /* Link adapter wrapper back to our context */
        IndirectDeviceContextWrapper* pWrapper =
            WdfObjectGet_IndirectDeviceContextWrapper(adapterInitOut.AdapterObject);
        pWrapper->pContext = ctx;

        VddLog("InitAdapter: IddCxAdapterInitAsync succeeded (adapter=%p)", (void*)adapterInitOut.AdapterObject);
    }
    else
    {
        VddLog("InitAdapter: IddCxAdapterInitAsync FAILED st=0x%08X", st);
    }
}

/* ========================================================================= */
/*  FinishInit (called from AdapterInitFinished)                             */
/* ========================================================================= */

static void VddFinishInit(VDD_DEVICE_CONTEXT* ctx)
{
    VddLog("FinishInit: adapter ready (ctx=%p)", (void*)ctx);
    UNREFERENCED_PARAMETER(ctx);
}

/* ========================================================================= */
/*  CreateMonitor (called after adapter init finished)                       */
/* ========================================================================= */

static NTSTATUS VddCreateMonitor(VDD_DISPLAY* ctx,
    UINT width = VDD_WIDTH, UINT height = VDD_HEIGHT, BOOL matchWindow = FALSE, UINT refresh = 60,
    BOOL hdr = FALSE, BOOL directRefresh = FALSE)
{
    VddLog("CreateMonitor: entered (display=%u, adapter=%p)", ctx->index, (void*)ctx->pDevice->hAdapter);

    IDDCX_MONITOR_INFO monitorInfo = {};
    monitorInfo.Size = sizeof(monitorInfo);
    monitorInfo.MonitorType = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI;
    monitorInfo.ConnectorIndex = ctx->index;
    ResolutionEntry modes[VDD_MAX_MODES] = {};
    UINT modeCount = 1;
    modes[0] = { width, height, refresh };
    /* The Mac viewer negotiates sizes over the frame stream. Hyper-V
       publishes only the mode sent through display control, even on recovery. */
    if (asb_transport_is_ivshmem() && !matchWindow) {
        if (directRefresh && refresh != 60) modes[modeCount++] = { width, height, 60 };
        if (directRefresh && refresh != DISPLAY_MAX_REFRESH)
            modes[modeCount++] = { width, height, DISPLAY_MAX_REFRESH };
        for (UINT i = 0; i < g_NumResolutions; ++i) {
            const auto &mode = g_SupportedResolutions[i];
            if (mode.width != width || mode.height != height) {
                modes[modeCount++] = mode;
                if (directRefresh) modes[modeCount++] = { mode.width, mode.height, DISPLAY_MAX_REFRESH };
            }
        }
    }
    BYTE edid[VDD_EDID_BYTES];

    monitorInfo.MonitorDescription.Size     = sizeof(monitorInfo.MonitorDescription);
    monitorInfo.MonitorDescription.Type     = IDDCX_MONITOR_DESCRIPTION_TYPE_EDID;
    monitorInfo.MonitorDescription.DataSize = VddBuildEdid(edid, modes, modeCount, hdr, ctx->index);
    monitorInfo.MonitorDescription.pData    = edid;

    VddLog("CreateMonitor: EDID checksum byte=0x%02X, IDDCX_MONITOR_INFO.Size=%u",
           ((const BYTE*)monitorInfo.MonitorDescription.pData)[127],
           (unsigned)monitorInfo.Size);

    monitorInfo.MonitorContainerId = ctx->monitorContainerId;

    WDF_OBJECT_ATTRIBUTES monAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&monAttrs, MonitorContextWrapper);

    IDARG_IN_MONITORCREATE createIn = {};
    createIn.ObjectAttributes = &monAttrs;
    createIn.pMonitorInfo     = &monitorInfo;

    IDARG_OUT_MONITORCREATE createOut = {};

    VddLog("CreateMonitor: calling IddCxMonitorCreate...");
    NTSTATUS st = IddCxMonitorCreate(ctx->pDevice->hAdapter, &createIn, &createOut);
    if (!NT_SUCCESS(st))
    {
        VddLog("CreateMonitor: IddCxMonitorCreate FAILED st=0x%08X", st);
        return st;
    }
    VddLog("CreateMonitor: IddCxMonitorCreate succeeded (monitor=%p)", (void*)createOut.MonitorObject);

    /* Store context on the monitor object */
    MonitorContextWrapper* pMonCtx = WdfObjectGet_MonitorContextWrapper(createOut.MonitorObject);
    pMonCtx->pContext = ctx;
    pMonCtx->modeCount = modeCount;
    pMonCtx->matchWindow = matchWindow;
    pMonCtx->hdr = hdr;
    pMonCtx->directRefresh = directRefresh;
    memcpy(pMonCtx->modes, modes, modeCount * sizeof(*modes));
    AcquireSRWLockExclusive(&ctx->swapLock);
    ctx->hMonitor = createOut.MonitorObject;
    ReleaseSRWLockExclusive(&ctx->swapLock);

    VddLog("CreateMonitor: calling IddCxMonitorArrival...");
    IDARG_OUT_MONITORARRIVAL arrivalOut = {};
    st = IddCxMonitorArrival(ctx->hMonitor, &arrivalOut);
    if (!NT_SUCCESS(st))
    {
        VddLog("CreateMonitor: IddCxMonitorArrival FAILED st=0x%08X", st);
        AcquireSRWLockExclusive(&ctx->swapLock);
        ctx->hMonitor = NULL;
        ReleaseSRWLockExclusive(&ctx->swapLock);
        WdfObjectDelete(createOut.MonitorObject);
        return st;
    }

    VddLog("CreateMonitor: monitor created and arrived successfully");

    return STATUS_SUCCESS;
}

static void VddSendControlState(VDD_DEVICE_CONTEXT* device, UINT type, UINT index, NTSTATUS status,
                                BOOL removal = FALSE, UINT64 revision = 0);

/* Answer a waiting PLUG against the mode actually attached after recovery. */
static void VddFinishRecreation(VDD_DISPLAY* ctx, NTSTATUS status, UINT64 started)
{
    AcquireSRWLockExclusive(&ctx->swapLock);
    ctx->departing = FALSE;
    UINT64 revision = ctx->plugRevision;
    if (ctx->hMonitor) {
        const auto &mode = WdfObjectGet_MonitorContextWrapper(ctx->hMonitor)->modes[0];
        status = mode.width == ctx->plugWidth && mode.height == ctx->plugHeight ?
            STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
    }
    BOOL superseded = ctx->plugReplyPending && started != revision &&
                      (!ctx->hMonitor || !NT_SUCCESS(status));
    BOOL reply = ctx->plugReplyPending && !superseded;
    if (reply) ctx->plugReplyPending = FALSE;
    ReleaseSRWLockExclusive(&ctx->swapLock);
    if (superseded) WdfWorkItemEnqueue(ctx->hDisplayWork);
    if (!asb_transport_is_ivshmem())
        VddSendControlState(ctx->pDevice, reply ? DISPLAY_CONTROL_RESULT : DISPLAY_CONTROL_STATE,
                            ctx->index, status, FALSE, revision);
}

/* Plugs a display or unplugs an extra display to match what the host
   asked for. Returns TRUE when the display is unplugged, or when this call
   plugged it in; the caller then does nothing more for it. */
static BOOL VddApplyPlug(VDD_DISPLAY* ctx)
{
    if (!ctx->index && asb_transport_is_ivshmem()) return FALSE;
    AcquireSRWLockExclusive(&ctx->swapLock);
    /* A new PLUG can still cancel a queued departure up to this point. */
    BOOL wanted = InterlockedCompareExchange(&ctx->plugged, 0, 0) != 0;
    IDDCX_MONITOR monitor = ctx->hMonitor;
    if (!ctx->plugWidth) {
        ReleaseSRWLockExclusive(&ctx->swapLock);
        return TRUE;
    }
    if (ctx->swapChanging || wanted == (monitor != NULL)) {
        BOOL deferred = ctx->swapChanging && (ctx->plugReplyPending || wanted != (monitor != NULL));
        ReleaseSRWLockExclusive(&ctx->swapLock);
        /* A swap chain change is under way: try again after it. */
        if (deferred && ctx->hRecoveryTimer) WdfTimerStart(ctx->hRecoveryTimer, WDF_REL_TIMEOUT_IN_SEC(2));
        return !wanted;
    }
    if (!wanted) {
        VDD_SWAP_PROC* proc = ctx->pSwapProc;
        ctx->hMonitor = NULL;
        ctx->pSwapProc = NULL;
        ctx->departing = TRUE;
        /* The RESULT below answers an UNPLUG that waited for the arrival. */
        ctx->unplugReplyPending = FALSE;
        ReleaseSRWLockExclusive(&ctx->swapLock);
        if (ctx->hRecoveryTimer) WdfTimerStop(ctx->hRecoveryTimer, FALSE);
        VddDestroySwapProc(proc);
        NTSTATUS status = IddCxMonitorDeparture(monitor);
        VddLog("Display %u: unplugged (departure 0x%08X)", ctx->index, status);
        /* Windows still has the monitor: keep its handle, so the state the
           host sees says so, and try the departure again. */
        AcquireSRWLockExclusive(&ctx->swapLock);
        if (!NT_SUCCESS(status) && !ctx->hMonitor) ctx->hMonitor = monitor;
        ctx->departing = FALSE;
        if (ctx->hMonitor) ctx->plugReplyPending = FALSE;
        ReleaseSRWLockExclusive(&ctx->swapLock);
        if (!NT_SUCCESS(status) && ctx->hRecoveryTimer)
            WdfTimerStart(ctx->hRecoveryTimer, WDF_REL_TIMEOUT_IN_SEC(2));
        /* A replacement PLUG needs its own arrival result. A departure
           that failed left the original monitor present. */
        VddSendControlState(ctx->pDevice, DISPLAY_CONTROL_RESULT, ctx->index, status, TRUE);
        return TRUE;
    }
    /* Present from here: an UNPLUG that cancels the plug meanwhile does not
       make the monitor being attached look absent. One that came before it
       is seen by the check that follows, and no monitor is attached. */
    ctx->arriving = TRUE;
    if (!InterlockedCompareExchange(&ctx->plugged, 0, 0)) {
        ctx->arriving = FALSE;
        ReleaseSRWLockExclusive(&ctx->swapLock);
        VddSendControlState(ctx->pDevice, DISPLAY_CONTROL_STATE, 0, STATUS_SUCCESS);
        return TRUE;
    }
    /* The mode of one PLUG, written together under this lock. */
    UINT64 arrivingRevision = ctx->plugRevision;
    UINT plugWidth = ctx->plugWidth, plugHeight = ctx->plugHeight, plugRefresh = ctx->plugRefresh;
    ReleaseSRWLockExclusive(&ctx->swapLock);
    NTSTATUS status = VddCreateMonitor(ctx, plugWidth, plugHeight, FALSE, plugRefresh);
    AcquireSRWLockExclusive(&ctx->swapLock);
    ctx->arriving = FALSE;
    UINT64 revision = ctx->plugRevision;
    BOOL sameMode = ctx->plugWidth == plugWidth && ctx->plugHeight == plugHeight && ctx->plugRefresh == plugRefresh;
    BOOL superseded = ctx->plugReplyPending && revision != arrivingRevision &&
                      (!sameMode || !NT_SUCCESS(status));
    BOOL requested = ctx->plugReplyPending && !superseded;
    if (requested) ctx->plugReplyPending = FALSE;
    /* An UNPLUG that came during a failed arrival: no monitor is left to
       remove, so it is answered now. A successful arrival leaves it to the
       departure, which the UNPLUG's work item runs next. */
    BOOL unplugged = !NT_SUCCESS(status) && ctx->unplugReplyPending;
    if (unplugged) ctx->unplugReplyPending = FALSE;
    ReleaseSRWLockExclusive(&ctx->swapLock);
    if (superseded) WdfWorkItemEnqueue(ctx->hDisplayWork);
    VddLog("Display %u: plugged in at %ux%u@%u (0x%08X)", ctx->index,
           plugWidth, plugHeight, plugRefresh, status);
    if (unplugged) {
        /* As an UNPLUG of an absent display is answered: success. A newer
           PLUG for the slot drops this RESULT (removal). */
        VddSendControlState(ctx->pDevice, DISPLAY_CONTROL_RESULT, ctx->index, STATUS_SUCCESS, TRUE);
        return TRUE;
    }
    if (!NT_SUCCESS(status)) {
        /* Keep trying. Only a pending PLUG needs a RESULT. Automatic
           retries still report STATE, including the eventual arrival. */
        if (ctx->hRecoveryTimer) WdfTimerStart(ctx->hRecoveryTimer, WDF_REL_TIMEOUT_IN_SEC(2));
        VddSendControlState(ctx->pDevice, requested ? DISPLAY_CONTROL_RESULT : DISPLAY_CONTROL_STATE,
                            ctx->index, status, FALSE, revision);
        return TRUE;
    }
    VddSendControlState(ctx->pDevice, requested ? DISPLAY_CONTROL_RESULT : DISPLAY_CONTROL_STATE,
                        ctx->index, STATUS_SUCCESS, FALSE, revision);
    return TRUE;
}

static void VddUpdateDisplay(VDD_DISPLAY* ctx)
{
    if (InterlockedCompareExchange(&ctx->pDevice->stopping, 0, 0)) return;
    if (VddApplyPlug(ctx)) return;
    BOOL recoveryEnabled = asb_display_settings_enabled();
    DisplayGpuPacket request = {};
    UINT64 session;
    AcquireSRWLockExclusive(&ctx->swapLock);
    IDDCX_MONITOR monitor = ctx->hMonitor;
    VDD_SWAP_PROC* proc = ctx->pSwapProc;
    BOOL resize = FALSE;
    if (monitor && ctx->plugWidth) {
        const auto &mode = WdfObjectGet_MonitorContextWrapper(monitor)->modes[0];
        resize = mode.width != ctx->plugWidth || mode.height != ctx->plugHeight;
    }
    if (ctx->swapChanging || (!proc && !recoveryEnabled && !resize)) {
        ReleaseSRWLockExclusive(&ctx->swapLock);
        return;
    }
    AcquireSRWLockExclusive(&ctx->displayLock);
    session = ctx->gpuModeSession;
    BOOL memory = asb_transport_is_ivshmem();
    BOOL gpu = session && proc && proc->gpuSession == session &&
        proc->bGpuPoolReady && proc->gpuResizeSupported &&
        !InterlockedCompareExchange(&proc->gpuIoFailed, 0, 0) &&
        proc->pDevice->GetDeviceRemovedReason() == S_OK;
    BOOL available = gpu || (memory && proc && proc->gpuSession && proc->gpuResizeSupported &&
        proc->hClientConn && proc->pDevice->GetDeviceRemovedReason() == S_OK);
    if (!resize && !available && monitor && ctx->gpuModes && ctx->reconfiguring &&
        (!proc || proc->pDevice->GetDeviceRemovedReason() == S_OK)) {
        ReleaseSRWLockExclusive(&ctx->displayLock);
        ReleaseSRWLockExclusive(&ctx->swapLock);
        return;
    }
    request = ctx->displayRequest;
    ctx->displayRequest.type = 0;
    ReleaseSRWLockExclusive(&ctx->displayLock);
    if (request.type && (!proc || request.session != proc->gpuSession)) request.type = 0;
    InterlockedExchange(&ctx->gpuModes, gpu);
    BOOL fullModes = gpu || memory;
    BOOL hdr = ctx->pDevice->hdrSupported && ((!memory && gpu) ||
        (memory && InterlockedCompareExchange(&ctx->directHdrSupported, 0, 0)));
    BOOL directRefresh = memory && InterlockedCompareExchange(&ctx->directRefreshSupported, 0, 0);
    BOOL modesChanged = InterlockedExchange(&ctx->fullModes, fullModes) != fullModes;
    if (!monitor) {
        ReleaseSRWLockExclusive(&ctx->swapLock);
        /* Only the shared memory transport creates a default monitor.
           Hyper-V arrivals are handled by VddApplyPlug with a saved size. */
        if (!memory) return;
        NTSTATUS status = VddCreateMonitor(ctx, VDD_WIDTH, VDD_HEIGHT, FALSE, 60, hdr, directRefresh);
        if (!NT_SUCCESS(status) && ctx->hRecoveryTimer)
            WdfTimerStart(ctx->hRecoveryTimer, WDF_REL_TIMEOUT_IN_SEC(2));
        return;
    }
    MonitorContextWrapper* mon = WdfObjectGet_MonitorContextWrapper(monitor);
    UINT width = mon->modes[0].width, height = mon->modes[0].height;
    UINT refresh = mon->modes[0].refresh;
    BOOL matchWindow = mon->matchWindow;
    BOOL recreate = !proc;
    if (resize) {
        width = ctx->plugWidth;
        height = ctx->plugHeight;
        refresh = ctx->plugRefresh;
        recreate = TRUE;
    } else if (request.type && available && request.session == proc->gpuSession) {
        matchWindow = request.slot == DISPLAY_SIZE_WINDOW;
        width = request.width;
        height = request.height;
        refresh = matchWindow && request.handle ? (UINT)request.handle : 60;
        recreate = refresh != mon->modes[0].refresh || matchWindow != mon->matchWindow ||
            (matchWindow && (width != mon->modes[0].width || height != mon->modes[0].height));
    }
    ResolutionEntry previous = mon->modes[0];
    BOOL previousMatch = mon->matchWindow;
    BOOL previousHdr = mon->hdr;
    BOOL previousDirectRefresh = mon->directRefresh;
    if (memory && !directRefresh && refresh > 60) {
        refresh = 60;
        recreate = TRUE;
    }
    UINT64 started = ctx->plugRevision;
    recreate |= hdr != mon->hdr || directRefresh != mon->directRefresh;
    if (recreate) {
        InterlockedExchange(&ctx->reconfiguring, 1);
        ctx->hMonitor = NULL;
        ctx->pSwapProc = NULL;
        ctx->departing = TRUE;  /* replaced, not removed: still present */
    }
    ReleaseSRWLockExclusive(&ctx->swapLock);
    if (recreate) {
        VddDestroySwapProc(proc);
        VddLog("Display: recreating monitor %ux%u@%u matchWindow=%d gpu=%d", width, height, refresh, matchWindow, available);
        NTSTATUS status = IddCxMonitorDeparture(monitor);
        if (!NT_SUCCESS(status)) {
            AcquireSRWLockExclusive(&ctx->swapLock);
            ctx->hMonitor = monitor;
            InterlockedExchange(&ctx->reconfiguring, 0);
            ReleaseSRWLockExclusive(&ctx->swapLock);
            VddFinishRecreation(ctx, status, started);
            VddLog("Display: monitor departure failed 0x%08X", status);
            if (ctx->hRecoveryTimer) WdfTimerStart(ctx->hRecoveryTimer, WDF_REL_TIMEOUT_IN_SEC(2));
            return;
        }
        status = VddCreateMonitor(ctx, width, height, matchWindow, refresh, hdr, directRefresh);
        if (!NT_SUCCESS(status)) {
            VddLog("Display: resize failed 0x%08X; restoring monitor", status);
            status = VddCreateMonitor(ctx, !memory || available ? previous.width : VDD_WIDTH,
                !memory || available ? previous.height : VDD_HEIGHT, available && previousMatch,
                available && (!memory || directRefresh) ? previous.refresh : 60,
                memory && hdr && previousHdr, directRefresh && previousDirectRefresh);
        }
        VddFinishRecreation(ctx, status, started);
        if (ctx->hRecoveryTimer)
            WdfTimerStart(ctx->hRecoveryTimer, WDF_REL_TIMEOUT_IN_SEC(NT_SUCCESS(status) ? 5 : 2));
    } else if (memory && modesChanged) {
        InterlockedExchange(&ctx->reconfiguring, 1);
        ResolutionEntry resolutions[VDD_MAX_MODES];
        UINT count = VddTargetResolutions(monitor, resolutions);
        NTSTATUS status;
#pragma warning(suppress: 4127)
        if (IDD_IS_FUNCTION_AVAILABLE(IddCxMonitorUpdateModes2)) {
            IDDCX_TARGET_MODE2 modes[VDD_MAX_MODES] = {};
            for (UINT i = 0; i < count; ++i) {
                modes[i].Size = sizeof(modes[i]);
                modes[i].BitsPerComponent.Rgb = hdr
                    ? (IDDCX_BITS_PER_COMPONENT)(IDDCX_BITS_PER_COMPONENT_8 | IDDCX_BITS_PER_COMPONENT_10)
                    : IDDCX_BITS_PER_COMPONENT_8;
                VddCreateMonitorMode(&modes[i].TargetVideoSignalInfo.targetVideoSignalInfo, 1,
                    resolutions[i].width, resolutions[i].height, resolutions[i].refresh);
            }
            IDARG_IN_UPDATEMODES2 args = {};
            args.Reason = IDDCX_UPDATE_REASON_CONFIGURATION_CONSTRAINTS;
            args.TargetModeCount = count;
            args.pTargetModes = modes;
            status = IddCxMonitorUpdateModes2(monitor, &args);
        } else {
            IDDCX_TARGET_MODE modes[VDD_MAX_MODES] = {};
            for (UINT i = 0; i < count; ++i) {
                modes[i].Size = sizeof(modes[i]);
                VddCreateMonitorMode(&modes[i].TargetVideoSignalInfo.targetVideoSignalInfo, 1,
                    resolutions[i].width, resolutions[i].height, resolutions[i].refresh);
            }
            IDARG_IN_UPDATEMODES args = {};
            args.Reason = IDDCX_UPDATE_REASON_CONFIGURATION_CONSTRAINTS;
            args.TargetModeCount = count;
            args.pTargetModes = modes;
            status = IddCxMonitorUpdateModes(monitor, &args);
        }
        VddLog("Display: full modes=%d count=%u status=0x%08X", fullModes, count, status);
        if (!NT_SUCCESS(status)) InterlockedExchange(&ctx->reconfiguring, 0);
        else if (ctx->hRecoveryTimer)
            WdfTimerStart(ctx->hRecoveryTimer, WDF_REL_TIMEOUT_IN_SEC(5));
    }
}

static VOID VddDisplayWork(WDFWORKITEM work)
{
    VDD_DISPLAY* ctx = WdfObjectGet_DisplayWorkContext(work)->pContext;
    if (!ctx) return;
    AcquireSRWLockExclusive(&ctx->displayWorkLock);
    VddUpdateDisplay(ctx);
    ReleaseSRWLockExclusive(&ctx->displayWorkLock);
}

/* ========================================================================= */
/*  Monitor recovery: depart + re-arrive if no AssignSwapChain after Unassign*/
/*  Uses WDF timer so callback runs on a proper WDF thread — IddCx APIs     */
/*  crash when called from raw CreateThread threads in UMDF.                 */
/* ========================================================================= */

static VOID VddRecoveryTimerCallback(WDFTIMER Timer)
{
    RecoveryTimerContext* timerCtx = WdfObjectGet_RecoveryTimerContext(Timer);
    VDD_DISPLAY* ctx = timerCtx->pContext;

    if (InterlockedCompareExchange(&ctx->pDevice->stopping, 0, 0)) return;
    if (!TryAcquireSRWLockExclusive(&ctx->displayWorkLock)) {
        /* The display work is running (perhaps the failed plug that armed
           this timer): an extra display's retry comes again later. */
        if (ctx->index) WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_SEC(2));
        return;
    }
    AcquireSRWLockExclusive(&ctx->swapLock);
    /* An extra display that is plugged when it should not be, or the
       reverse: its plug or unplug was put off and is tried again. */
    BOOL mismatch = ctx->plugWidth &&
        ((InterlockedCompareExchange(&ctx->plugged, 0, 0) != 0) != (ctx->hMonitor != NULL));
    if (ctx->hMonitor && ctx->plugWidth) {
        const auto &mode = WdfObjectGet_MonitorContextWrapper(ctx->hMonitor)->modes[0];
        mismatch |= mode.width != ctx->plugWidth || mode.height != ctx->plugHeight;
    }
    if (ctx->swapChanging) {
        ReleaseSRWLockExclusive(&ctx->swapLock);
        ReleaseSRWLockExclusive(&ctx->displayWorkLock);
        if (mismatch) WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_SEC(2));
        return;
    }
    VDD_SWAP_PROC* proc = ctx->pSwapProc;
    BOOL ready = proc && proc->bGpuPoolReady && proc->bGpuHasFrame &&
        !InterlockedCompareExchange(&proc->gpuIoFailed, 0, 0) &&
        proc->pDevice->GetDeviceRemovedReason() == S_OK;
    InterlockedExchange(&ctx->reconfiguring, 0);
    BOOL update = mismatch || !ctx->hMonitor || !proc || (!ready && ctx->gpuModes);
    AcquireSRWLockExclusive(&ctx->displayLock);
    if (update) ctx->gpuModeSession = 0;
    update = update || ctx->displayRequest.type != 0;
    ReleaseSRWLockExclusive(&ctx->displayLock);
    ReleaseSRWLockExclusive(&ctx->swapLock);
    if (update && ctx->hDisplayWork) WdfWorkItemEnqueue(ctx->hDisplayWork);
    ReleaseSRWLockExclusive(&ctx->displayWorkLock);
}

/* ========================================================================= */
/*  IddCx: Assign / Unassign Swap Chain                                     */
/* ========================================================================= */

static NTSTATUS VddAssignSwapChain(
    IDDCX_MONITOR MonitorObject,
    const IDARG_IN_SETSWAPCHAIN* pInArgs)
{
    VddLog("AssignSwapChain: entered (MonitorObject=%p)", (void*)MonitorObject);

    MonitorContextWrapper* pMonCtx = WdfObjectGet_MonitorContextWrapper(MonitorObject);
    VDD_DISPLAY* ctx = pMonCtx->pContext;

    /* Cancel any pending recovery timer — a new swap chain is being assigned */
    if (ctx->hRecoveryTimer) {
        WdfTimerStop(ctx->hRecoveryTimer, FALSE);
        VddLog("AssignSwapChain: recovery timer cancelled");
    }

    VddLog("AssignSwapChain: allocating new swap proc (%u bytes)", (unsigned)sizeof(VDD_SWAP_PROC));
    VDD_SWAP_PROC* proc = (VDD_SWAP_PROC*)malloc(sizeof(VDD_SWAP_PROC));
    if (!proc)
    {
        VddLog("AssignSwapChain: malloc FAILED");
        return STATUS_NO_MEMORY;
    }
    memset(proc, 0, sizeof(*proc));
    proc->pOwner = ctx;
    VddLog("AssignSwapChain: swap proc allocated at %p", (void*)proc);

    proc->hSwapChain      = pInArgs->hSwapChain;
    proc->hAvailableEvent = pInArgs->hNextSurfaceAvailable;
    proc->hTerminateEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
    VddLog("AssignSwapChain: hSwapChain=%p hAvailableEvent=%p hTerminateEvent=%p",
           (void*)proc->hSwapChain, (void*)proc->hAvailableEvent, (void*)proc->hTerminateEvent);
    if (!proc->hTerminateEvent) {
        free(proc);
        return STATUS_NO_MEMORY;
    }

    VddLog("AssignSwapChain: getting D3D11 device (LUID=%08X:%08X)...",
           pInArgs->RenderAdapterLuid.HighPart, pInArgs->RenderAdapterLuid.LowPart);

    /* Get or reuse cached D3D11 device (cached in ctx to survive swap chain
       transitions) */
    HRESULT hr = VddGetOrCreateD3DDevice(ctx, pInArgs->RenderAdapterLuid,
                                          &proc->pDevice, &proc->pDeviceContext);
    if (FAILED(hr))
    {
        VddLog("AssignSwapChain: D3D11 device creation FAILED hr=0x%08X", hr);
        VddPreferSoftwareRenderAdapter(ctx->pDevice->hAdapter);
        if (proc->hTerminateEvent)
            CloseHandle(proc->hTerminateEvent);
        free(proc);
        return (NTSTATUS)0xC01E0012L; /* STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN */
    }
    VddLog("AssignSwapChain: D3D11 device ready (cached=%p)", (void*)proc->pDevice);

    /* Initialize network state */
    VddLog("AssignSwapChain: initializing network state");
    proc->hClientConn    = NULL;
    proc->hPendingConn   = NULL;
    proc->bStopNetwork   = FALSE;
    proc->frameSeq       = 0;
    asb_vdd_screenshot_init(&proc->screenshot, proc->pDevice,
        proc->pDeviceContext, proc->hTerminateEvent, VddLog);

    /* Setup hardware cursor BEFORE starting swap chain thread — the thread
       reads proc->hCursorEvent at startup to build its wait handle array */
    VddLog("AssignSwapChain: setting up hardware cursor...");
    proc->hMonitor = MonitorObject;
    proc->hCursorEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
    proc->cursorBufSize = 256 * 256 * 4 * 2;  /* max 256x256, 2x for MASKED_COLOR double-height */
    proc->pCursorShapeBuffer = (PBYTE)malloc(proc->cursorBufSize);
    proc->lastShapeId = 0;

    if (proc->hCursorEvent && proc->pCursorShapeBuffer) {
        IDDCX_CURSOR_CAPS cursorCaps = {};
        IDARG_IN_SETUP_HWCURSOR hwCursorArgs = {};

        cursorCaps.Size = sizeof(cursorCaps);
        cursorCaps.ColorXorCursorSupport = IDDCX_XOR_CURSOR_SUPPORT_FULL;
        cursorCaps.AlphaCursorSupport = TRUE;
        cursorCaps.MaxX = 256;
        cursorCaps.MaxY = 256;

        hwCursorArgs.CursorInfo = cursorCaps;
        hwCursorArgs.hNewCursorDataAvailable = proc->hCursorEvent;

        VddLog("AssignSwapChain: calling IddCxMonitorSetupHardwareCursor...");
        NTSTATUS status = IddCxMonitorSetupHardwareCursor(MonitorObject, &hwCursorArgs);
        if (NT_SUCCESS(status)) {
            VddLog("AssignSwapChain: hardware cursor enabled (max 256x256)");
        } else {
            VddLog("AssignSwapChain: hardware cursor setup FAILED 0x%08X", status);
            CloseHandle(proc->hCursorEvent);
            proc->hCursorEvent = NULL;
        }
    } else {
        VddLog("AssignSwapChain: failed to allocate cursor resources (event=%p buf=%p)",
               (void*)proc->hCursorEvent, (void*)proc->pCursorShapeBuffer);
    }

    /* Start swap chain processing thread (cursor must be set up first) */
    VddLog("AssignSwapChain: creating swap chain thread...");
    proc->hThread = CreateThread(NULL, 0, VddSwapChainThread, proc, 0, NULL);
    if (!proc->hThread)
    {
        VddLog("AssignSwapChain: CreateThread FAILED err=%u", GetLastError());
        if (proc->pStagingTex) proc->pStagingTex->Release();
        /* Don't release pDevice/pDeviceContext — they're cached in ctx */
        if (proc->hTerminateEvent)
            CloseHandle(proc->hTerminateEvent);
        if (proc->hCursorEvent)
            CloseHandle(proc->hCursorEvent);
        free(proc->pCursorShapeBuffer);
        free(proc);
        return (NTSTATUS)0xC01E0012L; /* STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN */
    }
    VddLog("AssignSwapChain: swap chain thread created (handle=%p)", (void*)proc->hThread);

    /* Start network listener thread for direct host connection */
    VddLog("AssignSwapChain: creating network thread...");
    proc->hNetworkThread = CreateThread(NULL, 0, VddNetworkThread, proc, 0, NULL);
    if (!proc->hNetworkThread)
    {
        VddLog("AssignSwapChain: network thread CreateThread FAILED err=%u", GetLastError());
        /* Non-fatal: swap chain still works, just no remote display */
    }
    else
    {
        VddLog("AssignSwapChain: network thread created (handle=%p)", (void*)proc->hNetworkThread);
    }

    ctx->pSwapProc = proc;

    /* The screenshot service (ASB_CH_SCREENSHOT) belongs to display 1. */
    if (!ctx->index) asb_vdd_screenshot_start(&proc->screenshot);

    VddLog("AssignSwapChain: COMPLETE — swap chain assigned, all threads started");
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS VddMonitorAssignSwapChain(IDDCX_MONITOR MonitorObject, const IDARG_IN_SETSWAPCHAIN* pInArgs)
{
    VDD_DISPLAY* ctx = WdfObjectGet_MonitorContextWrapper(MonitorObject)->pContext;
    AcquireSRWLockExclusive(&ctx->swapLock);
    if (ctx->hMonitor != MonitorObject || ctx->swapChanging ||
        InterlockedCompareExchange(&ctx->pDevice->stopping, 0, 0)) {
        ReleaseSRWLockExclusive(&ctx->swapLock);
        return (NTSTATUS)0xC01E0012L;
    }
    ctx->swapChanging = TRUE;
    VDD_SWAP_PROC* previous = ctx->pSwapProc;
    ctx->pSwapProc = NULL;
    ReleaseSRWLockExclusive(&ctx->swapLock);
    VddDestroySwapProc(previous);
    AcquireSRWLockExclusive(&ctx->swapLock);
    NTSTATUS status = VddAssignSwapChain(MonitorObject, pInArgs);
    ctx->swapChanging = FALSE;
    ReleaseSRWLockExclusive(&ctx->swapLock);
    if (ctx->hRecoveryTimer) WdfTimerStart(ctx->hRecoveryTimer, WDF_REL_TIMEOUT_IN_SEC(5));
    return status;
}

_Use_decl_annotations_
NTSTATUS VddMonitorUnassignSwapChain(
    IDDCX_MONITOR MonitorObject)
{
    MonitorContextWrapper* pMonCtx = WdfObjectGet_MonitorContextWrapper(MonitorObject);
    VDD_DISPLAY* ctx = pMonCtx->pContext;

    AcquireSRWLockExclusive(&ctx->swapLock);
    VDD_SWAP_PROC* proc = ctx->pSwapProc;
    if (!proc || proc->hMonitor != MonitorObject) {
        ReleaseSRWLockExclusive(&ctx->swapLock);
        return STATUS_SUCCESS;
    }
    ctx->pSwapProc = NULL;
    ctx->swapChanging = TRUE;
    ReleaseSRWLockExclusive(&ctx->swapLock);
    VddDestroySwapProc(proc);
    AcquireSRWLockExclusive(&ctx->swapLock);
    ctx->swapChanging = FALSE;
    ReleaseSRWLockExclusive(&ctx->swapLock);

    VddLog("SwapChain unassigned — starting recovery timer (5s)");
    if (ctx->pCachedDevice && FAILED(ctx->pCachedDevice->GetDeviceRemovedReason()))
        VddPreferSoftwareRenderAdapter(ctx->pDevice->hAdapter);

    /* Start recovery timer: if IddCx doesn't call AssignSwapChain within
       5 seconds, the timer callback departs and re-arrives the monitor. */
    if (ctx->hRecoveryTimer) {
        WdfTimerStart(ctx->hRecoveryTimer, WDF_REL_TIMEOUT_IN_SEC(5));
    } else {
        VddLog("Recovery: no timer available (not created during DeviceAdd)");
    }

    return STATUS_SUCCESS;
}

/* ========================================================================= */
/*  IddCx: Parse Monitor Description (EDID)                                 */
/* ========================================================================= */

_Use_decl_annotations_
NTSTATUS VddParseMonitorDescription(
    const IDARG_IN_PARSEMONITORDESCRIPTION* pInArgs,
    IDARG_OUT_PARSEMONITORDESCRIPTION* pOutArgs)
{
    ResolutionEntry modes[VDD_MAX_MODES];
    UINT count = VddReadModes(&pInArgs->MonitorDescription, modes);
    if (!count) return STATUS_INVALID_PARAMETER;
    pOutArgs->MonitorModeBufferOutputCount = count;
    pOutArgs->PreferredMonitorModeIdx = 0;
    if (!pInArgs->MonitorModeBufferInputCount) return STATUS_SUCCESS;
    if (pInArgs->MonitorModeBufferInputCount < count) return STATUS_BUFFER_TOO_SMALL;
    for (UINT i = 0; i < count; ++i) {
        IDDCX_MONITOR_MODE* mode = &pInArgs->pMonitorModes[i];
        ZeroMemory(mode, sizeof(*mode));
        mode->Size = sizeof(*mode);
        mode->Origin = IDDCX_MONITOR_MODE_ORIGIN_MONITORDESCRIPTOR;
        VddCreateMonitorMode(&mode->MonitorVideoSignalInfo, 0, modes[i].width, modes[i].height, modes[i].refresh);
    }
    return STATUS_SUCCESS;
}

/* ========================================================================= */
/*  IddCx: Get Default Modes                                                */
/* ========================================================================= */

_Use_decl_annotations_
NTSTATUS VddMonitorGetDefaultModes(
    IDDCX_MONITOR MonitorObject,
    const IDARG_IN_GETDEFAULTDESCRIPTIONMODES* pInArgs,
    IDARG_OUT_GETDEFAULTDESCRIPTIONMODES* pOutArgs)
{
    MonitorContextWrapper* mon = WdfObjectGet_MonitorContextWrapper(MonitorObject);
    pOutArgs->DefaultMonitorModeBufferOutputCount = mon->modeCount;
    pOutArgs->PreferredMonitorModeIdx = 0;

    if (pInArgs->DefaultMonitorModeBufferInputCount == 0)
        return STATUS_SUCCESS;

    if (pInArgs->DefaultMonitorModeBufferInputCount < mon->modeCount)
        return STATUS_BUFFER_TOO_SMALL;

    for (UINT i = 0; i < mon->modeCount; ++i) {
        IDDCX_MONITOR_MODE* mode = &pInArgs->pDefaultMonitorModes[i];
        ZeroMemory(mode, sizeof(*mode));
        mode->Size = sizeof(*mode);
        mode->Origin = IDDCX_MONITOR_MODE_ORIGIN_DRIVER;
        VddCreateMonitorMode(&mode->MonitorVideoSignalInfo, 0, mon->modes[i].width, mon->modes[i].height, mon->modes[i].refresh);
    }
    return STATUS_SUCCESS;
}

/* ========================================================================= */
/*  IddCx: Query Target Modes (WAS MISSING - required by IddCx)             */
/* ========================================================================= */

_Use_decl_annotations_
NTSTATUS VddMonitorQueryTargetModes(
    IDDCX_MONITOR MonitorObject,
    const IDARG_IN_QUERYTARGETMODES* pInArgs,
    IDARG_OUT_QUERYTARGETMODES* pOutArgs)
{
    ResolutionEntry modes[VDD_MAX_MODES];
    UINT count = VddTargetResolutions(MonitorObject, modes);
    pOutArgs->TargetModeBufferOutputCount = count;

    if (pInArgs->TargetModeBufferInputCount == 0)
        return STATUS_SUCCESS;

    if (pInArgs->TargetModeBufferInputCount < count)
        return STATUS_BUFFER_TOO_SMALL;

    for (UINT i = 0; i < count; ++i) {
        IDDCX_TARGET_MODE* mode = &pInArgs->pTargetModes[i];
        ZeroMemory(mode, sizeof(*mode));
        mode->Size = sizeof(*mode);
        VddCreateMonitorMode(&mode->TargetVideoSignalInfo.targetVideoSignalInfo, 1, modes[i].width, modes[i].height, modes[i].refresh);
    }
    return STATUS_SUCCESS;
}

/* ========================================================================= */
/*  IddCx: Commit Modes (v1 fallback)                                       */
/* ========================================================================= */

_Use_decl_annotations_
NTSTATUS VddAdapterCommitModes(
    IDDCX_ADAPTER AdapterObject,
    const IDARG_IN_COMMITMODES* pInArgs)
{
    UNREFERENCED_PARAMETER(AdapterObject);
    for (UINT i = 0; i < pInArgs->PathCount; ++i) {
        VDD_DISPLAY* ctx = pInArgs->pPaths[i].MonitorObject
            ? WdfObjectGet_MonitorContextWrapper(pInArgs->pPaths[i].MonitorObject)->pContext : NULL;
        if (ctx && ctx->gpuModes && (pInArgs->pPaths[i].Flags & IDDCX_PATH_FLAGS_CHANGED)) {
            InterlockedExchange(&ctx->reconfiguring, 1);
            if (ctx->hRecoveryTimer) WdfTimerStart(ctx->hRecoveryTimer, WDF_REL_TIMEOUT_IN_SEC(5));
        }
    }
    VddLog("CommitModes (v1): called");
    return STATUS_SUCCESS;
}

/* ========================================================================= */
/*  IddCx v2: Commit Modes 2                                                */
/* ========================================================================= */

_Use_decl_annotations_
NTSTATUS VddAdapterCommitModes2(
    IDDCX_ADAPTER AdapterObject,
    const IDARG_IN_COMMITMODES2* pInArgs)
{
    UNREFERENCED_PARAMETER(AdapterObject);

    VddLog("CommitModes2 (v2): called, PathCount=%u", pInArgs->PathCount);
    for (UINT i = 0; i < pInArgs->PathCount; i++) {
        UINT flags = (UINT)pInArgs->pPaths[i].Flags;
        BOOL active = (flags & IDDCX_PATH_FLAGS_ACTIVE) != 0;
        BOOL changed = (flags & IDDCX_PATH_FLAGS_CHANGED) != 0;
        VDD_DISPLAY* ctx = pInArgs->pPaths[i].MonitorObject
            ? WdfObjectGet_MonitorContextWrapper(pInArgs->pPaths[i].MonitorObject)->pContext : NULL;
        if (ctx && ctx->gpuModes && changed) {
            InterlockedExchange(&ctx->reconfiguring, 1);
            if (ctx->hRecoveryTimer) WdfTimerStart(ctx->hRecoveryTimer, WDF_REL_TIMEOUT_IN_SEC(5));
        }
        VddLog("CommitModes2: path[%u] monitor=%p flags=0x%X (active=%d changed=%d)",
               i, (void*)pInArgs->pPaths[i].MonitorObject, flags, active, changed);
    }

    return STATUS_SUCCESS;
}

/* ========================================================================= */
/*  IddCx v2: Parse Monitor Description 2                                   */
/* ========================================================================= */

_Use_decl_annotations_
NTSTATUS VddParseMonitorDescription2(
    const IDARG_IN_PARSEMONITORDESCRIPTION2* pInArgs,
    IDARG_OUT_PARSEMONITORDESCRIPTION* pOutArgs)
{
    ResolutionEntry modes[VDD_MAX_MODES];
    BOOL hdr;
    UINT count = VddReadModes(&pInArgs->MonitorDescription, modes, &hdr);
    if (!count) return STATUS_INVALID_PARAMETER;
    pOutArgs->MonitorModeBufferOutputCount = count;
    pOutArgs->PreferredMonitorModeIdx = 0;
    if (!pInArgs->MonitorModeBufferInputCount) return STATUS_SUCCESS;
    if (pInArgs->MonitorModeBufferInputCount < count) return STATUS_BUFFER_TOO_SMALL;
    for (UINT i = 0; i < count; ++i) {
        IDDCX_MONITOR_MODE2* mode = &pInArgs->pMonitorModes[i];
        ZeroMemory(mode, sizeof(*mode));
        mode->Size = sizeof(*mode);
        mode->Origin = IDDCX_MONITOR_MODE_ORIGIN_MONITORDESCRIPTOR;
        mode->BitsPerComponent.Rgb = hdr
            ? (IDDCX_BITS_PER_COMPONENT)(IDDCX_BITS_PER_COMPONENT_8 | IDDCX_BITS_PER_COMPONENT_10)
            : IDDCX_BITS_PER_COMPONENT_8;
        VddCreateMonitorMode(&mode->MonitorVideoSignalInfo, 0, modes[i].width, modes[i].height, modes[i].refresh);
    }
    return STATUS_SUCCESS;
}

/* ========================================================================= */
/*  IddCx v2: Query Target Modes 2                                          */
/* ========================================================================= */

_Use_decl_annotations_
NTSTATUS VddMonitorQueryTargetModes2(
    IDDCX_MONITOR MonitorObject,
    const IDARG_IN_QUERYTARGETMODES2* pInArgs,
    IDARG_OUT_QUERYTARGETMODES* pOutArgs)
{
    ResolutionEntry modes[VDD_MAX_MODES];
    UINT count = VddTargetResolutions(MonitorObject, modes);
    BOOL hdr = WdfObjectGet_MonitorContextWrapper(MonitorObject)->hdr;
    pOutArgs->TargetModeBufferOutputCount = count;
    if (!pInArgs->TargetModeBufferInputCount) return STATUS_SUCCESS;
    if (pInArgs->TargetModeBufferInputCount < count) return STATUS_BUFFER_TOO_SMALL;
    for (UINT i = 0; i < count; ++i) {
        IDDCX_TARGET_MODE2* mode = &pInArgs->pTargetModes[i];
        ZeroMemory(mode, sizeof(*mode));
        mode->Size = sizeof(*mode);
        mode->BitsPerComponent.Rgb = hdr
            ? (IDDCX_BITS_PER_COMPONENT)(IDDCX_BITS_PER_COMPONENT_8 | IDDCX_BITS_PER_COMPONENT_10)
            : IDDCX_BITS_PER_COMPONENT_8;
        VddCreateMonitorMode(&mode->TargetVideoSignalInfo.targetVideoSignalInfo, 1, modes[i].width, modes[i].height, modes[i].refresh);
    }
    return STATUS_SUCCESS;
}

/* ========================================================================= */
/*  IddCx v2: Adapter Query Target Info                                     */
/* ========================================================================= */

_Use_decl_annotations_
NTSTATUS VddAdapterQueryTargetInfo(
    IDDCX_ADAPTER AdapterObject,
    IDARG_IN_QUERYTARGET_INFO* pInArgs,
    IDARG_OUT_QUERYTARGET_INFO* pOutArgs)
{
    VddLog("QueryTargetInfo: called (ConnectorIndex=%u)", pInArgs->ConnectorIndex);

    const VDD_DEVICE_CONTEXT* ctx = WdfObjectGet_IndirectDeviceContextWrapper(AdapterObject)->pContext;
    pOutArgs->TargetCaps = ctx && ctx->hdrSupported
        ? (IDDCX_TARGET_CAPS)(IDDCX_TARGET_CAPS_WIDE_COLOR_SPACE | IDDCX_TARGET_CAPS_HIGH_COLOR_SPACE)
        : IDDCX_TARGET_CAPS_NONE;
    pOutArgs->DitheringSupport.Rgb = IDDCX_BITS_PER_COMPONENT_8;

    VddLog("QueryTargetInfo: returning caps=%u, dithering=8bpc", (UINT)pOutArgs->TargetCaps);
    return STATUS_SUCCESS;
}

/* ========================================================================= */
/*  IddCx v2: Set Default HDR Metadata (no-op)                              */
/* ========================================================================= */

_Use_decl_annotations_
NTSTATUS VddMonitorSetDefaultHdrMetadata(
    IDDCX_MONITOR MonitorObject,
    const IDARG_IN_MONITOR_SET_DEFAULT_HDR_METADATA* pInArgs)
{
    UNREFERENCED_PARAMETER(MonitorObject);
    UNREFERENCED_PARAMETER(pInArgs);
    return STATUS_SUCCESS;
}

/* ========================================================================= */
/*  IddCx v2: Set Gamma Ramp (no-op)                                        */
/* ========================================================================= */

_Use_decl_annotations_
NTSTATUS VddMonitorSetGammaRamp(
    IDDCX_MONITOR MonitorObject,
    const IDARG_IN_SET_GAMMARAMP* pInArgs)
{
    UNREFERENCED_PARAMETER(MonitorObject);
    UNREFERENCED_PARAMETER(pInArgs);
    VddLog("SetGammaRamp: called (no-op)");
    return STATUS_SUCCESS;
}

/* ========================================================================= */
/*  IddCx: Adapter Init Finished                                            */
/* ========================================================================= */

/* ========================================================================= */
/*  Display control (Add Display)                                            */
/*  The host plugs and unplugs extra displays over ASB_CH_DISPLAY_CONTROL    */
/*  (DisplayControlPacket, src/core/protocol.h). Only on the Hyper-V socket  */
/*  transport; on the shared memory transport (Mac hosts) there is one       */
/*  display, as before.                                                      */
/* ========================================================================= */

#define VDD_CONTROL_GRACE_MS 5000

/* The displays present and those the host asked for (display 0 always),
   each display's pair read under its lock: a plug marks its display arriving
   and checks the request again under that lock, so a display is never seen
   neither present nor asked for while its monitor is being attached. */
static void VddStateMasks(VDD_DEVICE_CONTEXT* device, UINT* present, UINT* intent, UINT* changing)
{
    *present = 0;
    *intent = 1;
    *changing = 0;
    for (UINT i = 0; i < VDD_MAX_DISPLAYS; ++i) {
        VDD_DISPLAY* display = &device->display[i];
        AcquireSRWLockShared(&display->swapLock);
        if (display->hMonitor || display->departing || display->arriving) *present |= 1u << i;
        if (display->departing || display->arriving) *changing |= 1u << i;
        if (i && InterlockedCompareExchange(&display->plugged, 0, 0)) *intent |= 1u << i;
        ReleaseSRWLockShared(&display->swapLock);
    }
}

static UINT VddPluggedMask(VDD_DEVICE_CONTEXT* device)
{
    UINT mask = 0;
    for (UINT i = 0; i < VDD_MAX_DISPLAYS; ++i) {
        VDD_DISPLAY* display = &device->display[i];
        AcquireSRWLockShared(&display->swapLock);
        /* A departure under way is not an absence yet, and an arrival under
           way is a presence already. */
        if (display->hMonitor || display->departing || display->arriving) mask |= 1u << i;
        ReleaseSRWLockShared(&display->swapLock);
    }
    return mask;
}

/* Sends RESULT (when type is DISPLAY_CONTROL_RESULT) and then STATE to the
   connected host, if one is connected. */
static void VddSendControlState(VDD_DEVICE_CONTEXT* device, UINT type, UINT index, NTSTATUS status,
                                BOOL removal, UINT64 revision)
{
    DisplayControlPacket packet[2] = {};
    int count = 0;
    if (type == DISPLAY_CONTROL_RESULT) {
        packet[count].type = DISPLAY_CONTROL_RESULT;
        packet[count].index = index;
        packet[count].status = (UINT32)status;
        ++count;
    }
    packet[count].type = DISPLAY_CONTROL_STATE;
    packet[count].index = VDD_MAX_DISPLAYS;
    ++count;
    for (int i = 0; i < count; ++i) {
        packet[i].magic = DISPLAY_CONTROL_MAGIC;
        packet[i].version = DISPLAY_CONTROL_VERSION;
    }
    /* Sampled under the send lock, so STATE packets go out in the order
       they were taken. */
    AcquireSRWLockExclusive(&device->controlSendLock);
    /* A PLUG may have been superseded after the worker compared modes.
       Publish the current STATE without answering the new request. */
    if (revision && count == 2 && revision != device->display[index].plugRevision) {
        packet[0] = packet[1];
        count = 1;
    }
    UINT present, intent, changing;
    VddStateMasks(device, &present, &intent, &changing);
    /* RESULT identifies only the slot. Do not let an old departure answer
       a successor's PLUG. If departure failed the monitor is still there. */
    if (removal && (intent & (1u << index))) {
        if (present & (1u << index)) packet[0].status = DISPLAY_CONTROL_ADOPTED;
        else {
            packet[0] = packet[1];
            count = 1;
        }
    }
    packet[count - 1].status = present;
    packet[count - 1].width = intent;
    packet[count - 1].height = changing;
    if (device->hControlConn &&
        VddSendAll(device->hControlConn, (const char*)packet, count * (int)sizeof(packet[0])) != 0) {
        unsigned long long s = asb_conn_socket_u64(device->hControlConn);
        if (s != ~0ull) shutdown((SOCKET)s, SD_BOTH);
        VddLog("Control: send failed");
    }
    ReleaseSRWLockExclusive(&device->controlSendLock);
}

/* `reply`: the UNPLUG's RESULT is still owed, by the departure or by a
   failed arrival of the monitor it removes. */
static void VddRequestUnplug(VDD_DISPLAY* display, BOOL reply)
{
    AcquireSRWLockExclusive(&display->pDevice->controlSendLock);
    AcquireSRWLockExclusive(&display->swapLock);
    ++display->plugRevision;
    display->plugReplyPending = FALSE;
    display->unplugReplyPending = reply;
    InterlockedExchange(&display->plugged, 0);
    ReleaseSRWLockExclusive(&display->swapLock);
    ReleaseSRWLockExclusive(&display->pDevice->controlSendLock);
    if (display->hDisplayWork) WdfWorkItemEnqueue(display->hDisplayWork);
}

static void VddUnplugExtras(VDD_DEVICE_CONTEXT* device)
{
    for (UINT i = 1; i < VDD_MAX_DISPLAYS; ++i) {
        VDD_DISPLAY* display = &device->display[i];
        BOOL present;
        AcquireSRWLockShared(&display->swapLock);
        present = display->hMonitor != NULL;
        ReleaseSRWLockShared(&display->swapLock);
        /* Wanted, or still present after a failed departure. */
        if (InterlockedCompareExchange(&display->plugged, 0, 0) || present) {
            VddLog("Control: host gone, unplugging display %u", i);
            VddRequestUnplug(&device->display[i], FALSE);
        }
    }
}

static void VddHandleControl(VDD_DEVICE_CONTEXT* device, const DisplayControlPacket* packet)
{
    if (packet->type == DISPLAY_CONTROL_HELLO) {
        VddSendControlState(device, DISPLAY_CONTROL_STATE, 0, STATUS_SUCCESS);
        return;
    }
    BOOL boot = packet->type == DISPLAY_CONTROL_BOOT && !packet->index;
    if (!boot && packet->type != DISPLAY_CONTROL_PLUG && packet->type != DISPLAY_CONTROL_UNPLUG) return;
    UINT index = packet->index;
    if ((!index && packet->type == DISPLAY_CONTROL_UNPLUG) || index >= VDD_MAX_DISPLAYS) {
        VddSendControlState(device, DISPLAY_CONTROL_RESULT, index, STATUS_INVALID_PARAMETER);
        return;
    }
    VDD_DISPLAY* display = &device->display[index];
    if (packet->type == DISPLAY_CONTROL_UNPLUG) {
        BOOL present = (VddPluggedMask(device) & (1u << index)) != 0;
        VddLog("Control: unplug display %u", index);
        if (!present) {
            /* Not there: this also ends a plug still being retried. The
               display work still runs (after any run under way), so a
               monitor a plug in progress attaches is removed again. */
            VddRequestUnplug(display, FALSE);
            VddSendControlState(device, DISPLAY_CONTROL_RESULT, index, STATUS_SUCCESS);
            return;
        }
        /* Present or arriving: the departure answers, or the arrival if it
           fails and leaves nothing to remove. */
        VddRequestUnplug(display, TRUE);
        return;
    }
    UINT refresh = packet->refresh ? packet->refresh : 60;
    if (!display_size_valid(packet->width, packet->height) || refresh != 60) {
        VddSendControlState(device, DISPLAY_CONTROL_RESULT, index, STATUS_INVALID_PARAMETER);
        return;
    }
    VddLog("Control: plug display %u at %ux%u@%u", index, packet->width, packet->height, refresh);
    if (!display->hDisplayWork || !display->hRecoveryTimer) {
        /* Its work item or recovery timer could not be created: nothing
           would plug it in, or try again after a failure, so the request is
           refused rather than kept. */
        VddLog("Control: display %u has no work item or timer, plug refused", index);
        VddSendControlState(device, DISPLAY_CONTROL_RESULT, index, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }
    AcquireSRWLockExclusive(&device->controlSendLock);
    AcquireSRWLockExclusive(&display->swapLock);
    if (boot && display->plugWidth) {
        ReleaseSRWLockExclusive(&display->swapLock);
        ReleaseSRWLockExclusive(&device->controlSendLock);
        return;
    }
    if (!++display->plugRevision) ++display->plugRevision;
    display->plugWidth = packet->width;
    display->plugHeight = packet->height;
    display->plugRefresh = refresh;
    /* Publish intent with the mode and test the actual monitor under the
       same lock used to commit departure. A departing handle is not reusable. */
    InterlockedExchange(&display->plugged, 1);
    BOOL ready = display->hMonitor && !display->departing && !display->arriving;
    if (ready) {
        const auto &mode = WdfObjectGet_MonitorContextWrapper(display->hMonitor)->modes[0];
        ready = mode.width == packet->width && mode.height == packet->height;
    }
    display->plugReplyPending = !ready && !boot;
    /* This PLUG supersedes an UNPLUG still waiting for its RESULT. */
    display->unplugReplyPending = FALSE;
    ReleaseSRWLockExclusive(&display->swapLock);
    ReleaseSRWLockExclusive(&device->controlSendLock);
    if (ready)
        VddSendControlState(device, DISPLAY_CONTROL_RESULT, index, DISPLAY_CONTROL_ADOPTED);
    else
        WdfWorkItemEnqueue(display->hDisplayWork);
}

/* Reads one host's control packets until it disconnects or the driver stops. */
static void VddServeControl(VDD_DEVICE_CONTEXT* device, AsbConn* connection)
{
    DisplayControlPacket packet;
    UINT have = 0;
    while (!InterlockedCompareExchange(&device->controlStop, 0, 0)) {
        int ready = asb_poll(connection, 500);
        if (ready == 0) continue;
        if (ready < 0) return;
        int received = asb_recv(connection, (char*)&packet + have, (int)(sizeof(packet) - have));
        if (received <= 0) return;
        have += (UINT)received;
        if (have < sizeof(packet)) continue;
        have = 0;
        if (packet.magic != DISPLAY_CONTROL_MAGIC) {
            VddLog("Control: bad packet, closing");
            return;
        }
        if (packet.version != DISPLAY_CONTROL_VERSION) continue;
        VddHandleControl(device, &packet);
    }
}

static DWORD WINAPI VddControlThread(LPVOID parameter)
{
    VDD_DEVICE_CONTEXT* device = (VDD_DEVICE_CONTEXT*)parameter;
    ULONGLONG lostAt = 0;
    VddEnsureTransportInit();
    if (asb_transport_is_ivshmem()) {
        VddLog("Control: shared memory transport, extra displays unavailable");
        return 0;
    }
    while (!InterlockedCompareExchange(&device->controlStop, 0, 0)) {
        AsbListener* l = asb_listen(ASB_CH_DISPLAY_CONTROL);
        if (!l) {
            VddLog("Control: asb_listen(ch%d) failed, retrying in 3s", ASB_CH_DISPLAY_CONTROL);
            for (int w = 0; w < 3000 && !InterlockedCompareExchange(&device->controlStop, 0, 0); w += 500)
                Sleep(500);
            continue;
        }
        VddLog("Control: listening on ch%d", ASB_CH_DISPLAY_CONTROL);
        while (!InterlockedCompareExchange(&device->controlStop, 0, 0)) {
            AsbConn* connection = asb_accept(l, 1000);
            if (!connection) {
                if (lostAt && GetTickCount64() - lostAt >= VDD_CONTROL_GRACE_MS) {
                    VddUnplugExtras(device);
                    lostAt = 0;
                }
                continue;
            }
            VddLog("Control: host connected");
            lostAt = 0;
            /* A send to a host that stops reading gives up after a second. */
            asb_set_timeout(connection, 1000, 1000);
            AcquireSRWLockExclusive(&device->controlConnLock);
            AcquireSRWLockExclusive(&device->controlSendLock);
            /* Work on the monitor survives reconnects. Its old reply does not. */
            for (UINT i = 0; i < VDD_MAX_DISPLAYS; ++i) {
                VDD_DISPLAY* display = &device->display[i];
                AcquireSRWLockExclusive(&display->swapLock);
                ++display->plugRevision;
                display->plugReplyPending = FALSE;
                display->unplugReplyPending = FALSE;
                ReleaseSRWLockExclusive(&display->swapLock);
            }
            device->hControlConn = connection;
            ReleaseSRWLockExclusive(&device->controlSendLock);
            ReleaseSRWLockExclusive(&device->controlConnLock);
            VddServeControl(device, connection);
            AcquireSRWLockExclusive(&device->controlConnLock);
            AcquireSRWLockExclusive(&device->controlSendLock);
            device->hControlConn = NULL;
            ReleaseSRWLockExclusive(&device->controlSendLock);
            AsbConn* closing = connection;
            VddCloseConn(&closing);
            ReleaseSRWLockExclusive(&device->controlConnLock);
            VddLog("Control: host disconnected");
            lostAt = GetTickCount64();
        }
        asb_close_listener(l);
    }
    return 0;
}

static void VddStartControl(VDD_DEVICE_CONTEXT* device)
{
    if (device->hControlThread) return;
    InterlockedExchange(&device->controlStop, 0);
    device->hControlThread = CreateThread(NULL, 0, VddControlThread, device, 0, NULL);
    if (!device->hControlThread)
        VddLog("Control: CreateThread failed err=%u", GetLastError());
}

static void VddStopControl(VDD_DEVICE_CONTEXT* device)
{
    InterlockedExchange(&device->controlStop, 1);
    /* Wake a send blocked on the connection; the control thread still owns
       and closes it (controlConnLock keeps it from being closed meanwhile). */
    AcquireSRWLockShared(&device->controlConnLock);
    if (device->hControlConn) {
        unsigned long long s = asb_conn_socket_u64(device->hControlConn);
        if (s != ~0ull) shutdown((SOCKET)s, SD_BOTH);
    }
    ReleaseSRWLockShared(&device->controlConnLock);
    if (!device->hControlThread) return;
    WaitForSingleObject(device->hControlThread, INFINITE);
    CloseHandle(device->hControlThread);
    device->hControlThread = NULL;
}

static void VddPreferHardwareRenderAdapter(IDDCX_ADAPTER adapterObject)
{
#pragma warning(suppress: 4127)
    if (!IDD_IS_FUNCTION_AVAILABLE(IddCxAdapterSetRenderAdapter)) return;
    IDXGIFactory1* factory = NULL;
    if (CreateDXGIFactory1(IID_PPV_ARGS(&factory)) != S_OK) return;
    for (UINT index = 0; ; ++index) {
        IDXGIAdapter1* adapter = NULL;
        if (factory->EnumAdapters1(index, &adapter) != S_OK) break;
        DXGI_ADAPTER_DESC1 desc = {};
        HRESULT hr = adapter->GetDesc1(&desc);
        adapter->Release();
        if (hr != S_OK || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
        IDARG_IN_ADAPTERSETRENDERADAPTER args = {};
        args.PreferredRenderAdapter = desc.AdapterLuid;
        IddCxAdapterSetRenderAdapter(adapterObject, &args);
        break;
    }
    factory->Release();
}

_Use_decl_annotations_
NTSTATUS VddAdapterInitFinished(
    IDDCX_ADAPTER AdapterObject,
    const IDARG_IN_ADAPTER_INIT_FINISHED* pInArgs)
{
    IndirectDeviceContextWrapper* pWrapper =
        WdfObjectGet_IndirectDeviceContextWrapper(AdapterObject);

    VddLog("AdapterInitFinished: AdapterInitStatus=0x%08X", pInArgs->AdapterInitStatus);

    if (NT_SUCCESS(pInArgs->AdapterInitStatus))
    {
        VddLog("AdapterInitFinished: adapter init succeeded");
        VddFinishInit(pWrapper->pContext);
        VddPreferHardwareRenderAdapter(AdapterObject);
        VddEnsureTransportInit();
        if (asb_transport_is_ivshmem())
            return VddCreateMonitor(&pWrapper->pContext->display[0]);
        /* Wait for the host's saved primary size before publishing any EDID. */
        VddStartControl(pWrapper->pContext);
        return pWrapper->pContext->hControlThread ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
    }

    VddLog("AdapterInitFinished: adapter init FAILED, not creating monitor");
    return STATUS_SUCCESS;
}

/* ========================================================================= */
/*  WDF: D0 Entry (device power-up)                                          */
/* ========================================================================= */

_Use_decl_annotations_
NTSTATUS VddDeviceD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState)
{
    VddLog("D0Entry: entered (Device=%p, PreviousState=%d)", (void*)Device, (int)PreviousState);

    /* Set GPU scheduling priority to realtime for this process (WUDFHost.exe) */
    {
        NTSTATUS st = D3DKMTSetProcessSchedulingPriorityClass(
            GetCurrentProcess(), D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME);
        VddLog("D0Entry: D3DKMTSetProcessSchedulingPriorityClass(REALTIME) = 0x%08X", st);
    }

    IndirectDeviceContextWrapper* pWrapper =
        WdfObjectGet_IndirectDeviceContextWrapper(Device);

    if (pWrapper && pWrapper->pContext)
    {
        VddLog("D0Entry: have context, calling VddInitAdapter");
        VddInitAdapter(pWrapper->pContext);
    }
    else
    {
        VddLog("D0Entry: WARNING - no context (pWrapper=%p)", (void*)pWrapper);
    }

    VddLog("D0Entry: returning STATUS_SUCCESS");
    return STATUS_SUCCESS;
}

/* ========================================================================= */
/*  WDF: EvtCleanupCallback                                                  */
/* ========================================================================= */

static void EvtCleanupCallback(WDFOBJECT Object)
{
    VddLog("EvtCleanupCallback: entered (Object=%p)", (void*)Object);
    IndirectDeviceContextWrapper* pWrapper =
        WdfObjectGet_IndirectDeviceContextWrapper(Object);
    if (pWrapper && pWrapper->pContext)
    {
        VddLog("EvtCleanupCallback: cleaning up context %p", (void*)pWrapper->pContext);
        VddContextCleanup(pWrapper->pContext);
        free(pWrapper->pContext);
        pWrapper->pContext = NULL;
    }
    else
    {
        VddLog("EvtCleanupCallback: no context to clean up");
    }
}

/* ========================================================================= */
/*  WDF: Device Add                                                          */
/* ========================================================================= */

_Use_decl_annotations_
NTSTATUS VddDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT pDeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;
    IDD_CX_CLIENT_CONFIG iddConfig;
    WDF_OBJECT_ATTRIBUTES attr;
    WDFDEVICE hDevice = NULL;
    IndirectDeviceContextWrapper* pWrapper;
    VDD_DEVICE_CONTEXT* ctx;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(Driver);

    VddLog("DeviceAdd: entered");

    /* PnP power callbacks FIRST */
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);
    pnpCallbacks.EvtDeviceD0Entry = VddDeviceD0Entry;
    WdfDeviceInitSetPnpPowerEventCallbacks(pDeviceInit, &pnpCallbacks);
    VddLog("DeviceAdd: PnP callbacks set");

    /* Configure IddCx callbacks */
    IDD_CX_CLIENT_CONFIG_INIT(&iddConfig);

    iddConfig.EvtIddCxAdapterInitFinished               = VddAdapterInitFinished;
    iddConfig.EvtIddCxMonitorGetDefaultDescriptionModes  = VddMonitorGetDefaultModes;
    iddConfig.EvtIddCxMonitorAssignSwapChain             = VddMonitorAssignSwapChain;
    iddConfig.EvtIddCxMonitorUnassignSwapChain           = VddMonitorUnassignSwapChain;

    /* Use v2 callbacks when compiled with IddCx 1.10+ */
    if (IDD_IS_FIELD_AVAILABLE(IDD_CX_CLIENT_CONFIG, EvtIddCxAdapterQueryTargetInfo)) {
        VddLog("DeviceAdd: registering v2 callbacks (IddCx 1.10+)");
        iddConfig.EvtIddCxAdapterQueryTargetInfo            = VddAdapterQueryTargetInfo;
        iddConfig.EvtIddCxMonitorSetDefaultHdrMetaData      = VddMonitorSetDefaultHdrMetadata;
        iddConfig.EvtIddCxParseMonitorDescription2          = VddParseMonitorDescription2;
        iddConfig.EvtIddCxMonitorQueryTargetModes2          = VddMonitorQueryTargetModes2;
        iddConfig.EvtIddCxAdapterCommitModes2               = VddAdapterCommitModes2;
        iddConfig.EvtIddCxMonitorSetGammaRamp               = VddMonitorSetGammaRamp;
    } else {
        VddLog("DeviceAdd: registering v1 callbacks");
        iddConfig.EvtIddCxParseMonitorDescription           = VddParseMonitorDescription;
        iddConfig.EvtIddCxMonitorQueryTargetModes            = VddMonitorQueryTargetModes;
        iddConfig.EvtIddCxAdapterCommitModes                = VddAdapterCommitModes;
    }

    st = IddCxDeviceInitConfig(pDeviceInit, &iddConfig);
    if (!NT_SUCCESS(st))
    {
        VddLog("DeviceAdd: IddCxDeviceInitConfig FAILED st=0x%08X", st);
        return st;
    }
    VddLog("DeviceAdd: IddCxDeviceInitConfig succeeded");

    /* Create WDFDEVICE with IndirectDeviceContextWrapper + EvtCleanupCallback */
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, IndirectDeviceContextWrapper);
    attr.EvtCleanupCallback = EvtCleanupCallback;

    st = WdfDeviceCreate(&pDeviceInit, &attr, &hDevice);
    if (!NT_SUCCESS(st))
    {
        VddLog("DeviceAdd: WdfDeviceCreate FAILED st=0x%08X", st);
        return st;
    }
    VddLog("DeviceAdd: WdfDeviceCreate succeeded (hDevice=%p)", (void*)hDevice);

    st = IddCxDeviceInitialize(hDevice);
    if (!NT_SUCCESS(st))
    {
        VddLog("DeviceAdd: IddCxDeviceInitialize FAILED st=0x%08X", st);
        return st;
    }
    VddLog("DeviceAdd: IddCxDeviceInitialize succeeded");

    /* Heap-allocate device context */
    ctx = (VDD_DEVICE_CONTEXT*)malloc(sizeof(VDD_DEVICE_CONTEXT));
    if (!ctx)
    {
        VddLog("DeviceAdd: malloc for VDD_DEVICE_CONTEXT FAILED");
        return STATUS_NO_MEMORY;
    }

    VddContextInit(ctx, hDevice);

    pWrapper = WdfObjectGet_IndirectDeviceContextWrapper(hDevice);
    pWrapper->pContext = ctx;

    /* Each display gets its own work item and recovery timer. Both run on WDF
       threads, where IddCx calls (MonitorCreate, Arrival, Departure) are safe. */
    for (UINT i = 0; i < VDD_MAX_DISPLAYS; ++i) {
        VDD_DISPLAY* display = &ctx->display[i];

        WDF_WORKITEM_CONFIG workConfig;
        WDF_WORKITEM_CONFIG_INIT(&workConfig, VddDisplayWork);
        workConfig.AutomaticSerialization = FALSE;
        WDF_OBJECT_ATTRIBUTES workAttrs;
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&workAttrs, DisplayWorkContext);
        workAttrs.ParentObject = hDevice;
        WDFWORKITEM hWork = NULL;
        st = WdfWorkItemCreate(&workConfig, &workAttrs, &hWork);
        if (NT_SUCCESS(st)) {
            WdfObjectGet_DisplayWorkContext(hWork)->pContext = display;
            display->hDisplayWork = hWork;
        } else {
            VddLog("Display %u: work item creation failed 0x%08X", i, st);
        }

        WDF_TIMER_CONFIG timerConfig;
        WDF_OBJECT_ATTRIBUTES timerAttrs;
        WDFTIMER hTimer = NULL;
        WDF_TIMER_CONFIG_INIT(&timerConfig, VddRecoveryTimerCallback);
        timerConfig.AutomaticSerialization = FALSE;
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&timerAttrs, RecoveryTimerContext);
        timerAttrs.ParentObject = hDevice;
        st = WdfTimerCreate(&timerConfig, &timerAttrs, &hTimer);
        if (NT_SUCCESS(st)) {
            WdfObjectGet_RecoveryTimerContext(hTimer)->pContext = display;
            display->hRecoveryTimer = hTimer;
        } else {
            VddLog("Display %u: WdfTimerCreate FAILED st=0x%08X (recovery disabled)", i, st);
        }
    }

    VddLog("DeviceAdd: complete, context=%p", (void*)ctx);
    return STATUS_SUCCESS;
}

/* ========================================================================= */
/*  WDF: Driver Unload                                                       */
/* ========================================================================= */

_Use_decl_annotations_
VOID VddDriverUnload(WDFDRIVER Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    VddLog("DriverUnload: called");
}

/* ========================================================================= */
/*  DllMain                                                                  */
/* ========================================================================= */

extern "C" BOOL WINAPI DllMain(
    _In_ HINSTANCE hInstance,
    _In_ UINT dwReason,
    _In_opt_ LPVOID lpReserved)
{
    UNREFERENCED_PARAMETER(hInstance);
    UNREFERENCED_PARAMETER(lpReserved);
    if (dwReason == DLL_PROCESS_ATTACH) {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
        VddLog("DllMain: DLL_PROCESS_ATTACH (WSAStartup done)");
    } else if (dwReason == DLL_PROCESS_DETACH) {
        VddLog("DllMain: DLL_PROCESS_DETACH");
        WSACleanup();
    }
    return TRUE;
}

/* ========================================================================= */
/*  DriverEntry                                                              */
/* ========================================================================= */

_Use_decl_annotations_
extern "C" NTSTATUS DriverEntry(
    PDRIVER_OBJECT pDriverObject,
    PUNICODE_STRING pRegistryPath)
{
    VddLog("DriverEntry: entered (pDriverObject=%p)", pDriverObject);

    WDF_DRIVER_CONFIG config;
    WDF_OBJECT_ATTRIBUTES attributes;

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    WDF_DRIVER_CONFIG_INIT(&config, VddDeviceAdd);
    config.EvtDriverUnload = VddDriverUnload;

    NTSTATUS st = WdfDriverCreate(pDriverObject, pRegistryPath, &attributes, &config, WDF_NO_HANDLE);

    if (!NT_SUCCESS(st))
    {
        VddLog("DriverEntry: WdfDriverCreate FAILED st=0x%08X", st);
    }
    else
    {
        VddLog("DriverEntry: WdfDriverCreate succeeded");
    }

    return st;
}
