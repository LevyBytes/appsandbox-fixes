#include <windows.h>
#include <dbt.h>
#include <wtsapi32.h>
#include <stdlib.h>
#include <errno.h>

#pragma comment(lib, "wtsapi32.lib")

static HANDLE g_display_changed;
static HANDLE g_display_stop;

static BOOL is_appsandbox_display(const DISPLAYCONFIG_PATH_INFO *path)
{
    DISPLAYCONFIG_TARGET_DEVICE_NAME target = {0};
    target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    target.header.size = sizeof(target);
    target.header.adapterId = path->targetInfo.adapterId;
    target.header.id = path->targetInfo.id;
    return DisplayConfigGetDeviceInfo(&target.header) == ERROR_SUCCESS &&
        !_wcsicmp(target.monitorFriendlyDeviceName, L"AppSandboxVDD");
}

static BOOL same_adapter(LUID a, LUID b)
{
    return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
}

/* QDC_ALL_PATHS includes alternate sources for a target. Keep active
   assignments first. Give each cloned or inactive target a free source. */
static LONG select_extended_paths(const DISPLAYCONFIG_PATH_INFO *paths, UINT32 count,
                                  DISPLAYCONFIG_PATH_INFO *selected, UINT32 *used,
                                  BOOL *changed)
{
    *used = 0;
    *changed = FALSE;
    for (UINT32 i = 0; i < count; ++i) {
        const DISPLAYCONFIG_PATH_INFO *path = &paths[i];
        if (!path->targetInfo.targetAvailable || !is_appsandbox_display(path)) continue;
        UINT32 j;
        for (j = 0; j < *used; ++j) {
            if (selected[j].targetInfo.id == path->targetInfo.id &&
                same_adapter(selected[j].targetInfo.adapterId, path->targetInfo.adapterId)) break;
        }
        if (j == *used) ++*used;
        else if (!(path->flags & DISPLAYCONFIG_PATH_ACTIVE)) continue;
        selected[j] = *path;
    }
    for (UINT32 i = 0; i < *used; ++i) {
        DISPLAYCONFIG_PATH_INFO *path = &selected[i];
        BOOL active = (path->flags & DISPLAYCONFIG_PATH_ACTIVE) != 0;
        if (active) {
            if (path->targetInfo.rotation != DISPLAYCONFIG_ROTATION_IDENTITY)
                *changed = TRUE;
            UINT32 j;
            for (j = 0; j < i; ++j)
                if (selected[j].sourceInfo.id == path->sourceInfo.id &&
                    same_adapter(selected[j].sourceInfo.adapterId, path->sourceInfo.adapterId)) break;
            if (j == i) continue;
        }
        UINT32 k;
        for (k = 0; k < count; ++k) {
            const DISPLAYCONFIG_PATH_INFO *candidate = &paths[k];
            if (!candidate->targetInfo.targetAvailable ||
                candidate->targetInfo.id != path->targetInfo.id ||
                !same_adapter(candidate->targetInfo.adapterId, path->targetInfo.adapterId)) continue;
            UINT32 j;
            for (j = 0; j < *used; ++j) {
                if (i == j || !(selected[j].flags & DISPLAYCONFIG_PATH_ACTIVE)) continue;
                if (selected[j].sourceInfo.id == candidate->sourceInfo.id &&
                    same_adapter(selected[j].sourceInfo.adapterId, candidate->sourceInfo.adapterId)) break;
            }
            if (j == *used) break;
        }
        if (k == count) return ERROR_NOT_READY;
        *path = paths[k];
        path->flags |= DISPLAYCONFIG_PATH_ACTIVE;
        *changed = TRUE;
    }
    return ERROR_SUCCESS;
}

static int disable_extra_displays(void)
{
    HDESK original_desktop = GetThreadDesktop(GetCurrentThreadId());
    HDESK input_desktop = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    DISPLAYCONFIG_PATH_INFO *paths = NULL, *selected = NULL;
    DISPLAYCONFIG_MODE_INFO *modes = NULL;
    UINT32 path_count = 0, mode_count = 0;
    LONG result = ERROR_INSUFFICIENT_BUFFER;

    if (!input_desktop || !SetThreadDesktop(input_desktop)) {
        result = (LONG)GetLastError();
        goto done;
    }

    for (int attempt = 0; attempt < 3; attempt++) {
        free(paths);
        free(modes);
        paths = NULL;
        modes = NULL;
        result = GetDisplayConfigBufferSizes(QDC_ALL_PATHS, &path_count, &mode_count);
        if (result != ERROR_SUCCESS || !path_count) break;
        paths = calloc(path_count, sizeof(*paths));
        modes = calloc(mode_count ? mode_count : 1, sizeof(*modes));
        if (!paths || !modes) {
            result = ERROR_NOT_ENOUGH_MEMORY;
            break;
        }
        result = QueryDisplayConfig(QDC_ALL_PATHS, &path_count, paths,
                                    &mode_count, modes, NULL);
        if (result != ERROR_INSUFFICIENT_BUFFER) break;
    }

    if (result == ERROR_SUCCESS && paths && modes) {
        UINT32 kept = 0, active = 0;
        BOOL activate = FALSE;
        for (UINT32 i = 0; i < path_count; ++i)
            if (paths[i].flags & DISPLAYCONFIG_PATH_ACTIVE) ++active;
        selected = calloc(path_count, sizeof(*selected));
        if (!selected) {
            result = ERROR_NOT_ENOUGH_MEMORY;
            goto done;
        }
        result = select_extended_paths(paths, path_count, selected, &kept, &activate);
        if (result != ERROR_SUCCESS) goto done;
        if (kept && activate) {
            /* Distinct source IDs define an extended desktop. Let Windows
               place the displays using each monitor's sole preferred mode. */
            for (UINT32 i = 0; i < kept; ++i) {
                selected[i].sourceInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
                selected[i].targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
                selected[i].targetInfo.rotation = DISPLAYCONFIG_ROTATION_IDENTITY;
                selected[i].targetInfo.refreshRate = (DISPLAYCONFIG_RATIONAL){0, 0};
                selected[i].targetInfo.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_UNSPECIFIED;
            }
            if (WaitForSingleObject(g_display_stop, 0) != WAIT_OBJECT_0)
                result = SetDisplayConfig(kept, selected, 0, NULL,
                    SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_SAVE_TO_DATABASE);
        } else if (kept && kept < active) {
            POINTL origin = {0};
            BOOL have_origin = FALSE;
            for (UINT32 i = 0; i < kept; i++) {
                UINT32 index = selected[i].sourceInfo.modeInfoIdx;
                if (index == DISPLAYCONFIG_PATH_MODE_IDX_INVALID) continue;
                if (index >= mode_count || modes[index].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
                    result = ERROR_INVALID_DATA;
                    goto done;
                }
                POINTL position = modes[index].sourceMode.position;
                if (!have_origin || (position.x == 0 && position.y == 0)) {
                    origin = position;
                    have_origin = TRUE;
                }
            }
            for (UINT32 i = 0; i < mode_count; i++) {
                if (modes[i].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
                    modes[i].sourceMode.position.x -= origin.x;
                    modes[i].sourceMode.position.y -= origin.y;
                }
            }
            if (WaitForSingleObject(g_display_stop, 0) != WAIT_OBJECT_0)
                result = SetDisplayConfig(kept, selected, mode_count, modes,
                    SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_SAVE_TO_DATABASE);
        }
    }
done:
    free(selected);
    free(modes);
    free(paths);
    if (input_desktop) {
        SetThreadDesktop(original_desktop);
        CloseDesktop(input_desktop);
    }
    return (int)result;
}

static DWORD WINAPI display_worker(LPVOID parameter)
{
    HWND window = (HWND)parameter;
    HANDLE events[] = {g_display_stop, g_display_changed};
    while (WaitForMultipleObjects(ARRAYSIZE(events), events, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) {
        DWORD result = (DWORD)disable_extra_displays();
        /* A monitor may arrive before Windows publishes the alternate paths. */
        for (int retry = 0; result == ERROR_NOT_READY && retry < 4; ++retry) {
            if (WaitForSingleObject(g_display_stop, 250) != WAIT_TIMEOUT) return 0;
            result = (DWORD)disable_extra_displays();
        }
        if (result != ERROR_SUCCESS) {
            PostMessageW(window, WM_CLOSE, 0, 0);
            return result;
        }
    }
    return 0;
}

static LRESULT CALLBACK display_window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
    switch (message) {
    case WM_DISPLAYCHANGE:
    case WM_WTSSESSION_CHANGE:
        SetEvent(g_display_changed);
        return 0;
    case WM_DEVICECHANGE:
        if ((wparam == DBT_DEVICEARRIVAL || wparam == DBT_DEVICEREMOVECOMPLETE) &&
            lparam && ((DEV_BROADCAST_HDR *)lparam)->dbch_devicetype == DBT_DEVTYP_DEVICEINTERFACE)
            SetEvent(g_display_changed);
        return 0;
    case WM_CLOSE:
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

static int watch_hyperv_outputs(HANDLE stop_event, HANDLE parent)
{
    static const GUID monitor_interface =
        {0xe6f07b5f, 0xee97, 0x4a90, {0xb0, 0x76, 0x33, 0xf5, 0x7b, 0xf4, 0xea, 0xa7}};
    WNDCLASSW cls = {0};
    DEV_BROADCAST_DEVICEINTERFACE_W filter = {0};
    HWND window = NULL;
    HANDLE worker = NULL;
    HDEVNOTIFY notification = NULL;
    BOOL session_notifications = FALSE;
    DWORD result = 1;
    MSG message;

    g_display_changed = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_display_stop = stop_event ? stop_event : CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!g_display_changed || !g_display_stop) goto done;
    cls.hInstance = GetModuleHandleW(NULL);
    cls.lpfnWndProc = display_window_proc;
    cls.lpszClassName = L"AppSandboxDisplayMonitor";
    if (!RegisterClassW(&cls)) goto done;
    window = CreateWindowExW(0, cls.lpszClassName, L"", WS_POPUP,
                            0, 0, 0, 0, NULL, NULL, cls.hInstance, NULL);
    if (!window) goto done;
    filter.dbcc_size = sizeof(filter);
    filter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
    filter.dbcc_classguid = monitor_interface;
    notification = RegisterDeviceNotificationW(window, &filter, DEVICE_NOTIFY_WINDOW_HANDLE);
    session_notifications = WTSRegisterSessionNotification(window, NOTIFY_FOR_THIS_SESSION);
    if (!notification) goto done;
    worker = CreateThread(NULL, 0, display_worker, window, 0, NULL);
    if (!worker) goto done;
    SetEvent(g_display_changed);
    for (;;) {
        HANDLE events[] = {g_display_stop, parent};
        DWORD count = parent ? ARRAYSIZE(events) : 1;
        DWORD wait = MsgWaitForMultipleObjects(count, events, FALSE, INFINITE, QS_ALLINPUT);
        if (wait != WAIT_OBJECT_0 + count) break;
        while (PeekMessageW(&message, NULL, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) goto done;
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
done:
    if (g_display_stop) SetEvent(g_display_stop);
    if (worker) {
        WaitForSingleObject(worker, INFINITE);
        GetExitCodeThread(worker, &result);
        CloseHandle(worker);
    }
    if (notification) UnregisterDeviceNotification(notification);
    if (session_notifications) WTSUnRegisterSessionNotification(window);
    if (window && IsWindow(window)) DestroyWindow(window);
    if (g_display_stop) CloseHandle(g_display_stop);
    if (g_display_changed) CloseHandle(g_display_changed);
    return (int)result;
}

int wmain(int argc, wchar_t **argv)
{
    HANDLE stop_event = NULL;
    HANDLE parent = NULL;
    if (argc != 1) {
        if (argc != 3 || wcscmp(argv[1], L"--stop-event")) return ERROR_INVALID_PARAMETER;
        wchar_t *end;
        errno = 0;
        DWORD parent_id = wcstoul(argv[2], &end, 10);
        if (errno || !parent_id || end == argv[2] || *end != ':') return ERROR_INVALID_PARAMETER;
        wchar_t *start = end + 1;
        unsigned long long value = _wcstoui64(start, &end, 10);
        if (errno || !value || start == end || *end || value != (ULONG_PTR)value) return ERROR_INVALID_PARAMETER;
        parent = OpenProcess(PROCESS_DUP_HANDLE | SYNCHRONIZE, FALSE, parent_id);
        if (!parent) return (int)GetLastError();
        BOOL copied = DuplicateHandle(parent, (HANDLE)(ULONG_PTR)value, GetCurrentProcess(),
                                      &stop_event, SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, 0);
        DWORD error = copied ? ERROR_SUCCESS : GetLastError();
        if (!copied) {
            CloseHandle(parent);
            return (int)error;
        }
    }
    int result = watch_hyperv_outputs(stop_event, parent);
    if (parent) CloseHandle(parent);
    return result;
}
