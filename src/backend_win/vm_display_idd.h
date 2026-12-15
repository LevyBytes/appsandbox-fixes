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

void vm_display_idd_destroy(VmDisplayIdd *display);
BOOL vm_display_idd_is_active(VmDisplayIdd *display);
BOOL vm_display_idd_is_open(VmDisplayIdd *display);
UINT_PTR vm_display_idd_token(VmDisplayIdd *display);
BOOL vm_display_idd_is_fullscreen(VmDisplayIdd *display);
BOOL vm_display_idd_set_fullscreen(VmDisplayIdd *display, BOOL enabled);

/* Bring an already-open display window to the foreground/focus.
   Safe to call from any thread; the work is marshaled to the window thread. */
void vm_display_idd_focus(VmDisplayIdd *display);

/* Add Display: plug in or unplug the VM's other displays until it shows
   `count` (1 to ASB_DISPLAY_MAX). Each extra display gets its own window,
   owned by this one (display 1); closing one of them unplugs it, and closing
   display 1 closes them all. While display 1 is open it alone saves the
   count (asb_vm_set_display_count), in the order the changes happen. Returns
   FALSE when display 1 is not open; the caller then saves the count itself.
   Safe to call from any thread. */
BOOL vm_display_idd_set_display_count(VmDisplayIdd *display, int count);

/* "ok" when display 1's guest driver answers on the display control channel,
   "unsupported" when the display is up but the driver never answers there,
   "unknown" otherwise (window closed, or not decided yet). */
const wchar_t *vm_display_idd_displays_state(VmDisplayIdd *display);

#endif /* VM_DISPLAY_IDD_H */
