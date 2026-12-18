#ifndef VM_DISPLAY_IDD_H
#define VM_DISPLAY_IDD_H

#include <windows.h>
#include "hcs_vm.h"

typedef struct VmDisplayIdd VmDisplayIdd;

/* Create IDD display window for VM. Connects to VM's AF_HYPERV channels
   (:0002 frames, :0003 input, :0005 clipboard writer, :0006 clipboard reader)
   and renders received frames via D3D11.
   main_hwnd receives WM_VM_DISPLAY_CLOSED when closed. */
VmDisplayIdd *vm_display_idd_create(VmInstance *vm, HINSTANCE hInstance, HWND main_hwnd);

void vm_display_idd_request_close(VmDisplayIdd *display);
BOOL vm_display_idd_wait_closed(VmDisplayIdd *display, DWORD timeout);
void vm_display_idd_destroy(VmDisplayIdd *display);
/* Controller thread only. Retire transfers ownership, closing reaps finished
   windows without waiting, drain runs before final core shutdown. */
void vm_display_idd_retire(VmDisplayIdd *display);
BOOL vm_display_idd_closing(UINT64 id);
void vm_display_idd_drain(void);
BOOL vm_display_idd_is_active(VmDisplayIdd *display);
BOOL vm_display_idd_is_closing(VmDisplayIdd *display);
BOOL vm_display_idd_is_open(VmDisplayIdd *display);
UINT_PTR vm_display_idd_token(VmDisplayIdd *display);
BOOL vm_display_idd_is_fullscreen(VmDisplayIdd *display);
BOOL vm_display_idd_set_fullscreen(VmDisplayIdd *display, BOOL enabled);

/* Bring an already-open display window to the foreground/focus.
   Safe to call from any thread; the work is marshaled to the window thread. */
void vm_display_idd_focus(VmDisplayIdd *display);

/* S_FALSE means saved but no open viewer can apply the change. */
HRESULT vm_display_idd_save_size(VmDisplayIdd *display, VmInstance *vm, int slot, UINT size, UINT expected);

/* "ok" when display 1's guest driver answers on the display control channel,
   "unsupported" when the display is up but the driver never answers there,
   "unknown" otherwise (window closed, or not decided yet). */
const wchar_t *vm_display_idd_displays_state(VmDisplayIdd *display);

#endif /* VM_DISPLAY_IDD_H */
