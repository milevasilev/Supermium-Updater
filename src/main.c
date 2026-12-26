/* Unofficial Updater for Supermium - Windows user interface. Plain Win32, runs on Windows XP and newer. */
#include <winsock2.h>
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "core.h"
#include "net.h"

#define APP_TITLE   L"Unofficial Updater for Supermium"
#define API_URL     "https://api.github.com/repos/win32ss/supermium/releases/latest"
#define DOWNLOAD_PREFIX "https://github.com/win32ss/supermium/releases/download/"

#ifdef E2E_TEST /* test build only: talks to a local fake GitHub and presses the button by itself */
#undef API_URL
#undef DOWNLOAD_PREFIX
#define API_URL "https://localhost:8443/api/latest"
#define DOWNLOAD_PREFIX "https://localhost:8443/dl/"
extern const br_x509_trust_anchor* const g_test_anchors; extern const size_t g_test_anchor_count;
static int e2e_allow(const char* h) { return strcmp(h, "localhost") == 0; }
#endif

#ifndef PBS_MARQUEE
#define PBS_MARQUEE 0x08
#endif
#ifndef PBM_SETMARQUEE
#define PBM_SETMARQUEE (WM_USER + 10)
#endif
#ifndef IDC_HAND
#define IDC_HAND MAKEINTRESOURCE(32649)
#endif

/* control ids */
enum { ID_CUR = 101, ID_CURBITS, ID_NEW, ID_NEWTAG, ID_LOC, ID_STATUS, ID_BTN, ID_PROG, ID_AGAIN, ID_CHOOSE, ID_REINST,
       ID_CAP1, ID_CAP2, ID_FOOT, ID_AUTHOR };

/* messages from worker threads */
#define WM_APP_STATUS   (WM_APP + 1)  /* lParam: malloc'd wchar_t* */
#define WM_APP_PROGRESS (WM_APP + 2)  /* wParam: 0..100 percent, 101 marquee on, 102 hide */
#define WM_APP_CHECKED  (WM_APP + 3)  /* lParam: CheckResult* */
#define WM_APP_INSTALLED (WM_APP + 4) /* lParam: InstallResult* */
#define WM_APP_ASK      (WM_APP + 5)  /* SendMessage from a worker: wParam = AskKind, lParam = const wchar_t*; returns the button */

typedef enum { ASK_CLOSE = 1, ASK_OPEN_INSTALLER, ASK_FINISH_THEN_OK, ASK_DID_FINISH } AskKind;
typedef enum { PH_IDLE, PH_CHECK, PH_DOWNLOAD, PH_INSTALL } Phase;

typedef struct {
    int have; Installed inst;
    Release* rel;                 /* NULL when GitHub could not be read */
    int has_saved; char saved[256];
    wchar_t error[600];
    int cancelled;
} CheckResult;

typedef struct {
    int ok, cancelled;
    int have_after; Installed after;
    wchar_t message[900];         /* shown in a warning box when not empty */
    wchar_t done[200];            /* status line on success */
} InstallResult;

typedef struct { Release* rel; int have; Installed before; } InstallJob;

/* ---------------------------------------------------------------- globals (UI thread only unless noted) */
static HINSTANCE g_inst_h;
static HWND g_wnd, g_cur, g_curbits, g_new, g_newtag, g_loc, g_status, g_btn, g_prog, g_again, g_choose, g_reinst;
static HFONT f_normal, f_big, f_btn, f_small, f_tiny, f_link;
static HBRUSH g_white;
static int g_dpi = 96;
static volatile LONG g_phase = PH_IDLE;      /* written by both, read by both */
static volatile LONG g_cancel = 0;
static int g_close_when_done = 0;
static int g_busy = 0;
static Installed g_installed; static int g_have_installed;
static Release* g_release;
static wchar_t g_download_folder[MAX_PATH];  /* worker thread only */

#define S(x) MulDiv((x), g_dpi, 96)

static const COLORREF C_ACCENT = RGB(37, 99, 235), C_ACCENT_DOWN = RGB(29, 78, 216), C_MUTED = RGB(107, 114, 128),
                      C_BTN_OFF = RGB(229, 231, 235), C_AUTHOR = RGB(170, 175, 185), C_BLACK = RGB(0, 0, 0);

/* ---------------------------------------------------------------- helpers */
static void post_status(const wchar_t* text)
{
    wchar_t* c = _wcsdup(text);
    if (c && !PostMessageW(g_wnd, WM_APP_STATUS, 0, (LPARAM)c)) free(c);
}
static void post_statusf(const wchar_t* fmt, ...)
{
    wchar_t buf[600]; va_list ap;
    va_start(ap, fmt); _vsnwprintf(buf, 599, fmt, ap); va_end(ap); buf[599] = 0;
    post_status(buf);
}

static int os_is_64bit(void)
{
    wchar_t buf[16];
    if (GetEnvironmentVariableW(L"PROCESSOR_ARCHITEW6432", buf, 16)) return 1; /* 32-bit program on 64-bit Windows */
    if (GetEnvironmentVariableW(L"PROCESSOR_ARCHITECTURE", buf, 16)) return _wcsicmp(buf, L"x86") != 0;
    return 0;
}

static int read_one(const wchar_t* exe, Installed* out)
{
    wchar_t (*reg)[MAX_PATH] = (wchar_t (*)[MAX_PATH])malloc(sizeof(wchar_t[MAX_PATH]) * 32);
    int n = reg ? registered_folders(reg, 32) : 0, ok = read_exe(exe, reg, n, out);
    free(reg);
    return ok;
}

static void utf8_name(const char* s, wchar_t* out, size_t n) { utf8_to_wide(s, out, n); }

/* ---------------------------------------------------------------- download */
typedef struct { unsigned __int64 total; DWORD last; int lastpct; } ProgCtx;

static int on_progress(unsigned __int64 got, unsigned __int64 total, void* p)
{
    ProgCtx* c = (ProgCtx*)p;
    if (g_cancel) return 1;
    if (!total) total = c->total;
    {
        int pct = total ? (int)(got * 100 / total) : 0;
        DWORD now = GetTickCount();
        if (pct > 100) pct = 100;
        if (pct != c->lastpct || now - c->last > 250) {
            if (now - c->last > 100 || pct == 100) {
                c->last = now; c->lastpct = pct;
                PostMessageW(g_wnd, WM_APP_PROGRESS, (WPARAM)pct, 0);
                post_statusf(L"Downloading... %I64u / %I64u MB", got / 1048576ULL, total / 1048576ULL);
            }
        }
    }
    return 0;
}

static void delete_download_folder(void)
{
    if (g_download_folder[0]) { delete_tree(g_download_folder); RemoveDirectoryW(g_download_folder); g_download_folder[0] = 0; }
}

/* downloads the asset, checks the SHA-256. Returns 1 and fills file; otherwise fills err (cancel => err empty, g_cancel set) */
static int download_asset(const Asset* a, wchar_t* file, size_t nfile, wchar_t* err, size_t nerr)
{
    char e8[600] = ""; wchar_t name[200]; ProgCtx pc; char hex[65]; size_t i;
    err[0] = 0;
    if (!a->sha256[0]) { _snwprintf(err, nerr - 1, L"No SHA-256 is published for %hs, so it will not be installed.", a->name); return 0; }
    if (_strnicmp(a->url, DOWNLOAD_PREFIX, strlen(DOWNLOAD_PREFIX)) != 0) { _snwprintf(err, nerr - 1, L"Unexpected download address: %hs", a->url); return 0; }
    /* the file name comes from the release; keep only a plain file name */
    for (i = 0; a->name[i]; i++) if (a->name[i] == '/' || a->name[i] == '\\' || a->name[i] == ':' || (unsigned char)a->name[i] < 32) { wcscpy(err, L"Unexpected file name in the release."); return 0; }

    delete_download_folder();
    if (!create_download_folder(g_download_folder, MAX_PATH)) { g_download_folder[0] = 0; wcscpy(err, L"Could not create a download folder."); return 0; }
    utf8_name(a->name, name, 200);
    join_path(file, nfile, g_download_folder, name);

    memset(&pc, 0, sizeof pc); pc.total = a->size; pc.lastpct = -1;
    PostMessageW(g_wnd, WM_APP_PROGRESS, 0, 0);
    if (!http_get(a->url, NULL, NULL, 0, file, on_progress, &pc, e8, sizeof e8)) {
        DeleteFileW(file);
        if (g_cancel) return 0;
        utf8_to_wide(e8, err, nerr);
        return 0;
    }
    post_status(L"Verifying the file...");
    PostMessageW(g_wnd, WM_APP_PROGRESS, 101, 0);
    if (!sha256_file(file, hex)) { DeleteFileW(file); wcscpy(err, L"Could not read the downloaded file to verify it."); return 0; }
    if (_stricmp(hex, a->sha256) != 0) { DeleteFileW(file); wcscpy(err, L"SHA-256 does not match. The file was deleted and nothing was installed."); return 0; }
    return 1;
}

/* returns 1 when closed, 0 when the user cancelled */
static int wait_until_closed(const Installed* copy)
{
    while (copy && is_running(copy->exe)) {
        if (g_cancel) return 0;
        if ((int)SendMessageW(g_wnd, WM_APP_ASK, ASK_CLOSE, (LPARAM)L"Close Supermium (also from the tray), then press Retry.") == IDCANCEL) return 0;
        Sleep(500);
    }
    return 1;
}

/* ---------------------------------------------------------------- check thread */
static int on_search(const wchar_t* folder, void* ctx) { (void)folder; (void)ctx; return g_cancel ? 1 : 0; }

static unsigned __stdcall check_thread(void* arg)
{
    CheckResult* r = (CheckResult*)calloc(1, sizeof *r);
    unsigned char* mem = NULL; size_t len = 0; char err8[600] = "";
    (void)arg;
    if (!r) return 0;

    r->have = find_installed(&r->inst);
    if (!r->have && !g_cancel) {
        const wchar_t* roots[26]; wchar_t storage[26 * 8]; int nr, nf;
        wchar_t (*found)[MAX_PATH] = (wchar_t (*)[MAX_PATH])malloc(sizeof(wchar_t[MAX_PATH]) * 20);
        post_status(L"Searching all drives for Supermium...");
        nr = list_drive_roots(roots, storage, 26);
        if (found && nr > 0) {
            nf = search_roots(roots, nr, 60, found, 20, on_search, NULL);
            if (nf > 0) r->have = newest_of(found, nf, &r->inst);
        }
        free(found);
    }
    if (g_cancel) { r->cancelled = 1; PostMessageW(g_wnd, WM_APP_CHECKED, 0, (LPARAM)r); return 0; }

    post_status(L"Checking GitHub...");
    r->rel = (Release*)calloc(1, sizeof(Release));
    if (!r->rel) { wcscpy(r->error, L"Out of memory."); }
    else if (!http_get(API_URL, &mem, &len, 4u << 20, NULL, NULL, NULL, err8, sizeof err8)) {
        if (g_cancel) r->cancelled = 1;
        utf8_to_wide(err8, r->error, 600);
        free(r->rel); r->rel = NULL;
    } else {
        if (!parse_release((const char*)mem, len, r->rel, err8, sizeof err8)) {
            utf8_to_wide(err8, r->error, 600);
            free(r->rel); r->rel = NULL;
        }
        free(mem);
    }
    if (r->rel && r->have) r->has_saved = load_state(r->inst.exe, r->saved, sizeof r->saved);
    PostMessageW(g_wnd, WM_APP_CHECKED, 0, (LPARAM)r);
    return 0;
}

/* ---------------------------------------------------------------- install thread */
static void fail(InstallResult* res, const wchar_t* fmt, ...)
{
    va_list ap; va_start(ap, fmt); _vsnwprintf(res->message, 899, fmt, ap); va_end(ap); res->message[899] = 0;
}

static void install_portable(InstallJob* job, int bits, InstallResult* res)
{
    const Asset* a = select_zip(job->rel, bits);
    wchar_t zip[MAX_PATH], err[600], target[MAX_PATH], backup[MAX_PATH]; char e8[600] = ""; wchar_t* slash;
    if (!a) { fail(res, L"This release has no %d-bit portable zip.", bits); return; }
    wcscpy(target, job->before.exe); slash = wcsrchr(target, L'\\'); if (slash) *slash = 0;
    if (!download_asset(a, zip, MAX_PATH, err, 600)) { if (g_cancel) res->cancelled = 1; else fail(res, L"%s", err); return; }
    if (!wait_until_closed(&job->before)) { res->cancelled = 1; return; }

    InterlockedExchange(&g_phase, PH_INSTALL);
    post_status(L"Updating files... please wait.");
    PostMessageW(g_wnd, WM_APP_PROGRESS, 101, 0);
    if (!update_from_zip(zip, target, e8, sizeof e8)) { utf8_to_wide(e8, err, 600); fail(res, L"%s", err); return; }
    delete_download_folder();

    res->have_after = read_one(job->before.exe, &res->after);
    res->ok = res->have_after && ver_cmp(&res->after.version, &job->rel->version) == 0;
    join_path(backup, MAX_PATH, target, L"updater-backup");
    if (res->ok) {
        save_state(job->rel, res->after.exe);
        _snwprintf(res->done, 199, L"Done. %hs is ready.", job->rel->tag);
    } else fail(res, L"The files were replaced, but the version is not the expected one.\nThe old files are in:\n%s", backup);
}

static unsigned __stdcall install_thread(void* arg)
{
    InstallJob* job = (InstallJob*)arg;
    InstallResult* res = (InstallResult*)calloc(1, sizeof *res);
    int bits, keep_file = 0; wchar_t target[MAX_PATH];
    if (!res) { free(job); return 0; }

    bits = job->have ? job->before.bits : (os_is_64bit() ? 64 : 32);
    if (bits != 32 && bits != 64) bits = os_is_64bit() ? 64 : 32;
    if (job->have) { wcscpy(target, job->before.exe); { wchar_t* s = wcsrchr(target, L'\\'); if (s) *s = 0; } }
    else default_folder(bits, target, MAX_PATH);

    if (job->have && !(job->before.registered && safe_to_replace(target))) {
        install_portable(job, bits, res);
    } else {
        const Asset* a = select_setup(job->rel, bits, is_win10());
        wchar_t file[MAX_PATH], err[600];
        if (!a) fail(res, L"This release has no %d-bit installer.", bits);
        else if (!safe_to_replace(target))
            fail(res, L"The installer deletes the whole folder before copying, and this one may hold other data:\n%s\n\nNothing was changed.", target);
        else if (!download_asset(a, file, MAX_PATH, err, 600)) { if (g_cancel) res->cancelled = 1; else fail(res, L"%s", err); }
        else if (!wait_until_closed(job->have ? &job->before : NULL)) res->cancelled = 1;
        else {
            /* The installer (win32ss/supermium-installer): silent mode needs --path, deletes that folder first,
               makes shortcuts only with --shortcuts. Its exit code is 1 either way, so the files are checked instead. */
            wchar_t cmd[2 * MAX_PATH + 100], marker[MAX_PATH], tdir[MAX_PATH]; STARTUPINFOW si; PROCESS_INFORMATION pi;
            int ok = 0, running = 0, started; DWORD t0 = GetTickCount(), exited = 0;
            Installed after; int have_after = 0; size_t tl;
            InterlockedExchange(&g_phase, PH_INSTALL);
            post_status(L"Installing... please wait.");
            PostMessageW(g_wnd, WM_APP_PROGRESS, 101, 0);
            wcscpy(tdir, target); tl = wcslen(tdir); while (tl > 3 && (tdir[tl - 1] == L'\\' || tdir[tl - 1] == L'/')) tdir[--tl] = 0;
            _snwprintf(cmd, 2 * MAX_PATH + 99, L"\"%s\" -y --silent --path=\"%s\"%s", file, tdir, job->have ? L"" : L" --shortcuts");
            cmd[2 * MAX_PATH + 99] = 0;
            join_path(marker, MAX_PATH, target, L"updater-marker.tmp");
            if (job->have) {
                HANDLE h = CreateFileW(marker, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
                if (h != INVALID_HANDLE_VALUE) { DWORD w; WriteFile(h, job->rel->tag, (DWORD)strlen(job->rel->tag), &w, NULL); CloseHandle(h); }
            }
            memset(&si, 0, sizeof si); si.cb = sizeof si; memset(&pi, 0, sizeof pi);
            started = CreateProcessW(file, cmd, NULL, NULL, FALSE, 0, NULL, g_download_folder, &si, &pi);
            if (!started) {
                fail(res, L"Could not start the installer (error %lu).", GetLastError());
                if (job->have) DeleteFileW(marker);
            } else {
                memset(&after, 0, sizeof after);
                while (GetTickCount() - t0 < 10u * 60u * 1000u) {
                    running = WaitForSingleObject(pi.hProcess, 1000) == WAIT_TIMEOUT;
                    if (running) continue;
                    if (!exited) exited = GetTickCount();
                    {
                        wchar_t exe[MAX_PATH]; join_path(exe, MAX_PATH, target, L"chrome.exe");
                        have_after = read_one(exe, &after) || find_installed(&after);
                        ok = have_after && ver_cmp(&after.version, &job->rel->version) == 0 && !file_exists(marker);
                    }
                    if (ok || GetTickCount() - exited > 20000u) break;
                }
                CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
                if (!running && job->have) DeleteFileW(marker);

                if (!ok && running) fail(res, L"The installer is still running. Wait for it to finish, then press Check again.");
                else if (!ok && (int)SendMessageW(g_wnd, WM_APP_ASK, ASK_OPEN_INSTALLER,
                         (LPARAM)L"The automatic installation could not be confirmed.\nOpen the normal installer window instead?") == IDYES) {
                    SHELLEXECUTEINFOW se; memset(&se, 0, sizeof se); se.cbSize = sizeof se; se.lpFile = file; se.nShow = SW_SHOWNORMAL; se.fMask = SEE_MASK_FLAG_NO_UI;
                    ShellExecuteExW(&se);
                    SendMessageW(g_wnd, WM_APP_ASK, ASK_FINISH_THEN_OK, (LPARAM)L"Finish the installation, THEN press OK here.");
                    have_after = find_installed(&after);
                    ok = have_after && ver_cmp(&after.version, &job->rel->version) == 0;
                    if (ok && job->have && ver_cmp(&job->before.version, &job->rel->version) == 0)
                        ok = (int)SendMessageW(g_wnd, WM_APP_ASK, ASK_DID_FINISH, (LPARAM)L"Did the installation finish without errors?") == IDYES;
                }
                if (ok) {
                    save_state(job->rel, after.exe);
                    save_exe(after.exe);
                    delete_download_folder();
                    res->have_after = 1; res->after = after;
                    _snwprintf(res->done, 199, L"Done. %hs is installed.", job->rel->tag);
                } else {
                    res->have_after = have_after; if (have_after) res->after = after;
                    if (!res->message[0]) { fail(res, L"Could not confirm the installation. The installer is here:\n%s", file); keep_file = 1; }
                }
                res->ok = ok;
            }
        }
    }
    if (!res->ok && !res->have_after && job->have) { res->have_after = 1; res->after = job->before; }
    if (!res->ok && !keep_file) delete_download_folder(); /* the installer is kept only when the user may need it */
    free(job);
    PostMessageW(g_wnd, WM_APP_INSTALLED, 0, (LPARAM)res);
    return 0;
}

/* ---------------------------------------------------------------- UI */
static void set_button(const wchar_t* text, int enabled)
{
    SetWindowTextW(g_btn, text);
    EnableWindow(g_btn, enabled);
    InvalidateRect(g_btn, NULL, TRUE);
}
static void set_busy(int busy)
{
    g_busy = busy;
    InvalidateRect(g_again, NULL, TRUE); InvalidateRect(g_choose, NULL, TRUE); InvalidateRect(g_reinst, NULL, TRUE);
}
static void progress_marquee(int on)
{
    LONG_PTR st = GetWindowLongPtrW(g_prog, GWL_STYLE);
    if (on) {
        SetWindowLongPtrW(g_prog, GWL_STYLE, st | PBS_MARQUEE);
        SendMessageW(g_prog, PBM_SETMARQUEE, TRUE, 40);
    } else {
        SendMessageW(g_prog, PBM_SETMARQUEE, FALSE, 0);
        SetWindowLongPtrW(g_prog, GWL_STYLE, st & ~(LONG_PTR)PBS_MARQUEE);
    }
}

static void show_state(const Installed* found, int have, Release* latest, const char* saved)
{
    wchar_t buf[200], bufs[200];
    g_have_installed = have; if (have) g_installed = *found;
    if (g_release != latest) { free(g_release); g_release = latest; }

    if (have) ver_text(&found->version, buf, 200); else wcscpy(buf, L"Not installed");
    SetWindowTextW(g_cur, buf);
    ver_text(&latest->version, buf, 200); SetWindowTextW(g_new, buf);
    utf8_to_wide(latest->tag, buf, 200); SetWindowTextW(g_newtag, buf);
    if (!have) _snwprintf(bufs, 199, L"Windows is %d-bit", os_is_64bit() ? 64 : 32);
    else if (file_exists(found->exe)) _snwprintf(bufs, 199, L"%d-bit, %s", found->bits, found->registered ? L"installed" : L"portable");
    else bufs[0] = 0;
    bufs[199] = 0; SetWindowTextW(g_curbits, bufs);
    SetWindowTextW(g_loc, have ? found->exe : L"");
    ShowWindow(g_reinst, SW_HIDE);

    switch (decide(have ? &found->version : NULL, &latest->version, latest->tag, saved)) {
    case ST_NOT_INSTALLED: SetWindowTextW(g_status, L"Supermium is not installed on your computer."); set_button(L"INSTALL", 1); break;
    case ST_UPDATE:        SetWindowTextW(g_status, L"A new version is available."); set_button(L"UPDATE", 1); break;
    case ST_UP_TO_DATE:    SetWindowTextW(g_status, L"You have the newest version."); set_button(L"UP TO DATE", 0); ShowWindow(g_reinst, SW_SHOW); break;
    case ST_SAME:          SetWindowTextW(g_status, L"Same version number. Release revision unknown."); set_button(L"UP TO DATE", 0); ShowWindow(g_reinst, SW_SHOW); break;
    default:               SetWindowTextW(g_status, L"Your version is newer than the latest stable one."); set_button(L"UP TO DATE", 0); break;
    }
}

static void problem(const wchar_t* text) { MessageBoxW(g_wnd, text, APP_TITLE, MB_OK | MB_ICONWARNING); }

static void start_check(void)
{
    uintptr_t h;
    if (g_phase != PH_IDLE) return;
    InterlockedExchange(&g_phase, PH_CHECK); g_cancel = 0;
    set_busy(1);
    ShowWindow(g_reinst, SW_HIDE);
    set_button(L"UPDATE", 0);
    SetWindowTextW(g_status, L"Looking for Supermium...");
    h = _beginthreadex(NULL, 0, check_thread, NULL, 0, NULL);
    if (!h) { InterlockedExchange(&g_phase, PH_IDLE); set_busy(0); SetWindowTextW(g_status, L"Could not start. Try again."); }
    else CloseHandle((HANDLE)h);
}

static void start_install(void)
{
    InstallJob* job; uintptr_t h;
    if (g_phase != PH_IDLE || !g_release) return;
    job = (InstallJob*)calloc(1, sizeof *job);
    if (!job) return;
    job->rel = g_release; job->have = g_have_installed; job->before = g_installed;
    InterlockedExchange(&g_phase, PH_DOWNLOAD); g_cancel = 0;
    set_busy(1);
    ShowWindow(g_reinst, SW_HIDE);
    set_button(L"WORKING...", 0);
    SendMessageW(g_prog, PBM_SETPOS, 0, 0); progress_marquee(0);
    ShowWindow(g_prog, SW_SHOW);
    h = _beginthreadex(NULL, 0, install_thread, job, 0, NULL);
    if (!h) { free(job); InterlockedExchange(&g_phase, PH_IDLE); set_busy(0); ShowWindow(g_prog, SW_HIDE); show_state(&g_installed, g_have_installed, g_release, NULL); }
    else CloseHandle((HANDLE)h);
}

static void choose_location(void)
{
    OPENFILENAMEW ofn; wchar_t file[MAX_PATH] = L"";
    if (g_phase != PH_IDLE) return;
    memset(&ofn, 0, sizeof ofn);
    ofn.lStructSize = sizeof ofn; ofn.hwndOwner = g_wnd;
    ofn.lpstrFilter = L"Supermium (chrome.exe)\0chrome.exe\0\0";
    ofn.lpstrFile = file; ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = L"Select chrome.exe in your Supermium folder";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return;
    if (!is_supermium(file)) { problem(L"That does not look like Supermium."); return; }
    save_exe(file);
    start_check();
}

static void on_checked(CheckResult* r)
{
#ifdef E2E_TEST
    static int clicked = 0;
    if (!clicked) { clicked = 1; SetTimer(g_wnd, 77, 2500, NULL); }
#endif
    InterlockedExchange(&g_phase, PH_IDLE);
    set_busy(0);
    if (g_close_when_done) { free(r->rel); free(r); DestroyWindow(g_wnd); return; }
    if (r->have) {
        wchar_t b[200]; ver_text(&r->inst.version, b, 200); SetWindowTextW(g_cur, b); SetWindowTextW(g_loc, r->inst.exe);
    }
    if (r->rel) {
        show_state(&r->inst, r->have, r->rel, r->has_saved ? r->saved : NULL);
        r->rel = NULL;
    } else {
        if (!r->have) { SetWindowTextW(g_cur, L"Not installed"); SetWindowTextW(g_loc, L""); }
        SetWindowTextW(g_status, L"Could not check. Try again.");
        set_button(L"UPDATE", 0);
        if (!r->cancelled) problem(r->error[0] ? r->error : L"Could not read the release information from GitHub.");
    }
    free(r->rel); free(r);
}

static void on_installed(InstallResult* r)
{
#ifdef E2E_TEST
    SetTimer(g_wnd, 78, 3000, NULL);
    { FILE* f = fopen("Z:\\tmp\\e2e\\result.txt", "wb"); if (f) { fprintf(f, "ok=%d cancelled=%d done=%ls message=%ls\n", r->ok, r->cancelled, r->done, r->message); fclose(f); } }
#endif
    InterlockedExchange(&g_phase, PH_IDLE);
    set_busy(0);
    progress_marquee(0);
    ShowWindow(g_prog, SW_HIDE);
    if (g_close_when_done) { free(r); DestroyWindow(g_wnd); return; }
    {
        char saved[256]; int has = 0;
        if (r->have_after) has = load_state(r->after.exe, saved, sizeof saved);
        show_state(&r->after, r->have_after, g_release, has ? saved : NULL);
    }
    if (r->ok) SetWindowTextW(g_status, r->done);
    else if (!r->cancelled && r->message[0]) problem(r->message);
    free(r);
}

static LRESULT on_ask(int kind, const wchar_t* text)
{
    switch (kind) {
    case ASK_CLOSE:           return MessageBoxW(g_wnd, text, APP_TITLE, MB_RETRYCANCEL | MB_ICONINFORMATION);
    case ASK_OPEN_INSTALLER:
    case ASK_DID_FINISH:      return MessageBoxW(g_wnd, text, APP_TITLE, MB_YESNO | MB_ICONQUESTION);
    default:                  return MessageBoxW(g_wnd, text, APP_TITLE, MB_OK | MB_ICONINFORMATION);
    }
}

static int is_link(HWND h) { return h == g_again || h == g_choose || h == g_reinst; }

static void draw_button(DRAWITEMSTRUCT* d)
{
    int off = (d->itemState & ODS_DISABLED) != 0, down = (d->itemState & ODS_SELECTED) != 0;
    HBRUSH br = CreateSolidBrush(off ? C_BTN_OFF : (down ? C_ACCENT_DOWN : C_ACCENT));
    wchar_t text[64]; HFONT old; RECT rc = d->rcItem;
    FillRect(d->hDC, &rc, br); DeleteObject(br);
    GetWindowTextW(d->hwndItem, text, 64);
    SetBkMode(d->hDC, TRANSPARENT);
    SetTextColor(d->hDC, off ? C_MUTED : RGB(255, 255, 255));
    old = (HFONT)SelectObject(d->hDC, f_btn);
    DrawTextW(d->hDC, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(d->hDC, old);
    if ((d->itemState & ODS_FOCUS) && !off) { RECT f = rc; InflateRect(&f, -S(4), -S(4)); DrawFocusRect(d->hDC, &f); }
}

static LRESULT CALLBACK wnd_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_COMMAND:
        if (HIWORD(w) == BN_CLICKED || HIWORD(w) == STN_CLICKED) {
            switch (LOWORD(w)) {
            case ID_BTN: start_install(); return 0;
            case ID_AGAIN: if (!g_busy) start_check(); return 0;
            case ID_CHOOSE: if (!g_busy) choose_location(); return 0;
            case ID_REINST: if (!g_busy) start_install(); return 0;
            }
        }
        break;
    case WM_DRAWITEM:
        if (w == ID_BTN) { draw_button((DRAWITEMSTRUCT*)l); return TRUE; }
        break;
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)w; HWND c = (HWND)l; int id = GetDlgCtrlID(c);
        COLORREF col = C_BLACK;
        switch (id) {
        case ID_CAP1: case ID_CAP2: case ID_CURBITS: case ID_NEWTAG: case ID_LOC: case ID_FOOT: col = C_MUTED; break;
        case ID_AUTHOR: col = C_AUTHOR; break;
        case ID_AGAIN: case ID_CHOOSE: case ID_REINST: col = g_busy ? C_MUTED : C_ACCENT; break;
        }
        SetTextColor(dc, col); SetBkColor(dc, RGB(255, 255, 255));
        return (LRESULT)g_white;
    }
    case WM_SETCURSOR:
        if (is_link((HWND)w) && !g_busy) { SetCursor(LoadCursor(NULL, IDC_HAND)); return TRUE; }
        break;
    case WM_APP_STATUS: {
        wchar_t* t = (wchar_t*)l;
        if (g_phase != PH_IDLE) SetWindowTextW(g_status, t);
        free(t);
        return 0;
    }
    case WM_APP_PROGRESS:
        if (w <= 100) { progress_marquee(0); SendMessageW(g_prog, PBM_SETPOS, w, 0); }
        else if (w == 101) progress_marquee(1);
        return 0;
#ifdef E2E_TEST
    case WM_TIMER:
        KillTimer(h, w);
        if (w == 77) PostMessageW(h, WM_COMMAND, MAKEWPARAM(ID_BTN, BN_CLICKED), 0);
        if (w == 78) DestroyWindow(h);
        return 0;
#endif
    case WM_APP_CHECKED: on_checked((CheckResult*)l); return 0;
    case WM_APP_INSTALLED: on_installed((InstallResult*)l); return 0;
    case WM_APP_ASK: return on_ask((int)w, (const wchar_t*)l);
    case WM_CLOSE:
        if (g_phase == PH_INSTALL) {
            MessageBoxW(h, L"Please wait until the installation is finished.", APP_TITLE, MB_OK | MB_ICONINFORMATION);
            return 0;
        }
        if (g_phase != PH_IDLE) { g_cancel = 1; g_close_when_done = 1; SetWindowTextW(g_status, L"Stopping..."); return 0; }
        DestroyWindow(h);
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

/* ---------------------------------------------------------------- start up */
static HFONT make_font(const wchar_t* face, int tenth_pt, int bold, int underline)
{
    return CreateFontW(-MulDiv(tenth_pt, g_dpi, 720), 0, 0, 0, bold ? FW_BOLD : FW_NORMAL, FALSE, underline ? TRUE : FALSE, FALSE,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, face);
}
static int font_exists(const wchar_t* face)
{
    HDC dc = GetDC(NULL); HFONT f = make_font(face, 100, 0, 0), old; wchar_t got[64] = L"";
    old = (HFONT)SelectObject(dc, f); GetTextFaceW(dc, 64, got); SelectObject(dc, old); DeleteObject(f); ReleaseDC(NULL, dc);
    return _wcsicmp(got, face) == 0;
}

static HWND make_static(const wchar_t* text, DWORD style, int x, int y, int w, int h, int id, HFONT font)
{
    HWND c = CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h), g_wnd, (HMENU)(INT_PTR)id, g_inst_h, NULL);
    SendMessageW(c, WM_SETFONT, (WPARAM)font, TRUE);
    return c;
}

static int create_window(int show)
{
    WNDCLASSW wc; RECT rc; DWORD style = WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX; int ww, wh;
    const wchar_t* face; HDC dc; INITCOMMONCONTROLSEX icc;
    HMODULE user = LoadLibraryW(L"user32.dll");

    /* sharp text on high-DPI screens (Vista and newer); XP simply has no such function */
    if (user) { BOOL (WINAPI *setaware)(void) = (BOOL (WINAPI*)(void))GetProcAddress(user, "SetProcessDPIAware"); if (setaware) setaware(); }
    dc = GetDC(NULL); g_dpi = GetDeviceCaps(dc, LOGPIXELSY); ReleaseDC(NULL, dc);
    if (g_dpi < 96) g_dpi = 96;

    icc.dwSize = sizeof icc; icc.dwICC = ICC_PROGRESS_CLASS; InitCommonControlsEx(&icc);
    g_white = CreateSolidBrush(RGB(255, 255, 255));
    face = font_exists(L"Segoe UI") ? L"Segoe UI" : L"Tahoma";
    f_normal = make_font(face, 98, 0, 0); f_big = make_font(face, 160, 1, 0); f_btn = make_font(face, 200, 1, 0);
    f_small = make_font(face, 83, 0, 0); f_tiny = make_font(face, 80, 0, 0); f_link = make_font(face, 98, 0, 1);

    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wnd_proc; wc.hInstance = g_inst_h; wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = g_white; wc.lpszClassName = L"SupermiumUpdaterWnd";
    wc.hIcon = LoadIconW(g_inst_h, MAKEINTRESOURCEW(1));
    if (!wc.hIcon) wc.hIcon = LoadIcon(NULL, IDI_APPLICATION);
    if (!RegisterClassW(&wc)) return 0;

    rc.left = 0; rc.top = 0; rc.right = S(460); rc.bottom = S(366);
    AdjustWindowRect(&rc, style, FALSE);
    ww = rc.right - rc.left; wh = rc.bottom - rc.top;
    g_wnd = CreateWindowExW(0, wc.lpszClassName, APP_TITLE, style, (GetSystemMetrics(SM_CXSCREEN) - ww) / 2, (GetSystemMetrics(SM_CYSCREEN) - wh) / 2,
                            ww, wh, NULL, NULL, g_inst_h, NULL);
    if (!g_wnd) return 0;

    make_static(L"Current version", 0, 20, 20, 200, 22, ID_CAP1, f_normal);
    make_static(L"Newest version", 0, 240, 20, 200, 22, ID_CAP2, f_normal);
    g_cur = make_static(L"-", 0, 20, 46, 210, 34, ID_CUR, f_big);
    g_new = make_static(L"-", 0, 240, 46, 210, 34, ID_NEW, f_big);
    g_curbits = make_static(L"", 0, 20, 82, 210, 22, ID_CURBITS, f_normal);
    g_newtag = make_static(L"", 0, 240, 82, 200, 22, ID_NEWTAG, f_normal);
    g_loc = make_static(L"", SS_PATHELLIPSIS | SS_NOPREFIX, 20, 107, 420, 20, ID_LOC, f_small);
    g_status = make_static(L"Starting...", SS_CENTER | SS_NOPREFIX, 20, 132, 420, 24, ID_STATUS, f_normal);

    g_btn = CreateWindowExW(0, L"BUTTON", L"UPDATE", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW | WS_DISABLED,
                            S(30), S(164), S(400), S(78), g_wnd, (HMENU)(INT_PTR)ID_BTN, g_inst_h, NULL);
    SendMessageW(g_btn, WM_SETFONT, (WPARAM)f_btn, TRUE);

    g_prog = CreateWindowExW(0, L"msctls_progress32", NULL, WS_CHILD, S(30), S(256), S(400), S(14), g_wnd, (HMENU)(INT_PTR)ID_PROG, g_inst_h, NULL);
    SendMessageW(g_prog, PBM_SETRANGE32, 0, 100);

    g_again = make_static(L"Check again", SS_NOTIFY | SS_NOPREFIX, 30, 292, 130, 22, ID_AGAIN, f_link);
    g_choose = make_static(L"Choose location...", SS_NOTIFY | SS_NOPREFIX, 175, 292, 130, 22, ID_CHOOSE, f_link);
    g_reinst = make_static(L"Reinstall latest", SS_NOTIFY | SS_NOPREFIX, 315, 292, 120, 22, ID_REINST, f_link);
    ShowWindow(g_reinst, SW_HIDE);

    make_static(L"Downloads only from github.com/win32ss/supermium", SS_CENTER | SS_NOPREFIX, 20, 320, 420, 20, ID_FOOT, f_small);
    make_static(L"Made by Mile", SS_RIGHT | SS_NOPREFIX, 20, 342, 424, 20, ID_AUTHOR, f_tiny);

    ShowWindow(g_wnd, show); UpdateWindow(g_wnd);
    if (user) FreeLibrary(user);
    return 1;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, LPWSTR cmd, int show)
{
    MSG msg; HANDLE mutex;
    (void)prev; (void)cmd;
    g_inst_h = inst;
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX); /* no "insert a disk" boxes while searching drives */

    mutex = CreateMutexW(NULL, TRUE, L"Local\\UnofficialSupermiumUpdater");
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxW(NULL, L"The updater is already open.", APP_TITLE, MB_OK | MB_ICONINFORMATION);
        return 0;
    }
    g_http.anchors = g_default_anchors; g_http.nanchors = g_default_anchor_count; g_http.host_allowed = github_host_allowed;
#ifdef E2E_TEST
    g_http.anchors = g_test_anchors; g_http.nanchors = g_test_anchor_count; g_http.host_allowed = e2e_allow;
    GetEnvironmentVariableW(L"E2E_STATE", g_state_dir_override, MAX_PATH);
#endif

    if (!create_window(show)) { MessageBoxW(NULL, L"Could not create the window.", APP_TITLE, MB_OK | MB_ICONERROR); return 1; }
    start_check();
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (!IsDialogMessageW(g_wnd, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }
    return (int)msg.wParam;
}
