/* Mapped folders. See vm_mappings.h and MAPPED-FOLDERS.md. */
#include <winsock2.h>
#include "vm_mappings.h"
#include "vm_mappings_scripts.h"
#include "headless_ssh.h"
#include "asb_core.h"
#include "ui.h"
#include "asb_events.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REASON_CHARS 160

typedef struct {
    UINT64          vm_id;
    int             count;
    AsbMapping      items[ASB_MAX_MAPPINGS];
    AsbMappingState state[ASB_MAX_MAPPINGS];
    wchar_t         reason[ASB_MAX_MAPPINGS][REASON_CHARS];
    LONG            generation;   /* new value when the list changes or the VM stops */
} VmMappings;

static VmMappings g_maps[ASB_MAX_VMS];
static SRWLOCK    g_lock = SRWLOCK_INIT;
/* Source of every generation value. One counter for all VMs, so a value is never reused:
   an activation holds the value it started with, and any stop, change or deletion of the
   VM's list makes that value stale. */
static volatile LONG g_epoch;
/* TRUE when the saved file exists but could not be read in full: nothing is saved then,
   since a save writes the whole file from the partial list. */
static BOOL g_load_failed;
/* Orders VM access grants with the stop's revoke: a grant happens only while its start is
   live, under this lock, and a stop marks its start ended and revokes under it too. So no
   grant outlives a stop, and no worker ever revokes (which could undo a later start's grant). */
static SRWLOCK g_access_lock = SRWLOCK_INIT;

/* ---- storage ---- */

static void mappings_path(wchar_t *out, size_t chars, const wchar_t *suffix)
{
    wchar_t base[MAX_PATH];
    if (!GetEnvironmentVariableW(L"ProgramData", base, MAX_PATH))
        wcscpy_s(base, MAX_PATH, L"C:\\ProgramData");
    swprintf_s(out, chars, L"%s\\AppSandbox\\vms.cfg.mappings%s", base, suffix);
}

/* Caller holds g_lock. */
static VmMappings *find_slot(UINT64 vm_id, BOOL create)
{
    VmMappings *free_slot = NULL;
    if (!vm_id) return NULL;
    for (int i = 0; i < ASB_MAX_VMS; i++) {
        if (g_maps[i].vm_id == vm_id) return &g_maps[i];
        if (!g_maps[i].vm_id && !free_slot) free_slot = &g_maps[i];
    }
    if (create && free_slot) {
        ZeroMemory(free_slot, sizeof(*free_slot));
        free_slot->vm_id = vm_id;
    }
    return create ? free_slot : NULL;
}

/* Caller holds g_lock. Writes a temporary file and moves it over the old one. */
static BOOL save_locked(void)
{
    wchar_t path[MAX_PATH], tmp[MAX_PATH];
    FILE *f = NULL;
    BOOL ok;
    if (g_load_failed) return FALSE;
    mappings_path(path, MAX_PATH, L"");
    mappings_path(tmp, MAX_PATH, L".tmp");
    if (_wfopen_s(&f, tmp, L"w, ccs=UTF-8") || !f) return FALSE;
    fwprintf(f, L"# App Sandbox mapped folders v1: VM ID, read-only, host folder, guest folder\n");
    for (int i = 0; i < ASB_MAX_VMS; i++) {
        char id[ASB_VM_ID_TEXT_SIZE];
        if (!g_maps[i].vm_id || !g_maps[i].count) continue;
        asb_vm_id_format(g_maps[i].vm_id, id);
        for (int j = 0; j < g_maps[i].count; j++)
            fwprintf(f, L"%S\t%d\t%s\t%s\n", id, g_maps[i].items[j].read_only ? 1 : 0,
                     g_maps[i].items[j].host_path, g_maps[i].items[j].guest_path);
    }
    ok = fflush(f) == 0;
    ok = (fclose(f) == 0) && ok;
    if (ok) ok = MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    if (!ok) DeleteFileW(tmp);
    return ok;
}

void asb_mappings_load(void)
{
    wchar_t path[MAX_PATH], line[1024];
    FILE *f = NULL;
    errno_t open_error;
    mappings_path(path, MAX_PATH, L"");
    AcquireSRWLockExclusive(&g_lock);
    ZeroMemory(g_maps, sizeof(g_maps));
    open_error = _wfopen_s(&f, path, L"r, ccs=UTF-8");
    g_load_failed = open_error && open_error != ENOENT;
    if (!open_error && f) {
        while (fgetws(line, ARRAYSIZE(line), f)) {
            wchar_t *ctx = NULL, *id_w, *ro, *host, *guest;
            char id[ASB_VM_ID_TEXT_SIZE + 1] = {0};
            VmMappings *m;
            line[wcscspn(line, L"\r\n")] = 0;
            if (!line[0] || line[0] == L'#') continue;
            id_w = wcstok_s(line, L"\t", &ctx);
            ro = wcstok_s(NULL, L"\t", &ctx);
            host = wcstok_s(NULL, L"\t", &ctx);
            guest = wcstok_s(NULL, L"\t", &ctx);
            /* A line that cannot be kept whole marks the load incomplete, so no save drops it. */
            if (!id_w || !ro || !host || !guest || wcslen(id_w) != 19 ||
                wcslen(host) >= MAX_PATH || wcslen(guest) >= ASB_MAPPING_GUEST_MAX) { g_load_failed = TRUE; continue; }
            for (int i = 0; i < 19; i++) id[i] = (char)id_w[i];
            m = find_slot(asb_vm_id_parse(id), TRUE);
            if (!m || m->count >= ASB_MAX_MAPPINGS) { g_load_failed = TRUE; continue; }
            wcsncpy_s(m->items[m->count].host_path, MAX_PATH, host, _TRUNCATE);
            wcsncpy_s(m->items[m->count].guest_path, ASB_MAPPING_GUEST_MAX, guest, _TRUNCATE);
            m->items[m->count].read_only = ro[0] != L'0';
            m->count++;
        }
        if (ferror(f)) g_load_failed = TRUE;
        fclose(f);
    }
    ReleaseSRWLockExclusive(&g_lock);
}

int asb_mappings_count(UINT64 vm_id)
{
    int n;
    AcquireSRWLockShared(&g_lock);
    { VmMappings *m = find_slot(vm_id, FALSE); n = m ? m->count : 0; }
    ReleaseSRWLockShared(&g_lock);
    return n;
}

int asb_mappings_get(UINT64 vm_id, AsbMapping *out, int max)
{
    int n = 0;
    AcquireSRWLockShared(&g_lock);
    {
        VmMappings *m = find_slot(vm_id, FALSE);
        if (m) for (; n < m->count && n < max; n++) out[n] = m->items[n];
    }
    ReleaseSRWLockShared(&g_lock);
    return n;
}

BOOL asb_mappings_forget(UINT64 vm_id)
{
    BOOL ok = TRUE;
    AcquireSRWLockExclusive(&g_lock);
    {
        VmMappings *m = find_slot(vm_id, FALSE);
        /* The record leaves memory even when the save fails: any later save writes the file
           without it. */
        if (m) { ZeroMemory(m, sizeof(*m)); ok = save_locked(); }
    }
    ReleaseSRWLockExclusive(&g_lock);
    return ok;
}

AsbMappingState asb_mappings_state(UINT64 vm_id, int index, wchar_t *reason, size_t reason_chars)
{
    AsbMappingState s = ASB_MAPPING_STOPPED;
    if (reason && reason_chars) reason[0] = 0;
    AcquireSRWLockShared(&g_lock);
    {
        VmMappings *m = find_slot(vm_id, FALSE);
        if (m && index >= 0 && index < m->count) {
            s = m->state[index];
            if (reason && reason_chars) wcsncpy_s(reason, reason_chars, m->reason[index], _TRUNCATE);
        }
    }
    ReleaseSRWLockShared(&g_lock);
    return s;
}

void asb_mappings_vm_stopped(UINT64 vm_id)
{
    wchar_t hosts[ASB_MAX_MAPPINGS][MAX_PATH];
    int n = 0;
    VmInstance *vm;
    AcquireSRWLockExclusive(&g_access_lock);
    AcquireSRWLockExclusive(&g_lock);
    {
        VmMappings *m = find_slot(vm_id, FALSE);
        if (m) {
            m->generation = InterlockedIncrement(&g_epoch);
            for (int i = 0; i < ASB_MAX_MAPPINGS; i++) { m->state[i] = ASB_MAPPING_STOPPED; m->reason[i][0] = 0; }
            for (n = 0; n < m->count; n++) wcscpy_s(hosts[n], MAX_PATH, m->items[n].host_path);
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    /* Take back the access each start grants to the folders and to the keepalive folder, so
       the VM keeps no ACL entry on a folder once it stops (the list changes only then). */
    vm = n ? asb_find_vm_by_id(vm_id) : NULL;
    if (vm) {
        wchar_t empty[MAX_PATH], *slash;
        for (int i = 0; i < n; i++) (void)hcs_revoke_vm_access(vm->name, hosts[i]);
        wcsncpy_s(empty, ARRAYSIZE(empty), vm->vhdx_path, _TRUNCATE);
        slash = wcsrchr(empty, L'\\');
        if (slash && !wcsncpy_s(slash + 1, ARRAYSIZE(empty) - (slash + 1 - empty), L"vsmb-empty", _TRUNCATE))
            (void)hcs_revoke_vm_access(vm->name, empty);
    }
    ReleaseSRWLockExclusive(&g_access_lock);
}

void asb_mappings_fail(UINT64 vm_id, const wchar_t *reason)
{
    BOOL changed = FALSE;
    AcquireSRWLockExclusive(&g_lock);
    {
        VmMappings *m = find_slot(vm_id, FALSE);
        /* Only mappings still waiting for setup: a connected folder keeps working over vSMB. */
        if (m) for (int i = 0; i < m->count; i++) {
            if (m->state[i] != ASB_MAPPING_STOPPED && m->state[i] != ASB_MAPPING_PENDING) continue;
            m->state[i] = ASB_MAPPING_FAILED;
            wcsncpy_s(m->reason[i], REASON_CHARS, reason, _TRUNCATE);
            changed = TRUE;
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (changed) asb_events_changed();
}

/* ---- validation ---- */

/* TRUE when path equals root or lies inside it. Both are full paths without a
   trailing backslash (a drive root keeps its "X:\"). */
static BOOL path_within(const wchar_t *path, const wchar_t *root)
{
    size_t n = wcslen(root);
    if (!n || _wcsnicmp(path, root, n)) return FALSE;
    return path[n] == 0 || path[n] == L'\\' || root[n - 1] == L'\\';
}

static BOOL paths_overlap(const wchar_t *a, const wchar_t *b)
{
    return path_within(a, b) || path_within(b, a);
}

BOOL asb_mappings_cover_path(const wchar_t *folder)
{
    wchar_t real[MAX_PATH + 8];
    const wchar_t *check = folder;
    BOOL covered = FALSE;
    HANDLE h = CreateFileW(folder, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD n = GetFinalPathNameByHandleW(h, real, ARRAYSIZE(real), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        CloseHandle(h);
        if (n && n < ARRAYSIZE(real) && !wcsncmp(real, L"\\\\?\\", 4)) check = real + 4;
    }
    AcquireSRWLockShared(&g_lock);
    for (int v = 0; v < ASB_MAX_VMS && !covered; v++)
        for (int i = 0; i < g_maps[v].count && !covered; i++)
            covered = path_within(check, g_maps[v].items[i].host_path);
    ReleaseSRWLockShared(&g_lock);
    return covered;
}

static void set_error(wchar_t *error, size_t chars, const wchar_t *fmt, ...)
{
    va_list ap;
    if (!error || !chars) return;
    va_start(ap, fmt);
    _vsnwprintf_s(error, chars, _TRUNCATE, fmt, ap);   /* a long path shortens the message, never ends the app */
    va_end(ap);
}

/* Host folder: an existing local directory on a fixed drive, not a drive root, reached
   without any junction, symbolic link or substituted drive on the way. */
static BOOL normalize_host(const wchar_t *in, wchar_t *out, wchar_t *error, size_t error_chars)
{
    wchar_t full[MAX_PATH], final_path[MAX_PATH + 8], drive[4];
    DWORD attrs, len;
    HANDLE h;
    for (const wchar_t *p = in; *p; p++)
        if (*p < 32) { set_error(error, error_chars, L"Host folder contains a control character."); return FALSE; }
    len = GetFullPathNameW(in, MAX_PATH, full, NULL);
    if (!len || len >= MAX_PATH) { set_error(error, error_chars, L"Host folder path is invalid or too long."); return FALSE; }
    if (!iswalpha(full[0]) || full[1] != L':' || full[2] != L'\\') {
        set_error(error, error_chars, L"Host folder must be on a local drive, for example D:\\Projects."); return FALSE;
    }
    while (wcslen(full) > 3 && full[wcslen(full) - 1] == L'\\') full[wcslen(full) - 1] = 0;
    if (wcslen(full) <= 3) { set_error(error, error_chars, L"A whole drive cannot be mapped. Choose a folder."); return FALSE; }
    swprintf_s(drive, ARRAYSIZE(drive), L"%c:\\", full[0]);
    if (GetDriveTypeW(drive) != DRIVE_FIXED) { set_error(error, error_chars, L"Host folder must be on a fixed local drive."); return FALSE; }
    attrs = GetFileAttributesW(full);
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        set_error(error, error_chars, L"Host folder %s does not exist.", full); return FALSE;
    }
    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
        set_error(error, error_chars, L"Host folder %s is a junction or link. Map the real folder.", full); return FALSE;
    }
    h = CreateFileW(full, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) { set_error(error, error_chars, L"Host folder %s cannot be opened (%lu).", full, GetLastError()); return FALSE; }
    len = GetFinalPathNameByHandleW(h, final_path, ARRAYSIZE(final_path), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    CloseHandle(h);
    if (!len || len >= ARRAYSIZE(final_path) || wcsncmp(final_path, L"\\\\?\\", 4) || _wcsicmp(final_path + 4, full)) {
        set_error(error, error_chars, L"Host folder %s is reached through a link or short name. Use its real full path.", full);
        return FALSE;
    }
    wcscpy_s(out, MAX_PATH, final_path + 4);   /* the folder's own spelling */
    return TRUE;
}

static BOOL reserved_name(const wchar_t *c, size_t n)
{
    static const wchar_t *names[] = { L"CON", L"PRN", L"AUX", L"NUL" };
    size_t base = 0;
    while (base < n && c[base] != L'.') base++;
    for (int i = 0; i < 4; i++) if (base == 3 && !_wcsnicmp(c, names[i], 3)) return TRUE;
    if (base == 4 && (!_wcsnicmp(c, L"COM", 3) || !_wcsnicmp(c, L"LPT", 3)) && c[3] >= L'0' && c[3] <= L'9') return TRUE;
    return FALSE;
}

/* Guest folder: X:\name[\name...], plain names only, outside the guest's system folders.
   The guest side refuses an existing folder that is not empty. */
static BOOL normalize_guest(const wchar_t *in, wchar_t *out, wchar_t *error, size_t error_chars)
{
    static const wchar_t *system_dirs[] = { L"Windows", L"Program Files", L"Program Files (x86)", L"ProgramData",
                                            L"Recovery", L"System Volume Information", L"Users", L"Boot", L"EFI" };
    size_t n = wcslen(in);
    const wchar_t *p;
    if (n < 4 || n >= ASB_MAPPING_GUEST_MAX || !iswalpha(in[0]) || in[1] != L':' || in[2] != L'\\') {
        set_error(error, error_chars, L"Guest folder must be a full path such as C:\\Projects."); return FALSE;
    }
    for (p = in + 3; *p; ) {
        const wchar_t *start = p;
        size_t len;
        while (*p && *p != L'\\') {
            if (*p < 32 || wcschr(L"<>:\"/|?*", *p)) { set_error(error, error_chars, L"Guest folder contains a character Windows does not allow."); return FALSE; }
            p++;
        }
        len = (size_t)(p - start);
        if (!len || (len == 1 && start[0] == L'.') || (len == 2 && start[0] == L'.' && start[1] == L'.') ||
            start[len - 1] == L'.' || start[len - 1] == L' ' || reserved_name(start, len)) {
            set_error(error, error_chars, L"Guest folder has an empty or reserved name in it."); return FALSE;
        }
        if (start == in + 3) {
            if (start[0] == L'$') { set_error(error, error_chars, L"Guest folder cannot be a system folder."); return FALSE; }
            for (int i = 0; i < ARRAYSIZE(system_dirs); i++) {
                size_t sl = wcslen(system_dirs[i]);
                if (sl == len && !_wcsnicmp(start, system_dirs[i], len) && (i != 6 || !*p)) {
                    set_error(error, error_chars, L"Guest folder cannot be %s or inside it.", system_dirs[i]); return FALSE;
                }
            }
        }
        if (*p) p++;
        if (!*p && p[-1] == L'\\') { set_error(error, error_chars, L"Guest folder must not end with a backslash."); return FALSE; }
    }
    wcscpy_s(out, ASB_MAPPING_GUEST_MAX, in);
    out[0] = (wchar_t)towupper(out[0]);
    return TRUE;
}

HRESULT asb_mappings_set(UINT64 vm_id, const AsbMapping *list, int count,
                         const wchar_t *const *protected_roots, int protected_count,
                         BOOL check_only, wchar_t *error, size_t error_chars)
{
    AsbMapping clean[ASB_MAX_MAPPINGS];
    VmMappings *m, saved;
    if (error && error_chars) error[0] = 0;
    if (!vm_id || count < 0 || (count && !list)) return E_INVALIDARG;
    if (count > ASB_MAX_MAPPINGS) { set_error(error, error_chars, L"At most %d mapped folders per VM.", ASB_MAX_MAPPINGS); return E_INVALIDARG; }
    for (int i = 0; i < count; i++) {
        ZeroMemory(&clean[i], sizeof(clean[i]));
        if (!normalize_host(list[i].host_path, clean[i].host_path, error, error_chars) ||
            !normalize_guest(list[i].guest_path, clean[i].guest_path, error, error_chars)) return E_INVALIDARG;
        clean[i].read_only = list[i].read_only;
        for (int r = 0; r < protected_count; r++) {
            if (protected_roots[r] && protected_roots[r][0] && paths_overlap(clean[i].host_path, protected_roots[r])) {
                set_error(error, error_chars, L"Host folder %s overlaps App Sandbox's own files at %s.", clean[i].host_path, protected_roots[r]);
                return E_INVALIDARG;
            }
        }
        for (int j = 0; j < i; j++) {
            if (paths_overlap(clean[i].host_path, clean[j].host_path)) {
                set_error(error, error_chars, L"Host folders %s and %s overlap.", clean[j].host_path, clean[i].host_path); return E_INVALIDARG;
            }
            if (paths_overlap(clean[i].guest_path, clean[j].guest_path)) {
                set_error(error, error_chars, L"Guest folders %s and %s overlap.", clean[j].guest_path, clean[i].guest_path); return E_INVALIDARG;
            }
        }
    }
    /* Refused in the check too, so a request is turned down before its other settings apply. */
    if (g_load_failed) {
        set_error(error, error_chars, L"The saved mapped folders could not be read when App Sandbox started, so changes are not saved. Restart App Sandbox.");
        return E_FAIL;
    }
    if (check_only) return S_OK;
    AcquireSRWLockExclusive(&g_lock);
    m = find_slot(vm_id, count > 0);
    if (!m) {
        ReleaseSRWLockExclusive(&g_lock);
        if (!count) return S_OK;
        set_error(error, error_chars, L"Too many VMs with mapped folders.");
        return E_OUTOFMEMORY;
    }
    saved = *m;
    ZeroMemory(m, sizeof(*m));
    if (count) {
        m->vm_id = vm_id;
        m->count = count;
        memcpy(m->items, clean, sizeof(AsbMapping) * (size_t)count);
        m->generation = InterlockedIncrement(&g_epoch);
    }
    if (!save_locked()) {
        *m = saved;
        ReleaseSRWLockExclusive(&g_lock);
        set_error(error, error_chars, L"Mapped folders could not be saved.");
        return E_FAIL;
    }
    ReleaseSRWLockExclusive(&g_lock);
    return S_OK;
}

/* ---- activation ---- */

static char *base64(const BYTE *data, size_t n)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char *out = malloc((n + 2) / 3 * 4 + 1), *o = out;
    if (!out) return NULL;
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = (unsigned)data[i] << 16 | (i + 1 < n ? (unsigned)data[i + 1] << 8 : 0) | (i + 2 < n ? data[i + 2] : 0);
        *o++ = t[v >> 18 & 63]; *o++ = t[v >> 12 & 63];
        *o++ = i + 1 < n ? t[v >> 6 & 63] : '=';
        *o++ = i + 2 < n ? t[v & 63] : '=';
    }
    *o = 0;
    return out;
}

/* Replace the single placeholder in text; caller frees the result. */
static char *replace_once(const char *text, const char *placeholder, const char *value)
{
    const char *at = strstr(text, placeholder);
    size_t pre, size;
    char *out;
    if (!at) return NULL;
    pre = (size_t)(at - text);
    size = strlen(text) - strlen(placeholder) + strlen(value) + 1;
    out = malloc(size);
    if (!out) return NULL;
    memcpy(out, text, pre);
    strcpy_s(out + pre, size - pre, value);
    strcat_s(out, size, at + strlen(placeholder));
    return out;
}

static void json_escape_path(const wchar_t *in, wchar_t *out, size_t chars)
{
    size_t o = 0;
    for (; *in && o + 2 < chars; in++) {
        if (*in == L'\\' || *in == L'"') out[o++] = L'\\';
        out[o++] = *in;
    }
    out[o] = 0;
}

typedef struct {
    UINT64      vm_id;
    LONG        generation;
    GUID        runtime;      /* HCS runtime ID of the start that began this activation */
} ActivateArgs;

/* Record a state for mapping index unless the VM stopped or the list changed meanwhile,
   then tell the UI and API to read the VM again. */
static void set_state(UINT64 vm_id, LONG generation, int index, AsbMappingState s, const wchar_t *reason)
{
    BOOL changed = FALSE;
    AcquireSRWLockExclusive(&g_lock);
    {
        VmMappings *m = find_slot(vm_id, FALSE);
        if (m && m->generation == generation && index >= 0 && index < m->count) {
            m->state[index] = s;
            wcsncpy_s(m->reason[index], REASON_CHARS, reason ? reason : L"", _TRUNCATE);
            changed = TRUE;
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (changed) asb_events_changed();
}

/* A mapping failed after its share was added: the reason says the share is still attached,
   so a failed row tells whether host access began. */
static void set_failed_shared(UINT64 vm_id, LONG generation, int index, const wchar_t *text)
{
    static const wchar_t tail[] = L" The host share stays attached until the VM stops.";
    wchar_t reason[REASON_CHARS];
    _snwprintf_s(reason, ARRAYSIZE(reason), _TRUNCATE, L"%.*s%s",
                 (int)(REASON_CHARS - ARRAYSIZE(tail)), text, tail);
    set_state(vm_id, generation, index, ASB_MAPPING_FAILED, reason);
}

/* The VM that started this activation, or NULL once it stopped, was deleted or its list
   changed. Checked before every host grant, share and guest command, so a slow worker
   never acts on a later boot or on another VM that reused the record. */
static VmInstance *live_vm(const ActivateArgs *a)
{
    BOOL current;
    VmInstance *vm;
    AcquireSRWLockShared(&g_lock);
    {
        VmMappings *m = find_slot(a->vm_id, FALSE);
        current = m && m->generation == a->generation;
    }
    ReleaseSRWLockShared(&g_lock);
    if (!current) return NULL;
    vm = asb_find_vm_by_id(a->vm_id);
    return vm && vm->running && IsEqualGUID(&vm->runtime_id, &a->runtime) ? vm : NULL;
}

/* Grant the VM access to path only while this activation's start is live (see g_access_lock).
   FALSE when the start has ended; *hr is the grant's result otherwise. */
static BOOL grant_live(const ActivateArgs *a, const wchar_t *path, HRESULT *hr)
{
    VmInstance *vm;
    AcquireSRWLockExclusive(&g_access_lock);
    vm = live_vm(a);
    if (vm) *hr = hcs_grant_vm_access(vm->name, path);
    ReleaseSRWLockExclusive(&g_access_lock);
    return vm != NULL;
}

/* At activation, the saved host folder must still be the same real folder outside App
   Sandbox's own folders: nothing may have replaced it with a link, or created an App
   Sandbox or VM folder inside it, since it was saved. */
static BOOL host_still_valid(const wchar_t *saved, wchar_t *error, size_t error_chars)
{
    static wchar_t roots[ASB_MAX_VMS + 2][MAX_PATH];
    static SRWLOCK roots_lock = SRWLOCK_INIT;
    wchar_t now[MAX_PATH];
    BOOL ok;
    if (!normalize_host(saved, now, error, error_chars)) return FALSE;
    if (_wcsicmp(now, saved)) { set_error(error, error_chars, L"Host folder %s now resolves to %s.", saved, now); return FALSE; }
    AcquireSRWLockExclusive(&roots_lock);
    {
        int n = asb_core_protected_roots(roots, ARRAYSIZE(roots));
        ok = TRUE;
        for (int r = 0; r < n && ok; r++)
            if (roots[r][0] && paths_overlap(now, roots[r])) {
                set_error(error, error_chars, L"Host folder %s now overlaps App Sandbox's own files at %s.", now, roots[r]);
                ok = FALSE;
            }
    }
    ReleaseSRWLockExclusive(&roots_lock);
    return ok;
}

/* The folder's file ID, to tell whether a path still names the same folder. */
static BOOL folder_id(const wchar_t *path, FILE_ID_INFO *id)
{
    BOOL ok;
    HANDLE h = CreateFileW(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    ok = GetFileInformationByHandleEx(h, FileIdInfo, id, sizeof(*id));
    CloseHandle(h);
    return ok;
}

/* The keepalive folder, inside the VM's own folder, must be a real folder (not a link)
   with nothing in it, since share k gives the guest read access to it. */
static BOOL empty_folder_ok(const wchar_t *path)
{
    wchar_t pattern[MAX_PATH + 4];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    DWORD attrs = GetFileAttributesW(path);
    BOOL empty = TRUE;
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY) || (attrs & FILE_ATTRIBUTE_REPARSE_POINT))
        return FALSE;
    swprintf_s(pattern, ARRAYSIZE(pattern), L"%s\\*", path);
    h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    do {
        if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L"..")) empty = FALSE;
    } while (empty && FindNextFileW(h, &fd));
    FindClose(h);
    return empty;
}

/* Remove a share this worker added before the guest bound it. hcsshim's removeVSMB
   (internal/uvm/vsmb.go) keeps direct-mapped shares only because removal breaks handles
   the guest has open on them; no guest handle exists yet here. */
static void remove_share(VmInstance *vm, const wchar_t *name)
{
    wchar_t request[256];
    HRESULT hr;
    swprintf_s(request, ARRAYSIZE(request),
        L"{\"ResourcePath\":\"VirtualMachine/Devices/VirtualSmb/Shares\",\"RequestType\":\"Remove\","
        L"\"Settings\":{\"Name\":\"%s\"}}", name);
    hr = hcs_modify_vm(vm, request);
    if (FAILED(hr)) ui_log(L"Mapped folders: share %s could not be removed (0x%08X).", name, hr);
}

/* Run one command in the guest over the VM's SSH channel (stdin closed at once) and
   collect its output; stderr is appended after a "STDERR:" line. */
static DWORD run_guest_command(VmInstance *vm, const GUID *runtime, const wchar_t *command, DWORD timeout_ms, char **output)
{
    AsbHeadlessTarget target;
    char *collected = NULL;
    size_t used = 0;
    UINT64 session = 0;
    DWORD error;
    ULONGLONG deadline = GetTickCount64() + timeout_ms;
    char *err_text = NULL;
    size_t err_used = 0;
    UINT64 id = vm->unique_id;

    *output = NULL;
    ZeroMemory(&target, sizeof(target));
    target.id = id;
    target.runtime = *runtime;   /* the start that began the activation, never a later one */
    wcscpy_s(target.name, ARRAYSIZE(target.name), vm->name);
    wcscpy_s(target.os_type, ARRAYSIZE(target.os_type), vm->os_type);
    wcscpy_s(target.user, ARRAYSIZE(target.user), vm->admin_user);
    target.ssh_port = vm->ssh_port;
    error = asb_ssh_open_ex(&target, command, FALSE, &session);
    if (error) return error;
    (void)asb_ssh_write(id, session, NULL, 0, TRUE);   /* may already have finished */
    while (!error) {
        AsbSshOutput out;
        BOOL done;
        error = asb_ssh_read(id, session, 5000, &out);
        if (error) break;
        for (int k = 0; k < 2; k++) {
            const BYTE *bytes = k ? out.stderr_bytes : out.stdout_bytes;
            DWORD size = k ? out.stderr_size : out.stdout_size;
            char **buf = k ? &err_text : &collected;
            size_t *len = k ? &err_used : &used;
            if (size && *len < 65536) {
                char *grown = realloc(*buf, *len + size + 1);
                if (!grown) { error = ERROR_NOT_ENOUGH_MEMORY; break; }
                *buf = grown;
                memcpy(*buf + *len, bytes, size);
                *len += size;
                (*buf)[*len] = 0;
            }
        }
        done = !out.running && !out.stdout_size && !out.stderr_size;
        asb_ssh_output_free(&out);
        if (error || done) break;
        if (GetTickCount64() > deadline) { error = WAIT_TIMEOUT; break; }
    }
    asb_ssh_close(id, session);
    if (error == ERROR_NOT_FOUND) error = 0;   /* session already finished */
    if (!error && err_text) {
        size_t size = used + err_used + 16;
        char *joined = realloc(collected, size);
        if (joined) {
            if (!used) joined[0] = 0;
            strcat_s(joined, size, "\nSTDERR:");
            strcat_s(joined, size, err_text);
            collected = joined;
        }
    }
    free(err_text);
    if (error) { free(collected); return error; }
    *output = collected ? collected : _strdup("");
    return *output ? 0 : ERROR_NOT_ENOUGH_MEMORY;
}

/* Deliver DEPLOY (as Base64) to a temporary guest file in chunks well below cmd.exe's
   8191-character line limit, then run and delete it. Only Base64 characters and fixed
   text reach the command line. */
static DWORD run_guest(const ActivateArgs *a, const char *payload, char **output)
{
    VmInstance *vm;
    enum { CHUNK = 6000 };
    wchar_t file[96], command[CHUNK + 512];
    size_t total = strlen(payload);
    DWORD error = 0;
    char *ignored = NULL;
    GUID g;
    *output = NULL;
    if (FAILED(CoCreateGuid(&g))) return ERROR_GEN_FAILURE;
    swprintf_s(file, ARRAYSIZE(file), L"C:\\Windows\\Temp\\asb-vsmb-%08lx%04x%04x.b64",
               g.Data1, g.Data2, g.Data3);
    for (size_t off = 0; off < total && !error; off += CHUNK) {
        size_t n = total - off < CHUNK ? total - off : CHUNK;
        if (!(vm = live_vm(a))) return ERROR_CANCELLED;
        swprintf_s(command, ARRAYSIZE(command),
                   L"powershell.exe -NoProfile -NonInteractive -Command \"[IO.File]::%s('%s','%.*S')\"",
                   off ? L"AppendAllText" : L"WriteAllText", file, (int)n, payload + off);
        error = run_guest_command(vm, &a->runtime, command, 30000, &ignored);
        free(ignored); ignored = NULL;
    }
    if (!error) {
        wchar_t script[512];
        char *encoded;
        swprintf_s(script, ARRAYSIZE(script),
                   L"$p='%s';$d=[IO.File]::ReadAllText($p);Remove-Item $p -Force;"
                   L"iex ([Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($d)))", file);
        encoded = base64((const BYTE *)script, wcslen(script) * sizeof(wchar_t));
        if (!encoded) return ERROR_NOT_ENOUGH_MEMORY;
        if (!(vm = live_vm(a))) { free(encoded); return ERROR_CANCELLED; }
        swprintf_s(command, ARRAYSIZE(command),
                   L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand %S", encoded);
        free(encoded);
        error = run_guest_command(vm, &a->runtime, command, 150000, output);
    }
    return error;
}

static DWORD WINAPI activate_thread(void *param)
{
    ActivateArgs *a = param;
    VmInstance *vm;
    wchar_t vm_name[ARRAYSIZE(((VmInstance *)0)->name)];
    AsbMapping items[ASB_MAX_MAPPINGS];
    BOOL sent[ASB_MAX_MAPPINGS] = {0};
    int count = asb_mappings_get(a->vm_id, items, ASB_MAX_MAPPINGS), active = 0;
    char lines[ASB_MAX_MAPPINGS * (ASB_MAPPING_GUEST_MAX * 3 + 16)] = "";
    char *keeper = NULL, *keeper_b64 = NULL, *deploy = NULL, *payload = NULL, *output = NULL, *raw = NULL;
    wchar_t reason[REASON_CHARS];
    DWORD error;

    if (!(vm = live_vm(a))) goto out;
    wcscpy_s(vm_name, ARRAYSIZE(vm_name), vm->name);

    /* The guest holds its keepalive handle on an empty read-only share, never on a user
       folder: hcsshim internal/uvm/create_wcow.go adds "defaultEmptyShare" the same way
       (ReadOnly, ShareRead, NoOplocks) for gcs-sidecar's keepalive. */
    {
        wchar_t empty[MAX_PATH], empty_esc[MAX_PATH * 2], request[MAX_PATH * 2 + 512], *slash;
        HRESULT hr = E_FAIL;
        wcsncpy_s(empty, ARRAYSIZE(empty), vm->vhdx_path, _TRUNCATE);
        slash = wcsrchr(empty, L'\\');
        if (slash && !wcsncpy_s(slash + 1, ARRAYSIZE(empty) - (slash + 1 - empty), L"vsmb-empty", _TRUNCATE) &&
            (CreateDirectoryW(empty, NULL) || GetLastError() == ERROR_ALREADY_EXISTS) && empty_folder_ok(empty)) {
            if (!grant_live(a, empty, &hr)) goto out;
            if (SUCCEEDED(hr)) {
                json_escape_path(empty, empty_esc, ARRAYSIZE(empty_esc));
                swprintf_s(request, ARRAYSIZE(request),
                    L"{\"ResourcePath\":\"VirtualMachine/Devices/VirtualSmb/Shares\",\"RequestType\":\"Add\","
                    L"\"Settings\":{\"Name\":\"k\",\"Path\":\"%s\",\"Options\":"
                    L"{\"ReadOnly\":true,\"ShareRead\":true,\"NoOplocks\":true}}}", empty_esc);
                hr = hcs_modify_vm(vm, request);
                if (hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS) || hr == HRESULT_FROM_WIN32(ERROR_FILE_EXISTS)) hr = S_OK;
            }
        }
        if (FAILED(hr)) {
            swprintf_s(reason, ARRAYSIZE(reason), L"The host could not prepare the VM's folder connection (0x%08X).", hr);
            for (int i = 0; i < count; i++) set_state(a->vm_id, a->generation, i, ASB_MAPPING_FAILED, reason);
            goto out;
        }
    }

    for (int i = 0; i < count; i++) {
        wchar_t path_esc[MAX_PATH * 2], request[MAX_PATH * 2 + 512], share[32];
        char guest[ASB_MAPPING_GUEST_MAX * 3], line[ASB_MAPPING_GUEST_MAX * 3 + 16];
        HRESULT hr;
        wchar_t why[REASON_CHARS] = L"";
        FILE_ID_INFO checked, attached;
        /* The share name carries this start's generation, so a share a stale worker adds to a
           later start never takes the place of that start's own share. */
        swprintf_s(share, ARRAYSIZE(share), L"m%dg%ld", i, a->generation);
        if (!(vm = live_vm(a))) goto out;
        if (!host_still_valid(items[i].host_path, why, ARRAYSIZE(why)) || !folder_id(items[i].host_path, &checked)) {
            if (!why[0]) wcscpy_s(why, ARRAYSIZE(why), L"The host folder could not be opened.");
            set_state(a->vm_id, a->generation, i, ASB_MAPPING_FAILED, why);
            continue;
        }
        if (!grant_live(a, items[i].host_path, &hr)) goto out;
        if (FAILED(hr)) ui_log(L"Mapped folder %s: VM access grant failed (0x%08X).", items[i].host_path, hr);
        json_escape_path(items[i].host_path, path_esc, ARRAYSIZE(path_esc));
        swprintf_s(request, ARRAYSIZE(request),
            L"{\"ResourcePath\":\"VirtualMachine/Devices/VirtualSmb/Shares\",\"RequestType\":\"Add\","
            L"\"Settings\":{\"Name\":\"%s\",\"Path\":\"%s\",\"Options\":%s}}",
            share, path_esc, items[i].read_only
                ? L"{\"ReadOnly\":true,\"ShareRead\":true,\"CacheIo\":true,\"PseudoOplocks\":true}" : L"{}");
        hr = hcs_modify_vm(vm, request);
        if (FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS) && hr != HRESULT_FROM_WIN32(ERROR_FILE_EXISTS)) {
            swprintf_s(reason, ARRAYSIZE(reason), L"The host could not share this folder with the VM (0x%08X).", hr);
            set_state(a->vm_id, a->generation, i, ASB_MAPPING_FAILED, reason);
            continue;
        }
        /* Checked again once added: the VM is still this start, and the path still names the
           folder that was checked. Otherwise the share goes before the guest can bind it. */
        if (!live_vm(a)) { remove_share(vm, share); goto out; }
        why[0] = 0;
        if (!host_still_valid(items[i].host_path, why, ARRAYSIZE(why)) || !folder_id(items[i].host_path, &attached) ||
            checked.VolumeSerialNumber != attached.VolumeSerialNumber ||
            memcmp(&checked.FileId, &attached.FileId, sizeof(checked.FileId))) {
            remove_share(vm, share);
            set_state(a->vm_id, a->generation, i, ASB_MAPPING_FAILED,
                      why[0] ? why : L"The host folder changed while it was being connected.");
            continue;
        }
        WideCharToMultiByte(CP_UTF8, 0, items[i].guest_path, -1, guest, sizeof(guest), NULL, NULL);
        sprintf_s(line, sizeof(line), "%S|%s|%d\n", share, guest, items[i].read_only ? 1 : 0);
        strcat_s(lines, sizeof(lines), line);
        sent[i] = TRUE;
    }
    if (!lines[0]) goto out;

    keeper = replace_once(ASB_VSMB_KEEPER_PS1, "__MAPPINGS__", lines);
    keeper_b64 = keeper ? base64((const BYTE *)keeper, strlen(keeper)) : NULL;
    deploy = keeper_b64 ? replace_once(ASB_VSMB_DEPLOY_PS1, "__KEEPER_B64__", keeper_b64) : NULL;
    payload = deploy ? base64((const BYTE *)deploy, strlen(deploy)) : NULL;
    if (!payload) {
        for (int i = 0; i < count; i++) if (sent[i]) set_failed_shared(a->vm_id, a->generation, i, L"Out of memory.");
        goto shared;
    }
    error = run_guest(a, payload, &output);
    if (error == ERROR_CANCELLED) goto out;   /* the VM stopped or its list changed */
    if (error) {
        swprintf_s(reason, ARRAYSIZE(reason), L"The guest could not be reached over SSH (error %lu). Mapped folders need SSH enabled in the VM.", error);
        for (int i = 0; i < count; i++) if (sent[i]) set_failed_shared(a->vm_id, a->generation, i, reason);
        goto shared;
    }
    {
        /* The whole output is read before any state is set: a folder counts as connected
           only when the keeper reached READY, and only from a line about this start's share,
           or, when the keeper was already running from earlier in this boot, from a line
           with the same guest folder and mode (the list cannot change while the VM runs). */
        int result[ASB_MAX_MAPPINGS] = {0};   /* 0 none, 1 connected, -1 failed */
        wchar_t why[ASB_MAX_MAPPINGS][REASON_CHARS];
        char *ctx = NULL, *ln, guest_error[REASON_CHARS] = "";
        BOOL ready = FALSE, already = FALSE;
        raw = _strdup(output);   /* kept for the log: strtok_s splits output in place */
        for (ln = strtok_s(output, "\r\n", &ctx); ln; ln = strtok_s(NULL, "\r\n", &ctx)) {
            /* Keeper lines are "<time> <status>"; the deploy script's own lines have no time. */
            const char *word = strchr(ln, ' ');
            const char *map = word && !strncmp(word + 1, "MAP m", 5) ? word + 1 : NULL;
            const char *err = !strncmp(ln, "ERROR ", 6) ? ln : word && !strncmp(word + 1, "ERROR ", 6) ? word + 1 : NULL;
            if (!strcmp(ln, "ALREADY-RUNNING")) already = TRUE;
            else if (word && !strcmp(word + 1, "READY")) ready = TRUE;
            else if (map) {
                int idx = atoi(map + 5);
                /* "MAP <share> FAIL <why>" or "MAP <share> <guest> <ro|rw> hr=0x<code>": FAIL comes
                   right after the share name and the code is the last "hr=0x", so a guest folder
                   name containing either text is not read as the result. */
                const char *after = strchr(map + 4, ' '), *hrtext = NULL, *fail = NULL;
                char expected[32], guest[ASB_MAPPING_GUEST_MAX * 3 + 8];
                size_t name_len = after ? (size_t)(after - (map + 4)) : 0;
                BOOL ours;
                if (!after || idx < 0 || idx >= count || !sent[idx]) continue;
                if (!strncmp(after, " FAIL ", 6)) fail = after;
                else for (const char *s = strstr(map, " hr=0x"); s; s = strstr(s + 1, " hr=0x")) hrtext = s + 1;
                sprintf_s(expected, sizeof(expected), "m%dg%ld", idx, a->generation);
                ours = name_len == strlen(expected) && !strncmp(map + 4, expected, name_len);
                if (!ours) {
                    size_t n;
                    if (!already || fail || !hrtext) continue;
                    WideCharToMultiByte(CP_UTF8, 0, items[idx].guest_path, -1, guest, ASB_MAPPING_GUEST_MAX * 3, NULL, NULL);
                    strcat_s(guest, sizeof(guest), items[idx].read_only ? " ro" : " rw");
                    n = strlen(guest);
                    if ((size_t)(hrtext - 1 - (after + 1)) != n || strncmp(after + 1, guest, n)) continue;
                }
                if (hrtext && strtoul(hrtext + 5, NULL, 16) == 0 && !fail) {
                    result[idx] = 1;
                } else {
                    result[idx] = -1;
                    _snwprintf_s(why[idx], REASON_CHARS, _TRUNCATE, L"Guest: %S", fail ? fail + 6 : map);
                }
            } else if (err) {
                strncpy_s(guest_error, sizeof(guest_error), err + 6, _TRUNCATE);
            } else if (!guest_error[0] && strstr(ln, "<S S=\"Error\">")) {
                /* PowerShell's serialized error record: keep its text, not the envelope. */
                const char *s = strstr(ln, "<S S=\"Error\">") + 13, *e = strstr(s, "</S>");
                size_t n = e ? (size_t)(e - s) : strlen(s), o = 0;
                for (size_t j = 0; j < n && o + 1 < sizeof(guest_error); j++) {
                    if (!strncmp(s + j, "_x000D__x000A_", 14)) { guest_error[o++] = ' '; j += 13; }
                    else guest_error[o++] = s[j];
                }
                guest_error[o] = 0;
            } else if (!strncmp(ln, "STDERR:", 7) && !guest_error[0] && strncmp(ln + 7, "#< CLIXML", 9)) {
                strncpy_s(guest_error, sizeof(guest_error), ln + 7, _TRUNCATE);
            }
        }
        for (int i = 0; i < count; i++) {
            if (!sent[i]) continue;
            if (!ready) {
                _snwprintf_s(reason, ARRAYSIZE(reason), _TRUNCATE, L"The guest setup did not finish%s%S.",
                             guest_error[0] ? L": " : L"", guest_error);
                set_failed_shared(a->vm_id, a->generation, i, reason);
            } else if (result[i] == 1) {
                set_state(a->vm_id, a->generation, i, ASB_MAPPING_ACTIVE, L"");
                active++;
            } else if (result[i] == -1) {
                set_failed_shared(a->vm_id, a->generation, i, why[i]);
            } else {
                _snwprintf_s(reason, ARRAYSIZE(reason), _TRUNCATE, L"Guest did not apply this folder%s%S.",
                             guest_error[0] ? L": " : L"", guest_error);
                set_failed_shared(a->vm_id, a->generation, i, reason);
            }
        }
    }
    ui_log(L"Mapped folders for \"%s\": %d of %d active.", vm_name, active, count);
    if (active < count && raw) ui_log(L"Mapped folders guest output: %.600S", raw);
    /* hcsshim does not remove a direct-mapped vSMB share either (internal/uvm/vsmb.go,
       removeVSMB), so a share whose guest folder failed stays until the VM stops. */
shared:
    for (int i = 0; i < count; i++)
        if (sent[i] && asb_mappings_state(a->vm_id, i, NULL, 0) == ASB_MAPPING_FAILED)
            ui_log(L"Mapped folder %s: the host share stays attached to \"%s\" until it stops.", items[i].host_path, vm_name);

out:
    free(raw); free(output); free(payload); free(deploy); free(keeper_b64); free(keeper);
    free(a);
    return 0;
}

void asb_mappings_activate(VmInstance *vm)
{
    ActivateArgs *a;
    HANDLE thread;
    LONG generation = 0;
    int count = 0;
    if (!vm || _wcsicmp(vm->os_type, L"Windows")) return;
    AcquireSRWLockExclusive(&g_lock);
    {
        VmMappings *m = find_slot(vm->unique_id, FALSE);
        if (m && m->count) {
            count = m->count;
            generation = m->generation;
            for (int i = 0; i < m->count; i++) { m->state[i] = ASB_MAPPING_PENDING; m->reason[i][0] = 0; }
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (!count) return;
    a = calloc(1, sizeof(*a));
    if (a) {
        a->vm_id = vm->unique_id; a->generation = generation; a->runtime = vm->runtime_id;
        thread = CreateThread(NULL, 0, activate_thread, a, 0, NULL);
        if (thread) { CloseHandle(thread); return; }
        free(a);
    }
    for (int i = 0; i < count; i++)
        set_state(vm->unique_id, generation, i, ASB_MAPPING_FAILED, L"App Sandbox could not start applying mapped folders.");
}
