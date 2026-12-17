#ifndef HEADLESS_H
#define HEADLESS_H

#include <windows.h>
#include "webview2_bridge.h"

/* Run the AppSandbox headless daemon (appsandbox.exe --headless).
   Owns the core for the process lifetime and serves a local HTTP API.
   Returns the process exit code. */
int run_headless(HINSTANCE hInst, const wchar_t *cmdline);

#define WM_ASB_API_REQUEST (WM_APP + 30)
#define WM_ASB_API_SHUTDOWN (WM_APP + 31)
#define WM_ASB_API_RESUME (WM_APP + 33)
BOOL asb_api_start(HINSTANCE instance, HWND owner);
void asb_api_stop(void);
LRESULT asb_api_dispatch(void *request);
void asb_api_resume(WPARAM slot, LPARAM ticket);
void asb_api_cancel_start(UINT64 id);
BOOL asb_api_viewer_pending(UINT64 id); /* zero checks all VMs */
BOOL asb_api_busy(void);
void asb_api_append_network_choices(JsonBuilder *json);

#endif /* HEADLESS_H */
