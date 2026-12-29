// libs: kernel32.lib
// Live application & file discovery for Windows (libs/switchblade_host/win/watch_win.c).
//
// Drop-in replacement for libs/gui2/linux/watch_linux.c: the same five switchblade_mac_watch_*
// symbols, the same 300 ms trailing debounce, and the same drained wire formats.
//  - apps:  the two Start Menu "Programs" trees (common + per-user), watched recursively with
//           ReadDirectoryChangesW; a settled batch calls switchblade_mac_scan_apps and publishes
//           the catalog TSV, then posts SWITCHBLADE_MENU_APPS_READY.
//  - files: the requested index root (custom_root, else home), watched recursively and filtered by
//           the same non-hidden / non-build / non-bundle rules as src/index.blood; every queued path
//           is re-stat'ed at flush time and published as "U\t<path>" / "D\t<path>" rows, or "F\t"
//           when the kernel coalesced events or the delta would overflow.
//
// One IOCP, one worker thread, one outstanding overlapped ReadDirectoryChangesW per root. The
// thread waits in GetQueuedCompletionStatus (INFINITE while clean), so idle CPU stays at 0.00%.
// Roots that do not exist yet (a fresh per-user Start Menu) are retried every 5 s without polling
// any watcher that is already armed.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "switchblade_abi.h"

#define WW_PATH_CAP       1024u
#define WW_PENDING_CAP    (64u * 1024u)
#define WW_APPS_TSV_CAP   (256u * 1024u)
#define WW_FILES_TSV_CAP  (128u * 1024u)
#define WW_DEBOUNCE_MS    300u
#define WW_RETRY_MS       5000u
#define WW_MAX_ROOTS      8
#define WW_MAX_DEPTH      7u
#define WW_NOTIFY_BYTES   (63u * 1024u)   // stays under the 64 KiB SMB notify cap
#define WW_SET_CAP        1024u

#define WW_KIND_APPS  0
#define WW_KIND_FILES 1

#define WW_KEY_STOP  0u
#define WW_KEY_WAKE  1u
#define WW_KEY_BASE  2u

// FILE_NOTIFY_CHANGE_FILE_NAME | DIR_NAME | ATTRIBUTES | SIZE | LAST_WRITE | CREATION.
#define WW_NOTIFY_FILTER 0x0000005Fu

// HostEvent posts go through the owning Windows shell; libs/ui/win/shell_win.c exports this.
extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);

typedef struct {
    HANDLE     dir;
    OVERLAPPED ov;
    wchar_t   *wpath;
    char       path[WW_PATH_CAP];   // UTF-8 root, trailing separators trimmed
    uint8_t   *buf;
    DWORD      buf_bytes;
    int        kind;
    ULONG_PTR  key;
    bool       listening;
    bool       dead;
} WinRoot;

typedef struct {
    HANDLE       iocp;
    HANDLE       thread;
    atomic_bool  running;
    atomic_bool  stopping;
    uint64_t     host;

    char         home[WW_PATH_CAP];
    char         root[WW_PATH_CAP];
    char         cache[WW_PATH_CAP];

    WinRoot      roots[WW_MAX_ROOTS];
    int          root_count;

    SRWLOCK      mu;                // publishes apps/files deltas to the drain functions
    uint8_t     *apps_buf;
    size_t       apps_len;
    uint8_t     *files_buf;
    size_t       files_len;

    // Worker-thread scratch.
    uint8_t     *apps_scratch;
    uint8_t     *files_scratch;
    uint8_t     *pending;
    size_t       pending_len;
    uint32_t     set_off[WW_SET_CAP];   // offsets into pending; one entry per unique path
    uint32_t     set_count;
    bool         apps_dirty;
    bool         files_dirty;
    bool         files_full;

    atomic_bool  rescan;
    atomic_bool  rescan_discard;
} WinWatch;

static WinWatch   *g_watch = NULL;
static SRWLOCK     g_life_mu = SRWLOCK_INIT;
static atomic_bool g_apps_wake_pending  = false;
static atomic_bool g_files_wake_pending = false;

static uint64_t ww_mono_ms(void) {
    return (uint64_t)GetTickCount64();
}

// ============================================================================
// UTF-8 <-> UTF-16 at the boundary
// ============================================================================
static wchar_t *ww_utf8_to_wide(const uint8_t *s, uint64_t n) {
    if (!s || n == 0u || n > 0x7fffffffu) return NULL;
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

static size_t ww_wide_to_utf8(const wchar_t *w, int n, char *out, size_t cap) {
    if (!w || n <= 0 || !out || cap < 2u || cap > 0x7fffffffu) return 0u;
    int need = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, n, NULL, 0, NULL, NULL);
    if (need <= 0 || (size_t)need + 1u > cap) return 0u;
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, n, out, need, NULL, NULL) != need) return 0u;
    out[need] = 0;
    return (size_t)need;
}

// "C:\Users\x\" -> "C:\Users\x", but keep a drive/UNC root intact.
static void ww_trim_in_place(char *path) {
    size_t n = strlen(path);
    while (n > 1u && (path[n - 1u] == '/' || path[n - 1u] == '\\')) {
        if (n == 3u && path[1] == ':') break;
        if (n == 2u && path[0] == '\\' && path[1] == '\\') break;
        n--;
        path[n] = 0;
    }
}

static bool ww_copy_trim_path(char *dst, size_t cap, const uint8_t *src, uint64_t len) {
    if (!dst || cap == 0u || !src || len == 0u || len >= cap) return false;
    memcpy(dst, src, (size_t)len);
    dst[len] = 0;
    ww_trim_in_place(dst);
    return dst[0] != 0;
}

static wchar_t *ww_env_dir(const wchar_t *var, const wchar_t *suffix) {
    DWORD cap = GetEnvironmentVariableW(var, NULL, 0);
    if (cap == 0u) return NULL;
    wchar_t *base = (wchar_t *)malloc((size_t)cap * sizeof(wchar_t));
    if (!base) return NULL;
    DWORD got = GetEnvironmentVariableW(var, base, cap);
    if (got == 0u || got >= cap) {
        free(base);
        return NULL;
    }
    size_t bl = wcslen(base);
    size_t sl = wcslen(suffix);
    wchar_t *full = (wchar_t *)malloc((bl + sl + 1u) * sizeof(wchar_t));
    if (!full) {
        free(base);
        return NULL;
    }
    memcpy(full, base, bl * sizeof(wchar_t));
    memcpy(full + bl, suffix, (sl + 1u) * sizeof(wchar_t));
    free(base);
    return full;
}

// root + "/" + relative, always with '/' so rows match SearchIndex's own walk paths.
static bool ww_join(char *dst, size_t cap, const char *base, const char *rel) {
    size_t bl = strlen(base);
    size_t rl = strlen(rel);
    if (bl == 0u || rl == 0u || bl + 1u + rl + 1u > cap) return false;
    memcpy(dst, base, bl);
    dst[bl] = '/';
    memcpy(dst + bl + 1u, rel, rl + 1u);
    return true;
}

// ============================================================================
// Name filters (exact port of src/index.blood's is_excluded_dir + idx_is_bundle)
// ============================================================================
static bool ww_name_plain(const char *s) {
    return s[0] != 0 && strpbrk(s, "\t\r\n") == NULL;
}

static bool ww_ci_ends_with(const char *s, size_t n, const char *suffix, size_t sn) {
    if (n < sn) return false;
    const char *p = s + (n - sn);
    for (size_t i = 0; i < sn; i++) {
        char a = p[i];
        char b = suffix[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

static bool ww_excluded_dir(const char *s, size_t n) {
    if (n == 0u || s[0] == '.') return true;
    if (n >= 8u && ww_ci_ends_with(s, n, ".noindex", 8u)) return true;
    switch (n) {
        case 4:  return memcmp(s, "Pods", 4) == 0 || memcmp(s, "dist", 4) == 0 ||
                        memcmp(s, "objs", 4) == 0 || memcmp(s, "venv", 4) == 0;
        case 5:  return memcmp(s, "build", 5) == 0 || memcmp(s, "packs", 5) == 0 ||
                        memcmp(s, "Music", 5) == 0 || memcmp(s, "cache", 5) == 0 ||
                        memcmp(s, "Cache", 5) == 0;
        case 6:  return memcmp(s, "target", 6) == 0 || memcmp(s, "Caches", 6) == 0 ||
                        memcmp(s, "vendor", 6) == 0 || memcmp(s, "Movies", 6) == 0;
        case 7:  return memcmp(s, "Library", 7) == 0 || memcmp(s, "derived", 7) == 0;
        case 8:  return memcmp(s, "Pictures", 8) == 0 || memcmp(s, "GPUCache", 8) == 0 ||
                        memcmp(s, "Carthage", 8) == 0;
        case 9:  return memcmp(s, "worktrees", 9) == 0 || memcmp(s, "zig-cache", 9) == 0 ||
                        memcmp(s, "elm-stuff", 9) == 0 || memcmp(s, "artifacts", 9) == 0;
        case 10: return memcmp(s, "Code Cache", 10) == 0 || memcmp(s, "xcuserdata", 10) == 0;
        case 11: return memcmp(s, "DerivedData", 11) == 0 || memcmp(s, "__pycache__", 11) == 0;
        case 12: return memcmp(s, "Applications", 12) == 0 || memcmp(s, "node_modules", 12) == 0;
        case 13: return memcmp(s, "site-packages", 13) == 0 || memcmp(s, "oss-harnesses", 13) == 0;
        case 14: return memcmp(s, "__pypackages__", 14) == 0;
        case 16: return memcmp(s, "bower_components", 16) == 0;
        case 17: return memcmp(s, "cmake-build-debug", 17) == 0;
        case 19: return memcmp(s, "cmake-build-release", 19) == 0;
        default: return false;
    }
}

static bool ww_bundle_suffix(const char *s, size_t n) {
    return ww_ci_ends_with(s, n, ".xcodeproj", 10u) || ww_ci_ends_with(s, n, ".xcworkspace", 12u) ||
           ww_ci_ends_with(s, n, ".framework", 10u) || ww_ci_ends_with(s, n, ".bundle", 7u) ||
           ww_ci_ends_with(s, n, ".pkg", 4u) || ww_ci_ends_with(s, n, ".photoslibrary", 14u);
}

static bool ww_attrs_hidden_system(DWORD attrs) {
    return (attrs & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0u;
}

// True when a parent of the normalized in-root path is hidden or system. The watched
// root itself is never checked, so an explicit --root (even an AppData subtree) stays live.
static bool ww_rel_hidden_ancestor(const char *root, const char *rel) {
    char prefix[WW_PATH_CAP];
    size_t pl = 0u;
    for (size_t i = 0u;; i++) {
        char c = rel[i];
        if (!c) break;
        if (c == '/') {
            if (pl > 0u) {
                prefix[pl] = 0;
                char full[WW_PATH_CAP];
                if (!ww_join(full, sizeof(full), root, prefix)) return true;
                wchar_t *wp = ww_utf8_to_wide((const uint8_t *)full, (uint64_t)strlen(full));
                DWORD attrs = wp ? GetFileAttributesW(wp) : INVALID_FILE_ATTRIBUTES;
                free(wp);
                if (attrs != INVALID_FILE_ATTRIBUTES && ww_attrs_hidden_system(attrs)) return true;
            }
            if (pl + 1u >= sizeof(prefix)) return true;
            prefix[pl++] = '/';
        } else {
            if (pl + 1u >= sizeof(prefix)) return true;
            prefix[pl++] = c;
        }
    }
    return false;
}

// The relative name arrives with '\' separators normalized to '/'; only plain, in-root,
// non-hidden, non-bundle paths at most WW_MAX_DEPTH deep are reported.
static bool ww_rel_allowed(const char *rel, bool is_dir) {
    if (!ww_name_plain(rel)) return false;
    const char *c = rel;
    uint32_t depth = 0u;
    for (;;) {
        const char *slash = strchr(c, '/');
        size_t sn = slash ? (size_t)(slash - c) : strlen(c);
        if (sn == 0u || c[0] == '.') return false;
        if (ww_ci_ends_with(c, sn, ".app", 4u)) return false;
        depth++;
        if (depth > WW_MAX_DEPTH) return false;
        if (!slash) {
            if (is_dir && ww_excluded_dir(c, sn)) return false;
            return true;
        }
        if (ww_bundle_suffix(c, sn) || ww_excluded_dir(c, sn)) return false;
        c = slash + 1;
    }
}

// ============================================================================
// Delta accumulation (worker thread, except the *_buf publications under mu)
// ============================================================================
static uint32_t ww_hash_path(const char *s) {
    uint64_t h = 1469598103934665603u;
    for (const unsigned char *p = (const unsigned char *)s; *p != 0; p++) {
        h ^= (uint64_t)*p;
        h *= 1099511628211u;
    }
    return (uint32_t)(h ^ (h >> 32));
}

// One delta window carries each path once: a create arrives as ADDED + MODIFIED + LAST_WRITE on
// Windows, and SearchIndex only needs one stat per unique path. The open-addressed set compares
// full strings, so a hash collision can never drop a real path; a full set escalates to "F\t".
static void ww_queue_path(WinWatch *w, const char *path) {
    size_t l = strlen(path);
    if (l == 0u || l >= WW_PATH_CAP || !ww_name_plain(path)) return;
    if (w->set_count >= WW_SET_CAP) {
        w->files_full = true;
        w->files_dirty = true;
        return;
    }
    uint32_t mask = WW_SET_CAP - 1u;
    uint32_t start = ww_hash_path(path) & mask;
    for (uint32_t k = 0; k < WW_SET_CAP; k++) {
        uint32_t ix = (start + k) & mask;
        uint32_t off = w->set_off[ix];
        if (off == UINT32_MAX) {
            if (w->pending_len + l + 1u > WW_PENDING_CAP) {
                w->files_full = true;
                w->files_dirty = true;
                return;
            }
            off = (uint32_t)w->pending_len;
            memcpy(w->pending + off, path, l);
            w->pending[off + l] = (uint8_t)'\n';
            w->pending_len += l + 1u;
            w->set_off[ix] = off;
            w->set_count++;
            w->files_dirty = true;
            return;
        }
        if ((size_t)off < w->pending_len) {
            const char *e = (const char *)(w->pending + off);
            const char *nl = (const char *)memchr(e, '\n', w->pending_len - (size_t)off);
            size_t el = nl ? (size_t)(nl - e) : w->pending_len - (size_t)off;
            if (el == l && memcmp(e, path, l) == 0) return;
        }
    }
}

static void ww_post_menu(uint64_t host, int32_t code) {
    if (host == 0u) return;
    (void)blood_ui_post_event(host, (uint64_t)SWITCHBLADE_EV_MENU, 0u, (int64_t)code, 0);
}

static void ww_scan_apps(WinWatch *w) {
    uint64_t n = switchblade_mac_scan_apps(
        (const uint8_t *)w->cache, (uint64_t)strlen(w->cache),
        w->apps_scratch, (uint64_t)WW_APPS_TSV_CAP
    );
    if (n > (uint64_t)WW_APPS_TSV_CAP) n = (uint64_t)WW_APPS_TSV_CAP;

    AcquireSRWLockExclusive(&w->mu);
    if (n > 0u) memcpy(w->apps_buf, w->apps_scratch, (size_t)n);
    w->apps_len = (size_t)n;
    ReleaseSRWLockExclusive(&w->mu);

    if (!atomic_exchange(&g_apps_wake_pending, true)) ww_post_menu(w->host, SWITCHBLADE_MENU_APPS_READY);
}

static void ww_flush_files(WinWatch *w) {
    bool full = w->files_full;
    size_t rec = 0u;
    size_t off = 0u;

    while (!full && off < w->pending_len) {
        uint8_t *nl = (uint8_t *)memchr(w->pending + off, '\n', w->pending_len - off);
        if (!nl) break;
        size_t l = (size_t)(nl - (w->pending + off));
        if (l > 0u && l + 4u < WW_PATH_CAP) {
            char path[WW_PATH_CAP];
            memcpy(path, w->pending + off, l);
            path[l] = 0;
            wchar_t *wp = ww_utf8_to_wide((const uint8_t *)path, (uint64_t)l);
            DWORD attrs = wp ? GetFileAttributesW(wp) : INVALID_FILE_ATTRIBUTES;
            free(wp);
            // A missing path and a reparse point both read as "gone" to the index, exactly like
            // lstat() + S_ISLNK on Linux and macOS.
            char tag = (attrs == INVALID_FILE_ATTRIBUTES || ww_attrs_hidden_system(attrs) ||
                        (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) ? 'D' : 'U';
            if (rec + l + 3u > WW_FILES_TSV_CAP) {
                full = true;
                break;
            }
            w->files_scratch[rec++] = (uint8_t)tag;
            w->files_scratch[rec++] = (uint8_t)'\t';
            memcpy(w->files_scratch + rec, path, l);
            rec += l;
            w->files_scratch[rec++] = (uint8_t)'\n';
        }
        off += l + 1u;
    }

    w->pending_len = 0u;
    for (uint32_t i = 0; i < WW_SET_CAP; i++) w->set_off[i] = UINT32_MAX;
    w->set_count = 0u;
    w->files_full = false;
    w->files_dirty = false;

    AcquireSRWLockExclusive(&w->mu);
    if (full) {
        memcpy(w->files_buf, "F\t\n", 3);
        w->files_len = 3u;
    } else if (rec > 0u) {
        if (w->files_len + rec > WW_FILES_TSV_CAP) {
            memcpy(w->files_buf, "F\t\n", 3);
            w->files_len = 3u;
        } else {
            memcpy(w->files_buf + w->files_len, w->files_scratch, rec);
            w->files_len += rec;
        }
    }
    bool have = w->files_len > 0u;
    ReleaseSRWLockExclusive(&w->mu);

    if (have && !atomic_exchange(&g_files_wake_pending, true)) {
        ww_post_menu(w->host, SWITCHBLADE_MENU_FILES_CHANGED);
    }
}

// ============================================================================
// Roots + overlapped ReadDirectoryChangesW
// ============================================================================
static void ww_root_close(WinRoot *r) {
    if (r->dir != INVALID_HANDLE_VALUE) CloseHandle(r->dir);
    r->dir = INVALID_HANDLE_VALUE;
    r->listening = false;
}

static void ww_root_arm(WinRoot *r) {
    if (r->dir == INVALID_HANDLE_VALUE || r->listening) return;
    memset(&r->ov, 0, sizeof(r->ov));
    DWORD bytes = 0u;
    if (!ReadDirectoryChangesW(r->dir, r->buf, r->buf_bytes, TRUE,
                               WW_NOTIFY_FILTER, &bytes, &r->ov, NULL)) {
        if (GetLastError() != ERROR_IO_PENDING) {
            r->dead = true;
            ww_root_close(r);
            return;
        }
    }
    r->listening = true;
    r->dead = false;
}

static bool ww_root_open(WinWatch *w, WinRoot *r) {
    if (r->dir != INVALID_HANDLE_VALUE) return true;
    DWORD attrs = GetFileAttributesW(r->wpath);
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
        r->dead = true;
        return false;
    }
    HANDLE h = CreateFileW(r->wpath, FILE_LIST_DIRECTORY,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        r->dead = true;
        return false;
    }
    if (CreateIoCompletionPort(h, w->iocp, r->key, 0u) == NULL) {
        CloseHandle(h);
        r->dead = true;
        return false;
    }
    r->dir = h;
    r->dead = false;
    ww_root_arm(r);
    if (!r->listening) {
        ww_root_close(r);
        r->dead = true;
        return false;
    }
    return true;
}

static bool ww_root_add(WinWatch *w, const wchar_t *wpath, const char *utf8, int kind) {
    if (!wpath || w->root_count >= WW_MAX_ROOTS) return false;
    for (int i = 0; i < w->root_count; i++) {
        if (_wcsicmp(w->roots[i].wpath, wpath) == 0) return false;
    }
    size_t wl = wcslen(wpath);
    wchar_t *wcopy = (wchar_t *)malloc((wl + 1u) * sizeof(wchar_t));
    if (!wcopy) return false;
    memcpy(wcopy, wpath, (wl + 1u) * sizeof(wchar_t));

    char path[WW_PATH_CAP];
    if (utf8 && utf8[0]) {
        if (!ww_copy_trim_path(path, sizeof(path), (const uint8_t *)utf8, (uint64_t)strlen(utf8))) {
            free(wcopy);
            return false;
        }
    } else {
        if (ww_wide_to_utf8(wpath, (int)wl, path, sizeof(path)) == 0u) {
            free(wcopy);
            return false;
        }
        ww_trim_in_place(path);
    }

    WinRoot *r = &w->roots[w->root_count];
    memset(r, 0, sizeof(*r));
    r->dir = INVALID_HANDLE_VALUE;
    r->wpath = wcopy;
    r->kind = kind;
    r->key = (ULONG_PTR)(WW_KEY_BASE + (unsigned)w->root_count);
    r->buf_bytes = (DWORD)WW_NOTIFY_BYTES;
    r->buf = (uint8_t *)malloc(WW_NOTIFY_BYTES);
    if (!r->buf) {
        free(wcopy);
        r->wpath = NULL;
        return false;
    }
    memcpy(r->path, path, strlen(path) + 1u);
    w->root_count++;
    return true;
}

static void ww_roots_init(WinWatch *w) {
    const wchar_t *suffix = L"\\Microsoft\\Windows\\Start Menu\\Programs";
    wchar_t *common = ww_env_dir(L"ProgramData", suffix);
    if (!common) common = ww_env_dir(L"ALLUSERSPROFILE", suffix);
    if (common) {
        (void)ww_root_add(w, common, NULL, WW_KIND_APPS);
        free(common);
    }
    wchar_t *user = ww_env_dir(L"APPDATA", suffix);
    if (user) {
        (void)ww_root_add(w, user, NULL, WW_KIND_APPS);
        free(user);
    }
    const char *file_root = w->root[0] ? w->root : w->home;
    if (file_root[0]) {
        wchar_t *wr = ww_utf8_to_wide((const uint8_t *)file_root, (uint64_t)strlen(file_root));
        if (wr) {
            (void)ww_root_add(w, wr, file_root, WW_KIND_FILES);
            free(wr);
        }
    }
}

// Returns true when at least one missing root came back (the caller must rescan/flush).
static bool ww_retry_dead(WinWatch *w) {
    bool recovered = false;
    for (int i = 0; i < w->root_count; i++) {
        WinRoot *r = &w->roots[i];
        if (!r->dead) continue;
        ww_root_close(r);
        r->dead = false;
        if (ww_root_open(w, r)) {
            recovered = true;
            if (r->kind == WW_KIND_FILES) {
                w->files_full = true;
                w->files_dirty = true;
            } else {
                w->apps_dirty = true;
            }
        }
    }
    return recovered;
}

// ============================================================================
// FILE_NOTIFY_INFORMATION handling
// ============================================================================
static void ww_handle_entry(WinWatch *w, WinRoot *r, const wchar_t *name, DWORD name_chars) {
    if (name_chars == 0u || name_chars > 0x7fffu) return;
    char rel[WW_PATH_CAP];
    size_t rl = ww_wide_to_utf8(name, (int)name_chars, rel, sizeof(rel));
    if (rl == 0u) return;
    for (size_t i = 0; i < rl; i++) {
        if (rel[i] == '\\') rel[i] = '/';
    }
    if (r->kind == WW_KIND_APPS) {
        w->apps_dirty = true;
        return;
    }
    char full[WW_PATH_CAP];
    if (!ww_join(full, sizeof(full), r->path, rel)) return;
    wchar_t *fw = ww_utf8_to_wide((const uint8_t *)full, (uint64_t)strlen(full));
    DWORD attrs = fw ? GetFileAttributesW(fw) : INVALID_FILE_ATTRIBUTES;
    free(fw);
    // Queue the leaf even when it just became hidden: flush emits a tombstone.
    if (ww_rel_hidden_ancestor(r->path, rel)) return;
    bool is_dir = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u;
    if (!ww_rel_allowed(rel, is_dir)) return;
    ww_queue_path(w, full);
}

static void ww_handle_buffer(WinWatch *w, WinRoot *r, DWORD bytes) {
    const size_t header = offsetof(FILE_NOTIFY_INFORMATION, FileName);
    if (bytes < header + sizeof(WCHAR)) {
        w->files_full = true;
        w->files_dirty = true;
        w->apps_dirty = true;
        return;
    }
    uint8_t *base = r->buf;
    DWORD off = 0u;
    for (;;) {
        if ((size_t)off + header > (size_t)bytes) break;
        FILE_NOTIFY_INFORMATION *fni = (FILE_NOTIFY_INFORMATION *)(void *)(base + off);
        if ((size_t)fni->FileNameLength > (size_t)bytes - (size_t)off - header) break;
        ww_handle_entry(w, r, fni->FileName, fni->FileNameLength / sizeof(WCHAR));
        if (fni->NextEntryOffset == 0u) break;
        if (fni->NextEntryOffset > bytes - off) break;
        off += fni->NextEntryOffset;
    }
}

// ============================================================================
// Rescan, cancellation and the worker loop
// ============================================================================
static void ww_handle_rescan(WinWatch *w) {
    if (!atomic_exchange(&w->rescan, false)) return;
    bool discard = atomic_exchange(&w->rescan_discard, false);
    if (discard && w->cache[0]) {
        wchar_t *cw = ww_utf8_to_wide((const uint8_t *)w->cache, (uint64_t)strlen(w->cache));
        if (cw) {
            (void)DeleteFileW(cw);
            free(cw);
        }
    }
    (void)ww_retry_dead(w);
    ww_scan_apps(w);
}

static void ww_drain_cancelled(WinWatch *w) {
    bool any = false;
    for (int i = 0; i < w->root_count; i++) {
        WinRoot *r = &w->roots[i];
        if (r->listening && r->dir != INVALID_HANDLE_VALUE) {
            (void)CancelIoEx(r->dir, &r->ov);
            any = true;
        }
    }
    if (!any) return;
    uint64_t until = ww_mono_ms() + 2000u;
    while (ww_mono_ms() < until) {
        bool left = false;
        for (int i = 0; i < w->root_count; i++) {
            if (w->roots[i].listening) left = true;
        }
        if (!left) break;
        DWORD bytes = 0u;
        ULONG_PTR key = 0u;
        LPOVERLAPPED pov = NULL;
        BOOL ok = GetQueuedCompletionStatus(w->iocp, &bytes, &key, &pov, 50u);
        if (!ok && pov == NULL && GetLastError() != WAIT_TIMEOUT) break;
        if (pov != NULL && key >= (ULONG_PTR)WW_KEY_BASE) {
            int ix = (int)(key - (ULONG_PTR)WW_KEY_BASE);
            if (ix >= 0 && ix < w->root_count && pov == &w->roots[ix].ov) {
                w->roots[ix].listening = false;
            }
        }
    }
}

static DWORD WINAPI ww_thread(LPVOID arg) {
    WinWatch *w = (WinWatch *)arg;

    ww_roots_init(w);
    for (int i = 0; i < w->root_count; i++) (void)ww_root_open(w, &w->roots[i]);

    uint64_t retry_at = ww_mono_ms() + WW_RETRY_MS;
    uint64_t deadline = 0u;
    bool dirty = false;

    for (;;) {
        if (atomic_load(&w->stopping)) {
            ww_drain_cancelled(w);
            break;
        }

        uint64_t now = ww_mono_ms();
        DWORD timeout = INFINITE;
        if (dirty) {
            uint64_t wait = deadline > now ? deadline - now : 0u;
            if (wait > 0x7fffffffu) wait = 0x7fffffffu;
            timeout = (DWORD)wait;
        }
        bool missing = false;
        for (int i = 0; i < w->root_count; i++) {
            if (w->roots[i].dead) missing = true;
        }
        if (missing) {
            uint64_t wait = retry_at > now ? retry_at - now : 0u;
            if (wait > 0x7fffffffu) wait = 0x7fffffffu;
            if ((DWORD)wait < timeout) timeout = (DWORD)wait;
        }

        DWORD bytes = 0u;
        ULONG_PTR key = 0u;
        LPOVERLAPPED pov = NULL;
        BOOL ok = GetQueuedCompletionStatus(w->iocp, &bytes, &key, &pov, timeout);
        DWORD err = ok ? 0u : GetLastError();
        now = ww_mono_ms();

        if (ok) {
            if (key == (ULONG_PTR)WW_KEY_STOP) {
                ww_drain_cancelled(w);
                break;
            }
            if (key == (ULONG_PTR)WW_KEY_WAKE) {
                ww_handle_rescan(w);
                continue;
            }
            if (pov != NULL && key >= (ULONG_PTR)WW_KEY_BASE) {
                int ix = (int)(key - (ULONG_PTR)WW_KEY_BASE);
                if (ix >= 0 && ix < w->root_count) {
                    WinRoot *r = &w->roots[ix];
                    if (pov == &r->ov) {
                        r->listening = false;
                        if (bytes > 0u) {
                            ww_handle_buffer(w, r, bytes);
                        } else {
                            w->files_full = true;
                            w->files_dirty = true;
                            w->apps_dirty = true;
                        }
                        if (!atomic_load(&w->stopping)) ww_root_arm(r);
                        if (w->apps_dirty || w->files_dirty) {
                            dirty = true;
                            deadline = now + WW_DEBOUNCE_MS;
                        }
                    }
                }
            }
        } else if (pov != NULL && key >= (ULONG_PTR)WW_KEY_BASE) {
            int ix = (int)(key - (ULONG_PTR)WW_KEY_BASE);
            if (ix >= 0 && ix < w->root_count) {
                WinRoot *r = &w->roots[ix];
                if (pov == &r->ov) {
                    r->listening = false;
                    if (err == ERROR_OPERATION_ABORTED) {
                        // Cancellation (stop): nothing to report.
                    } else if (err == ERROR_ACCESS_DENIED || err == ERROR_INVALID_HANDLE ||
                               err == ERROR_PATH_NOT_FOUND || err == ERROR_FILE_NOT_FOUND ||
                               err == ERROR_INVALID_PARAMETER) {
                        ww_root_close(r);
                        r->dead = true;
                        if (r->kind == WW_KIND_APPS) {
                            w->apps_dirty = true;
                            dirty = true;
                            deadline = now + WW_DEBOUNCE_MS;
                        }
                    } else {
                        // ERROR_NOTIFY_ENUM_DIR (buffer overflow) or any other failure: no paths.
                        w->files_full = true;
                        w->files_dirty = true;
                        w->apps_dirty = true;
                        dirty = true;
                        deadline = now + WW_DEBOUNCE_MS;
                        if (!atomic_load(&w->stopping)) ww_root_arm(r);
                    }
                }
            }
        } else if (!ok && pov == NULL && err != WAIT_TIMEOUT) {
            ww_drain_cancelled(w);
            break;  // the completion port is gone; never spin
        }

        now = ww_mono_ms();
        bool any_dead = false;
        for (int i = 0; i < w->root_count; i++) {
            if (w->roots[i].dead) any_dead = true;
        }
        if (any_dead && now >= retry_at) {
            if (ww_retry_dead(w)) {
                dirty = true;
                deadline = ww_mono_ms() + WW_DEBOUNCE_MS;
            }
            retry_at = ww_mono_ms() + WW_RETRY_MS;
        }
        if (dirty && ww_mono_ms() >= deadline) {
            if (w->apps_dirty) {
                w->apps_dirty = false;
                ww_scan_apps(w);
            }
            if (w->files_dirty || w->files_full || w->pending_len > 0u) ww_flush_files(w);
            dirty = false;
        }
    }

    atomic_store(&w->running, false);
    return 0u;
}

// ============================================================================
// Lifecycle
// ============================================================================
static void ww_free(WinWatch *w) {
    for (int i = 0; i < w->root_count; i++) {
        ww_root_close(&w->roots[i]);
        free(w->roots[i].wpath);
        free(w->roots[i].buf);
    }
    if (w->thread) CloseHandle(w->thread);
    if (w->iocp) CloseHandle(w->iocp);
    free(w->apps_buf);
    free(w->files_buf);
    free(w->apps_scratch);
    free(w->files_scratch);
    free(w->pending);
    free(w);
}

static uint64_t ww_shutdown(WinWatch *w) {
    atomic_store(&w->stopping, true);
    if (w->iocp) (void)PostQueuedCompletionStatus(w->iocp, 0u, (ULONG_PTR)WW_KEY_STOP, NULL);
    if (w->thread) {
        DWORD wr = WaitForSingleObject(w->thread, 15000u);
        if (wr != WAIT_OBJECT_0) {
            // The worker is still inside a kernel call; keep every allocation alive so it can
            // never touch freed memory. Leaking beats a use-after-free.
            return 1u;
        }
    }
    atomic_store(&w->running, false);
    bool pending_io = false;
    for (int i = 0; i < w->root_count; i++) {
        if (w->roots[i].listening) {
            if (w->roots[i].dir != INVALID_HANDLE_VALUE) {
                (void)CancelIoEx(w->roots[i].dir, &w->roots[i].ov);
            }
            pending_io = true;
        }
    }
    if (pending_io) {
        // A ReadDirectoryChangesW request is still pending after cancellation; keep WinWatch
        // (including each root's OVERLAPPED and buffer) alive so the kernel cannot write to
        // freed memory.
        if (w->thread) {
            CloseHandle(w->thread);
            w->thread = NULL;
        }
        return 1u;
    }
    ww_free(w);
    return 1u;
}

uint64_t switchblade_mac_watch_start(
    uint64_t host,
    const uint8_t *home, uint64_t home_len,
    const uint8_t *custom_root, uint64_t root_len,
    const uint8_t *cache_path, uint64_t cache_len
) {
    if (host == 0u) return 0u;

    AcquireSRWLockExclusive(&g_life_mu);
    if (g_watch) {
        if (atomic_load(&g_watch->running)) {
            ReleaseSRWLockExclusive(&g_life_mu);
            return 1u;
        }
        WinWatch *dead = g_watch;
        g_watch = NULL;
        (void)ww_shutdown(dead);
    }

    WinWatch *w = (WinWatch *)calloc(1u, sizeof(WinWatch));
    if (!w) {
        ReleaseSRWLockExclusive(&g_life_mu);
        return 0u;
    }
    InitializeSRWLock(&w->mu);
    atomic_init(&w->running, false);
    atomic_init(&w->stopping, false);
    atomic_init(&w->rescan, false);
    atomic_init(&w->rescan_discard, false);
    for (uint32_t i = 0; i < WW_SET_CAP; i++) w->set_off[i] = UINT32_MAX;
    w->host = host;
    if (home && home_len > 0u) (void)ww_copy_trim_path(w->home, sizeof(w->home), home, home_len);
    if (custom_root && root_len > 0u) (void)ww_copy_trim_path(w->root, sizeof(w->root), custom_root, root_len);
    if (cache_path && cache_len > 0u) (void)ww_copy_trim_path(w->cache, sizeof(w->cache), cache_path, cache_len);

    w->apps_buf = (uint8_t *)malloc(WW_APPS_TSV_CAP);
    w->files_buf = (uint8_t *)malloc(WW_FILES_TSV_CAP);
    w->apps_scratch = (uint8_t *)malloc(WW_APPS_TSV_CAP);
    w->files_scratch = (uint8_t *)malloc(WW_FILES_TSV_CAP);
    w->pending = (uint8_t *)malloc(WW_PENDING_CAP);
    w->iocp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0u, 1u);
    if (!w->apps_buf || !w->files_buf || !w->apps_scratch || !w->files_scratch ||
        !w->pending || !w->iocp) {
        ww_free(w);
        ReleaseSRWLockExclusive(&g_life_mu);
        return 0u;
    }

    atomic_store(&w->running, true);
    w->thread = CreateThread(NULL, 0u, ww_thread, w, 0u, NULL);
    if (!w->thread) {
        atomic_store(&w->running, false);
        ww_free(w);
        ReleaseSRWLockExclusive(&g_life_mu);
        return 0u;
    }
    g_watch = w;
    ReleaseSRWLockExclusive(&g_life_mu);
    return 1u;
}

uint64_t switchblade_mac_watch_stop(uint64_t host) {
    (void)host;
    AcquireSRWLockExclusive(&g_life_mu);
    WinWatch *w = g_watch;
    if (!w) {
        ReleaseSRWLockExclusive(&g_life_mu);
        return 0u;
    }
    g_watch = NULL;
    ReleaseSRWLockExclusive(&g_life_mu);
    return ww_shutdown(w);
}

uint64_t switchblade_mac_apps_request_rescan(uint64_t host, uint64_t discard_cache) {
    if (host == 0u) return 0u;
    AcquireSRWLockExclusive(&g_life_mu);
    WinWatch *w = g_watch;
    if (!w || !atomic_load(&w->running)) {
        ReleaseSRWLockExclusive(&g_life_mu);
        return 0u;
    }
    atomic_store(&w->rescan_discard, discard_cache != 0u);
    atomic_store(&w->rescan, true);
    if (w->iocp) (void)PostQueuedCompletionStatus(w->iocp, 0u, (ULONG_PTR)WW_KEY_WAKE, NULL);
    ReleaseSRWLockExclusive(&g_life_mu);
    return 1u;
}

static size_t ww_copy_records(uint8_t *dst, size_t dst_cap, uint8_t *src, size_t *src_len) {
    size_t n = *src_len;
    if (n == 0u) return 0u;
    if (n > dst_cap) {
        size_t cut = dst_cap;
        while (cut > 0u && src[cut - 1u] != (uint8_t)'\n') cut--;
        if (cut == 0u) return 0u;
        n = cut;
    }
    memcpy(dst, src, n);
    if (n < *src_len) {
        memmove(src, src + n, *src_len - n);
        *src_len -= n;
    } else {
        *src_len = 0u;
    }
    return n;
}

uint64_t switchblade_mac_watch_drain_apps(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap == 0u) return 0u;
    AcquireSRWLockExclusive(&g_life_mu);
    WinWatch *w = g_watch;
    if (!w) {
        ReleaseSRWLockExclusive(&g_life_mu);
        return 0u;
    }
    // Clear the coalesced wake latch before reading: a scan that publishes afterwards posts again.
    atomic_store(&g_apps_wake_pending, false);
    AcquireSRWLockExclusive(&w->mu);
    size_t out = ww_copy_records(buf, (size_t)cap, w->apps_buf, &w->apps_len);
    ReleaseSRWLockExclusive(&w->mu);
    ReleaseSRWLockExclusive(&g_life_mu);
    return (uint64_t)out;
}

uint64_t switchblade_mac_watch_drain_files(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap == 0u) return 0u;
    AcquireSRWLockExclusive(&g_life_mu);
    WinWatch *w = g_watch;
    if (!w) {
        ReleaseSRWLockExclusive(&g_life_mu);
        return 0u;
    }
    atomic_store(&g_files_wake_pending, false);
    AcquireSRWLockExclusive(&w->mu);
    size_t out = ww_copy_records(buf, (size_t)cap, w->files_buf, &w->files_len);
    ReleaseSRWLockExclusive(&w->mu);
    ReleaseSRWLockExclusive(&g_life_mu);
    return (uint64_t)out;
}
