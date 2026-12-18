/*
 * appsandbox-input.exe — Console-session input injector for AppSandbox.
 *
 * Runs in the interactive console session (Session 1+), spawned by the agent
 * service via CreateProcessAsUser. Receives InputPacket messages from the host
 * over the AppSandbox transport (asb_transport, ASB_CH_INPUT: AF_HYPERV on a
 * Windows host, ivshmem shared memory on a macOS host) and calls SendInput to
 * inject mouse/keyboard events into the active desktop.
 *
 * Logs to C:\Windows\AppSandbox\input.log (beside agent.log).
 */

#include "../transport/asb_transport.h"
#include "../../src/core/protocol.h"
#include <windows.h>
#include <cfgmgr32.h>
#include <winioctl.h>
#include "../gamepad/AppSandboxPad.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include "../transport/asb_gamepad_worker.h"

#pragma comment(lib, "user32.lib")

/* ---- Displays ----
 * The display driver gives display N (index N - 1) the EDID manufacturer
 * "ASB" and product code N. The input helper finds each display's place on
 * the guest desktop from that, so a position from a display's window lands on
 * that display. The table is read again when the desktop's layout changes,
 * when a display's cached rectangle is no longer a monitor's, and at least
 * once a second. */

#define ASB_EDID_MANUFACTURER 0x6206u   /* "ASB", EDID bytes 8-9 */

typedef struct {
    RECT rect[ASB_DISPLAY_MAX];
    WCHAR device[ASB_DISPLAY_MAX][CCHDEVICENAME];  /* each display's GDI name */
    BYTE found[ASB_DISPLAY_MAX];
    ULONGLONG read_at;
    RECT desktop;           /* the virtual desktop when the table was read */
    int monitors;           /* and its number of monitors */
    BOOL pointer_unplaced;  /* the last position could not be placed: clicks are held back */
    InputPacket last_move;  /* that position, tried again before a click */
    UINT target;            /* 1 + the display of the last placed position, 0 for none */
    RECT target_rect;       /* that display's rectangle when the position was placed */
    BOOL withheld;          /* a press or wheel turn was held back since the last query */
    BOOL move_failed;       /* a compound click may still retry before its barrier */
    BOOL moved_relative;    /* relative movement came after the last placed position */
    UINT buttons;           /* buttons this connection pressed and has not released */
    UINT pending_focus; /* one plus connector, until inherited releases complete */
    UINT rejected_ups;      /* of those, buttons whose release SendInput refused: tried again
                               before new pointer input and at each barrier */
} DisplayMap;

static void desktop_layout(RECT *desktop, int *monitors)
{
    desktop->left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    desktop->top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    desktop->right = desktop->left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
    desktop->bottom = desktop->top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
    *monitors = GetSystemMetrics(SM_CMONITORS);
}

static void display_map_read(DisplayMap *map)
{
    UINT32 path_count = 0, mode_count = 0;
    DISPLAYCONFIG_PATH_INFO *paths = NULL;
    DISPLAYCONFIG_MODE_INFO *modes = NULL;
    LONG status;

    ZeroMemory(map->found, sizeof(map->found));
    map->read_at = GetTickCount64();
    desktop_layout(&map->desktop, &map->monitors);
    do {
        free(paths); free(modes);
        paths = NULL; modes = NULL;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS)
            return;
        paths = (DISPLAYCONFIG_PATH_INFO *)calloc(path_count ? path_count : 1, sizeof(*paths));
        modes = (DISPLAYCONFIG_MODE_INFO *)calloc(mode_count ? mode_count : 1, sizeof(*modes));
        if (!paths || !modes) { free(paths); free(modes); return; }
        status = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths, &mode_count, modes, NULL);
    } while (status == ERROR_INSUFFICIENT_BUFFER);
    if (status == ERROR_SUCCESS) {
        for (UINT32 i = 0; i < path_count; ++i) {
            DISPLAYCONFIG_TARGET_DEVICE_NAME name;
            DISPLAYCONFIG_SOURCE_DEVICE_NAME source;
            UINT32 source_mode = paths[i].sourceInfo.modeInfoIdx;
            UINT index;
            ZeroMemory(&name, sizeof(name));
            ZeroMemory(&source, sizeof(source));
            source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            source.header.size = sizeof(source);
            source.header.adapterId = paths[i].sourceInfo.adapterId;
            source.header.id = paths[i].sourceInfo.id;
            name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
            name.header.size = sizeof(name);
            name.header.adapterId = paths[i].targetInfo.adapterId;
            name.header.id = paths[i].targetInfo.id;
            if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS ||
                !name.flags.edidIdsValid ||
                (name.edidManufactureId != ASB_EDID_MANUFACTURER &&
                 name.edidManufactureId != 0x0662u) ||
                !name.edidProductCodeId || name.edidProductCodeId > ASB_DISPLAY_MAX ||
                source_mode == DISPLAYCONFIG_PATH_MODE_IDX_INVALID || source_mode >= mode_count ||
                modes[source_mode].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE ||
                DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS)
                continue;
            index = name.edidProductCodeId - 1u;
            wcscpy_s(map->device[index], CCHDEVICENAME, source.viewGdiDeviceName);
            map->rect[index].left = modes[source_mode].sourceMode.position.x;
            map->rect[index].top = modes[source_mode].sourceMode.position.y;
            map->rect[index].right = map->rect[index].left + (LONG)modes[source_mode].sourceMode.width;
            map->rect[index].bottom = map->rect[index].top + (LONG)modes[source_mode].sourceMode.height;
            map->found[index] = map->rect[index].right > map->rect[index].left &&
                                map->rect[index].bottom > map->rect[index].top;
        }
    }
    free(paths); free(modes);
}

/* The rectangle of display `index` on the guest desktop, in physical pixels.
   FALSE when that display is not on the desktop. */
static BOOL display_rect(DisplayMap *map, UINT index, RECT *rect)
{
    RECT desktop;
    int monitors;
    BOOL stale;
    if (index >= ASB_DISPLAY_MAX) return FALSE;
    desktop_layout(&desktop, &monitors);
    stale = !map->read_at || GetTickCount64() - map->read_at >= 1000 ||
            (!map->found[index] && GetTickCount64() - map->read_at >= 100) ||
            !EqualRect(&desktop, &map->desktop) || monitors != map->monitors;
    if (!stale && map->found[index]) {
        /* A rearrangement can keep the desktop's bounds: the cached
           rectangle must still be exactly a monitor's, and that monitor
           must still be this display (two displays of one size can swap). */
        MONITORINFOEXW info;
        POINT center = { (map->rect[index].left + map->rect[index].right) / 2,
                         (map->rect[index].top + map->rect[index].bottom) / 2 };
        HMONITOR monitor = MonitorFromPoint(center, MONITOR_DEFAULTTONULL);
        ZeroMemory(&info, sizeof(info));
        info.cbSize = sizeof(info);
        stale = !monitor || !GetMonitorInfoW(monitor, (MONITORINFO *)&info) ||
                !EqualRect(&info.rcMonitor, &map->rect[index]) ||
                wcscmp(info.szDevice, map->device[index]) != 0;
    }
    if (stale) display_map_read(map);
    if (!map->found[index]) return FALSE;
    *rect = map->rect[index];
    return TRUE;
}

typedef struct {
    BYTE scan[2][256];
    BYTE vk[2][256];
} PhysicalKeyState;

/* ---- Logging ---- */

static void input_log(const char *fmt, ...)
{
    FILE *f;
    va_list ap;
    SYSTEMTIME st;

    if (fopen_s(&f, "C:\\Windows\\AppSandbox\\input.log", "a") != 0 || !f)
        return;
    GetLocalTime(&st);
    fprintf(f, "[%04d-%02d-%02d %02d:%02d:%02d] ",
        st.wYear, st.wMonth, st.wDay,
        st.wHour, st.wMinute, st.wSecond);
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fprintf(f, "\n");
    fclose(f);
}

/* Per-monitor DPI awareness keeps GetSystemMetrics in the same physical pixel
 * space as the host framebuffer coordinates normalized for SendInput. */
static BOOL initialize_dpi_awareness(void)
{
    if (SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2))
        return TRUE;
    /* A manifest or compatibility setting may already have set the process
     * default. Input is received/injected on this thread, so override it here. */
    if (SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2))
        return TRUE;
    input_log("Cannot enable per-monitor DPI awareness: %lu", GetLastError());
    return FALSE;
}

/* ---- Desktop switching ---- */

static void switch_to_input_desktop(void)
{
    HDESK desk = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (desk) {
        SetThreadDesktop(desk);
        CloseDesktop(desk);
    }
}

/* ---- Input injection ---- */

/* Moves the pointer to an absolute position. Returns TRUE when it was placed;
   FALSE leaves clicks held back (pointer_unplaced) until a position is. */
/* Windows maps an absolute coordinate to pixel coordinate * size / 65536.
   The middle of the coordinates that map to the pixel lands on it, where a
   value scaled by 65535 / (size - 1) can land on the pixel before it. */
static LONG absolute_coordinate(UINT32 pixel, UINT32 size)
{
    UINT64 first = ((UINT64)pixel * 65536 + size - 1) / size;
    UINT64 last = (((UINT64)pixel + 1) * 65536 + size - 1) / size - 1;
    UINT64 value = (first + last) / 2;
    return (LONG)(value > INPUT_MOUSE_ABSOLUTE_MAX ? INPUT_MOUSE_ABSOLUTE_MAX : value);
}

static BOOL inject_move(const InputPacket *pkt, UINT mouse_version, DisplayMap *map)
{
    INPUT inp;
    UINT result;
    UINT display = pkt->param3 >> INPUT_MOUSE_DISPLAY_SHIFT;
    UINT target = 0;
    RECT rect;
    ZeroMemory(&inp, sizeof(inp));
    inp.type = INPUT_MOUSE;
    if ((pkt->param3 & 0xFFu) == INPUT_MOUSE_NORMALIZED &&
        mouse_version >= INPUT_MOUSE_NORMALIZED_VERSION &&
        (!display || mouse_version >= INPUT_MOUSE_DISPLAY_VERSION)) {
        if (pkt->param1 > INPUT_MOUSE_ABSOLUTE_MAX ||
            pkt->param2 > INPUT_MOUSE_ABSOLUTE_MAX) return FALSE;
        map->last_move = *pkt;
        if (mouse_version >= INPUT_MOUSE_DISPLAY_VERSION && display_rect(map, display, &rect)) {
            /* Place the point on its display, then normalize it to the
               whole virtual desktop. */
            int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
            int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
            int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
            int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
            LONG x = rect.left + (LONG)(((UINT64)pkt->param1 * (UINT32)(rect.right - rect.left - 1) + INPUT_MOUSE_ABSOLUTE_MAX / 2) / INPUT_MOUSE_ABSOLUTE_MAX);
            LONG y = rect.top + (LONG)(((UINT64)pkt->param2 * (UINT32)(rect.bottom - rect.top - 1) + INPUT_MOUSE_ABSOLUTE_MAX / 2) / INPUT_MOUSE_ABSOLUTE_MAX);
            if (vw <= 1 || vh <= 1 || x < vx || y < vy || x >= vx + vw || y >= vy + vh) {
                map->pointer_unplaced = TRUE;
                map->target = display + 1;
                map->moved_relative = FALSE;
                return FALSE;
            }
            inp.mi.dx = absolute_coordinate((UINT32)(x - vx), (UINT32)vw);
            inp.mi.dy = absolute_coordinate((UINT32)(y - vy), (UINT32)vh);
            inp.mi.dwFlags = MOUSEEVENTF_VIRTUALDESK;
            target = display + 1;
            map->target_rect = rect;
        } else if (display || mouse_version >= INPUT_MOUSE_DISPLAY_VERSION) {
            /* That display is not on the desktop: the pointer stays where
               it is, so the clicks meant for it are held back. Every App
               Sandbox display driver names display 1 (product code 1), so
               with version 3 a missing display 1 is not stood in for by
               whichever monitor remains; older hosts keep the primary
               screen. The display asked for stays the target, so a press
               after relative movement is still checked against it. */
            map->pointer_unplaced = TRUE;
            map->target = display + 1;
            map->moved_relative = FALSE;
            return FALSE;
        } else {
            inp.mi.dx = (LONG)pkt->param1;
            inp.mi.dy = (LONG)pkt->param2;
        }
    } else if (pkt->param3 == 0) {
        int screen_w = GetSystemMetrics(SM_CXSCREEN);
        int screen_h = GetSystemMetrics(SM_CYSCREEN);
        map->last_move = *pkt;
        if (screen_w <= 1) screen_w = 1920;
        if (screen_h <= 1) screen_h = 1080;
        inp.mi.dx = absolute_coordinate(pkt->param1 < (UINT32)screen_w ? pkt->param1 : (UINT32)screen_w - 1, (UINT32)screen_w);
        inp.mi.dy = absolute_coordinate(pkt->param2 < (UINT32)screen_h ? pkt->param2 : (UINT32)screen_h - 1, (UINT32)screen_h);
    } else {
        return FALSE;
    }
    inp.mi.dwFlags |= MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
    result = SendInput(1, &inp, sizeof(INPUT));
    if (result == 0)
        input_log("SendInput(MOUSE_MOVE) failed: %lu", GetLastError());
    map->pointer_unplaced = result == 0;
    map->target = target;
    map->moved_relative = FALSE;
    return result != 0;
}

/* TRUE when the pointer is on the display the last position was placed on,
   or when that position named no display. A display that moved since the
   position was placed has that position somewhere else: FALSE, so it is
   placed again. After relative movement there is no position to keep. */
static BOOL pointer_on_target(DisplayMap *map)
{
    RECT rect;
    POINT point;
    if (!map->target) return TRUE;
    return display_rect(map, map->target - 1, &rect) &&
           GetPhysicalCursorPos(&point) && PtInRect(&rect, point) &&
           (map->moved_relative || EqualRect(&rect, &map->target_rect));
}

/* Before a press or the wheel: when the last position could not be placed
   (its display was missing), or the pointer is no longer on that position's
   display, try it again; TRUE once the pointer is placed there. After
   relative movement (game mode, or movement pushed past the picture's edge)
   there is no position to place again: a pointer that left the display
   holds the press back. */
static BOOL pointer_placed(UINT mouse_version, DisplayMap *map)
{
    InputPacket retry;
    if (!map->pointer_unplaced && pointer_on_target(map)) return TRUE;
    if (map->moved_relative) return FALSE;
    if (map->last_move.magic != INPUT_MAGIC) return FALSE;
    retry = map->last_move;
    return inject_move(&retry, mouse_version, map) && pointer_on_target(map);
}

static void inject_input(const InputPacket *pkt, UINT mouse_version, DisplayMap *map)
{
    INPUT inp;
    UINT result;
    ZeroMemory(&inp, sizeof(inp));
    switch_to_input_desktop();

    switch (pkt->type) {
    case INPUT_MOUSE_MOVE:
        map->move_failed = !inject_move(pkt, mouse_version, map);
        break;
    case INPUT_MOUSE_BUTTON: {
        inp.type = INPUT_MOUSE;
        switch (pkt->param1) {
        case INPUT_BTN_LEFT:
            inp.mi.dwFlags = pkt->param2 ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
            break;
        case INPUT_BTN_RIGHT:
            inp.mi.dwFlags = pkt->param2 ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
            break;
        case INPUT_BTN_MIDDLE:
            inp.mi.dwFlags = pkt->param2 ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
            break;
        default:
            return;
        }
        /* A press waits for a placed pointer; a release always goes, so no
           button is left held. */
        if (pkt->param2 && !pointer_placed(mouse_version, map)) { map->withheld = TRUE; return; }
        if (pkt->param2) map->move_failed = FALSE;
        result = SendInput(1, &inp, sizeof(INPUT));
        if (result == 0) {
            map->withheld = TRUE;
            /* A refused release leaves the button down: it is not a held
               button the host meant to keep. */
            if (!pkt->param2 && (map->buttons & (1u << pkt->param1)))
                map->rejected_ups |= 1u << pkt->param1;
            input_log("SendInput(MOUSE_BUTTON btn=%u down=%u) failed: %lu",
                       pkt->param1, pkt->param2, GetLastError());
        } else if (pkt->param2) map->buttons |= 1u << pkt->param1;
        else {
            map->buttons &= ~(1u << pkt->param1);
            map->rejected_ups &= ~(1u << pkt->param1);
        }
        break;
    }
    case INPUT_MOUSE_WHEEL: {
        inp.type = INPUT_MOUSE;
        if (!pointer_placed(mouse_version, map)) { map->withheld = TRUE; return; }
        map->move_failed = FALSE;
        inp.mi.dwFlags = MOUSEEVENTF_WHEEL;
        inp.mi.mouseData = (DWORD)(INT32)pkt->param1;
        result = SendInput(1, &inp, sizeof(INPUT));
        if (result == 0) {
            map->withheld = TRUE;
            input_log("SendInput(MOUSE_WHEEL delta=%d) failed: %lu",
                       (INT32)pkt->param1, GetLastError());
        }
        break;
    }
    case INPUT_KEY: {
        inp.type = INPUT_KEYBOARD;
        inp.ki.wVk = (WORD)pkt->param1;
        inp.ki.wScan = (WORD)pkt->param2;
        inp.ki.dwFlags = 0;
        if (pkt->param3 & 1) inp.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
        if (pkt->param3 & 2) inp.ki.dwFlags |= KEYEVENTF_KEYUP;
        result = SendInput(1, &inp, sizeof(INPUT));
        if (result == 0)
            input_log("SendInput(KEY vk=0x%X scan=0x%X flags=0x%X) failed: %lu",
                       pkt->param1, pkt->param2, pkt->param3, GetLastError());
        break;
    }
    }
}

static BOOL is_function_key(UINT32 vk)
{
    return vk == VK_CANCEL || vk == VK_PAUSE || vk == VK_SNAPSHOT ||
           vk == VK_SLEEP || (vk >= VK_BROWSER_BACK && vk <= VK_LAUNCH_APP2);
}

static UINT unicode_utf16(UINT32 scalar, WORD units[2])
{
    if (!scalar || scalar > 0x10ffff || (scalar >= 0xd800 && scalar <= 0xdfff)) return 0;
    if (scalar <= 0xffff) { units[0] = (WORD)scalar; return 1; }
    scalar -= 0x10000;
    units[0] = (WORD)(0xd800 + (scalar >> 10));
    units[1] = (WORD)(0xdc00 + (scalar & 0x3ff));
    return 2;
}

static void inject_unicode(const InputPacket *pkt)
{
    WORD units[2];
    UINT count = unicode_utf16(pkt->param1, units);
    INPUT events[4] = {0};
    if (!count || pkt->param2 || pkt->param3)
        return;
    for (UINT i = 0; i < count; ++i) {
        events[i * 2].type = INPUT_KEYBOARD;
        events[i * 2].ki.wScan = units[i];
        events[i * 2].ki.dwFlags = KEYEVENTF_UNICODE;
        events[i * 2 + 1] = events[i * 2];
        events[i * 2 + 1].ki.dwFlags |= KEYEVENTF_KEYUP;
    }
    switch_to_input_desktop();
    if (SendInput(count * 2, events, sizeof(INPUT)) != count * 2)
        input_log("SendInput(UNICODE) failed: %lu", GetLastError());
}

/* Only a click that takes control of a viewer can clear a game clip
   confined to another display. Never install a persistent guest clip. */
static void focus_display(DisplayMap *map, UINT index)
{
    RECT target, clip, overlap;
    switch_to_input_desktop();
    if (display_rect(map, index, &target) && GetClipCursor(&clip) && !IsRectEmpty(&clip) &&
        !IntersectRect(&overlap, &clip, &target))
        ClipCursor(NULL);
}

/* A game can recenter the cursor on its own monitor. Before sending
   another raw delta, recover the viewer's last position on its monitor.
   Missing or inaccessible displays must not receive stray movement. */
static BOOL relative_target_ready(DisplayMap *map, UINT version)
{
    if (version < INPUT_MOUSE_DISPLAY_VERSION || !map->target) return TRUE;
    if (!map->pointer_unplaced && pointer_on_target(map)) return TRUE;
    InputPacket move = map->last_move;
    return move.magic == INPUT_MAGIC && move.type == INPUT_MOUSE_MOVE &&
           (move.param3 >> INPUT_MOUSE_DISPLAY_SHIFT) == map->target - 1 &&
           inject_move(&move, version, map) && pointer_on_target(map);
}

static void inject_relative_mouse(const InputPacket *pkt)
{
    INPUT inp = {0};
    inp.type = INPUT_MOUSE;
    inp.mi.dx = (LONG)(INT32)pkt->param1;
    inp.mi.dy = (LONG)(INT32)pkt->param2;
    inp.mi.dwFlags = MOUSEEVENTF_MOVE;
    SendInput(1, &inp, sizeof(inp));
}

static void inject_physical_key(const InputPacket *pkt, PhysicalKeyState *keys)
{
    INPUT inp;
    BYTE *held;
    UINT extended = (pkt->param3 & INPUT_KEY_EXTENDED) != 0;

    if (pkt->param2 > 0xFF ||
        (pkt->param3 & ~(INPUT_KEY_EXTENDED | INPUT_KEY_UP)))
        return;

    ZeroMemory(&inp, sizeof(inp));
    inp.type = INPUT_KEYBOARD;
    if (pkt->param2) {
        inp.ki.wScan = (WORD)pkt->param2;
        inp.ki.dwFlags = KEYEVENTF_SCANCODE;
        held = &keys->scan[extended][pkt->param2];
    } else {
        if (!is_function_key(pkt->param1))
            return;
        inp.ki.wVk = (WORD)pkt->param1;
        held = &keys->vk[extended][pkt->param1];
    }
    if (extended) inp.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    if (pkt->param3 & INPUT_KEY_UP) inp.ki.dwFlags |= KEYEVENTF_KEYUP;

    switch_to_input_desktop();
    if (SendInput(1, &inp, sizeof(inp)) == 1)
        *held = (pkt->param3 & INPUT_KEY_UP) == 0;
    else
        input_log("SendInput(PHYSICAL_KEY scan=0x%X flags=0x%X) failed: %lu",
                  pkt->param2, pkt->param3, GetLastError());
}

static void release_physical_keys(PhysicalKeyState *keys)
{
    UINT kind, extended, code;

    switch_to_input_desktop();
    for (kind = 0; kind < 2; kind++) {
        for (extended = 0; extended < 2; extended++) {
            for (code = 1; code < 256; code++) {
                BYTE *held = kind ? &keys->vk[extended][code] :
                                    &keys->scan[extended][code];
                INPUT inp;
                if (!*held) continue;
                ZeroMemory(&inp, sizeof(inp));
                inp.type = INPUT_KEYBOARD;
                inp.ki.dwFlags = KEYEVENTF_KEYUP;
                if (kind)
                    inp.ki.wVk = (WORD)code;
                else {
                    inp.ki.wScan = (WORD)code;
                    inp.ki.dwFlags |= KEYEVENTF_SCANCODE;
                }
                if (extended) inp.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
                if (SendInput(1, &inp, sizeof(inp)) == 0)
                    input_log("SendInput(key release) failed: %lu", GetLastError());
                *held = 0;
            }
        }
    }
}

/* Releases the buttons a connection pressed, when it ends: its host can no
   longer send their releases, and a newer connection's are not its own. */
static void release_mouse_buttons(DisplayMap *map, UINT mask)
{
    static const DWORD up[3] = {MOUSEEVENTF_LEFTUP, MOUSEEVENTF_RIGHTUP, MOUSEEVENTF_MIDDLEUP};
    UINT button;

    switch_to_input_desktop();
    for (button = 0; button < 3; button++) {
        INPUT inp;
        if (!(map->buttons & mask & (1u << button))) continue;
        ZeroMemory(&inp, sizeof(inp));
        inp.type = INPUT_MOUSE;
        inp.mi.dwFlags = up[button];
        if (SendInput(1, &inp, sizeof(inp)) == 0)
            input_log("SendInput(button release) failed: %lu", GetLastError());
        else
            map->buttons &= ~(1u << button);
    }
    map->rejected_ups &= map->buttons;
}

/* ---- Receive exactly len bytes (transport may deliver partial reads) ---- */

static int recv_full(AsbConn *c, void *buf, int len, GamepadWorker *worker)
{
    int got = 0;
    while (got < len) {
        if (gamepad_failed(worker)) return -1;
        int ready = asb_poll(c, 100);
        if (ready < 0) return -1;
        if (!ready) continue;
        int n = asb_recv(c, (char *)buf + got, len - got);
        if (n <= 0)
            return n;   /* 0 = peer closed, <0 = error */
        got += n;
    }
    return got;
}

typedef struct {
    HANDLE handle;
    DWORD attached,active,sequence[INPUT_PAD_SLOTS],probeError;
} Pads;

static BOOL poll_pads(Pads *pads,GamepadWorker *w)
{
    AsbPadFeedback state;
    DWORD bytes;
    BOOL ok=DeviceIoControl(pads->handle,ASB_PAD_POLL,NULL,0,&state,sizeof(state),&bytes,NULL);
    if (!ok || bytes!=sizeof(state) || state.version!=ASB_PAD_VERSION) {
        DWORD error=ok?ERROR_INVALID_DATA:GetLastError();
        DWORD affected=pads->attached|pads->active;
        input_log("Gamepad driver unavailable: %lu",error);
        CloseHandle(pads->handle);
        *pads=(Pads){INVALID_HANDLE_VALUE};
        if (!w) { pads->probeError=error;return FALSE; }
        for (unsigned i=0;i<INPUT_PAD_SLOTS;++i) {
            if (!(affected&(1u<<i))) continue;
            InputPacket reply=input_pad_status(0,error,i);
            if (!input_reply(w,&reply)) return FALSE;
        }
        return TRUE;
    }
    if (!w) return TRUE;
    if (state.active!=pads->active) {
        InputPacket reply=input_pad_status(state.active,0,0);
        if (!input_reply(w,&reply)) return FALSE;
        pads->active=state.active;
    }
    for (unsigned i=0;i<INPUT_PAD_SLOTS;++i) {
        if (pads->sequence[i]==state.motors[i].sequence) continue;
        pads->sequence[i]=state.motors[i].sequence;
        InputPacket reply={INPUT_MAGIC,INPUT_PAD_MOTORS,i,0,0};
        memcpy(&reply.param2,&state.motors[i].mask,8);
        if (!input_reply(w,&reply)) return FALSE;
    }
    return TRUE;
}

static BOOL open_pads(Pads *pads)
{
    WCHAR path[512];
    if (CM_Get_Device_Interface_ListW((LPGUID)&ASB_PAD_INTERFACE,NULL,path,ARRAYSIZE(path),
                                      CM_GET_DEVICE_INTERFACE_LIST_PRESENT)!=CR_SUCCESS || !*path) return FALSE;
    pads->handle=CreateFileW(path,GENERIC_READ|GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_WRITE,NULL,
                            OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,NULL);
    if (pads->handle==INVALID_HANDLE_VALUE) return FALSE;
    return poll_pads(pads,NULL);
}

static BOOL update_pad(Pads *pads,GamepadWorker *w,const InputPacket *pkt)
{
    AsbPadUpdate update={0};
    update.version=ASB_PAD_VERSION;
    uint32_t slot;
    InputPadState state={0};
    if (!input_pad_decode(pkt,&slot,&state)) return TRUE;
    C_ASSERT(ASB_PAD_COUNT==INPUT_PAD_SLOTS);
    C_ASSERT(sizeof(state)==sizeof(update.state));
    memcpy(&update.state,&state,sizeof(state));
    update.slot=slot;
    update.connected=pkt->type!=INPUT_PAD_REMOVE;
    DWORD bytes,error=0;
    if (pads->handle==INVALID_HANDLE_VALUE) {
        if (!update.connected) return TRUE;
        if (!open_pads(pads)) error=ERROR_DEVICE_NOT_CONNECTED;
    }
    if (!error && !DeviceIoControl(pads->handle,ASB_PAD_UPDATE,&update,sizeof(update),NULL,0,&bytes,NULL))
        error=GetLastError();
    if (error) {
        input_log("Gamepad update failed: %lu",error);
        if (!update.connected) return FALSE; /* reset before acknowledging a handoff */
        InputPacket reply=input_pad_status(pads->active,error,update.slot);
        return input_reply(w,&reply);
    }
    if (update.connected) pads->attached|=1u<<update.slot;
    else pads->attached&=~(1u<<update.slot);
    return update.connected || poll_pads(pads,w);
}

static int gamepad_worker(void *context)
{
    GamepadWorker *w=context;
    Pads pads={INVALID_HANDLE_VALUE};
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    LONGLONG next_poll=0;
    InputPacket pkt;
    for (;;) {
        int received=next_gamepad(w,&pkt,pads.attached!=0);
        if (received<0) break;
        if (received && pkt.type==INPUT_PAD_QUERY) {
            InputPacket reply=input_pad_reply(&pkt);
            if (reply.param1 && pads.handle==INVALID_HANDLE_VALUE && !open_pads(&pads)) reply.param1=0;
            if (!input_reply(w,&reply)) break;
        } else if (received && !update_pad(&pads,w,&pkt)) break;
        if (pads.attached) {
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            if (now.QuadPart>=next_poll) {
                if (!poll_pads(&pads,w)) break;
                next_poll=now.QuadPart+frequency.QuadPart/250;
            }
        }
    }
    fail_gamepads(w);
    if (pads.handle!=INVALID_HANDLE_VALUE) CloseHandle(pads.handle);
    return 0;
}

/* ---- Handle one host connection ---- */

static void handle_conn(AsbConn *c, UINT *pending_buttons)
{
    InputPacket pkt;
    PhysicalKeyState keys = {0};
    GamepadWorker worker={.client=c};
    asb_set_timeout(c,0,2000);
    UINT keyboard_version = 1;
    UINT mouse_version = 0;
    UINT pkt_count = 0;
    UINT32 ready = INPUT_READY_MAGIC;
    DisplayMap displays = {0};
    BOOL supports_withheld = FALSE;
    BOOL supports_unreleased = FALSE;
    displays.buttons = *pending_buttons;
    if (displays.buttons) release_mouse_buttons(&displays, *pending_buttons);
    *pending_buttons = displays.buttons;

    /* Tell the host we're ready to receive input. */
    if (asb_send(c, &ready, sizeof(ready)) != (int)sizeof(ready)) {
        input_log("Failed to send ready signal.");
        return;
    }
    input_log("Sent ready signal to host. Entering recv loop.");

    for (;;) {
        int n = recv_full(c, &pkt, (int)sizeof(pkt), &worker);
        if (n <= 0) {
            input_log("%s after %u packets.",
                       n == 0 ? "Host disconnected" : "recv error", pkt_count);
            break;
        }
        if (pkt.magic != INPUT_MAGIC) {
            input_log("Bad magic 0x%08X, skipping.", pkt.magic);
            continue;
        }
        pkt_count++;
        if (pkt_count == 1)
            input_log("First packet: type=%u p1=%u p2=%u p3=%u",
                       pkt.type, pkt.param1, pkt.param2, pkt.param3);
        if ((*pending_buttons || displays.rejected_ups) &&
            (pkt.type == INPUT_MOUSE_MOVE || pkt.type == INPUT_MOUSE_RELATIVE ||
             (pkt.type == INPUT_MOUSE_BUTTON && pkt.param2) || pkt.type == INPUT_MOUSE_WHEEL)) {
            /* Wheel placement can retry a move too. Only finish presses
               inherited from the previous connection, and releases this
               connection sent that the guest refused: the pointer does not
               move with a button the host has let go still down. */
            release_mouse_buttons(&displays, *pending_buttons | displays.rejected_ups);
            *pending_buttons &= displays.buttons;
            if (*pending_buttons || displays.rejected_ups) {
                if (pkt.type == INPUT_MOUSE_MOVE) {
                    /* A click sends its press before the next barrier. Retry
                       this position once the inherited release succeeds. */
                    displays.last_move = pkt;
                    displays.pointer_unplaced = TRUE;
                    displays.moved_relative = FALSE;
                    displays.move_failed = TRUE;
                    /* The display this move names, as a placed move would
                       record: a press after relative movement is checked
                       against it, not against the display before. */
                    if ((pkt.param3 & 0xFFu) == INPUT_MOUSE_NORMALIZED &&
                        mouse_version >= INPUT_MOUSE_DISPLAY_VERSION)
                        displays.target = (pkt.param3 >> INPUT_MOUSE_DISPLAY_SHIFT) + 1;
                } else {
                    if (pkt.type == INPUT_MOUSE_RELATIVE) {
                        displays.pointer_unplaced = TRUE;
                        displays.moved_relative = TRUE;
                    }
                    displays.withheld = TRUE;
                }
                continue;
            }
        }
        if (pkt.type == INPUT_MOUSE_MOVE && displays.pending_focus) {
            if (displays.pending_focus == (pkt.param3 >> INPUT_MOUSE_DISPLAY_SHIFT) + 1)
                focus_display(&displays, displays.pending_focus - 1);
            displays.pending_focus = 0;
        }
        if (pkt.type == INPUT_MOUSE_CAPABILITIES) {
            supports_withheld = (pkt.param1 & INPUT_MOUSE_REPLY_WITHHELD) != 0;
            supports_unreleased = (pkt.param1 & INPUT_MOUSE_REPLY_UNRELEASED) != 0;
            continue;
        }
        if (pkt.type==INPUT_PAD_QUERY || pkt.type==INPUT_PAD_REMOVE || (pkt.type&255)==INPUT_PAD_STATE) {
            if (!queue_gamepad(&worker,&pkt)) break;
        } else if (pkt.type == INPUT_MOUSE_QUERY) {
            InputPacket reply = {INPUT_MAGIC, INPUT_MOUSE_REPLY, 0, pkt.param2, 0};
            if (pkt.param3 != 0) continue;
            /* A release the guest refused, or one inherited from the last
               connection, is tried again before any answer. */
            if (displays.rejected_ups || *pending_buttons) {
                release_mouse_buttons(&displays, displays.rejected_ups | *pending_buttons);
                *pending_buttons &= displays.buttons;
            }
            /* A hand over of control (a viewer or automation takes over): a
               position the last sender could not place is not held for the
               next. A barrier between automation actions keeps it. */
            if ((pkt.param1 >= INPUT_MOUSE_DISPLAY_VERSION || supports_withheld) &&
                (pkt.param2 & (INPUT_MOUSE_QUERY_ROUTER | INPUT_MOUSE_QUERY_HANDOFF)) ==
                (INPUT_MOUSE_QUERY_ROUTER | INPUT_MOUSE_QUERY_HANDOFF)) {
                displays.pointer_unplaced = FALSE;
                displays.target = 0;
                displays.pending_focus = 0;
                displays.moved_relative = FALSE;
                ZeroMemory(&displays.last_move, sizeof(displays.last_move));
            } else if ((pkt.param2 & INPUT_MOUSE_QUERY_ROUTER) &&
                       (displays.withheld || displays.move_failed || displays.rejected_ups || *pending_buttons)) {
                /* Legacy hosts count any matching barrier reply as success. */
                if (pkt.param1 < INPUT_MOUSE_DISPLAY_VERSION && !supports_withheld) break;
                reply.param3 = INPUT_MOUSE_REPLY_WITHHELD;
                /* Still refused after the retry: the button may be down. */
                if ((displays.rejected_ups || *pending_buttons) &&
                    (pkt.param1 >= INPUT_MOUSE_DISPLAY_VERSION || supports_unreleased))
                    reply.param3 |= INPUT_MOUSE_REPLY_UNRELEASED;
            }
            displays.withheld = FALSE;
            displays.move_failed = FALSE;
            if (pkt.param1 >= INPUT_MOUSE_DISPLAY_VERSION)
                reply.param1 = INPUT_MOUSE_DISPLAY_VERSION;
            else if (pkt.param1 >= INPUT_MOUSE_NORMALIZED_VERSION)
                reply.param1 = INPUT_MOUSE_NORMALIZED_VERSION;
            else if (pkt.param1 >= INPUT_MOUSE_VERSION)
                reply.param1 = INPUT_MOUSE_VERSION;
            if (!input_reply(&worker, &reply))
                break;
            mouse_version = reply.param1;
        } else if (pkt.type == INPUT_MOUSE_FOCUS) {
            if (mouse_version >= INPUT_MOUSE_DISPLAY_VERSION && !pkt.param2 && !pkt.param3 &&
                pkt.param1 < ASB_DISPLAY_MAX) {
                displays.pending_focus = pkt.param1 + 1;
                if (!*pending_buttons && !displays.rejected_ups) {
                    focus_display(&displays, pkt.param1);
                    displays.pending_focus = 0;
                }
            }
        } else if (pkt.type == INPUT_MOUSE_RELATIVE) {
            if (mouse_version >= INPUT_MOUSE_VERSION && pkt.param3 == 0) {
                switch_to_input_desktop();
                if (!relative_target_ready(&displays, mouse_version)) {
                    displays.pointer_unplaced = TRUE;
                    displays.moved_relative = TRUE;
                    continue;
                }
                /* The pointer moves from where it is: no position is held
                   for the next press, but the press is still checked against
                   the display of the last position. */
                displays.pointer_unplaced = FALSE;
                displays.moved_relative = TRUE;
                inject_relative_mouse(&pkt);
                /* The final delta at an edge can cross onto a neighbor
                   even when no further movement follows. */
                if (!relative_target_ready(&displays, mouse_version)) {
                    displays.pointer_unplaced = TRUE;
                    displays.moved_relative = TRUE;
                }
            }
        } else if (pkt.type == INPUT_MOUSE_POSITION_QUERY) {
            POINT point;
            InputPacket reply = {INPUT_MAGIC, INPUT_MOUSE_POSITION_REPLY,
                                 (UINT32)INT32_MIN, (UINT32)INT32_MIN, pkt.param1};
            RECT rect = {0};
            BOOL exact = pkt.param3 == INPUT_MOUSE_POSITION_EXACT;
            if (mouse_version < INPUT_MOUSE_VERSION || (pkt.param3 && !exact) ||
                ((pkt.param2 || exact) && (mouse_version < INPUT_MOUSE_DISPLAY_VERSION ||
                                           pkt.param2 >= ASB_DISPLAY_MAX))) continue;
            switch_to_input_desktop();
            /* Version 3: relative to the asked display. Display 1 falls back
               to the desktop origin when the table has no entry for it,
               unless the host asked for that display exactly. */
            if ((mouse_version < INPUT_MOUSE_DISPLAY_VERSION ||
                 display_rect(&displays, pkt.param2, &rect) || (!pkt.param2 && !exact)) &&
                GetPhysicalCursorPos(&point)) {
                reply.param1 = (UINT32)(point.x - rect.left);
                reply.param2 = (UINT32)(point.y - rect.top);
            }
            if (!input_reply(&worker, &reply))
                break;
        } else if (pkt.type == INPUT_KEYBOARD_QUERY) {
            InputPacket reply = {INPUT_MAGIC, INPUT_KEYBOARD_REPLY, 1, pkt.param2, 0};
            if (pkt.param3 != 0) continue;
            if (pkt.param1 >= INPUT_KEYBOARD_VERSION)
                reply.param1 = INPUT_KEYBOARD_VERSION;
            if (reply.param1 != keyboard_version)
                release_physical_keys(&keys);
            if (!input_reply(&worker, &reply)) {
                input_log("Failed to send keyboard reply.");
                break;
            }
            keyboard_version = reply.param1;
        } else if (pkt.type == INPUT_KEY_PHYSICAL) {
            if (keyboard_version >= INPUT_KEYBOARD_VERSION)
                inject_physical_key(&pkt, &keys);
        } else if (pkt.type == INPUT_UNICODE) {
            inject_unicode(&pkt);
        } else {
            inject_input(&pkt, mouse_version, &displays);
            *pending_buttons &= displays.buttons;
        }
    }
    release_physical_keys(&keys);
    release_mouse_buttons(&displays, displays.buttons);
    *pending_buttons = displays.buttons;
    stop_gamepads(&worker);
}

/* ---- Main: listen on the input channel, accept connections ---- */

int main(void)
{
    AsbListener *l;
    UINT pending_buttons = 0;
    BOOL waiting_for_release = FALSE;

    if (!initialize_dpi_awareness()) return 1;

    input_log("Starting (PID=%lu, session=%lu).",
              GetCurrentProcessId(),
              WTSGetActiveConsoleSessionId());

    if (asb_transport_init() != 0) {
        input_log("asb_transport_init failed.");
        return 1;
    }

    l = asb_listen(ASB_CH_INPUT);
    if (!l) {
        input_log("asb_listen(ASB_CH_INPUT) failed.");
        return 1;
    }
    input_log("Listening on input channel (transport=%s).",
              asb_transport_is_ivshmem() ? "ivshmem" : "hyperv");

    /* Accept loop — one host connection at a time. */
    for (;;) {
        AsbConn *c = asb_accept(l, -1);
        if (!c) {
            Sleep(100);
            continue;
        }
        /* An absent optional driver is normal except during recovery. Its
           temporary disappearance during restart cannot prove a release. */
        Pads probe={INVALID_HANDLE_VALUE};
        if (open_pads(&probe)) {
            CloseHandle(probe.handle);
            waiting_for_release=FALSE;
        } else if (probe.probeError==ERROR_BUSY) {
            /* Neutral reports completed, but the old port is still attached. */
            waiting_for_release=FALSE;
        } else if (probe.probeError==ERROR_RETRY) {
            if (!waiting_for_release) input_log("Waiting for virtual gamepad release or device restart.");
            waiting_for_release=TRUE;
        }
        if (waiting_for_release) {
            asb_close(c);
            Sleep(100);
            continue;
        }
        input_log("Host connected.");
        handle_conn(c, &pending_buttons);
        asb_close(c);
    }
}
