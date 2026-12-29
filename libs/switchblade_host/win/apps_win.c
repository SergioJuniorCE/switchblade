// libs: shell32.lib ole32.lib oleaut32.lib uuid.lib shlwapi.lib advapi32.lib user32.lib iphlpapi.lib dwmapi.lib version.lib ws2_32.lib
// Windows implementations of the Switchblade "apps & processes" DesktopHost slice:
//   list_processes, kill_process, scan_apps (Start Menu .lnk + Store/UWP AppsFolder), running_apps,
//   open_app_url, apps_for_file (SHAssocEnumHandlers, desktop and packaged AppX handlers), open_file_with
//   (the chosen handler invoked through the shell, plus the native reveal/edit/terminal internal actions),
//   app_lifecycle, open_url, uninstall_scan/read/exec
//   (HKLM+HKCU Uninstall registry, UninstallString, Recycle Bin).
//
// Wire formats are copied from libs/gui2/linux/os_linux_apps.c and libs/switchblade_host/mac:
//   catalog row   : full\tcanon\tparent\tbid\ttitle\talts\tkeywords\tprio\thas_icon\trunning\tmtime\n
//   running apps  : <exe-or-shell path>\t<aumid-or-empty>\n
//   processes     : pid\tcpu_x10\tmem_mb\tport\tname\tcommand\n
//   apps_for_file : <1 default|0>\t<display name>\t<app path or shell:AppsFolder\\<AUMID>>\n
//   uninstall     : UNINSTALL_SCAN_V1 / META / ITEM ... / UNINSTALL_DONE_V1 (mac uninstall_mac.m)
//
// host_win.c already defines strong open_url / open_app_url / open_file_with (plain ShellExecuteW).
// The richer Store-AUMID / association-handler / scheme-filtered versions here compile only with
// -DSB_APPS_OWNS_LAUNCHERS; define that and delete host_win.c's three copies to use them. Every other
// symbol below is a strong override of the weak stubs in stubs_win.c.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#define COBJMACROS
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <initguid.h>
#include <shlobj.h>
#include <shlguid.h>
#include <knownfolders.h>
#include <shobjidl.h>
#include <propkey.h>
#include <shlwapi.h>
#include <appmodel.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <iphlpapi.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <stdbool.h>
#include <stdint.h>
#include <wctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

// switchblade_host/host.blood APP_OP_* and menu event codes.
#define SB_APP_OP_QUIT       1u
#define SB_APP_OP_FORCE_QUIT 2u
#define SB_APP_OP_RESTART    3u
#define SB_APP_OP_HIDE       4u
#define SB_APP_OP_UNHIDE     5u
#define SB_APP_OP_TRACK_QUIT 6u
#define SB_APP_OP_TRACK_FORCE_QUIT 7u
#define SB_APP_OP_QUIT_STATUS 8u
#define SB_EV_MENU           9u
#define SB_MENU_UNINSTALL_SCAN_READY 322
#define SB_MENU_UNINSTALL_DONE       323

// Posted by libs/ui/win/shell_win.c; declared locally so this file stays independent of libs/ui headers.
extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);

#define SB_WPATH 2048
#define SB_WNAME 256
#define SB_WCMD  2048
#define SB_UNINSTALL_CAP (128u * 1024u)
#define SB_UNINSTALL_MAX_ITEMS 128u

// ============================================================================
// UTF-8 <-> UTF-16, byte/wide builders
// ============================================================================

static wchar_t *sb_wide_alloc(const uint8_t *s, uint64_t n) {
    if (!s || n == 0u || n > 0x7fffffffu || memchr(s, 0, (size_t)n) != NULL) return NULL;
    int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)s, (int)n, NULL, 0);
    if (need <= 0) return NULL;
    wchar_t *w = (wchar_t *)malloc(((size_t)need + 1u) * sizeof(wchar_t));
    if (!w) return NULL;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)s, (int)n, w, need) != need) {
        free(w);
        return NULL;
    }
    w[need] = 0;
    return w;
}

static void sb_copy_w(wchar_t *dst, size_t cap, const wchar_t *src) {
    if (!dst || cap == 0u) return;
    if (!src) { dst[0] = 0; return; }
    size_t i = 0;
    while (src[i] && i + 1u < cap) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

// Windows paths compare case-insensitively; the catalog and the running-apps snapshot both use this
// lowercase form so the Blood-side exact-match refresh (CatalogIndex.refresh_running) always hits.
static void sb_copy_lower_w(wchar_t *dst, size_t cap, const wchar_t *src) {
    if (!dst || cap == 0u) return;
    if (!src) { dst[0] = 0; return; }
    size_t i = 0;
    while (src[i] && i + 1u < cap) { dst[i] = (wchar_t)towlower(src[i]); i++; }
    dst[i] = 0;
}

typedef struct {
    uint8_t *p;
    size_t len;
    size_t cap;
} SbU8;

static bool sb_u8_reserve(SbU8 *b, size_t add) {
    if (b->len + add <= b->cap) return true;
    size_t nc = b->cap ? b->cap : 8192u;
    while (nc < b->len + add) {
        if (nc > (size_t)0x7ffffff0u) return false;
        nc *= 2u;
    }
    uint8_t *np = (uint8_t *)realloc(b->p, nc);
    if (!np) return false;
    b->p = np;
    b->cap = nc;
    return true;
}

static void sb_u8_raw(SbU8 *b, const void *src, size_t n) {
    if (!b || !src || n == 0u) return;
    if (!sb_u8_reserve(b, n)) return;
    memcpy(b->p + b->len, src, n);
    b->len += n;
}

static void sb_u8_cstr(SbU8 *b, const char *s) {
    if (s) sb_u8_raw(b, s, strlen(s));
}

static void sb_u8_ch(SbU8 *b, char c) { sb_u8_raw(b, &c, 1u); }

static void sb_u8_u64(SbU8 *b, uint64_t v) {
    char tmp[24];
    size_t i = sizeof(tmp);
    if (v == 0u) { sb_u8_ch(b, '0'); return; }
    while (v > 0u && i > 0u) { tmp[--i] = (char)('0' + (v % 10u)); v /= 10u; }
    sb_u8_raw(b, tmp + i, sizeof(tmp) - i);
}

static void sb_u8_wide_n(SbU8 *b, const wchar_t *w, size_t max_chars) {
    if (!b || !w) return;
    size_t n = 0;
    while (w[n] && (max_chars == 0u || n < max_chars)) n++;
    if (n == 0u) return;
    int need = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, (int)n, NULL, 0, NULL, NULL);
    UINT flags = WC_ERR_INVALID_CHARS;
    if (need <= 0) {
        flags = 0;
        need = WideCharToMultiByte(CP_UTF8, 0, w, (int)n, NULL, 0, NULL, NULL);
    }
    if (need <= 0) return;
    if (!sb_u8_reserve(b, (size_t)need)) return;
    if (WideCharToMultiByte(CP_UTF8, flags, w, (int)n, (char *)b->p + b->len, need, NULL, NULL) <= 0) return;
    // TSV is line-oriented: tabs, CR, LF and other C0 controls become spaces.
    for (int i = 0; i < need; i++) {
        unsigned char c = b->p[b->len + (size_t)i];
        if (c < 0x20u || c == 0x7fu) b->p[b->len + (size_t)i] = (uint8_t)' ';
    }
    b->len += (size_t)need;
}

static void sb_u8_wide(SbU8 *b, const wchar_t *w) { sb_u8_wide_n(b, w, 0u); }

static uint64_t sb_u8_flush(SbU8 *b, uint8_t *buf, uint64_t cap) {
    if (!b || !buf || cap == 0u) return 0u;
    size_t n = b->len;
    if (n > (size_t)cap) n = (size_t)cap;
    while (n > 0u && b->p[n - 1u] != (uint8_t)'\n') n--;
    if (n > 0u) memcpy(buf, b->p, n);
    return (uint64_t)n;
}

// ============================================================================
// Path helpers
// ============================================================================

static const wchar_t *sb_base_w(const wchar_t *p) {
    const wchar_t *base = p;
    for (const wchar_t *q = p; q && *q; q++) if (*q == L'\\' || *q == L'/') base = q + 1;
    return base;
}

static void sb_dir_w(const wchar_t *p, wchar_t *out, size_t cap) {
    const wchar_t *base = sb_base_w(p);
    size_t n = (size_t)(base - p);
    while (n > 0u && (p[n - 1u] == L'\\' || p[n - 1u] == L'/')) n--;
    if (n >= cap) n = cap - 1u;
    if (n > 0u) memcpy(out, p, n * sizeof(wchar_t));
    out[n] = 0;
}

static void sb_stem_w(const wchar_t *p, wchar_t *out, size_t cap) {
    const wchar_t *base = sb_base_w(p);
    const wchar_t *dot = NULL;
    for (const wchar_t *q = base; *q; q++) if (*q == L'.') dot = q;
    size_t n = dot ? (size_t)(dot - base) : wcslen(base);
    if (n >= cap) n = cap - 1u;
    memcpy(out, base, n * sizeof(wchar_t));
    out[n] = 0;
}

static bool sb_ends_i(const wchar_t *s, const wchar_t *suffix) {
    if (!s || !suffix) return false;
    size_t sl = wcslen(s), fl = wcslen(suffix);
    return sl >= fl && _wcsicmp(s + sl - fl, suffix) == 0;
}

static bool sb_contains_i(const wchar_t *s, const wchar_t *needle) {
    if (!s || !needle || !*needle) return false;
    size_t nl = wcslen(needle);
    for (const wchar_t *q = s; *q; q++) {
        if (_wcsnicmp(q, needle, nl) == 0) return true;
    }
    return false;
}

static bool sb_path_exists_w(const wchar_t *p) {
    return p && p[0] && GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES;
}

static bool sb_path_isdir_w(const wchar_t *p) {
    DWORD a = p && p[0] ? GetFileAttributesW(p) : INVALID_FILE_ATTRIBUTES;
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

static bool sb_join_w(wchar_t *out, size_t cap, const wchar_t *dir, const wchar_t *name) {
    if (!out || cap == 0u || !dir || !name) return false;
    size_t dl = wcslen(dir);
    bool sep = dl > 0u && dir[dl - 1u] != L'\\' && dir[dl - 1u] != L'/';
    if (dl + (sep ? 1u : 0u) + wcslen(name) + 1u > cap) return false;
    sb_copy_w(out, cap, dir);
    if (sep) sb_copy_w(out + dl, cap - dl, L"\\");
    size_t cur = wcslen(out);
    sb_copy_w(out + cur, cap - cur, name);
    return true;
}

static bool sb_valid_utf8_arg(const uint8_t *p, uint64_t n, uint64_t cap) {
    if (!p || n == 0u || n >= cap) return false;
    return memchr(p, 0, (size_t)n) == NULL;
}

static bool sb_looks_like_aumid(const wchar_t *s);

// ============================================================================
// COM guard
// ============================================================================

typedef struct {
    bool owned;
} SbCom;

static void sb_com_enter(SbCom *c) {
    c->owned = false;
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (hr == S_OK || hr == S_FALSE) c->owned = true;
}

static void sb_com_leave(SbCom *c) {
    if (c->owned) CoUninitialize();
    c->owned = false;
}

// ============================================================================
// Process / app snapshots
// ============================================================================

typedef struct {
    DWORD pid;
    wchar_t exe[SB_WPATH];
    wchar_t name[SB_WNAME];
    wchar_t aumid[SB_WNAME];
} SbProc;

static size_t sb_proc_snapshot(SbProc **out, bool with_aumid) {
    *out = NULL;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0u;
    size_t cap = 512u, n = 0u;
    SbProc *arr = (SbProc *)calloc(cap, sizeof(SbProc));
    if (!arr) { CloseHandle(snap); return 0u; }
    PROCESSENTRY32W pe;
    memset(&pe, 0, sizeof(pe));
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (n >= cap) {
                size_t nc = cap * 2u;
                SbProc *np = (SbProc *)realloc(arr, nc * sizeof(SbProc));
                if (!np) break;
                memset(np + cap, 0, (nc - cap) * sizeof(SbProc));
                arr = np;
                cap = nc;
            }
            SbProc *p = &arr[n];
            p->pid = pe.th32ProcessID;
            sb_copy_w(p->name, SB_WNAME, pe.szExeFile);
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p->pid);
            if (h) {
                DWORD sz = (DWORD)SB_WPATH;
                if (!QueryFullProcessImageNameW(h, 0, p->exe, &sz)) p->exe[0] = 0;
                if (with_aumid) {
                    UINT32 alen = SB_WNAME;
                    if (GetApplicationUserModelId(h, &alen, p->aumid) != ERROR_SUCCESS) p->aumid[0] = 0;
                }
                CloseHandle(h);
            }
            if (!p->exe[0]) sb_copy_w(p->exe, SB_WPATH, p->name);
            n++;
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    *out = arr;
    return n;
}

static bool sb_is_app_window(HWND hwnd) {
    if (GetWindow(hwnd, GW_OWNER) != NULL) return false;
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex & WS_EX_TOOLWINDOW) != 0) return false;
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0u) return false;
    wchar_t cls[64];
    cls[0] = 0;
    GetClassNameW(hwnd, cls, 64);
    static const wchar_t *skip[] = { L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd" };
    for (size_t i = 0; i < sizeof(skip) / sizeof(skip[0]); i++) {
        if (_wcsicmp(cls, skip[i]) == 0) return false;
    }
    return true;
}

static bool sb_is_running_app_window(HWND hwnd) {
    // Real app windows, including ones Hide Other Apps hid: excludes dwm/svchost/conhost helpers
    // with no title, so a hidden app still counts as running and can be unhidden.
    if (!sb_is_app_window(hwnd)) return false;
    return GetWindowTextLengthW(hwnd) > 0;
}

typedef struct {
    DWORD *pids;
    size_t n;
    size_t cap;
} SbPidSet;

static bool sb_pidset_add(SbPidSet *s, DWORD pid) {
    if (pid == 0u) return true;
    for (size_t i = 0; i < s->n; i++) if (s->pids[i] == pid) return true;
    if (s->n >= s->cap) {
        size_t nc = s->cap ? s->cap * 2u : 64u;
        DWORD *np = (DWORD *)realloc(s->pids, nc * sizeof(DWORD));
        if (!np) return false;
        s->pids = np;
        s->cap = nc;
    }
    s->pids[s->n++] = pid;
    return true;
}

typedef struct {
    DWORD frame_pid;
    DWORD app_pid;
} SbHostedPid;

static BOOL CALLBACK sb_core_window_cb(HWND hwnd, LPARAM lp) {
    SbHostedPid *s = (SbHostedPid *)lp;
    wchar_t cls[64];
    if (GetClassNameW(hwnd, cls, 64u) == 0) return TRUE;
    if (_wcsicmp(cls, L"Windows.UI.Core.CoreWindow") != 0) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != 0u && pid != s->frame_pid) {
        s->app_pid = pid;
        return FALSE;
    }
    return TRUE;
}

// A Store app's top-level window belongs to ApplicationFrameHost; its CoreWindow child is the app.
static DWORD sb_window_app_pid(HWND hwnd, DWORD owner_pid) {
    wchar_t cls[64];
    if (GetClassNameW(hwnd, cls, 64u) == 0) return owner_pid;
    if (_wcsicmp(cls, L"ApplicationFrameWindow") != 0) return owner_pid;
    SbHostedPid s = { owner_pid, 0u };
    EnumChildWindows(hwnd, sb_core_window_cb, (LPARAM)&s);
    return s.app_pid != 0u ? s.app_pid : owner_pid;
}

static bool sb_window_owned_by(HWND hwnd, DWORD pid) {
    DWORD owner = 0;
    GetWindowThreadProcessId(hwnd, &owner);
    if (owner == pid) return true;
    return sb_window_app_pid(hwnd, owner) == pid;
}

static BOOL CALLBACK sb_running_win_cb(HWND hwnd, LPARAM lp) {
    SbPidSet *s = (SbPidSet *)lp;
    if (!sb_is_running_app_window(hwnd)) return TRUE;
    DWORD owner = 0;
    GetWindowThreadProcessId(hwnd, &owner);
    DWORD pid = sb_window_app_pid(hwnd, owner);
    if (pid > 0u && pid != GetCurrentProcessId()) (void)sb_pidset_add(s, pid);
    return TRUE;
}

typedef struct {
    wchar_t path[SB_WPATH];
    wchar_t aumid[SB_WNAME];
} SbRunApp;

typedef struct {
    SbRunApp *v;
    size_t n;
    size_t cap;
} SbRunSet;

static bool sb_runset_has_path(const SbRunSet *s, const wchar_t *path) {
    if (!path || !path[0]) return false;
    for (size_t i = 0; i < s->n; i++)
        if (_wcsicmp(s->v[i].path, path) == 0) return true;
    return false;
}

static bool sb_runset_has_aumid(const SbRunSet *s, const wchar_t *aumid) {
    if (!aumid || !aumid[0]) return false;
    for (size_t i = 0; i < s->n; i++)
        if (_wcsicmp(s->v[i].aumid, aumid) == 0) return true;
    return false;
}

static void sb_runset_free(SbRunSet *s) {
    free(s->v);
    memset(s, 0, sizeof(*s));
}

static void sb_running_set(SbRunSet *out) {
    memset(out, 0, sizeof(*out));
    SbPidSet pids;
    memset(&pids, 0, sizeof(pids));
    EnumWindows(sb_running_win_cb, (LPARAM)&pids);
    if (pids.n == 0u) { free(pids.pids); return; }
    SbProc *procs = NULL;
    size_t n = sb_proc_snapshot(&procs, true);
    out->cap = pids.n;
    out->v = (SbRunApp *)calloc(out->cap, sizeof(SbRunApp));
    if (!out->v) { free(pids.pids); free(procs); return; }
    for (size_t i = 0; i < n; i++) {
        bool hit = false;
        for (size_t k = 0; k < pids.n; k++) {
            if (procs[i].pid == pids.pids[k]) { hit = true; break; }
        }
        if (!hit || out->n >= out->cap) continue;
        if (!procs[i].exe[0]) continue;
        sb_copy_lower_w(out->v[out->n].path, SB_WPATH, procs[i].exe);
        sb_copy_w(out->v[out->n].aumid, SB_WNAME, procs[i].aumid);
        out->n++;
    }
    free(pids.pids);
    free(procs);
}

// ============================================================================
// .lnk resolution and file version strings
// ============================================================================

typedef struct {
    wchar_t target[SB_WPATH];
    wchar_t args[SB_WCMD];
    wchar_t desc[SB_WNAME];
    wchar_t icon[SB_WPATH];
} SbLink;

static bool sb_resolve_lnk(const wchar_t *lnk_path, SbLink *out) {
    memset(out, 0, sizeof(*out));
    IShellLinkW *sl = NULL;
    HRESULT hr = CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&sl);
    if (FAILED(hr) || !sl) return false;
    IPersistFile *pf = NULL;
    hr = IShellLinkW_QueryInterface(sl, &IID_IPersistFile, (void **)&pf);
    if (SUCCEEDED(hr) && pf) {
        hr = IPersistFile_Load(pf, lnk_path, STGM_READ);
        if (SUCCEEDED(hr)) {
            WIN32_FIND_DATAW fd;
            memset(&fd, 0, sizeof(fd));
            (void)IShellLinkW_GetPath(sl, out->target, SB_WPATH, &fd, 0);
            (void)IShellLinkW_GetArguments(sl, out->args, SB_WCMD);
            (void)IShellLinkW_GetDescription(sl, out->desc, SB_WNAME);
            int icon_idx = 0;
            (void)IShellLinkW_GetIconLocation(sl, out->icon, SB_WPATH, &icon_idx);
        }
        IPersistFile_Release(pf);
    }
    IShellLinkW_Release(sl);
    return hr >= 0;
}

// Resolve a .lnk on a thread whose COM apartment state is unknown (UI thread, plain worker).
static bool sb_resolve_lnk_auto(const wchar_t *lnk_path, SbLink *out) {
    SbCom com;
    sb_com_enter(&com);
    bool ok = sb_resolve_lnk(lnk_path, out);
    sb_com_leave(&com);
    return ok;
}

typedef struct {
    wchar_t description[SB_WNAME];
    wchar_t product[SB_WNAME];
    wchar_t company[SB_WNAME];
} SbVerInfo;

static void sb_version_strings(const wchar_t *path, SbVerInfo *out) {
    memset(out, 0, sizeof(*out));
    DWORD dummy = 0;
    DWORD sz = GetFileVersionInfoSizeW(path, &dummy);
    if (sz == 0u) return;
    void *block = malloc(sz);
    if (!block) return;
    if (!GetFileVersionInfoW(path, 0, sz, block)) { free(block); return; }
    struct { WORD lang; WORD cp; } *tr = NULL;
    UINT tr_len = 0;
    if (VerQueryValueW(block, L"\\VarFileInfo\\Translation", (void **)&tr, &tr_len) && tr_len >= sizeof(*tr) && tr) {
        wchar_t key[96];
        UINT dummy_len = 0;
        wchar_t *val = NULL;
        swprintf(key, 96, L"\\StringFileInfo\\%04x%04x\\FileDescription", tr->lang, tr->cp);
        if (VerQueryValueW(block, key, (void **)&val, &dummy_len) && val) sb_copy_w(out->description, SB_WNAME, val);
        val = NULL;
        swprintf(key, 96, L"\\StringFileInfo\\%04x%04x\\ProductName", tr->lang, tr->cp);
        if (VerQueryValueW(block, key, (void **)&val, &dummy_len) && val) sb_copy_w(out->product, SB_WNAME, val);
        val = NULL;
        swprintf(key, 96, L"\\StringFileInfo\\%04x%04x\\CompanyName", tr->lang, tr->cp);
        if (VerQueryValueW(block, key, (void **)&val, &dummy_len) && val) sb_copy_w(out->company, SB_WNAME, val);
    }
    free(block);
}

static long long sb_file_mtime(const wchar_t *path) {
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad)) return 0;
    ULARGE_INTEGER u;
    u.LowPart = fad.ftLastWriteTime.dwLowDateTime;
    u.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    if (u.QuadPart < 116444736000000000ull) return 0;
    return (long long)((u.QuadPart - 116444736000000000ull) / 10000000ull);
}

// ============================================================================
// Start Menu / AppsFolder catalog scan
// ============================================================================

typedef struct {
    wchar_t **v;
    size_t n;
    size_t cap;
} SbWList;

static void sb_wlist_free(SbWList *l) {
    for (size_t i = 0; i < l->n; i++) free(l->v[i]);
    free(l->v);
    memset(l, 0, sizeof(*l));
}

static bool sb_wlist_push(SbWList *l, const wchar_t *s, size_t len) {
    if (l->n >= l->cap) {
        size_t nc = l->cap ? l->cap * 2u : 64u;
        wchar_t **nv = (wchar_t **)realloc(l->v, nc * sizeof(wchar_t *));
        if (!nv) return false;
        l->v = nv;
        l->cap = nc;
    }
    wchar_t *copy = (wchar_t *)malloc((len + 1u) * sizeof(wchar_t));
    if (!copy) return false;
    memcpy(copy, s, len * sizeof(wchar_t));
    copy[len] = 0;
    l->v[l->n++] = copy;
    return true;
}

static void sb_collect_links(const wchar_t *dir, int depth, SbWList *out) {
    if (!dir || !dir[0] || depth > 5 || out->n >= 4096u) return;
    wchar_t pat[SB_WPATH];
    if (!sb_join_w(pat, SB_WPATH, dir, L"*")) return;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) continue;
        wchar_t full[SB_WPATH];
        if (!sb_join_w(full, SB_WPATH, dir, fd.cFileName)) continue;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            sb_collect_links(full, depth + 1, out);
        } else if (sb_ends_i(fd.cFileName, L".lnk")) {
            (void)sb_wlist_push(out, full, wcslen(full));
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static int sb_wcmp_qsort(const void *a, const void *b) {
    const wchar_t *const *pa = (const wchar_t *const *)a;
    const wchar_t *const *pb = (const wchar_t *const *)b;
    return _wcsicmp(*pa, *pb);
}

static bool sb_link_is_junk(const wchar_t *link_path, const wchar_t *target) {
    static const wchar_t *name_junk[] = {
        L"uninstall", L"readme", L"read me", L"documentation", L"release notes",
        L"what's new", L"whats new", L"changelog", L"change log", L"license",
        L"website", L"homepage", L"support", L"help", L"manual", L"updater",
    };
    static const wchar_t *exe_junk[] = {
        L"unins000.exe", L"unins001.exe", L"uninstall.exe", L"unwise.exe",
        L"setup.exe", L"update.exe", L"updater.exe", L"msiexec.exe", L"install.exe",
    };
    wchar_t stem[SB_WNAME];
    sb_stem_w(link_path, stem, SB_WNAME);
    for (size_t i = 0; i < sizeof(name_junk) / sizeof(name_junk[0]); i++) {
        if (sb_contains_i(stem, name_junk[i])) return true;
    }
    if (target && target[0]) {
        const wchar_t *base = sb_base_w(target);
        for (size_t i = 0; i < sizeof(exe_junk) / sizeof(exe_junk[0]); i++) {
            if (_wcsicmp(base, exe_junk[i]) == 0) return true;
        }
    }
    return false;
}

static void sb_cat_row(
    SbU8 *b, const wchar_t *full, const wchar_t *canon, const wchar_t *parent,
    const wchar_t *bid, const wchar_t *title, const wchar_t *alts,
    const wchar_t *kws, int prio, int has_icon, int running, long long mtime
) {
    sb_u8_wide(b, full);       sb_u8_ch(b, '\t');
    sb_u8_wide(b, canon);      sb_u8_ch(b, '\t');
    sb_u8_wide(b, parent);     sb_u8_ch(b, '\t');
    sb_u8_wide(b, bid);        sb_u8_ch(b, '\t');
    sb_u8_wide(b, title);      sb_u8_ch(b, '\t');
    sb_u8_wide(b, alts);       sb_u8_ch(b, '\t');
    sb_u8_wide(b, kws);        sb_u8_ch(b, '\t');
    sb_u8_u64(b, (uint64_t)prio); sb_u8_ch(b, '\t');
    sb_u8_u64(b, (uint64_t)has_icon); sb_u8_ch(b, '\t');
    sb_u8_u64(b, (uint64_t)running); sb_u8_ch(b, '\t');
    {
        char tmp[32];
        int n = snprintf(tmp, sizeof(tmp), "%lld", mtime);
        if (n > 0) sb_u8_raw(b, tmp, (size_t)n);
    }
    sb_u8_ch(b, '\n');
}

static void sb_scan_links_root(SbU8 *b, const wchar_t *root, int prio, const SbRunSet *run, size_t *found) {
    SbWList links;
    memset(&links, 0, sizeof(links));
    sb_collect_links(root, 0, &links);
    if (links.n > 1u) qsort(links.v, links.n, sizeof(wchar_t *), sb_wcmp_qsort);
    for (size_t i = 0; i < links.n; i++) {
        if (b->len + 4096u > (size_t)0x4000000u) break; // 64 MB safety cap
        const wchar_t *lnk = links.v[i];
        SbLink link;
        bool ok = sb_resolve_lnk(lnk, &link);
        const wchar_t *target = ok ? link.target : L"";
        if (target[0] && sb_contains_i(target, L"\\Windows\\Installer\\")) target = L"";
        if (sb_link_is_junk(lnk, target)) continue;
        if (target[0] && !sb_path_exists_w(target)) continue;
        if (!ok || !target[0]) {
            // Advertised / broken links: keep the .lnk itself, the shell repairs it at launch.
            target = lnk;
        }
        wchar_t title[SB_WNAME];
        sb_stem_w(lnk, title, SB_WNAME);
        if (!title[0]) continue;

        SbVerInfo vi;
        sb_version_strings(target[0] ? target : lnk, &vi);

        wchar_t alts[1024];
        alts[0] = 0;
        const wchar_t *cands[3] = { link.desc, vi.description, vi.product };
        for (size_t c = 0; c < 3; c++) {
            if (!cands[c][0] || _wcsicmp(cands[c], title) == 0) continue;
            bool dup = false;
            size_t cur = wcslen(alts);
            for (size_t k = 0; k < cur;) {
                size_t e = k;
                while (alts[e] && alts[e] != L'|') e++;
                if (e - k == wcslen(cands[c]) && _wcsnicmp(alts + k, cands[c], e - k) == 0) { dup = true; break; }
                k = alts[e] ? e + 1u : e;
            }
            if (dup) continue;
            if (cur + wcslen(cands[c]) + 2u >= 1024u) break;
            if (cur > 0u) sb_copy_w(alts + cur, 1024u - cur, L"|");
            cur = wcslen(alts);
            sb_copy_w(alts + cur, 1024u - cur, cands[c]);
        }

        wchar_t parent[SB_WPATH];
        sb_dir_w(lnk, parent, SB_WPATH);

        int running = 0;
        if (run && sb_runset_has_path(run, target)) running = 1;

        wchar_t canon_lc[SB_WPATH];
        wchar_t bid_lc[SB_WPATH];
        sb_copy_lower_w(canon_lc, SB_WPATH, target);
        sb_copy_lower_w(bid_lc, SB_WPATH, target);
        sb_cat_row(b, lnk, canon_lc, parent, bid_lc, title, alts, vi.company,
                   prio, sb_path_exists_w(target) ? 1 : (link.icon[0] != 0), running,
                   sb_file_mtime(lnk));
        (*found)++;
    }
    sb_wlist_free(&links);
}

static void sb_scan_apps_folder(SbU8 *b, const SbRunSet *run, size_t *found) {
    IShellItem *folder = NULL;
    HRESULT hr = SHGetKnownFolderItem(&FOLDERID_AppsFolder, KF_FLAG_DEFAULT, NULL, &IID_IShellItem, (void **)&folder);
    if (FAILED(hr) || !folder) return;
    IEnumShellItems *items = NULL;
    hr = IShellItem_BindToHandler(folder, NULL, &BHID_EnumItems, &IID_IEnumShellItems, (void **)&items);
    if (FAILED(hr) || !items) { IShellItem_Release(folder); return; }
    IShellItem *child = NULL;
    size_t guard = 0;
    while (guard++ < 4096u && IEnumShellItems_Next(items, 1, &child, NULL) == S_OK && child) {
        wchar_t aumid[SB_WNAME];
        aumid[0] = 0;
        IShellItem2 *item2 = NULL;
        if (SUCCEEDED(IShellItem_QueryInterface(child, &IID_IShellItem2, (void **)&item2)) && item2) {
            LPWSTR id = NULL;
            if (SUCCEEDED(IShellItem2_GetString(item2, &PKEY_AppUserModel_ID, &id)) && id) {
                sb_copy_w(aumid, SB_WNAME, id);
                CoTaskMemFree(id);
            }
            IShellItem2_Release(item2);
        }
        wchar_t title[SB_WNAME];
        title[0] = 0;
        LPWSTR disp = NULL;
        if (SUCCEEDED(IShellItem_GetDisplayName(child, SIGDN_NORMALDISPLAY, &disp)) && disp) {
            sb_copy_w(title, SB_WNAME, disp);
            CoTaskMemFree(disp);
        }
        // The AppsFolder also lists desktop apps (as CLSIDs/parsing names); only packaged AUMIDs are
        // new entries here, so the Start Menu scan above does not double-list them.
        if (aumid[0] && sb_looks_like_aumid(aumid) && title[0] && !sb_contains_i(title, L"uninstall")) {
            wchar_t full[SB_WPATH];
            full[0] = 0;
            sb_copy_w(full, SB_WPATH, L"shell:AppsFolder\\");
            size_t cur = wcslen(full);
            sb_copy_w(full + cur, SB_WPATH - cur, aumid);

            // Publisher + package tokens as search keywords: Microsoft.WindowsCalculator_8wekyb3d8bbwe!App
            wchar_t kws[SB_WNAME];
            kws[0] = 0;
            size_t kw = 0;
            for (const wchar_t *q = aumid; *q && kw + 2u < SB_WNAME; q++) {
                if (*q == L'!' || *q == L'_') break;
                wchar_t c = (*q == L'.') ? L' ' : *q;
                if (c == L' ' && (kw == 0u || kws[kw - 1u] == L' ')) continue;
                kws[kw++] = c;
            }
            kws[kw] = 0;

            wchar_t canon_lc[SB_WPATH];
            sb_copy_lower_w(canon_lc, SB_WPATH, full);
            sb_cat_row(b, full, canon_lc, L"Apps", aumid, title, L"", kws, 2, 1,
                       run && sb_runset_has_aumid(run, aumid) ? 1 : 0, 0);
            (*found)++;
        }
        IShellItem_Release(child);
        child = NULL;
    }
    IEnumShellItems_Release(items);
    IShellItem_Release(folder);
}

uint64_t switchblade_mac_scan_apps(const uint8_t *cache_path, uint64_t cache_len, uint8_t *buf, uint64_t cap) {
    (void)cache_path;
    (void)cache_len;
    if (!buf || cap == 0u) return 0u;
    SbCom com;
    sb_com_enter(&com);
    SbRunSet run;
    sb_running_set(&run);

    SbU8 b;
    memset(&b, 0, sizeof(b));
    size_t found = 0;

    wchar_t common[SB_WPATH];
    common[0] = 0;
    PWSTR p = NULL;
    if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_CommonPrograms, KF_FLAG_DEFAULT, NULL, &p)) && p) {
        sb_copy_w(common, SB_WPATH, p);
        CoTaskMemFree(p);
    }
    wchar_t user[SB_WPATH];
    user[0] = 0;
    p = NULL;
    if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_Programs, KF_FLAG_DEFAULT, NULL, &p)) && p) {
        sb_copy_w(user, SB_WPATH, p);
        CoTaskMemFree(p);
    }
    if (common[0]) sb_scan_links_root(&b, common, 2, &run, &found);
    if (user[0]) sb_scan_links_root(&b, user, 3, &run, &found);
    sb_scan_apps_folder(&b, &run, &found);

    uint64_t n = sb_u8_flush(&b, buf, cap);
    free(b.p);
    sb_runset_free(&run);
    sb_com_leave(&com);
    (void)found;
    return n;
}

// ============================================================================
// Running apps (exe path \t AUMID per window-owning process)
// ============================================================================

uint64_t switchblade_mac_running_apps(uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0u) return 0u;
    SbRunSet run;
    sb_running_set(&run);
    SbU8 b;
    memset(&b, 0, sizeof(b));
    for (size_t i = 0; i < run.n; i++) {
        sb_u8_wide(&b, run.v[i].path);
        sb_u8_ch(&b, '\t');
        if (run.v[i].aumid[0]) sb_u8_wide(&b, run.v[i].aumid);
        else sb_u8_wide(&b, run.v[i].path);
        sb_u8_ch(&b, '\n');
    }
    uint64_t n = sb_u8_flush(&b, buf, cap);
    free(b.p);
    sb_runset_free(&run);
    return n;
}

// ============================================================================
// Process list / kill
// ============================================================================

typedef struct {
    DWORD pid;
    uint16_t port;
} SbPort;

typedef struct {
    DWORD pid;
    uint64_t cpu100;
    uint64_t wall100;
} SbCpuPrev;

#define SB_CPU_TABLE_CAP 2048
static SbCpuPrev g_cpu_prev[SB_CPU_TABLE_CAP];
static size_t g_cpu_prev_n = 0;
static SRWLOCK g_cpu_lock = SRWLOCK_INIT;

static uint32_t sb_cpu_delta(DWORD pid, uint64_t cur100, uint64_t wall100) {
    uint32_t out = 0;
    AcquireSRWLockExclusive(&g_cpu_lock);
    for (size_t i = 0; i < g_cpu_prev_n; i++) {
        if (g_cpu_prev[i].pid == pid) {
            if (wall100 > g_cpu_prev[i].wall100 && cur100 >= g_cpu_prev[i].cpu100) {
                uint64_t dw = wall100 - g_cpu_prev[i].wall100;
                uint64_t dc = cur100 - g_cpu_prev[i].cpu100;
                if (dw >= 500000u) { // 50 ms in 100 ns units
                    uint64_t x10 = (dc * 1000u) / dw;
                    out = x10 > 9999u ? 9999u : (uint32_t)x10;
                }
            }
            break;
        }
    }
    if (g_cpu_prev_n >= SB_CPU_TABLE_CAP) {
        memmove(g_cpu_prev, g_cpu_prev + 1, (SB_CPU_TABLE_CAP - 1u) * sizeof(SbCpuPrev));
        g_cpu_prev_n = SB_CPU_TABLE_CAP - 1u;
    }
    g_cpu_prev[g_cpu_prev_n].pid = pid;
    g_cpu_prev[g_cpu_prev_n].cpu100 = cur100;
    g_cpu_prev[g_cpu_prev_n].wall100 = wall100;
    g_cpu_prev_n++;
    ReleaseSRWLockExclusive(&g_cpu_lock);
    return out;
}

static void sb_ports_add(SbPort *ports, size_t *n, size_t cap, DWORD pid, uint16_t port) {
    if (!ports || pid == 0u || port == 0u || *n >= cap) return;
    for (size_t i = 0; i < *n; i++) if (ports[i].pid == pid) return;
    ports[*n].pid = pid;
    ports[*n].port = port;
    (*n)++;
}

static size_t sb_listening_ports(SbPort *ports, size_t cap) {
    size_t n = 0;
    DWORD size = 0;
    if (GetExtendedTcpTable(NULL, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0) == ERROR_INSUFFICIENT_BUFFER && size > 0u) {
        MIB_TCPTABLE_OWNER_PID *t = (MIB_TCPTABLE_OWNER_PID *)malloc(size);
        if (t) {
            if (GetExtendedTcpTable(t, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0) == NO_ERROR) {
                for (DWORD i = 0; i < t->dwNumEntries; i++) {
                    uint16_t port = (uint16_t)ntohs((u_short)t->table[i].dwLocalPort);
                    sb_ports_add(ports, &n, cap, t->table[i].dwOwningPid, port);
                }
            }
            free(t);
        }
    }
    size = 0;
    if (GetExtendedTcpTable(NULL, &size, FALSE, AF_INET6, TCP_TABLE_OWNER_PID_LISTENER, 0) == ERROR_INSUFFICIENT_BUFFER && size > 0u) {
        MIB_TCP6TABLE_OWNER_PID *t6 = (MIB_TCP6TABLE_OWNER_PID *)malloc(size);
        if (t6) {
            if (GetExtendedTcpTable(t6, &size, FALSE, AF_INET6, TCP_TABLE_OWNER_PID_LISTENER, 0) == NO_ERROR) {
                for (DWORD i = 0; i < t6->dwNumEntries; i++) {
                    uint16_t port = (uint16_t)ntohs((u_short)t6->table[i].dwLocalPort);
                    sb_ports_add(ports, &n, cap, t6->table[i].dwOwningPid, port);
                }
            }
            free(t6);
        }
    }
    return n;
}

static uint16_t sb_port_for(const SbPort *ports, size_t n, DWORD pid) {
    for (size_t i = 0; i < n; i++) if (ports[i].pid == pid) return ports[i].port;
    return 0u;
}

uint64_t switchblade_mac_list_processes(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap == 0u) return 0u;
    SbProc *procs = NULL;
    size_t n = sb_proc_snapshot(&procs, false);
    if (n == 0u) { free(procs); return 0u; }

    SbPort *ports = (SbPort *)malloc(2048u * sizeof(SbPort));
    size_t nports = ports ? sb_listening_ports(ports, 2048u) : 0u;

    DWORD self = GetCurrentProcessId();
    uint64_t wall100 = GetTickCount64() * 10000ull;
    SbU8 b;
    memset(&b, 0, sizeof(b));
    for (size_t i = 0; i < n; i++) {
        SbProc *p = &procs[i];
        if (p->pid <= 4u || p->pid == self) continue;
        const wchar_t *name = sb_base_w(p->exe);
        if (!name || !name[0]) name = p->name;
        if (!name || !name[0]) continue;

        uint64_t cpu100 = 0;
        uint64_t mem_mb = 0;
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p->pid);
        if (!h) continue; // system/protected process: mac filters other-uid processes the same way
        if (h) {
            FILETIME ct, et, kt, ut;
            if (GetProcessTimes(h, &ct, &et, &kt, &ut)) {
                ULARGE_INTEGER k, u;
                k.LowPart = kt.dwLowDateTime; k.HighPart = kt.dwHighDateTime;
                u.LowPart = ut.dwLowDateTime; u.HighPart = ut.dwHighDateTime;
                cpu100 = k.QuadPart + u.QuadPart;
            }
            CloseHandle(h);
        }
        HANDLE hm = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, p->pid);
        if (hm) {
            PROCESS_MEMORY_COUNTERS pmc;
            memset(&pmc, 0, sizeof(pmc));
            if (GetProcessMemoryInfo(hm, &pmc, sizeof(pmc))) mem_mb = (uint64_t)pmc.WorkingSetSize / (1024ull * 1024ull);
            CloseHandle(hm);
        }
        uint32_t cpu_x10 = sb_cpu_delta(p->pid, cpu100, wall100);
        uint16_t port = sb_port_for(ports, nports, p->pid);

        sb_u8_u64(&b, (uint64_t)p->pid); sb_u8_ch(&b, '\t');
        sb_u8_u64(&b, (uint64_t)cpu_x10); sb_u8_ch(&b, '\t');
        sb_u8_u64(&b, mem_mb); sb_u8_ch(&b, '\t');
        sb_u8_u64(&b, (uint64_t)port); sb_u8_ch(&b, '\t');
        sb_u8_wide(&b, name); sb_u8_ch(&b, '\t');
        sb_u8_wide(&b, p->exe);
        sb_u8_ch(&b, '\n');
    }
    uint64_t out = sb_u8_flush(&b, buf, cap);
    free(b.p);
    free(ports);
    free(procs);
    return out;
}

static bool sb_terminate_pid(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
    if (!h) return false;
    BOOL ok = TerminateProcess(h, 1u);
    CloseHandle(h);
    return ok != 0;
}

typedef struct {
    DWORD pid;
    int acted;
} SbWinAct;

static BOOL CALLBACK sb_close_win_cb(HWND hwnd, LPARAM lp) {
    SbWinAct *a = (SbWinAct *)lp;
    if (!sb_window_owned_by(hwnd, a->pid) || !sb_is_app_window(hwnd)) return TRUE;
    if (PostMessageW(hwnd, WM_CLOSE, 0, 0)) a->acted++;
    return TRUE;
}

static BOOL CALLBACK sb_hide_win_cb(HWND hwnd, LPARAM lp) {
    SbWinAct *a = (SbWinAct *)lp;
    if (!sb_window_owned_by(hwnd, a->pid) || !sb_is_app_window(hwnd)) return TRUE;
    if (IsWindowVisible(hwnd)) {
        ShowWindowAsync(hwnd, SW_HIDE);
        a->acted++;
    }
    return TRUE;
}

static BOOL CALLBACK sb_show_win_cb(HWND hwnd, LPARAM lp) {
    SbWinAct *a = (SbWinAct *)lp;
    if (!sb_window_owned_by(hwnd, a->pid) || !sb_is_app_window(hwnd)) return TRUE;
    if (!IsWindowVisible(hwnd)) {
        ShowWindowAsync(hwnd, SW_SHOWNOACTIVATE);
        a->acted++;
    }
    return TRUE;
}

static int sb_close_app(DWORD pid) {
    SbWinAct a = { pid, 0 };
    EnumWindows(sb_close_win_cb, (LPARAM)&a);
    return a.acted;
}

static int sb_hide_app(DWORD pid) {
    SbWinAct a = { pid, 0 };
    EnumWindows(sb_hide_win_cb, (LPARAM)&a);
    return a.acted;
}

static int sb_show_app(DWORD pid) {
    SbWinAct a = { pid, 0 };
    EnumWindows(sb_show_win_cb, (LPARAM)&a);
    return a.acted;
}

uint64_t switchblade_mac_kill_process(uint64_t host, uint64_t pid, uint64_t force) {
    (void)host;
    if (pid <= 4u || pid > 0xffffffffull) return 0u;
    DWORD target = (DWORD)pid;
    if (target == GetCurrentProcessId()) return 0u;
    // Only signal a process this user may open; never a recycled PID owned by someone else.
    HANDLE probe = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, target);
    if (!probe) return 0u;
    CloseHandle(probe);
    if (force != 0u) return sb_terminate_pid(target) ? 1u : 0u;
    int closed = sb_close_app(target);
    if (closed > 0) return 1u;
    return sb_terminate_pid(target) ? 1u : 0u;
}

// ============================================================================
// Launching: URLs, app links, Store AUMIDs, files with apps
// ============================================================================

static bool sb_shell_exec_in(const wchar_t *file, const wchar_t *params, const wchar_t *verb, const wchar_t *dir) {
    SHELLEXECUTEINFOW ei;
    memset(&ei, 0, sizeof(ei));
    ei.cbSize = sizeof(ei);
    ei.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    ei.lpVerb = verb ? verb : L"open";
    ei.lpFile = file;
    ei.lpParameters = params;
    ei.lpDirectory = dir;
    ei.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&ei) != FALSE;
}

static bool sb_shell_exec(const wchar_t *file, const wchar_t *params, const wchar_t *verb, bool runas) {
    SHELLEXECUTEINFOW ei;
    memset(&ei, 0, sizeof(ei));
    ei.cbSize = sizeof(ei);
    ei.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    ei.lpVerb = runas ? L"runas" : (verb ? verb : L"open");
    ei.lpFile = file;
    ei.lpParameters = params;
    ei.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&ei) != FALSE;
}

/// One quoted Windows command-line argument in `out`; false when it cannot be represented
/// (an embedded quote or no room). Trailing backslashes are doubled so the closing quote is
/// not escaped, which matters for a terminal opened at a drive root such as `C:\`.
static bool sb_quote_arg_w(wchar_t *out, size_t cap, const wchar_t *arg) {
    if (!out || !arg || wcschr(arg, L'"')) return false;
    size_t n = wcslen(arg);
    size_t trailing = 0;
    while (trailing < n && arg[n - 1u - trailing] == L'\\') trailing++;
    if (n + trailing + 3u > cap) return false;
    out[0] = L'"';
    memcpy(out + 1, arg, n * sizeof(wchar_t));
    for (size_t i = 0; i < trailing; i++) out[1u + n + i] = L'\\';
    out[1u + n + trailing] = L'"';
    out[2u + n + trailing] = 0;
    return true;
}

static bool sb_looks_like_aumid(const wchar_t *s) {
    if (!s || !s[0]) return false;
    if (_wcsnicmp(s, L"shell:AppsFolder\\", 17) == 0) s += 17;
    if (!s[0] || wcschr(s, L'\\') || wcschr(s, L'/') || wcschr(s, L':') || wcschr(s, L'"')) return false;
    // Packaged AUMIDs are <PackageFamilyName>!<AppId>, e.g. Microsoft.WindowsCalculator_8wekyb3d8bbwe!App.
    // AppsFolder also carries shell verbs whose AppUserModel.ID is junk; require exactly one
    // `!` and a package-family separator so a plain file name never launches as an app.
    bool has_bang = false, has_package_sep = false;
    for (const wchar_t *q = s; *q; q++) {
        wchar_t c = *q;
        if (c == L'!') {
            if (has_bang || !has_package_sep || !q[1]) return false;
            has_bang = true;
            continue;
        }
        if (c == L'_' && q != s && q[1] != L'!') has_package_sep = true;
        if (!(iswalnum(c) || c == L'.' || c == L'_' || c == L'-')) return false;
    }
    return has_bang && has_package_sep;
}

static bool sb_launch_spec(const wchar_t *spec) {
    if (!spec || !spec[0]) return false;
    if (_wcsnicmp(spec, L"shell:AppsFolder\\", 17) == 0) {
        // Only a well-formed packaged AUMID may reach ShellExecute as an AppsFolder spec, and it
        // is canonicalized so a case-varied prefix still opens the same app.
        if (!sb_looks_like_aumid(spec)) return false;
        wchar_t target[SB_WPATH];
        sb_copy_w(target, SB_WPATH, L"shell:AppsFolder\\");
        size_t cur = wcslen(target);
        sb_copy_w(target + cur, SB_WPATH - cur, spec + 17);
        return sb_shell_exec(target, NULL, L"open", false);
    }
    if (sb_looks_like_aumid(spec)) {
        wchar_t target[SB_WPATH];
        sb_copy_w(target, SB_WPATH, L"shell:AppsFolder\\");
        size_t cur = wcslen(target);
        sb_copy_w(target + cur, SB_WPATH - cur, spec);
        return sb_shell_exec(target, NULL, L"open", false);
    }
    return sb_shell_exec(spec, NULL, L"open", false);
}

#ifdef SB_APPS_OWNS_LAUNCHERS
uint64_t switchblade_mac_open_app_url(const uint8_t *path, uint64_t path_len) {
    if (!sb_valid_utf8_arg(path, path_len, 4096u)) return 0u;
    wchar_t *w = sb_wide_alloc(path, path_len);
    if (!w) return 0u;
    uint64_t ok = sb_launch_spec(w) ? 1u : 0u;
    free(w);
    return ok;
}

static bool sb_ascii_alpha_w(wchar_t c) {
    return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
}

static bool sb_ascii_digit_w(wchar_t c) {
    return c >= L'0' && c <= L'9';
}

static bool sb_is_drive_abs_w(const wchar_t *p) {
    return p && sb_ascii_alpha_w(p[0]) && p[1] == L':' && (p[2] == L'\\' || p[2] == L'/');
}

static bool sb_join_known_exe_w(const wchar_t *base, UINT blen, const wchar_t *rel, wchar_t *out, size_t cap) {
    if (!base || blen == 0u || !rel || !rel[0] || !out || cap == 0u) return false;
    while (blen > 0u && (base[blen - 1u] == L'\\' || base[blen - 1u] == L'/')) blen--;
    size_t rlen = wcslen(rel);
    if ((size_t)blen + 1u + rlen + 1u > cap) return false;
    memcpy(out, base, (size_t)blen * sizeof(wchar_t));
    out[blen] = L'\\';
    memcpy(out + blen + 1u, rel, (rlen + 1u) * sizeof(wchar_t));
    return sb_path_exists_w(out) && !sb_path_isdir_w(out);
}

static bool sb_sys_exe_w(const wchar_t *rel, wchar_t *out, size_t cap) {
    wchar_t sys[MAX_PATH];
    UINT n = GetSystemDirectoryW(sys, MAX_PATH);
    if (n == 0u || n >= MAX_PATH) return false;
    return sb_join_known_exe_w(sys, n, rel, out, cap);
}

static bool sb_win_exe_w(const wchar_t *rel, wchar_t *out, size_t cap) {
    wchar_t win[MAX_PATH];
    UINT n = GetWindowsDirectoryW(win, MAX_PATH);
    if (n == 0u || n >= MAX_PATH) return false;
    return sb_join_known_exe_w(win, n, rel, out, cap);
}

static bool sb_find_wt_w(wchar_t *out, size_t cap) {
    wchar_t lad[SB_WPATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", lad, SB_WPATH);
    if (n == 0u || n >= SB_WPATH || !sb_is_drive_abs_w(lad)) return false;
    return sb_join_known_exe_w(lad, (UINT)n, L"Microsoft\\WindowsApps\\wt.exe", out, cap);
}

static bool sb_scheme_denied(const wchar_t *url) {
    static const wchar_t *denied[] = {
        L"file", L"javascript", L"data", L"vbscript", L"about", L"blob", L"jar",
        L"ssh", L"sftp", L"ftp", L"telnet", L"smb", L"afp", L"nfs", L"vnc", L"rdp",
        L"shell", L"ms-msdt", L"search-ms", L"search", L"ms-appinstaller",
        L"ms-officecmd", L"ms-cxh", L"ms-its", L"its", L"mk", L"mhtml", L"res", L"jnlp",
    };
    if (!url || !url[0]) return true;
    const wchar_t *colon = wcschr(url, L':');
    if (!colon) return true;
    size_t len = (size_t)(colon - url);
    // Require >= 2 chars so single-letter Windows drive paths (C:\...) never pass as URL schemes.
    if (len < 2u || len > 64u || colon[1] == L'\\') return true;
    // RFC 3986 scheme = ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ).
    if (!sb_ascii_alpha_w(url[0])) return true;
    for (size_t i = 1u; i < len; i++) {
        wchar_t c = url[i];
        if (!sb_ascii_alpha_w(c) && !sb_ascii_digit_w(c) && c != L'+' && c != L'-' && c != L'.') {
            return true;
        }
    }
    for (size_t i = 0; i < sizeof(denied) / sizeof(denied[0]); i++) {
        if (wcslen(denied[i]) == len && _wcsnicmp(url, denied[i], len) == 0) return true;
    }
    return false;
}

static bool sb_http_url_w(const wchar_t *s) {
    return _wcsnicmp(s, L"https://", 8) == 0 || _wcsnicmp(s, L"http://", 7) == 0;
}

uint64_t switchblade_mac_open_url(const uint8_t *url, uint64_t url_len) {
    if (!sb_valid_utf8_arg(url, url_len, 4096u)) return 0u;
    wchar_t *w = sb_wide_alloc(url, url_len);
    if (!w) return 0u;
    uint64_t ok = 0u;
    if (!sb_scheme_denied(w)) ok = sb_shell_exec(w, NULL, L"open", false) ? 1u : 0u;
    free(w);
    return ok;
}

// Explorer reveal and the editor/terminal launches are native Shell calls rather than a
// spawned helper: none of them waits on the app, and none builds a shell command string.
static uint64_t switchblade_win_reveal_file(const wchar_t *w) {
    if (!sb_path_exists_w(w)) return 0u;

    SbCom com;
    sb_com_enter(&com);
    bool ok = false;
    PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(w);
    if (pidl) {
        ok = SUCCEEDED(SHOpenFolderAndSelectItems(pidl, 0, NULL, 0));
        ILFree(pidl);
    }
    if (!ok) {
        size_t cap = wcslen(w) + 16u;
        wchar_t *params = (wchar_t *)malloc(cap * sizeof(wchar_t));
        if (params) {
            sb_copy_w(params, cap, L"/select,");
            size_t cur = wcslen(params);
            wchar_t explorer[SB_WPATH];
            if (sb_win_exe_w(L"explorer.exe", explorer, SB_WPATH) &&
                sb_quote_arg_w(params + cur, cap - cur, w)) {
                ok = sb_shell_exec_in(explorer, params, L"open", NULL);
            }
            free(params);
        }
    }
    sb_com_leave(&com);
    return ok ? 1u : 0u;
}

/// Open `path` with the shell's edit verb, so a script is edited instead of executed. A system
/// with no editor association for the type falls back to Notepad rather than the open verb.
static uint64_t switchblade_win_edit_file(const wchar_t *w) {
    bool ok = false;
    if (sb_path_exists_w(w) && !sb_path_isdir_w(w)) {
        ok = sb_shell_exec_in(w, NULL, L"edit", NULL);
        if (!ok) {
            size_t cap = wcslen(w) + 4u;
            wchar_t *params = (wchar_t *)malloc(cap * sizeof(wchar_t));
            if (params) {
                wchar_t notepad[SB_WPATH];
                if (sb_sys_exe_w(L"notepad.exe", notepad, SB_WPATH) &&
                    sb_quote_arg_w(params, cap, w)) {
                    ok = sb_shell_exec_in(notepad, params, L"open", NULL);
                }
                free(params);
            }
        }
    }
    return ok ? 1u : 0u;
}

/// The directory a terminal should start in: the path itself for a directory, its parent for a
/// file (keeping the backslash on a drive root).
static bool sb_terminal_dir_w(const wchar_t *path, wchar_t *out, size_t cap) {
    if (!sb_path_exists_w(path)) return false;
    if (sb_path_isdir_w(path)) {
        sb_copy_w(out, cap, path);
        return out[0] != 0;
    }
    sb_dir_w(path, out, cap);
    size_t n = wcslen(out);
    if (n > 0u && out[n - 1u] == L':') {
        // A parent that is only a drive root (`C:` or `\\\\?\\C:`) needs its separator back.
        if (n + 2u <= cap) { out[n] = L'\\'; out[n + 1u] = 0; }
    } else if (n == 0u && cap > 1u) {
        sb_copy_w(out, cap, L"\\");
    }
    return out[0] != 0;
}

static uint64_t switchblade_win_open_terminal(const wchar_t *w) {
    wchar_t dir[SB_WPATH];
    bool ok = false;
    if (sb_terminal_dir_w(w, dir, SB_WPATH)) {
        // Resolve every terminal strictly from a trusted absolute directory and pass dir only via
        // lpDirectory (with "-d ." for wt.exe so semicolons in dir cannot split wt subcommands).
        wchar_t exe[SB_WPATH];
        if (sb_find_wt_w(exe, SB_WPATH)) {
            ok = sb_shell_exec_in(exe, L"-d .", L"open", dir);
        }
        if (!ok && sb_sys_exe_w(L"WindowsPowerShell\\v1.0\\powershell.exe", exe, SB_WPATH)) {
            ok = sb_shell_exec_in(exe, NULL, L"open", dir);
        }
        if (!ok && sb_sys_exe_w(L"cmd.exe", exe, SB_WPATH)) {
            ok = sb_shell_exec_in(exe, NULL, L"open", dir);
        }
    }
    return ok ? 1u : 0u;
}

// Hand the URL to a catalog-resolved executable without waiting on the browser.
static uint64_t switchblade_win_open_url_with_app(const wchar_t *u, const wchar_t *a) {
    bool target_ok = !sb_scheme_denied(u);
    bool app_ok = sb_ends_i(a, L".exe") && sb_path_exists_w(a) && !sb_path_isdir_w(a);
    uint64_t ok = 0u;
    if (target_ok && app_ok) {
        size_t cap = wcslen(u) + 4u;
        wchar_t *params = (wchar_t *)malloc(cap * sizeof(wchar_t));
        if (params) {
            if (sb_quote_arg_w(params, cap, u)) {
                ok = sb_shell_exec_in(a, params, L"open", NULL) ? 1u : 0u;
            }
            free(params);
        }
    }
    return ok;
}

/// A package identity ("PackageFamilyName!AppId") stripped of the optional AppsFolder prefix.
static const wchar_t *sb_aumid_core(const wchar_t *s) {
    if (!s || !s[0]) return NULL;
    if (_wcsnicmp(s, L"shell:AppsFolder\\", 17) == 0) s += 17;
    return s[0] ? s : NULL;
}

static bool sb_aumid_family(const wchar_t *aumid, wchar_t *out, size_t cap) {
    const wchar_t *core = sb_aumid_core(aumid);
    if (!core || !sb_looks_like_aumid(core)) return false;
    const wchar_t *bang = wcschr(core, L'!');
    if (!bang || bang == core) return false;
    size_t n = (size_t)(bang - core);
    if (n >= cap) return false;
    memcpy(out, core, n * sizeof(wchar_t));
    out[n] = 0;
    return true;
}

/// Installed for the current user, not just a stale association string. A package family that
/// no longer resolves (uninstalled or reset Store app) must never reach launch.
static bool sb_aumid_installed(const wchar_t *aumid) {
    wchar_t family[SB_WNAME];
    if (!sb_aumid_family(aumid, family, SB_WNAME)) return false;
    UINT32 count = 0;
    UINT32 chars = 0;
    LONG rc = GetPackagesByPackageFamily(family, &count, NULL, &chars, NULL);
    if (rc == ERROR_SUCCESS) return count > 0;
    if (rc != ERROR_INSUFFICIENT_BUFFER || count == 0 || count > 64u || chars == 0u || chars > 0x10000u) return false;
    PWSTR *names = (PWSTR *)calloc(count, sizeof(PWSTR));
    wchar_t *buf = (wchar_t *)malloc((size_t)chars * sizeof(wchar_t));
    if (!names || !buf) { free(names); free(buf); return false; }
    UINT32 got = count;
    UINT32 got_chars = chars;
    rc = GetPackagesByPackageFamily(family, &got, names, &got_chars, buf);
    bool ok = rc == ERROR_SUCCESS && got > 0;
    free(names);
    free(buf);
    return ok;
}

static bool sb_aumid_spec(const wchar_t *aumid, wchar_t *out, size_t cap) {
    const wchar_t *core = sb_aumid_core(aumid);
    if (!core || !sb_looks_like_aumid(core)) return false;
    sb_copy_w(out, cap, L"shell:AppsFolder\\");
    size_t cur = wcslen(out);
    sb_copy_w(out + cur, cap - cur, core);
    return true;
}

/// The AUMID the shell attaches to an association handler. Packaged (AppX/MSIX) handlers expose
/// IObjectWithAppUserModelID; a desktop handler's AppID is not a package and is ignored by callers.
static bool sb_assoc_handler_aumid(IAssocHandler *h, wchar_t *out, size_t cap) {
    out[0] = 0;
    IObjectWithAppUserModelID *obj = NULL;
    if (!h || FAILED(IAssocHandler_QueryInterface(h, &IID_IObjectWithAppUserModelID, (void **)&obj)) || !obj) return false;
    LPWSTR id = NULL;
    bool ok = SUCCEEDED(IObjectWithAppUserModelID_GetAppID(obj, &id)) && id && sb_looks_like_aumid(id);
    if (ok) sb_copy_w(out, cap, id);
    if (id) CoTaskMemFree(id);
    IObjectWithAppUserModelID_Release(obj);
    return ok;
}

static bool sb_path_absolute_w(const wchar_t *p) {
    if (!p || !p[0]) return false;
    if ((p[0] == L'\\' || p[0] == L'/') && (p[1] == L'\\' || p[1] == L'/')) return true;
    return iswalpha(p[0]) && p[1] == L':' && (p[2] == L'\\' || p[2] == L'/');
}

static bool sb_file_ext_w(const wchar_t *file, wchar_t *out, size_t cap) {
    if (!file || !out || cap < 2u) return false;
    const wchar_t *base = sb_base_w(file);
    const wchar_t *dot = wcsrchr(base, L'.');
    if (!dot || dot == base) return false;
    sb_copy_w(out, cap, dot);
    return out[0] == L'.' && out[1] != 0;
}

static bool sb_assoc_handler_named(IAssocHandler *h, const wchar_t *path) {
    LPWSTR name = NULL;
    bool match = SUCCEEDED(IAssocHandler_GetName(h, &name)) && name && _wcsicmp(name, path) == 0;
    if (name) CoTaskMemFree(name);
    return match;
}

/// Whether `app` is the current user default for `ext`. A default is allowed to come from the
/// broader NONE set because some defaults are not "recommended", but nothing else outside the
/// picker's RECOMMENDED set may be invoked.
static bool sb_assoc_is_default(const wchar_t *ext, bool packaged, const wchar_t *app) {
    wchar_t def[SB_WPATH];
    DWORD sz = (DWORD)SB_WPATH;
    HRESULT hr = AssocQueryStringW(ASSOCF_INIT_IGNOREUNKNOWN, packaged ? ASSOCSTR_APPID : ASSOCSTR_EXECUTABLE,
                                   ext, NULL, def, &sz);
    if (hr != S_OK) return false;
    const wchar_t *core = packaged ? sb_aumid_core(def) : def;
    return core && _wcsicmp(core, app) == 0;
}

/// 0 = not in this filter set, 1 = invoked, -1 = matched but the shell refused. A non-zero
/// result prevents a NONE fallback from turning a refused handler into a second activation attempt.
static int sb_assoc_try_filter(
    const wchar_t *ext, ASSOC_FILTER filter, bool packaged, const wchar_t *want, IDataObject *pdo
) {
    IEnumAssocHandlers *handlers = NULL;
    if (FAILED(SHAssocEnumHandlers(ext, filter, &handlers)) || !handlers) return 0;
    int result = 0;
    IAssocHandler *h = NULL;
    size_t guard = 0;
    while (guard++ < 256u && IEnumAssocHandlers_Next(handlers, 1, &h, NULL) == S_OK && h) {
        bool match = false;
        if (packaged) {
            wchar_t h_aumid[SB_WNAME];
            if (sb_assoc_handler_aumid(h, h_aumid, SB_WNAME)) {
                const wchar_t *core = sb_aumid_core(h_aumid);
                match = core && _wcsicmp(core, want) == 0;
            }
        } else {
            match = sb_assoc_handler_named(h, want);
        }
        if (match) {
            result = SUCCEEDED(IAssocHandler_Invoke(h, pdo)) ? 1 : -1;
        }
        IAssocHandler_Release(h);
        h = NULL;
        if (match) break;
    }
    IEnumAssocHandlers_Release(handlers);
    return result;
}

/// Invoke the handler the user picked for this exact file. The handler is re-enumerated from
/// the shell at call time and the file is bound through BHID_DataObject, so the OS owns the
/// command line, arguments and activation contract. Nothing here accepts a raw shell command,
/// and a handler that disappeared or a package that was uninstalled fails closed.
static bool sb_assoc_invoke(const wchar_t *file, const wchar_t *app) {
    if (!sb_path_exists_w(file) || sb_path_isdir_w(file)) return false;
    wchar_t ext[64];
    if (!sb_file_ext_w(file, ext, 64)) return false;

    wchar_t want_aumid[SB_WNAME];
    bool want_packaged = false;
    if (_wcsnicmp(app, L"shell:AppsFolder\\", 17) == 0 || sb_looks_like_aumid(app)) {
        const wchar_t *core = sb_aumid_core(app);
        if (!core || !sb_looks_like_aumid(core)) return false;
        sb_copy_w(want_aumid, SB_WNAME, core);
        want_packaged = true;
        if (!sb_aumid_installed(want_aumid)) return false;
    } else {
        if (!sb_path_absolute_w(app)) return false;
        if (!sb_path_exists_w(app) || sb_path_isdir_w(app)) return false;
        // ApplicationFrameHost hosts packaged windows; its raw path is not a document handler.
        // Other handler targets (including rundll32-backed .dll entries and .lnk) are fine: the
        // shell handler we re-enumerate owns the actual invocation.
        if (sb_ends_i(app, L"\\ApplicationFrameHost.exe") || sb_contains_i(app, L"\\WindowsApps\\")) return false;
    }

    IShellItem *item = NULL;
    if (FAILED(SHCreateItemFromParsingName(file, NULL, &IID_IShellItem, (void **)&item)) || !item) return false;
    IShellItemArray *items = NULL;
    HRESULT hr = SHCreateShellItemArrayFromShellItem(item, &IID_IShellItemArray, (void **)&items);
    IShellItem_Release(item);
    if (FAILED(hr) || !items) return false;
    IDataObject *pdo = NULL;
    hr = IShellItemArray_BindToHandler(items, NULL, &BHID_DataObject, &IID_IDataObject, (void **)&pdo);
    IShellItemArray_Release(items);
    if (FAILED(hr) || !pdo) return false;

    // Match the same RECOMMENDED set the picker lists. A default that is not marked
    // recommended may still be invoked, but only after re-checking it is the current default.
    int invoked = sb_assoc_try_filter(ext, ASSOC_FILTER_RECOMMENDED, want_packaged,
                                      want_packaged ? want_aumid : app, pdo);
    if (invoked == 0 && sb_assoc_is_default(ext, want_packaged, want_packaged ? want_aumid : app)) {
        invoked = sb_assoc_try_filter(ext, ASSOC_FILTER_NONE, want_packaged,
                                      want_packaged ? want_aumid : app, pdo);
    }
    IDataObject_Release(pdo);
    return invoked > 0;
}

static uint64_t sb_open_document(const wchar_t *f, const wchar_t *a) {
    if (!sb_path_exists_w(f) || sb_path_isdir_w(f)) return 0u;
    SbCom com;
    sb_com_enter(&com);
    bool ok = sb_assoc_invoke(f, a);
    sb_com_leave(&com);
    return ok ? 1u : 0u;
}

uint64_t switchblade_mac_open_file_with(const uint8_t *file_path, uint64_t file_len, const uint8_t *app_path, uint64_t app_len) {
    if (!sb_valid_utf8_arg(file_path, file_len, 4096u)) return 0u;
    if (!sb_valid_utf8_arg(app_path, app_len, 4096u)) return 0u;
    wchar_t *f = sb_wide_alloc(file_path, file_len);
    wchar_t *a = sb_wide_alloc(app_path, app_len);
    if (!f || !a) { free(f); free(a); return 0u; }

    // Internal verbs are never sent to the shell as executable names.
    uint64_t result;
    if (_wcsicmp(a, L"switchblade:reveal") == 0) result = switchblade_win_reveal_file(f);
    else if (_wcsicmp(a, L"switchblade:edit") == 0) result = switchblade_win_edit_file(f);
    else if (_wcsicmp(a, L"switchblade:terminal") == 0) result = switchblade_win_open_terminal(f);
    else if (sb_http_url_w(f)) result = switchblade_win_open_url_with_app(f, a);
    else result = sb_open_document(f, a);
    free(f);
    free(a);
    return result;
}
#endif // SB_APPS_OWNS_LAUNCHERS

// ============================================================================
// apps_for_file (SHAssocEnumHandlers)
// ============================================================================

typedef struct {
    wchar_t name[SB_WNAME];
    wchar_t path[SB_WPATH];
    bool is_default;
} SbAssoc;

static int sb_assoc_cmp(const void *a, const void *b) {
    const SbAssoc *pa = (const SbAssoc *)a;
    const SbAssoc *pb = (const SbAssoc *)b;
    int c = _wcsicmp(pa->name, pb->name);
    if (c != 0) return c;
    return _wcsicmp(pa->path, pb->path);
}

// Whether Open In may list `app`. A packaged handler must still resolve to a package family
// installed for this user (not a stale association left by an uninstalled Store app); a desktop
// handler must be an existing file (a .dll or .lnk handler is valid; IAssocHandler::Invoke knows
// how to launch it). Raw WindowsApps binaries and ApplicationFrameHost are never document
// handlers and are not exposed as launch targets.
static bool sb_assoc_app_supported(const wchar_t *app) {
    if (!app || !app[0]) return false;
    if (_wcsnicmp(app, L"shell:AppsFolder\\", 17) == 0 || sb_looks_like_aumid(app)) {
        return sb_aumid_installed(app);
    }
    if (!sb_path_exists_w(app) || sb_path_isdir_w(app)) return false;
    if (sb_ends_i(app, L"\\ApplicationFrameHost.exe") || sb_contains_i(app, L"\\WindowsApps\\")) return false;
    return true;
}

static bool sb_assoc_add(SbAssoc *arr, size_t *n, size_t cap, const wchar_t *name, const wchar_t *path, bool is_default) {
    if (*n >= cap || !name || !name[0] || !path || !path[0]) return false;
    if (!sb_assoc_app_supported(path)) return false;
    for (size_t i = 0; i < *n; i++) {
        if (_wcsicmp(arr[i].path, path) == 0) {
            if (is_default) arr[i].is_default = true;
            return true;
        }
    }
    sb_copy_w(arr[*n].name, SB_WNAME, name);
    sb_copy_w(arr[*n].path, SB_WPATH, path);
    arr[*n].is_default = is_default;
    (*n)++;
    return true;
}

uint64_t switchblade_mac_apps_for_file(const uint8_t *path, uint64_t path_len, uint8_t *out, uint64_t out_cap) {
    if (!sb_valid_utf8_arg(path, path_len, 4096u)) return 0u;
    if (!out || out_cap == 0u) return 0u;
    wchar_t *p = sb_wide_alloc(path, path_len);
    if (!p) return 0u;
    if (!sb_path_exists_w(p)) { free(p); return 0u; }
    const wchar_t *base = sb_base_w(p);
    const wchar_t *dot = wcsrchr(base, L'.');
    if (!dot || dot == base) { free(p); return 0u; }
    wchar_t ext[64];
    sb_copy_w(ext, 64, dot);

    SbCom com;
    sb_com_enter(&com);

    SbAssoc apps[64];
    size_t napps = 0;

    wchar_t def_exe[SB_WPATH];
    wchar_t def_name[SB_WNAME];
    wchar_t def_appid[SB_WNAME];
    def_exe[0] = 0;
    def_name[0] = 0;
    def_appid[0] = 0;
    DWORD sz = (DWORD)SB_WPATH;
    if (AssocQueryStringW(ASSOCF_INIT_IGNOREUNKNOWN, ASSOCSTR_EXECUTABLE, ext, NULL, def_exe, &sz) != S_OK) def_exe[0] = 0;
    sz = (DWORD)SB_WNAME;
    if (AssocQueryStringW(ASSOCF_INIT_IGNOREUNKNOWN, ASSOCSTR_FRIENDLYAPPNAME, ext, NULL, def_name, &sz) != S_OK) def_name[0] = 0;
    sz = (DWORD)SB_WNAME;
    if (AssocQueryStringW(ASSOCF_INIT_IGNOREUNKNOWN, ASSOCSTR_APPID, ext, NULL, def_appid, &sz) != S_OK) def_appid[0] = 0;
    if (def_appid[0] && !sb_looks_like_aumid(def_appid)) def_appid[0] = 0;
    if (def_exe[0] && sb_ends_i(def_exe, L"ApplicationFrameHost.exe")) def_exe[0] = 0;

    // A packaged default comes back as ApplicationFrameHost.exe from ASSOCSTR_EXECUTABLE; its
    // AUMID is the only valid launch identity. Fall back to the executable for desktop defaults
    // (including desktop apps that publish an AppID but are not packaged).
    bool def_added = false;
    if (def_appid[0] && def_name[0]) {
        wchar_t spec[SB_WPATH];
        if (sb_aumid_spec(def_appid, spec, SB_WPATH)) {
            def_added = sb_assoc_add(apps, &napps, 64u, def_name, spec, true);
        }
    }
    if (!def_added && def_exe[0] && def_name[0]) {
        (void)sb_assoc_add(apps, &napps, 64u, def_name, def_exe, true);
    }

    IEnumAssocHandlers *handlers = NULL;
    HRESULT hr = SHAssocEnumHandlers(ext, ASSOC_FILTER_RECOMMENDED, &handlers);
    if (FAILED(hr) || !handlers) hr = SHAssocEnumHandlers(ext, ASSOC_FILTER_NONE, &handlers);
    if (SUCCEEDED(hr) && handlers) {
        IAssocHandler *h = NULL;
        size_t guard = 0;
        while (guard++ < 128u && IEnumAssocHandlers_Next(handlers, 1, &h, NULL) == S_OK && h) {
            LPWSTR name = NULL;
            LPWSTR app = NULL;
            wchar_t handler_aumid[SB_WNAME];
            bool packaged = sb_assoc_handler_aumid(h, handler_aumid, SB_WNAME) && sb_aumid_installed(handler_aumid);
            // GetName returns a path that does not exist for packaged handlers (and may fail on
            // stale registry entries), so only require it for the desktop fallback.
            bool have_name = SUCCEEDED(IAssocHandler_GetUIName(h, &name)) && name && name[0];
            if (have_name && packaged) {
                wchar_t spec[SB_WPATH];
                if (sb_aumid_spec(handler_aumid, spec, SB_WPATH)) {
                    const wchar_t *core = sb_aumid_core(handler_aumid);
                    bool is_def = def_appid[0] && core && _wcsicmp(core, def_appid) == 0;
                    sb_assoc_add(apps, &napps, 64u, name, spec, is_def);
                }
            } else if (have_name && SUCCEEDED(IAssocHandler_GetName(h, &app)) && app && app[0]) {
                bool is_def = def_exe[0] && _wcsicmp(app, def_exe) == 0;
                if (!is_def && def_appid[0] && sb_looks_like_aumid(app)) {
                    const wchar_t *core = sb_aumid_core(app);
                    is_def = core && _wcsicmp(core, def_appid) == 0;
                }
                if (!is_def && def_name[0] && _wcsicmp(name, def_name) == 0) is_def = true;
                sb_assoc_add(apps, &napps, 64u, name, app, is_def);
            }
            if (name) CoTaskMemFree(name);
            if (app) CoTaskMemFree(app);
            IAssocHandler_Release(h);
            h = NULL;
        }
        IEnumAssocHandlers_Release(handlers);
    }

    // Default first (mac order), then the remaining handlers sorted by display name.
    SbU8 b;
    memset(&b, 0, sizeof(b));
    if (napps > 1u) qsort(apps, napps, sizeof(SbAssoc), sb_assoc_cmp);
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < napps; i++) {
            if ((pass == 0) != apps[i].is_default) continue;
            sb_u8_ch(&b, pass == 0 ? '1' : '0');
            sb_u8_ch(&b, '\t');
            sb_u8_wide(&b, apps[i].name);
            sb_u8_ch(&b, '\t');
            sb_u8_wide(&b, apps[i].path);
            sb_u8_ch(&b, '\n');
        }
    }
    uint64_t n = sb_u8_flush(&b, out, out_cap);
    free(b.p);
    sb_com_leave(&com);
    free(p);
    return n;
}

// ============================================================================
// app_lifecycle
// ============================================================================

typedef struct {
    wchar_t spec[SB_WPATH];
    DWORD pids[64];
    size_t npids;
} SbRestartJob;

static DWORD WINAPI sb_restart_thread(LPVOID arg) {
    SbRestartJob *job = (SbRestartJob *)arg;
    bool all_gone = false;
    for (int step = 0; step <= 80; step++) {
        bool alive = false;
        for (size_t i = 0; i < job->npids; i++) {
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, job->pids[i]);
            if (h) {
                DWORD code = 0;
                if (GetExitCodeProcess(h, &code) && code == STILL_ACTIVE) alive = true;
                CloseHandle(h);
            }
            if (alive) break;
        }
        if (!alive) { all_gone = true; break; }
        if (step < 80) Sleep(50);
    }
    if (all_gone) (void)sb_launch_spec(job->spec);
    free(job);
    return 0u;
}

// Creation time distinguishes a reused PID without holding a process handle across ticks.
static int sb_quit_instance(DWORD pid, FILETIME *created) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (!h) return GetLastError() == ERROR_INVALID_PARAMETER ? 0 : -1;
    FILETIME exit_time, kernel, user;
    DWORD wait = WaitForSingleObject(h, 0);
    int state = wait == WAIT_OBJECT_0 ? 0 : -1;
    if (wait == WAIT_TIMEOUT && GetProcessTimes(h, created, &exit_time, &kernel, &user)) state = 1;
    CloseHandle(h);
    return state;
}

int64_t switchblade_mac_app_lifecycle(const uint8_t *path_or_bid, uint64_t len, uint64_t op) {
    if (!sb_valid_utf8_arg(path_or_bid, len, 2048u)) return 0;
    if (op < SB_APP_OP_QUIT || op > SB_APP_OP_QUIT_STATUS) return 0;
    static uint8_t quit_spec[2048];
    static size_t quit_len, quit_count;
    static struct { DWORD pid; FILETIME created; } quitting[64];
    if (op == SB_APP_OP_QUIT_STATUS) {
        if (!quit_count || quit_len != len || memcmp(quit_spec, path_or_bid, quit_len) != 0) return 0;
        for (size_t i = 0; i < quit_count; i++) {
            FILETIME created;
            int state = sb_quit_instance(quitting[i].pid, &created);
            if (state < 0) return 0;
            if (state && CompareFileTime(&created, &quitting[i].created) == 0) return 1;
        }
        quit_count = 0;
        return 2;
    }
    bool tracked = op == SB_APP_OP_TRACK_QUIT || op == SB_APP_OP_TRACK_FORCE_QUIT;
    wchar_t *raw = sb_wide_alloc(path_or_bid, len);
    if (!raw) return 0;
    wchar_t spec[SB_WPATH];
    sb_copy_w(spec, SB_WPATH, raw);
    free(raw);
    // trim whitespace
    wchar_t *s = spec;
    while (*s == L' ' || *s == L'\t' || *s == L'\r' || *s == L'\n') s++;
    size_t sl = wcslen(s);
    while (sl > 0u && (s[sl - 1u] == L' ' || s[sl - 1u] == L'\t' || s[sl - 1u] == L'\r' || s[sl - 1u] == L'\n')) s[--sl] = 0;
    if (!s[0]) return 0;
    // Catalog rows for packaged apps carry the shell spec; match and relaunch by AUMID.
    if (_wcsnicmp(s, L"shell:AppsFolder\\", 17) == 0) {
        s += 17;
        if (!s[0]) return 0;
    }

    wchar_t target_exe[SB_WPATH];
    wchar_t target_aumid[SB_WNAME];
    wchar_t target_name[SB_WNAME];
    target_exe[0] = 0;
    target_aumid[0] = 0;
    target_name[0] = 0;

    bool path_like = (wcschr(s, L'\\') != NULL) || (wcschr(s, L'/') != NULL) || sb_ends_i(s, L".exe") || sb_ends_i(s, L".lnk");
    if (sb_ends_i(s, L".lnk") && sb_path_exists_w(s)) {
        SbLink link;
        if (sb_resolve_lnk_auto(s, &link) && link.target[0]) sb_copy_w(target_exe, SB_WPATH, link.target);
        sb_stem_w(s, target_name, SB_WNAME);
    } else if (sb_path_exists_w(s)) {
        if (sb_path_isdir_w(s)) {
            sb_copy_w(target_exe, SB_WPATH, s);
            sb_stem_w(s, target_name, SB_WNAME);
        } else {
            sb_copy_w(target_exe, SB_WPATH, s);
            sb_stem_w(s, target_name, SB_WNAME);
        }
    } else if (path_like) {
        return 0;
    } else if (sb_looks_like_aumid(s)) {
        sb_copy_w(target_aumid, SB_WNAME, s);
    } else {
        sb_copy_w(target_name, SB_WNAME, s);
        if (sb_ends_i(target_name, L".exe")) target_name[wcslen(target_name) - 4u] = 0;
    }

    if (target_exe[0] && sb_ends_i(target_exe, L".exe")) {
        wchar_t self[SB_WPATH];
        DWORD sz = (DWORD)SB_WPATH;
        if (GetModuleFileNameW(NULL, self, sz) > 0 && _wcsicmp(self, target_exe) == 0) return 0;
        sb_stem_w(target_exe, target_name, SB_WNAME);
    }

    SbProc *procs = NULL;
    size_t n = sb_proc_snapshot(&procs, true);
    if (n == 0u) { free(procs); return 0; }

    DWORD self_pid = GetCurrentProcessId();
    DWORD matched[64];
    size_t nmatched = 0;
    for (size_t i = 0; i < n && nmatched < 64u; i++) {
        SbProc *p = &procs[i];
        if (p->pid <= 4u || p->pid == self_pid) continue;
        bool hit = false;
        if (target_exe[0]) {
            if (_wcsicmp(p->exe, target_exe) == 0) hit = true;
            else if (sb_path_isdir_w(target_exe) && _wcsnicmp(p->exe, target_exe, wcslen(target_exe)) == 0) hit = true;
        }
        if (!hit && target_aumid[0] && p->aumid[0] && _wcsicmp(p->aumid, target_aumid) == 0) hit = true;
        if (!hit && target_name[0] && !(tracked && target_exe[0])) {
            wchar_t pname[SB_WNAME];
            sb_stem_w(p->exe, pname, SB_WNAME);
            if (_wcsicmp(pname, target_name) == 0) hit = true;
            if (!hit && p->aumid[0]) {
                const wchar_t *bang = wcschr(p->aumid, L'!');
                size_t plen = bang ? (size_t)(bang - p->aumid) : wcslen(p->aumid);
                if (plen == wcslen(target_name) && _wcsnicmp(p->aumid, target_name, plen) == 0) hit = true;
            }
        }
        if (hit) matched[nmatched++] = p->pid;
    }
    free(procs);

    if (tracked) {
        quit_count = 0;
        if (!nmatched) return 3;
        if (len > sizeof(quit_spec)) return 0;
        for (size_t i = 0; i < nmatched; i++) {
            quitting[i].pid = matched[i];
            if (sb_quit_instance(matched[i], &quitting[i].created) != 1) return 0;
        }
        quit_count = nmatched;
        quit_len = (size_t)len;
        memcpy(quit_spec, path_or_bid, quit_len);
        op = op == SB_APP_OP_TRACK_QUIT ? SB_APP_OP_QUIT : SB_APP_OP_FORCE_QUIT;
    }
    if (op == SB_APP_OP_QUIT) {
        // Quit All / Quit All Except Frontmost are graceful: ask windows to close, never terminate.
        int64_t acted = 0;
        for (size_t i = 0; i < nmatched; i++) {
            if (sb_close_app(matched[i]) > 0) acted = 1;
        }
        return acted;
    }

    if (op == SB_APP_OP_FORCE_QUIT) {
        int64_t acted = 0;
        for (size_t i = 0; i < nmatched; i++) {
            if (sb_terminate_pid(matched[i])) acted = 1;
        }
        return acted;
    }

    if (op == SB_APP_OP_HIDE) {
        int64_t acted = 0;
        for (size_t i = 0; i < nmatched; i++) if (sb_hide_app(matched[i]) > 0) acted = 1;
        return acted;
    }

    if (op == SB_APP_OP_UNHIDE) {
        int64_t acted = 0;
        for (size_t i = 0; i < nmatched; i++) if (sb_show_app(matched[i]) > 0) acted = 1;
        return acted;
    }

    // RESTART
    if (nmatched == 0u) return sb_launch_spec(s) ? 1 : 0;
    int64_t signaled = 0;
    for (size_t i = 0; i < nmatched; i++) {
        if (sb_close_app(matched[i]) > 0) signaled = 1;
    }
    if (!signaled) return 0;
    SbRestartJob *job = (SbRestartJob *)calloc(1, sizeof(SbRestartJob));
    if (!job) return 1;
    sb_copy_w(job->spec, SB_WPATH, s);
    job->npids = nmatched;
    memcpy(job->pids, matched, nmatched * sizeof(DWORD));
    HANDLE th = CreateThread(NULL, 0, sb_restart_thread, job, 0, NULL);
    if (th) CloseHandle(th);
    else free(job);
    return 1;
}

// ============================================================================
// Uninstall: registry scan, TSV slot, Recycle Bin / UninstallString exec
// ============================================================================

static char g_uninstall_buf[SB_UNINSTALL_CAP];
static size_t g_uninstall_len = 0u;
static SRWLOCK g_uninstall_lock = SRWLOCK_INIT;

static void sb_slot_store(const char *data) {
    if (!data) return;
    size_t n = strlen(data);
    if (n > SB_UNINSTALL_CAP - 1u) {
        n = SB_UNINSTALL_CAP - 1u;
        while (n > 0u && data[n - 1u] != '\n') n--;
    }
    AcquireSRWLockExclusive(&g_uninstall_lock);
    memcpy(g_uninstall_buf, data, n);
    g_uninstall_buf[n] = 0;
    g_uninstall_len = n;
    ReleaseSRWLockExclusive(&g_uninstall_lock);
}

static uint64_t sb_slot_read(uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0u) return 0u;
    AcquireSRWLockShared(&g_uninstall_lock);
    size_t n = g_uninstall_len;
    if (n > (size_t)cap) n = (size_t)cap;
    while (n > 0u && g_uninstall_buf[n - 1u] != '\n') n--;
    if (n > 0u) memcpy(buf, g_uninstall_buf, n);
    ReleaseSRWLockShared(&g_uninstall_lock);
    return (uint64_t)n;
}

typedef struct {
    wchar_t hive[8];
    wchar_t key[512];
    wchar_t display_name[SB_WNAME];
    wchar_t display_icon[SB_WPATH];
    wchar_t install_location[SB_WPATH];
    wchar_t uninstall[SB_WCMD];
    wchar_t quiet_uninstall[SB_WCMD];
    wchar_t publisher[SB_WNAME];
    wchar_t display_version[64];
    uint64_t estimated_kb;
    DWORD system_component;
    bool has_parent_key;
} SbUninstEntry;

static bool sb_reg_sz(HKEY hk, const wchar_t *name, wchar_t *out, size_t cap) {
    if (out && cap) out[0] = 0;
    DWORD type = 0;
    DWORD bytes = 0;
    if (RegQueryValueExW(hk, name, NULL, &type, NULL, &bytes) != ERROR_SUCCESS || bytes == 0u) return false;
    if (type != REG_SZ && type != REG_EXPAND_SZ) return false;
    if (bytes > 0x10000u) return false;
    wchar_t *tmp = (wchar_t *)malloc(bytes + sizeof(wchar_t));
    if (!tmp) return false;
    memset(tmp, 0, bytes + sizeof(wchar_t));
    DWORD got = bytes;
    if (RegQueryValueExW(hk, name, NULL, &type, (BYTE *)tmp, &got) != ERROR_SUCCESS) { free(tmp); return false; }
    tmp[bytes / sizeof(wchar_t)] = 0;
    if (type == REG_EXPAND_SZ) {
        wchar_t exp[SB_WPATH * 2u];
        DWORD n = ExpandEnvironmentStringsW(tmp, exp, (DWORD)(sizeof(exp) / sizeof(exp[0])));
        if (n > 0u && n <= sizeof(exp) / sizeof(exp[0])) sb_copy_w(out, cap, exp);
        else sb_copy_w(out, cap, tmp);
    } else {
        sb_copy_w(out, cap, tmp);
    }
    free(tmp);
    return out && out[0];
}

static DWORD sb_reg_dw(HKEY hk, const wchar_t *name) {
    DWORD v = 0, got = sizeof(v), type = 0;
    if (RegQueryValueExW(hk, name, NULL, &type, (BYTE *)&v, &got) == ERROR_SUCCESS && type == REG_DWORD) return v;
    return 0u;
}

static void sb_uninst_add_root(SbUninstEntry **arr, size_t *n, size_t *cap, HKEY root, const wchar_t *hive_name, const wchar_t *subkey) {
    HKEY hk = NULL;
    if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &hk) != ERROR_SUCCESS || !hk) return;
    wchar_t name[512];
    for (DWORD i = 0; i < 8192u; i++) {
        DWORD nlen = 512;
        if (RegEnumKeyExW(hk, i, name, &nlen, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
        HKEY child = NULL;
        if (RegOpenKeyExW(hk, name, 0, KEY_READ, &child) != ERROR_SUCCESS || !child) continue;
        SbUninstEntry e;
        memset(&e, 0, sizeof(e));
        sb_copy_w(e.hive, 8, hive_name);
        // Store the full subkey path (Software\Microsoft\Windows\CurrentVersion\Uninstall\<name>) so
        // META and the "uninstall:" item can reopen the key directly in uninstall_exec.
        sb_copy_w(e.key, 512, subkey);
        {
            size_t kl = wcslen(e.key);
            size_t nl = wcslen(name);
            if (kl + 1u + nl >= 512u) continue;
            e.key[kl] = L'\\';
            sb_copy_w(e.key + kl + 1u, 512u - kl - 1u, name);
        }
        bool ok = sb_reg_sz(child, L"DisplayName", e.display_name, SB_WNAME);
        sb_reg_sz(child, L"DisplayIcon", e.display_icon, SB_WPATH);
        sb_reg_sz(child, L"InstallLocation", e.install_location, SB_WPATH);
        sb_reg_sz(child, L"UninstallString", e.uninstall, SB_WCMD);
        sb_reg_sz(child, L"QuietUninstallString", e.quiet_uninstall, SB_WCMD);
        sb_reg_sz(child, L"Publisher", e.publisher, SB_WNAME);
        sb_reg_sz(child, L"DisplayVersion", e.display_version, 64);
        wchar_t parent[64];
        e.has_parent_key = sb_reg_sz(child, L"ParentKeyName", parent, 64);
        e.system_component = sb_reg_dw(child, L"SystemComponent");
        e.estimated_kb = (uint64_t)sb_reg_dw(child, L"EstimatedSize");
        RegCloseKey(child);
        if (!ok || e.system_component == 1u || e.has_parent_key) continue;
        if (!e.uninstall[0] && !e.quiet_uninstall[0] && !e.install_location[0]) continue;
        if (*n >= *cap) {
            size_t nc = *cap ? *cap * 2u : 128u;
            SbUninstEntry *na = (SbUninstEntry *)realloc(*arr, nc * sizeof(SbUninstEntry));
            if (!na) return;
            *arr = na;
            *cap = nc;
        }
        (*arr)[(*n)++] = e;
    }
    RegCloseKey(hk);
}

static size_t sb_uninst_collect(SbUninstEntry **out) {
    size_t n = 0, cap = 0;
    SbUninstEntry *arr = NULL;
    static const wchar_t *subs[4] = {
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall",
        L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall",
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall",
        L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall",
    };
    sb_uninst_add_root(&arr, &n, &cap, HKEY_LOCAL_MACHINE, L"HKLM", subs[0]);
    sb_uninst_add_root(&arr, &n, &cap, HKEY_LOCAL_MACHINE, L"HKLM", subs[1]);
    sb_uninst_add_root(&arr, &n, &cap, HKEY_CURRENT_USER, L"HKCU", subs[2]);
    sb_uninst_add_root(&arr, &n, &cap, HKEY_CURRENT_USER, L"HKCU", subs[3]);
    *out = arr;
    return n;
}

static void sb_uninst_icon_exe(const wchar_t *icon, wchar_t *out, size_t cap) {
    out[0] = 0;
    if (!icon || !icon[0]) return;
    wchar_t tmp[SB_WPATH];
    if (icon[0] == L'"') {
        sb_copy_w(tmp, SB_WPATH, icon + 1);
        wchar_t *q = wcschr(tmp, L'"');
        if (q) *q = 0;
    } else {
        sb_copy_w(tmp, SB_WPATH, icon);
        // strip a trailing ",0"
        wchar_t *comma = wcsrchr(tmp, L',');
        if (comma && (comma[1] == L'0' || comma[1] == L'-') && comma[2] == 0) *comma = 0;
    }
    sb_copy_w(out, cap, tmp);
}

static bool sb_path_prefix_i(const wchar_t *path, const wchar_t *dir) {
    if (!path || !dir || !dir[0]) return false;
    size_t dl = wcslen(dir);
    while (dl > 0u && (dir[dl - 1u] == L'\\' || dir[dl - 1u] == L'/')) dl--;
    if (_wcsnicmp(path, dir, dl) != 0) return false;
    return path[dl] == 0 || path[dl] == L'\\' || path[dl] == L'/';
}

static bool sb_under_home(const wchar_t *path) {
    if (!path || !path[0]) return false;
    wchar_t home[SB_WPATH];
    DWORD n = GetEnvironmentVariableW(L"USERPROFILE", home, SB_WPATH);
    if (n == 0u || n >= SB_WPATH) return false;
    wchar_t home_full[SB_WPATH];
    DWORD hn = GetFullPathNameW(home, SB_WPATH, home_full, NULL);
    if (hn == 0u || hn >= SB_WPATH) return false;
    while (hn > 0u && (home_full[hn - 1u] == L'\\' || home_full[hn - 1u] == L'/')) home_full[--hn] = 0;
    wchar_t path_full[SB_WPATH];
    DWORD pn = GetFullPathNameW(path, SB_WPATH, path_full, NULL);
    if (pn == 0u || pn >= SB_WPATH) return false;
    while (pn > 0u && (path_full[pn - 1u] == L'\\' || path_full[pn - 1u] == L'/')) path_full[--pn] = 0;
    return hn > 0u && pn > hn && sb_path_prefix_i(path_full, home_full);
}

static bool sb_safe_dir_segment_w(const wchar_t *s) {
    if (!s || !s[0]) return false;
    bool has_name_char = false;
    for (const wchar_t *p = s; *p; p++) {
        wchar_t c = *p;
        if (c < L' ' || c == L'\\' || c == L'/' || c == L':') return false;
        if (c != L'.' && c != L' ') has_name_char = true;
    }
    return has_name_char;
}

static bool sb_join_child_dir_w(wchar_t *out, size_t cap, const wchar_t *root, const wchar_t *seg) {
    if (!out || cap == 0u || !root || !root[0] || !sb_safe_dir_segment_w(seg)) return false;
    wchar_t root_full[SB_WPATH];
    DWORD rn = GetFullPathNameW(root, SB_WPATH, root_full, NULL);
    if (rn == 0u || rn >= SB_WPATH) return false;
    while (rn > 0u && (root_full[rn - 1u] == L'\\' || root_full[rn - 1u] == L'/')) root_full[--rn] = 0;
    if (rn == 0u) return false;
    wchar_t raw[SB_WPATH];
    if (!sb_join_w(raw, SB_WPATH, root_full, seg)) return false;
    wchar_t cand_full[SB_WPATH];
    DWORD cn = GetFullPathNameW(raw, SB_WPATH, cand_full, NULL);
    if (cn == 0u || cn >= SB_WPATH) return false;
    while (cn > 0u && (cand_full[cn - 1u] == L'\\' || cand_full[cn - 1u] == L'/')) cand_full[--cn] = 0;
    if (cn <= rn || !sb_path_prefix_i(cand_full, root_full)) return false;
    DWORD attr = GetFileAttributesW(cand_full);
    if (attr == INVALID_FILE_ATTRIBUTES) return false;
    if ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0u || (attr & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) return false;
    if ((size_t)cn + 1u > cap) return false;
    memcpy(out, cand_full, ((size_t)cn + 1u) * sizeof(wchar_t));
    return true;
}

static int sb_uninst_match_score(const SbUninstEntry *e, const wchar_t *exe, const wchar_t *name, const wchar_t *app_dir) {
    int score = 0;
    wchar_t icon_exe[SB_WPATH];
    sb_uninst_icon_exe(e->display_icon, icon_exe, SB_WPATH);
    if (exe && exe[0]) {
        if (icon_exe[0] && _wcsicmp(icon_exe, exe) == 0) score = 100;
        if (score < 80 && e->install_location[0] && sb_path_prefix_i(exe, e->install_location)) score = 80;
        if (score < 70 && e->uninstall[0] && sb_contains_i(e->uninstall, exe)) score = 70;
        if (score < 55 && app_dir && app_dir[0] && e->install_location[0] && sb_path_prefix_i(app_dir, e->install_location)) score = 55;
    }
    if (score == 0 && name && name[0] && _wcsicmp(e->display_name, name) == 0) score = 60;
    if (score == 0 && name && wcslen(name) >= 4u && e->display_name[0] && sb_contains_i(e->display_name, name)) score = 40;
    if (score > 0) {
        if (e->uninstall[0] || e->quiet_uninstall[0]) score += 2;
        if (wcscmp(e->hive, L"HKLM") == 0) score += 1;
    }
    return score;
}

#define SB_PATH_SIZE_MAX_DEPTH 48u

static uint64_t sb_path_size_rec(const wchar_t *path, uint32_t *entries, ULONGLONG deadline, uint32_t depth) {
    if (!path || !path[0] || depth >= SB_PATH_SIZE_MAX_DEPTH || *entries >= 40000u || GetTickCount64() >= deadline) return 0;
    wchar_t buf[SB_WPATH];
    if (!sb_join_w(buf, SB_WPATH, path, L"*")) return 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(buf, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD attr = GetFileAttributesW(path);
        if (attr == INVALID_FILE_ATTRIBUTES) return 0;
        (*entries)++;
        return 0;
    }
    uint64_t total = 0;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        if (*entries >= 40000u || GetTickCount64() >= deadline) break;
        if (!sb_join_w(buf, SB_WPATH, path, fd.cFileName)) continue;
        (*entries)++;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) continue;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            total += sb_path_size_rec(buf, entries, deadline, depth + 1u);
        } else {
            ULARGE_INTEGER u;
            u.LowPart = fd.nFileSizeLow;
            u.HighPart = fd.nFileSizeHigh;
            total += u.QuadPart;
        }
    } while (FindNextFile(h, &fd));
    FindClose(h);
    return total;
}

static uint64_t sb_path_size(const wchar_t *path) {
    uint32_t entries = 0;
    ULONGLONG deadline = GetTickCount64() + 120u;
    if (sb_path_isdir_w(path)) return sb_path_size_rec(path, &entries, deadline, 0u);
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad)) return 0;
    ULARGE_INTEGER u;
    u.LowPart = fad.nFileSizeLow;
    u.HighPart = fad.nFileSizeHigh;
    return u.QuadPart;
}

static void sb_uninst_display_path(const wchar_t *full, wchar_t *out, size_t cap) {
    wchar_t home[SB_WPATH];
    DWORD n = GetEnvironmentVariableW(L"USERPROFILE", home, SB_WPATH);
    if (n > 0u && n < SB_WPATH && sb_path_prefix_i(full, home)) {
        sb_copy_w(out, cap, L"~");
        size_t cur = 1;
        sb_copy_w(out + cur, cap - cur, full + n);
        return;
    }
    sb_copy_w(out, cap, full);
}

typedef struct {
    bool have;
    SbUninstEntry entry;
} SbUninstBest;

typedef struct {
    uint64_t host;
    wchar_t *app;
} SbUninstScanJob;

static void sb_uninstall_scan_work(uint64_t host, wchar_t *app) {
    SbCom com;
    sb_com_enter(&com);

    wchar_t app_name[SB_WNAME];
    wchar_t app_exe[SB_WPATH];
    wchar_t app_dir[SB_WPATH];
    app_exe[0] = 0;
    app_dir[0] = 0;
    sb_stem_w(app, app_name, SB_WNAME);

    if (sb_ends_i(app, L".lnk") && sb_path_exists_w(app)) {
        SbLink link;
        if (sb_resolve_lnk(app, &link) && link.target[0] &&
            !sb_contains_i(link.target, L"\\Windows\\Installer\\")) {
            sb_copy_w(app_exe, SB_WPATH, link.target);
        }
    } else if (sb_path_isdir_w(app)) {
        sb_copy_w(app_dir, SB_WPATH, app);
        sb_stem_w(app, app_name, SB_WNAME);
    } else if (sb_path_exists_w(app)) {
        sb_copy_w(app_exe, SB_WPATH, app);
    }
    if (app_exe[0]) sb_stem_w(app_exe, app_name, SB_WNAME);

    bool is_store = sb_looks_like_aumid(app);

    SbUninstEntry *entries = NULL;
    size_t nentries = 0;
    if (!is_store) nentries = sb_uninst_collect(&entries);

    SbUninstBest best;
    memset(&best, 0, sizeof(best));
    int best_score = 0;
    for (size_t i = 0; i < nentries; i++) {
        int score = sb_uninst_match_score(&entries[i], app_exe[0] ? app_exe : NULL, app_name, app_dir[0] ? app_dir : NULL);
        if (score > best_score) { best_score = score; best.entry = entries[i]; best.have = true; }
    }

    wchar_t running_name[SB_WNAME];
    sb_copy_w(running_name, SB_WNAME, app_exe[0] ? sb_base_w(app_exe) : app_name);
    bool running = false;
    {
        SbProc *procs = NULL;
        size_t np = sb_proc_snapshot(&procs, false);
        for (size_t i = 0; i < np; i++) {
            if (_wcsicmp(sb_base_w(procs[i].exe), running_name) == 0) { running = true; break; }
        }
        free(procs);
    }

    wchar_t meta_name[SB_WNAME];
    sb_copy_w(meta_name, SB_WNAME, best.have ? best.entry.display_name : app_name);
    if (!meta_name[0]) sb_copy_w(meta_name, SB_WNAME, app_name);

    SbU8 out;
    memset(&out, 0, sizeof(out));
    sb_u8_cstr(&out, "UNINSTALL_SCAN_V1\nMETA\t");
    sb_u8_wide(&out, meta_name); sb_u8_ch(&out, '\t');
    if (best.have) {
        sb_u8_wide(&out, best.entry.hive);
        sb_u8_ch(&out, '\\');
        sb_u8_wide(&out, best.entry.key);
    } else if (is_store) {
        sb_u8_wide(&out, app);
    }
    sb_u8_ch(&out, '\t');
    sb_u8_wide(&out, app);
    sb_u8_ch(&out, '\t');
    sb_u8_u64(&out, running ? 1u : 0u);
    sb_u8_ch(&out, '\n');

    size_t items = 0;
    if (best.have && (best.entry.uninstall[0] || best.entry.quiet_uninstall[0])) {
        sb_u8_cstr(&out, "ITEM\tUninstaller\t");
        sb_u8_u64(&out, best.entry.estimated_kb * 1024ull);
        sb_u8_ch(&out, '\t');
        sb_u8_wide(&out, L"Run ");
        sb_u8_wide(&out, best.entry.display_name);
        if (best.entry.display_version[0]) {
            sb_u8_wide(&out, L" ");
            sb_u8_wide(&out, best.entry.display_version);
        }
        sb_u8_cstr(&out, " uninstaller");
        sb_u8_ch(&out, '\t');
        sb_u8_cstr(&out, "uninstall:");
        sb_u8_wide(&out, best.entry.hive);
        sb_u8_ch(&out, '\\');
        sb_u8_wide(&out, best.entry.key);
        sb_u8_ch(&out, '\n');
        items++;
    } else if (best.have && best.entry.install_location[0] && sb_under_home(best.entry.install_location)) {
        uint64_t sz = sb_path_size(best.entry.install_location);
        sb_u8_cstr(&out, "ITEM\tApplication\t");
        sb_u8_u64(&out, sz); sb_u8_ch(&out, '\t');
        sb_u8_wide(&out, best.entry.install_location); sb_u8_ch(&out, '\t');
        sb_u8_wide(&out, best.entry.install_location); sb_u8_ch(&out, '\n');
        items++;
    } else if (!best.have && is_store) {
        // Store apps are removed through Settings; offer that entry point without pretending to trash files.
        sb_u8_cstr(&out, "ITEM\tStore App\t0\tOpen Settings > Apps > Installed apps\tms-settings:appsfeatures\n");
        items++;
    } else {
        const wchar_t *target = app_exe[0] ? app_exe : app;
        if (sb_path_exists_w(target) && (sb_under_home(target) || sb_ends_i(target, L".lnk"))) {
            uint64_t sz = sb_path_size(target);
            sb_u8_cstr(&out, "ITEM\tApplication\t");
            sb_u8_u64(&out, sz); sb_u8_ch(&out, '\t');
            sb_u8_wide(&out, target); sb_u8_ch(&out, '\t');
            sb_u8_wide(&out, target); sb_u8_ch(&out, '\n');
            items++;
        }
    }

    // Allowlisted user data roots: %LOCALAPPDATA%, %APPDATA%, %PROGRAMDATA%, matched by display
    // name, exe stem, or <publisher>\<name> (Chrome-style vendor folders).
    static const wchar_t *env_roots[3] = { L"LOCALAPPDATA", L"APPDATA", L"PROGRAMDATA" };
    static const wchar_t *labels[3] = { L"Local AppData", L"Roaming AppData", L"ProgramData" };
    wchar_t added[32][SB_WPATH];
    size_t nadded = 0;
    const wchar_t *name_cands[2] = { meta_name, app_name };
    for (size_t r = 0; r < 3u; r++) {
        wchar_t root[SB_WPATH];
        DWORD rn = GetEnvironmentVariableW(env_roots[r], root, SB_WPATH);
        if (rn == 0u || rn >= SB_WPATH) continue;
        for (size_t c = 0; c < 2u && items < SB_UNINSTALL_MAX_ITEMS; c++) {
            if (!name_cands[c][0] || (c == 1u && _wcsicmp(name_cands[c], meta_name) == 0)) continue;
            wchar_t cand[SB_WPATH];
            if (!sb_join_child_dir_w(cand, SB_WPATH, root, name_cands[c])) continue;
            bool dup = false;
            for (size_t a = 0; a < nadded; a++) if (_wcsicmp(added[a], cand) == 0) { dup = true; break; }
            if (dup) continue;
            if (nadded < 32u) sb_copy_w(added[nadded++], SB_WPATH, cand);
            uint64_t sz = sb_path_size(cand);
            wchar_t disp[SB_WPATH];
            sb_uninst_display_path(cand, disp, SB_WPATH);
            sb_u8_cstr(&out, "ITEM\t");
            sb_u8_wide(&out, labels[r]); sb_u8_ch(&out, '\t');
            sb_u8_u64(&out, sz); sb_u8_ch(&out, '\t');
            sb_u8_wide(&out, disp); sb_u8_ch(&out, '\t');
            sb_u8_wide(&out, cand); sb_u8_ch(&out, '\n');
            items++;
        }
        if (best.have && best.entry.publisher[0] && items < SB_UNINSTALL_MAX_ITEMS) {
            wchar_t pubdir[SB_WPATH];
            if (!sb_join_child_dir_w(pubdir, SB_WPATH, root, best.entry.publisher)) continue;
            for (size_t c = 0; c < 2u && items < SB_UNINSTALL_MAX_ITEMS; c++) {
                if (!name_cands[c][0] || (c == 1u && _wcsicmp(name_cands[c], meta_name) == 0)) continue;
                wchar_t cand2[SB_WPATH];
                if (!sb_join_child_dir_w(cand2, SB_WPATH, pubdir, name_cands[c])) continue;
                bool dup = false;
                for (size_t a = 0; a < nadded; a++) if (_wcsicmp(added[a], cand2) == 0) { dup = true; break; }
                if (dup) continue;
                if (nadded < 32u) sb_copy_w(added[nadded++], SB_WPATH, cand2);
                uint64_t sz = sb_path_size(cand2);
                wchar_t disp[SB_WPATH];
                sb_uninst_display_path(cand2, disp, SB_WPATH);
                sb_u8_cstr(&out, "ITEM\t");
                sb_u8_wide(&out, labels[r]); sb_u8_ch(&out, '\t');
                sb_u8_u64(&out, sz); sb_u8_ch(&out, '\t');
                sb_u8_wide(&out, disp); sb_u8_ch(&out, '\t');
                sb_u8_wide(&out, cand2); sb_u8_ch(&out, '\n');
                items++;
            }
        }
    }

    sb_u8_ch(&out, '\0');
    sb_slot_store((const char *)out.p);
    free(out.p);
    free(entries);
    if (host != 0u) (void)blood_ui_post_event(host, SB_EV_MENU, 0u, SB_MENU_UNINSTALL_SCAN_READY, 0);
    sb_com_leave(&com);
}

static DWORD WINAPI sb_uninstall_scan_thread(LPVOID lp) {
    SbUninstScanJob *job = (SbUninstScanJob *)lp;
    if (job) {
        sb_uninstall_scan_work(job->host, job->app);
        free(job->app);
        free(job);
    }
    return 0u;
}

uint64_t switchblade_mac_uninstall_scan(uint64_t host, const uint8_t *app_path, uint64_t app_path_len) {
    if (!sb_valid_utf8_arg(app_path, app_path_len, 2048u)) return 0u;
    wchar_t *w = sb_wide_alloc(app_path, app_path_len);
    if (!w) return 0u;
    if (sb_contains_i(w, L"switchblade")) { free(w); return 0u; }
    SbUninstScanJob *job = (SbUninstScanJob *)calloc(1, sizeof(SbUninstScanJob));
    if (!job) { free(w); return 0u; }
    job->host = host;
    job->app = w;
    HANDLE th = CreateThread(NULL, 0, sb_uninstall_scan_thread, job, 0, NULL);
    if (!th) { free(job->app); free(job); return 0u; }
    CloseHandle(th);
    return 1u;
}

uint64_t switchblade_mac_uninstall_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    return sb_slot_read(buf, cap);
}

static bool sb_reg_split(const wchar_t *full, HKEY *root, const wchar_t **sub) {
    if (_wcsnicmp(full, L"HKLM\\", 5) == 0) { *root = HKEY_LOCAL_MACHINE; *sub = full + 5; return true; }
    if (_wcsnicmp(full, L"HKCU\\", 5) == 0) { *root = HKEY_CURRENT_USER; *sub = full + 5; return true; }
    return false;
}

static bool sb_run_command(const wchar_t *cmd) {
    if (!cmd || !cmd[0]) return false;
    wchar_t *mutable = _wcsdup(cmd);
    if (!mutable) return false;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_SHOWNORMAL;
    memset(&pi, 0, sizeof(pi));
    BOOL ok = CreateProcessW(NULL, mutable, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    DWORD err = ok ? 0u : GetLastError();
    if (ok) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        free(mutable);
        return true;
    }
    free(mutable);
    if (err == ERROR_ELEVATION_REQUIRED) {
        // Split "exe args" for ShellExecuteExW runas.
        wchar_t exe[SB_WPATH];
        wchar_t params[SB_WCMD];
        exe[0] = 0;
        params[0] = 0;
        const wchar_t *r = cmd;
        while (*r == L' ') r++;
        size_t ei = 0;
        if (*r == L'"') {
            r++;
            while (*r && *r != L'"' && ei + 1u < SB_WPATH) exe[ei++] = *r++;
            if (*r == L'"') r++;
        } else {
            while (*r && *r != L' ' && ei + 1u < SB_WPATH) exe[ei++] = *r++;
        }
        exe[ei] = 0;
        while (*r == L' ') r++;
        sb_copy_w(params, SB_WCMD, r);
        return sb_shell_exec(exe, params[0] ? params : NULL, NULL, true);
    }
    return false;
}

static bool sb_pack_fileop_from(const wchar_t *item, wchar_t from[SB_WPATH + 2u]) {
    if (!item) return false;
    size_t n = wcslen(item);
    if (n == 0u || n >= SB_WPATH) return false;
    memcpy(from, item, n * sizeof(wchar_t));
    from[n] = 0;
    from[n + 1u] = 0;
    return true;
}

static uint64_t sb_uninstall_do_one(const wchar_t *item, wchar_t *first_err, size_t err_cap, bool *failed) {
    if (!item || !item[0]) return 0u;
    if (_wcsnicmp(item, L"uninstall:", 10) == 0) {
        HKEY root = NULL;
        const wchar_t *sub = NULL;
        if (!sb_reg_split(item + 10, &root, &sub)) { *failed = true; return 0u; }
        HKEY hk = NULL;
        if (RegOpenKeyExW(root, sub, 0, KEY_READ, &hk) != ERROR_SUCCESS || !hk) { *failed = true; return 0u; }
        wchar_t cmd[SB_WCMD];
        if (!sb_reg_sz(hk, L"UninstallString", cmd, SB_WCMD)) sb_reg_sz(hk, L"QuietUninstallString", cmd, SB_WCMD);
        uint64_t kb = (uint64_t)sb_reg_dw(hk, L"EstimatedSize");
        RegCloseKey(hk);
        if (!cmd[0] || !sb_run_command(cmd)) {
            *failed = true;
            if (!first_err[0]) sb_copy_w(first_err, err_cap, L"Couldn't start the uninstaller");
            return 0u;
        }
        return kb * 1024ull;
    }
    if (_wcsnicmp(item, L"ms-settings:", 12) == 0) {
        if (!sb_shell_exec(item, NULL, L"open", false)) { *failed = true; return 0u; }
        return 0u;
    }
    wchar_t from[SB_WPATH + 2u];
    if (!sb_pack_fileop_from(item, from) || !sb_path_exists_w(item)) { *failed = true; return 0u; }
    uint64_t sz = sb_path_size(item);
    SHFILEOPSTRUCTW op;
    memset(&op, 0, sizeof(op));
    op.wFunc = FO_DELETE;
    op.pFrom = from;
    op.fFlags = FOF_ALLOWUNDO | FOF_NO_UI;
    int rc = SHFileOperationW(&op);
    if (rc != 0) {
        *failed = true;
        if (!first_err[0]) {
            wchar_t msg[128];
            swprintf(msg, 128, L"Recycle Bin refused (code %d)", rc);
            sb_copy_w(first_err, err_cap, msg);
        }
        return 0u;
    }
    return sz;
}

typedef struct {
    uint64_t host;
    wchar_t *payload;
} SbUninstExecJob;

static void sb_uninstall_exec_work(uint64_t host, wchar_t *payload) {
    SbCom com;
    sb_com_enter(&com);
    uint64_t trashed = 0, failed = 0, freed = 0;
    wchar_t first_err[SB_WNAME];
    first_err[0] = 0;
    wchar_t *line = payload;
    while (line && *line) {
        wchar_t *nl = wcschr(line, L'\n');
        if (nl) *nl = 0;
        while (*line == L' ' || *line == L'\t' || *line == L'\r') line++;
        size_t ll = wcslen(line);
        while (ll > 0u && (line[ll - 1u] == L' ' || line[ll - 1u] == L'\t' || line[ll - 1u] == L'\r')) line[--ll] = 0;
        if (line[0]) {
            bool one_failed = false;
            uint64_t freed_one = sb_uninstall_do_one(line, first_err, SB_WNAME, &one_failed);
            if (one_failed) failed++;
            else { trashed++; freed += freed_one; }
            if (trashed >= SB_UNINSTALL_MAX_ITEMS) break;
        }
        if (!nl) break;
        line = nl + 1;
    }

    SbU8 out;
    memset(&out, 0, sizeof(out));
    sb_u8_cstr(&out, "UNINSTALL_DONE_V1\nDONE\t");
    sb_u8_u64(&out, trashed); sb_u8_ch(&out, '\t');
    sb_u8_u64(&out, failed); sb_u8_ch(&out, '\t');
    sb_u8_u64(&out, freed); sb_u8_ch(&out, '\t');
    sb_u8_wide(&out, first_err);
    sb_u8_ch(&out, '\n');
    sb_u8_ch(&out, '\0');
    sb_slot_store((const char *)out.p);
    free(out.p);
    if (host != 0u) (void)blood_ui_post_event(host, SB_EV_MENU, 0u, SB_MENU_UNINSTALL_DONE, 0);
    sb_com_leave(&com);
}

static DWORD WINAPI sb_uninstall_exec_thread(LPVOID lp) {
    SbUninstExecJob *job = (SbUninstExecJob *)lp;
    if (job) {
        sb_uninstall_exec_work(job->host, job->payload);
        free(job->payload);
        free(job);
    }
    return 0u;
}

uint64_t switchblade_mac_uninstall_exec(uint64_t host, const uint8_t *paths_tsv, uint64_t paths_len) {
    if (!paths_tsv || paths_len == 0u || paths_len > SB_UNINSTALL_CAP) return 0u;
    wchar_t *payload = sb_wide_alloc(paths_tsv, paths_len);
    if (!payload) return 0u;
    SbUninstExecJob *job = (SbUninstExecJob *)calloc(1, sizeof(SbUninstExecJob));
    if (!job) { free(payload); return 0u; }
    job->host = host;
    job->payload = payload;
    HANDLE th = CreateThread(NULL, 0, sb_uninstall_exec_thread, job, 0, NULL);
    if (!th) { free(job->payload); free(job); return 0u; }
    CloseHandle(th);
    return 1u;
}

#ifdef APPS_WIN_TEST_HOOKS
bool sb_apps_win_test_scheme_denied(const wchar_t *url) { return sb_scheme_denied(url); }
size_t sb_apps_win_test_wpath(void) { return (size_t)SB_WPATH; }
bool sb_apps_win_test_pack_fileop_from(const wchar_t *item) {
    wchar_t from[SB_WPATH + 2u];
    memset(from, 0x5A, sizeof(from));
    if (!sb_pack_fileop_from(item, from)) return false;
    size_t n = wcslen(item);
    return from[n] == 0 && from[n + 1u] == 0;
}
bool sb_apps_win_test_uninstall_rejects_overlong(const wchar_t *item) {
    if (!item || wcslen(item) < SB_WPATH) return false;
    wchar_t err[64] = {0};
    bool failed = false;
    return sb_uninstall_do_one(item, err, 64u, &failed) == 0u && failed;
}
#endif
