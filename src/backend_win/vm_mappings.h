#pragma once
/* Mapped folders: host folders shown inside a Windows guest as local folders.
   The host adds one HCS VirtualSmb share per mapping after the VM starts; the guest
   side is a PowerShell keeper that SSH starts once per boot (vm_mappings_scripts.h); the
   folders themselves travel over vSMB on VMBus.
   Mappings are kept per persistent VM ID in vms.cfg.mappings next to vms.cfg, so a
   host that does not know them cannot drop them when it rewrites vms.cfg. */
#include <windows.h>
#include "hcs_vm.h"

#define ASB_MAX_MAPPINGS 16
#define ASB_MAPPING_GUEST_MAX 200

typedef struct {
    wchar_t host_path[MAX_PATH];
    wchar_t guest_path[ASB_MAPPING_GUEST_MAX];
    BOOL    read_only;
} AsbMapping;

typedef enum {
    ASB_MAPPING_STOPPED = 0,   /* VM not running, or not yet applied */
    ASB_MAPPING_PENDING,       /* being applied */
    ASB_MAPPING_ACTIVE,
    ASB_MAPPING_FAILED
} AsbMappingState;

/* Load vms.cfg.mappings. Called once at startup. */
void asb_mappings_load(void);

/* Number of mappings saved for a VM. */
int asb_mappings_count(UINT64 vm_id);

/* Copy up to max mappings for a VM; returns the number copied. */
int asb_mappings_get(UINT64 vm_id, AsbMapping *out, int max);

/* Validate and save a VM's full mapping list (count 0 clears it). protected_roots are
   host folders no mapping may equal, contain or sit inside (App Sandbox data, the app,
   VM disk folders). On failure nothing changes and error holds the reason. With
   check_only the list is validated and nothing is saved. */
HRESULT asb_mappings_set(UINT64 vm_id, const AsbMapping *list, int count,
                         const wchar_t *const *protected_roots, int protected_count,
                         BOOL check_only, wchar_t *error, size_t error_chars);

/* Folders no mapping may equal, contain or sit inside: App Sandbox's data folder, the
   app's folder and every VM's folder, as final paths. Defined in asb_core.c; fills up
   to max entries and returns the count. */
int asb_core_protected_roots(wchar_t (*roots)[MAX_PATH], int max);

/* Remove a deleted VM's mappings. */
BOOL asb_mappings_forget(UINT64 vm_id);   /* FALSE when the saved file could not be rewritten */

/* Current state and reason text of mapping index for a VM. */
AsbMappingState asb_mappings_state(UINT64 vm_id, int index, wchar_t *reason, size_t reason_chars);

/* Apply a running VM's mappings in the background. Called once SSH works in the guest. */
void asb_mappings_activate(VmInstance *vm);

/* Clear runtime state when a VM stops. */
void asb_mappings_vm_stopped(UINT64 vm_id);

/* Mark every mapping of a running VM failed, with the reason, when the guest setup cannot run. */
void asb_mappings_fail(UINT64 vm_id, const wchar_t *reason);

/* TRUE when folder (an existing folder is resolved to its real path) is inside, or is,
   the host folder of any saved mapping of any VM. */
BOOL asb_mappings_cover_path(const wchar_t *folder);
