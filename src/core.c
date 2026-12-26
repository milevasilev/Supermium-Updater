/* Unofficial Updater for Supermium - core logic. Only functions that exist on Windows XP are used. */
#include "core.h"
#include <shlobj.h>
#include <sddl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>
#include <ctype.h>
#include "bearssl.h"
#include "zlib.h"

#define SNP(buf, ...) do { _snprintf((buf), sizeof(buf) - 1, __VA_ARGS__); (buf)[sizeof(buf) - 1] = 0; } while (0)
#define WSNP(buf, ...) do { _snwprintf((buf), (sizeof(buf) / sizeof(wchar_t)) - 1, __VA_ARGS__); (buf)[(sizeof(buf) / sizeof(wchar_t)) - 1] = 0; } while (0)

wchar_t g_state_dir_override[MAX_PATH] = L"";
int (*g_before_move)(const wchar_t* name) = NULL;

/* ------------------------------------------------------------------ strings */

void utf8_to_wide(const char* s, wchar_t* out, size_t n)
{
    if (n == 0) return;
    out[0] = 0;
    if (!MultiByteToWideChar(CP_UTF8, 0, s, -1, out, (int)n)) out[n - 1] = 0;
}

static void wide_to_utf8(const wchar_t* s, char* out, size_t n)
{
    if (n == 0) return;
    out[0] = 0;
    if (!WideCharToMultiByte(CP_UTF8, 0, s, -1, out, (int)n, NULL, NULL)) out[n - 1] = 0;
}

static int contains_nocase(const wchar_t* hay, const wchar_t* needle)
{
    size_t hl = wcslen(hay), nl = wcslen(needle), i, j;
    if (nl > hl) return 0;
    for (i = 0; i + nl <= hl; i++) {
        for (j = 0; j < nl; j++) if (towlower(hay[i + j]) != towlower(needle[j])) break;
        if (j == nl) return 1;
    }
    return 0;
}

static void trim_trailing_slash(wchar_t* p)
{
    size_t n = wcslen(p);
    while (n > 3 && (p[n - 1] == L'\\' || p[n - 1] == L'/')) p[--n] = 0;
}

void join_path(wchar_t* out, size_t n, const wchar_t* a, const wchar_t* b)
{
    size_t la = wcslen(a);
    if (la >= n) { out[0] = 0; return; }
    wcscpy(out, a);
    if (la > 0 && out[la - 1] != L'\\' && out[la - 1] != L'/') { if (la + 1 < n) { out[la++] = L'\\'; out[la] = 0; } }
    if (la + wcslen(b) < n) wcscat(out, b); else out[0] = 0;
}

/* ------------------------------------------------------------------ versions */

int ver_cmp(const Ver* a, const Ver* b)
{
    int i;
    for (i = 0; i < 4; i++) { if (a->v[i] < b->v[i]) return -1; if (a->v[i] > b->v[i]) return 1; }
    return 0;
}

void ver_text(const Ver* v, wchar_t* out, size_t n)
{
    _snwprintf(out, n - 1, L"%u.%u.%u.%u", v->v[0], v->v[1], v->v[2], v->v[3]);
    out[n - 1] = 0;
}

static void ver_text_a(const Ver* v, char* out, size_t n)
{
    _snprintf(out, n - 1, "%u.%u.%u.%u", v->v[0], v->v[1], v->v[2], v->v[3]);
    out[n - 1] = 0;
}

/* Chromium versions are major.0.build.patch; some release names leave out the ".0" */
int parse_version_text(const char* s, Ver* out)
{
    const char* p = s;
    while (*p) {
        if (isdigit((unsigned char)*p) && (p == s || !isdigit((unsigned char)p[-1]))) {
            unsigned num[8]; int len[8]; int count = 0;
            const char* q = p;
            for (;;) {
                const char* st = q; unsigned x = 0;
                while (isdigit((unsigned char)*q)) { if (x < 100000000) x = x * 10 + (unsigned)(*q - '0'); q++; }
                if (count < 8) { num[count] = x; len[count] = (int)(q - st); count++; }
                if (*q == '.' && isdigit((unsigned char)q[1])) q++; else break;
            }
            if (count >= 4 && len[2] >= 4) { out->v[0] = num[0]; out->v[1] = 0; out->v[2] = num[2]; out->v[3] = num[3]; return 1; }
            if (count == 3 && len[1] >= 4) { out->v[0] = num[0]; out->v[1] = 0; out->v[2] = num[1]; out->v[3] = num[2]; return 1; }
            p = q;
        } else p++;
    }
    return 0;
}

State decide(const Ver* installed, const Ver* latest, const char* tag, const char* saved)
{
    char want[160], lv[64]; size_t l;
    int c;
    if (!installed) return ST_NOT_INSTALLED;
    c = ver_cmp(installed, latest);
    if (c < 0) return ST_UPDATE;
    if (c > 0) return ST_NEWER;
    ver_text_a(latest, lv, sizeof lv);
    SNP(want, "%s|%s", tag, lv);
    if (saved && strcmp(saved, want) == 0) return ST_UP_TO_DATE;
    /* same Chromium version but we installed an older revision (R2 -> R2.01) */
    l = strlen(lv);
    if (saved) {
        size_t sl = strlen(saved);
        if (sl > l && strcmp(saved + sl - l, lv) == 0 && saved[sl - l - 1] == '|') return ST_UPDATE;
    }
    return ST_SAME;
}

/* ------------------------------------------------------------------ minimal JSON */

typedef struct JV { int t; char* s; struct JV** k; char** keys; int n; } JV;
enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ };
typedef struct { const char* p; const char* e; int bad; } JP;

static void jfree(JV* v)
{
    int i;
    if (!v) return;
    for (i = 0; i < v->n; i++) { jfree(v->k[i]); if (v->keys) free(v->keys[i]); }
    free(v->k); free(v->keys); free(v->s); free(v);
}

static void jskip(JP* j) { while (j->p < j->e && (*j->p == ' ' || *j->p == '\t' || *j->p == '\r' || *j->p == '\n')) j->p++; }

static int hex4(const char* p)
{
    int i, v = 0;
    for (i = 0; i < 4; i++) {
        char c = p[i]; v <<= 4;
        if (c >= '0' && c <= '9') v |= c - '0'; else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10; else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10; else return -1;
    }
    return v;
}

static char* jstring(JP* j)
{
    const char* q = j->p + 1;
    char* out; size_t o = 0;
    while (q < j->e && *q != '"') { if (*q == '\\') q++; q++; }
    if (q >= j->e) { j->bad = 1; return NULL; }
    out = (char*)malloc((size_t)(q - j->p) + 8);
    if (!out) { j->bad = 1; return NULL; }
    for (q = j->p + 1; *q != '"'; q++) {
        if (*q != '\\') { out[o++] = *q; continue; }
        q++;
        switch (*q) {
        case 'b': out[o++] = '\b'; break; case 'f': out[o++] = '\f'; break; case 'n': out[o++] = '\n'; break;
        case 'r': out[o++] = '\r'; break; case 't': out[o++] = '\t'; break;
        case 'u': {
            int cp = (q + 4 < j->e) ? hex4(q + 1) : -1;
            if (cp < 0) { free(out); j->bad = 1; return NULL; }
            q += 4;
            if (cp >= 0xD800 && cp < 0xDC00 && q[1] == '\\' && q[2] == 'u') {
                int lo = hex4(q + 3);
                if (lo >= 0xDC00 && lo < 0xE000) { cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); q += 6; }
            }
            if (cp < 0x80) out[o++] = (char)cp;
            else if (cp < 0x800) { out[o++] = (char)(0xC0 | (cp >> 6)); out[o++] = (char)(0x80 | (cp & 63)); }
            else if (cp < 0x10000) { out[o++] = (char)(0xE0 | (cp >> 12)); out[o++] = (char)(0x80 | ((cp >> 6) & 63)); out[o++] = (char)(0x80 | (cp & 63)); }
            else { out[o++] = (char)(0xF0 | (cp >> 18)); out[o++] = (char)(0x80 | ((cp >> 12) & 63)); out[o++] = (char)(0x80 | ((cp >> 6) & 63)); out[o++] = (char)(0x80 | (cp & 63)); }
            break; }
        default: out[o++] = *q; break;
        }
    }
    out[o] = 0;
    j->p = q + 1;
    return out;
}

static JV* jvalue(JP* j, int depth)
{
    JV* v;
    jskip(j);
    if (j->p >= j->e || depth > 40) { j->bad = 1; return NULL; }
    v = (JV*)calloc(1, sizeof(JV));
    if (!v) { j->bad = 1; return NULL; }
    if (*j->p == '"') { v->t = J_STR; v->s = jstring(j); if (!v->s) { free(v); return NULL; } return v; }
    if (*j->p == '{' || *j->p == '[') {
        int obj = (*j->p == '{'); int cap = 0;
        v->t = obj ? J_OBJ : J_ARR; j->p++;
        jskip(j);
        if (j->p < j->e && *j->p == (obj ? '}' : ']')) { j->p++; return v; }
        for (;;) {
            char* key = NULL; JV* item;
            jskip(j);
            if (obj) {
                if (j->p >= j->e || *j->p != '"') { j->bad = 1; break; }
                key = jstring(j); if (!key) break;
                jskip(j);
                if (j->p >= j->e || *j->p != ':') { free(key); j->bad = 1; break; }
                j->p++;
            }
            item = jvalue(j, depth + 1);
            if (!item) { free(key); break; }
            if (v->n == cap) {
                JV** nk; char** nkeys = NULL;
                cap = cap ? cap * 2 : 8;
                nk = (JV**)realloc(v->k, (size_t)cap * sizeof(JV*));
                if (nk) v->k = nk;
                if (obj) { nkeys = (char**)realloc(v->keys, (size_t)cap * sizeof(char*)); if (nkeys) v->keys = nkeys; }
                if (!nk || (obj && !nkeys)) { jfree(item); free(key); j->bad = 1; break; }
            }
            v->k[v->n] = item; if (obj) v->keys[v->n] = key; v->n++;
            jskip(j);
            if (j->p < j->e && *j->p == ',') { j->p++; continue; }
            if (j->p < j->e && *j->p == (obj ? '}' : ']')) { j->p++; return v; }
            j->bad = 1; break;
        }
        jfree(v); return NULL;
    }
    {   /* number, true, false, null */
        const char* st = j->p;
        while (j->p < j->e && *j->p != ',' && *j->p != '}' && *j->p != ']' && *j->p != ' ' && *j->p != '\r' && *j->p != '\n' && *j->p != '\t') j->p++;
        if (j->p == st) { j->bad = 1; free(v); return NULL; }
        v->t = (*st == 'n') ? J_NULL : (*st == 't' || *st == 'f') ? J_BOOL : J_NUM;
        v->s = (char*)malloc((size_t)(j->p - st) + 1);
        if (!v->s) { free(v); j->bad = 1; return NULL; }
        memcpy(v->s, st, (size_t)(j->p - st)); v->s[j->p - st] = 0;
        return v;
    }
}

static JV* jget(const JV* o, const char* key)
{
    int i;
    if (!o || o->t != J_OBJ) return NULL;
    for (i = 0; i < o->n; i++) if (strcmp(o->keys[i], key) == 0) return o->k[i];
    return NULL;
}

static const char* jtext(const JV* o, const char* key)
{
    JV* v = jget(o, key);
    return (v && (v->t == J_STR || v->t == J_NUM) && v->s) ? v->s : "";
}

static int is_hex64(const char* s)
{
    int i;
    for (i = 0; i < 64; i++) if (!isxdigit((unsigned char)s[i])) return 0;
    return 1;
}

static void hash_from_body(const char* body, const char* name, char out[65])
{
    const char* p = body; size_t nl = strlen(name);
    out[0] = 0;
    if (nl == 0) return;
    while ((p = strstr(p, name)) != NULL) {
        const char* from = p + nl; const char* lim = from; int k;
        for (k = 0; k < 120 && *lim; k++) lim++;
        {
            const char* m = from;
            while (m + 8 <= lim && strncmp(m, "SHA2-256", 8) != 0) m++;
            if (m + 8 <= lim) {
                m += 8;
                while (*m == ' ' || *m == '\t') m++;
                if (*m == ':') {
                    m++;
                    while (*m == ' ' || *m == '\t') m++;
                    if (is_hex64(m)) { memcpy(out, m, 64); out[64] = 0; return; }
                }
            }
        }
        p = from;
    }
}

int parse_release(const char* json, size_t len, Release* out, char* err, size_t errlen)
{
    JP jp; JV* root; JV* assets; int i;
    const char* name; const char* body;
    memset(out, 0, sizeof *out);
    jp.p = json; jp.e = json + len; jp.bad = 0;
    root = jvalue(&jp, 0);
    if (!root || root->t != J_OBJ) { jfree(root); _snprintf(err, errlen - 1, "GitHub sent an answer that could not be read."); err[errlen - 1] = 0; return 0; }
    name = jtext(root, "name"); body = jtext(root, "body");
    strncpy(out->tag, jtext(root, "tag_name"), sizeof(out->tag) - 1);
    if (!parse_version_text(name, &out->version)) {
        _snprintf(err, errlen - 1, "Cannot read the version from the release name: %s", name); err[errlen - 1] = 0;
        jfree(root); return 0;
    }
    assets = jget(root, "assets");
    for (i = 0; assets && assets->t == J_ARR && i < assets->n && out->count < MAX_ASSETS; i++) {
        JV* a = assets->k[i]; Asset* as = &out->assets[out->count]; const char* d; JV* sz;
        if (!a || a->t != J_OBJ) continue;
        strncpy(as->name, jtext(a, "name"), sizeof(as->name) - 1);
        strncpy(as->url, jtext(a, "browser_download_url"), sizeof(as->url) - 1);
        sz = jget(a, "size"); as->size = sz && sz->s ? (unsigned __int64)_strtoui64(sz->s, NULL, 10) : 0;
        d = jtext(a, "digest");
        if (strncmp(d, "sha256:", 7) == 0 && is_hex64(d + 7)) { memcpy(as->sha256, d + 7, 64); as->sha256[64] = 0; }
        else hash_from_body(body, as->name, as->sha256);
        out->count++;
    }
    jfree(root);
    return 1;
}

/* supermium_<digits>_<bits><suffix> */
static int match_asset(const char* name, int bits, const char* suffix)
{
    const char* p = name; char want[64];
    if (strncmp(p, "supermium_", 10) != 0) return 0;
    p += 10;
    if (!isdigit((unsigned char)*p)) return 0;
    while (isdigit((unsigned char)*p)) p++;
    if (*p != '_') return 0;
    p++;
    SNP(want, "%d%s", bits, suffix);
    return strcmp(p, want) == 0;
}

static const Asset* find_asset(const Release* r, int bits, const char* suffix)
{
    int i;
    for (i = 0; i < r->count; i++) if (match_asset(r->assets[i].name, bits, suffix)) return &r->assets[i];
    return NULL;
}

const Asset* select_setup(const Release* r, int bits, int win10)
{
    const Asset* a = NULL;
    if (bits == 64 && win10) a = find_asset(r, 64, "_setup_win10_11.exe");
    return a ? a : find_asset(r, bits, "_setup.exe");
}

const Asset* select_zip(const Release* r, int bits) { return find_asset(r, bits, "_nonsetup.zip"); }

/* ------------------------------------------------------------------ file system */

int dir_exists(const wchar_t* p) { DWORD a = GetFileAttributesW(p); return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY); }
int file_exists(const wchar_t* p) { DWORD a = GetFileAttributesW(p); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }

int make_dirs(const wchar_t* dir)
{
    wchar_t tmp[MAX_PATH * 2]; size_t i, n = wcslen(dir);
    if (n == 0 || n >= MAX_PATH * 2) return 0;
    wcscpy(tmp, dir);
    for (i = 3; i < n; i++) {
        if (tmp[i] == L'\\' || tmp[i] == L'/') {
            tmp[i] = 0;
            if (!dir_exists(tmp)) CreateDirectoryW(tmp, NULL);
            tmp[i] = L'\\';
        }
    }
    if (!dir_exists(tmp)) CreateDirectoryW(tmp, NULL);
    return dir_exists(tmp);
}

int delete_tree(const wchar_t* dir)
{
    wchar_t pat[MAX_PATH * 2]; WIN32_FIND_DATAW fd; HANDLE h; int ok = 1;
    if (!dir_exists(dir)) return 1;
    join_path(pat, MAX_PATH * 2, dir, L"*");
    h = FindFirstFileW(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            wchar_t child[MAX_PATH * 2];
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            join_path(child, MAX_PATH * 2, dir, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) { if (!RemoveDirectoryW(child)) ok = 0; }
                else if (!delete_tree(child)) ok = 0;
            } else {
                SetFileAttributesW(child, FILE_ATTRIBUTE_NORMAL);
                if (!DeleteFileW(child)) ok = 0;
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    SetFileAttributesW(dir, FILE_ATTRIBUTE_NORMAL);
    if (!RemoveDirectoryW(dir)) ok = 0;
    return ok;
}

static int is_empty_dir(const wchar_t* dir)
{
    wchar_t pat[MAX_PATH * 2]; WIN32_FIND_DATAW fd; HANDLE h; int empty = 1;
    join_path(pat, MAX_PATH * 2, dir, L"*");
    h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 1;
    do { if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L"..")) { empty = 0; break; } } while (FindNextFileW(h, &fd));
    FindClose(h);
    return empty;
}

static const wchar_t* base_name(const wchar_t* p)
{
    const wchar_t* b = p; const wchar_t* s;
    for (s = p; *s; s++) if (*s == L'\\' || *s == L'/') b = s + 1;
    return b;
}

static void parent_of(const wchar_t* p, wchar_t* out, size_t n)
{
    size_t len = wcslen(p);
    if (len >= n) { out[0] = 0; return; }
    wcscpy(out, p);
    trim_trailing_slash(out);
    len = wcslen(out);
    while (len > 0 && out[len - 1] != L'\\' && out[len - 1] != L'/') len--;
    if (len > 3) len--;
    out[len] = 0;
}

/* only let the installer wipe a folder that clearly holds nothing but the browser */
int safe_to_replace(const wchar_t* folder0)
{
    wchar_t folder[MAX_PATH], parent[MAX_PATH], tmp[MAX_PATH * 2]; int named; WIN32_FIND_DATAW fd; HANDLE h;
    if (wcslen(folder0) >= MAX_PATH) return 0;
    wcscpy(folder, folder0); trim_trailing_slash(folder);
    if (!dir_exists(folder)) return 1;
    parent_of(folder, parent, MAX_PATH);
    named = contains_nocase(base_name(folder), L"supermium") ||
            (!_wcsicmp(base_name(folder), L"Application") && contains_nocase(base_name(parent), L"supermium"));
    if (!named) return 0;
    if (is_empty_dir(folder)) return 1;
    join_path(tmp, MAX_PATH * 2, folder, L"chrome.exe");
    if (!file_exists(tmp)) return 0;
    join_path(tmp, MAX_PATH * 2, folder, L"User Data");
    if (dir_exists(tmp)) return 0;
    join_path(tmp, MAX_PATH * 2, folder, L"*Portable*.cmd");
    h = FindFirstFileW(tmp, &fd);
    if (h != INVALID_HANDLE_VALUE) { FindClose(h); return 0; }
    return 1;
}

/* ------------------------------------------------------------------ registry and installed copies */

static int is_wow64(void)
{
    typedef BOOL (WINAPI *Fn)(HANDLE, PBOOL);
    Fn fn = (Fn)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "IsWow64Process");
    BOOL r = FALSE;
    if (fn && fn(GetCurrentProcess(), &r)) return r ? 1 : 0;
    return 0;
}

int exe_bits(const wchar_t* exe)
{
    HANDLE h = CreateFileW(exe, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    unsigned char hdr[0x40]; DWORD got = 0; LONG off; unsigned char m[6]; int bits = 64;
    if (h == INVALID_HANDLE_VALUE) return 64;
    if (ReadFile(h, hdr, sizeof hdr, &got, NULL) && got == sizeof hdr) {
        off = (LONG)(hdr[0x3C] | (hdr[0x3D] << 8) | (hdr[0x3E] << 16) | (hdr[0x3F] << 24));
        if (off > 0 && SetFilePointer(h, off, NULL, FILE_BEGIN) != INVALID_SET_FILE_POINTER &&
            ReadFile(h, m, 6, &got, NULL) && got == 6)
            bits = (m[4] | (m[5] << 8)) == 0x14C ? 32 : 64;
    }
    CloseHandle(h);
    return bits;
}

int registered_folders(wchar_t (*out)[MAX_PATH], int max)
{
    int n = 0, pass; HKEY roots[2] = { HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE };
    int wow = is_wow64();
    for (pass = 0; pass < 4; pass++) {
        HKEY root = roots[pass < 1 ? 0 : 1]; REGSAM extra = 0; HKEY u; DWORD i;
        if (pass == 2) { if (!wow) continue; extra = KEY_WOW64_64KEY; }
        if (pass == 3) { if (!wow) continue; extra = KEY_WOW64_32KEY; }
        if (RegOpenKeyExW(root, L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall", 0, KEY_READ | extra, &u) != ERROR_SUCCESS) continue;
        for (i = 0; n < max; i++) {
            wchar_t name[256]; DWORD nl = 256; HKEY k; wchar_t disp[260], loc[MAX_PATH]; DWORD sz;
            if (RegEnumKeyExW(u, i, name, &nl, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
            if (RegOpenKeyExW(u, name, 0, KEY_READ | extra, &k) != ERROR_SUCCESS) continue;
            sz = sizeof disp - 2; disp[0] = 0; loc[0] = 0;
            if (RegQueryValueExW(k, L"DisplayName", NULL, NULL, (LPBYTE)disp, &sz) == ERROR_SUCCESS) {
                disp[259] = 0;
                if (_wcsnicmp(disp, L"Supermium", 9) == 0) {
                    sz = (MAX_PATH - 1) * sizeof(wchar_t);
                    if (RegQueryValueExW(k, L"InstallLocation", NULL, NULL, (LPBYTE)loc, &sz) == ERROR_SUCCESS && loc[0]) {
                        wchar_t* s = loc; size_t l;
                        loc[MAX_PATH - 1] = 0;
                        if (*s == L'"') s++;
                        l = wcslen(s); while (l > 0 && (s[l - 1] == L'"' || s[l - 1] == L'\\')) s[--l] = 0;
                        if (l > 0) { wcscpy(out[n], s); n++; }
                    }
                }
            }
            RegCloseKey(k);
        }
        RegCloseKey(u);
    }
    return n;
}

int read_exe(const wchar_t* exe, wchar_t (*registered)[MAX_PATH], int nreg, Installed* out)
{
    DWORD handle = 0, size; void* data; VS_FIXEDFILEINFO* fi = NULL; UINT fl = 0; wchar_t folder[MAX_PATH]; int i;
    if (!exe || !exe[0] || !file_exists(exe)) return 0;
    size = GetFileVersionInfoSizeW(exe, &handle);
    if (!size) return 0;
    data = malloc(size);
    if (!data) return 0;
    if (!GetFileVersionInfoW(exe, 0, size, data) || !VerQueryValueW(data, L"\\", (LPVOID*)&fi, &fl) || !fi) { free(data); return 0; }
    memset(out, 0, sizeof *out);
    wcsncpy(out->exe, exe, MAX_PATH - 1);
    out->version.v[0] = HIWORD(fi->dwFileVersionMS); out->version.v[1] = LOWORD(fi->dwFileVersionMS);
    out->version.v[2] = HIWORD(fi->dwFileVersionLS); out->version.v[3] = LOWORD(fi->dwFileVersionLS);
    free(data);
    parent_of(exe, folder, MAX_PATH);
    for (i = 0; i < nreg; i++) if (!_wcsicmp(registered[i], folder)) out->registered = 1;
    out->bits = exe_bits(exe);
    return 1;
}

int newest_of(wchar_t (*exes)[MAX_PATH], int n, Installed* out)
{
    wchar_t (*reg)[MAX_PATH] = (wchar_t (*)[MAX_PATH])malloc(sizeof(wchar_t[MAX_PATH]) * 32);
    int nreg = reg ? registered_folders(reg, 32) : 0, i, have = 0; Installed cur;
    for (i = 0; i < n; i++)
        if (read_exe(exes[i], reg, nreg, &cur) && (!have || ver_cmp(&cur.version, &out->version) > 0)) { *out = cur; have = 1; }
    free(reg);
    return have;
}

int is_supermium(const wchar_t* exe)
{
    DWORD handle = 0, size; void* data; int result = 0;
    if (_wcsicmp(base_name(exe), L"chrome.exe") != 0) return 0;
    if (contains_nocase(exe, L"supermium")) return 1;
    size = GetFileVersionInfoSizeW(exe, &handle);
    if (!size) return 0;
    data = malloc(size);
    if (!data) return 0;
    if (GetFileVersionInfoW(exe, 0, size, data)) {
        struct { WORD lang, cp; } *tr = NULL; UINT len = 0;
        if (VerQueryValueW(data, L"\\VarFileInfo\\Translation", (LPVOID*)&tr, &len) && tr && len >= 4) {
            const wchar_t* keys[2] = { L"ProductName", L"FileDescription" }; int k;
            for (k = 0; k < 2; k++) {
                wchar_t q[80]; wchar_t* val = NULL; UINT vl = 0;
                _snwprintf(q, 79, L"\\StringFileInfo\\%04x%04x\\%ls", tr->lang, tr->cp, keys[k]); q[79] = 0;
                if (VerQueryValueW(data, q, (LPVOID*)&val, &vl) && val && contains_nocase(val, L"supermium")) result = 1;
            }
        }
    }
    free(data);
    return result;
}

static void env_folder(const wchar_t* var, wchar_t* out, size_t n)
{
    DWORD r = GetEnvironmentVariableW(var, out, (DWORD)n);
    if (r == 0 || r >= n) out[0] = 0;
}

int find_installed(Installed* out)
{
    wchar_t (*reg)[MAX_PATH] = (wchar_t (*)[MAX_PATH])malloc(sizeof(wchar_t[MAX_PATH]) * 32);
    wchar_t (*cand)[MAX_PATH] = (wchar_t (*)[MAX_PATH])malloc(sizeof(wchar_t[MAX_PATH]) * 64);
    int nreg, nc = 0, i, found = 0; wchar_t saved[MAX_PATH];
    const wchar_t* vars[4] = { L"ProgramW6432", L"ProgramFiles", L"ProgramFiles(x86)", L"LOCALAPPDATA" };
    if (!reg || !cand) { free(reg); free(cand); return 0; }
    nreg = registered_folders(reg, 32);
    if (load_saved_exe(saved, MAX_PATH) && read_exe(saved, reg, nreg, out)) { free(reg); free(cand); return 1; }
    for (i = 0; i < nreg && nc < 60; i++) join_path(cand[nc++], MAX_PATH, reg[i], L"chrome.exe");
    for (i = 0; i < 4 && nc < 60; i++) {
        wchar_t base[MAX_PATH], p[MAX_PATH];
        env_folder(vars[i], base, MAX_PATH);
        if (!base[0]) continue;
        join_path(p, MAX_PATH, base, L"Supermium"); join_path(cand[nc++], MAX_PATH, p, L"chrome.exe");
        join_path(p, MAX_PATH, base, L"Supermium\\Application"); join_path(cand[nc++], MAX_PATH, p, L"chrome.exe");
    }
    found = newest_of(cand, nc, out);
    free(reg); free(cand);
    return found;
}

int list_drive_roots(const wchar_t** roots, wchar_t* storage, int max)
{
    wchar_t all[256]; wchar_t* p; int n = 0; wchar_t* w = storage;
    DWORD len = GetLogicalDriveStringsW(255, all);
    if (!len || len > 255) return 0;
    for (p = all; *p && n < max; p += wcslen(p) + 1) {
        UINT t = GetDriveTypeW(p);
        if (!_wcsicmp(p, L"A:\\") || !_wcsicmp(p, L"B:\\")) continue;
        if (t == DRIVE_FIXED || t == DRIVE_REMOVABLE) { wcscpy(w, p); roots[n++] = w; w += wcslen(p) + 1; }
    }
    return n;
}

int search_roots(const wchar_t** roots, int nroots, int seconds, wchar_t (*found)[MAX_PATH], int max, SearchProgress cb, void* ctx)
{
    static const wchar_t* skip[] = { L"Windows", L"$Recycle.Bin", L"RECYCLER", L"$WinREAgent", L"System Volume Information", L"node_modules", L"User Data", L"updater-backup", L"updater-new", L"WinSxS", NULL };
    wchar_t** q = NULL; int* qd = NULL; size_t qn = 0, qcap = 0, head = 0; int nf = 0, i; DWORD start = GetTickCount();
    for (i = 0; i < nroots; i++) {
        if (qn == qcap) { qcap = qcap ? qcap * 2 : 256; q = (wchar_t**)realloc(q, qcap * sizeof *q); qd = (int*)realloc(qd, qcap * sizeof *qd); }
        q[qn] = _wcsdup(roots[i]); qd[qn] = 0; qn++;
    }
    while (head < qn && nf < max && (GetTickCount() - start) < (DWORD)seconds * 1000) {
        wchar_t* dir = q[head]; int depth = qd[head]; wchar_t exe[MAX_PATH * 2], pat[MAX_PATH * 2]; WIN32_FIND_DATAW fd; HANDLE h;
        head++;
        if (cb && cb(dir, ctx)) { free(dir); break; }
        join_path(exe, MAX_PATH * 2, dir, L"chrome.exe");
        if (wcslen(exe) < MAX_PATH && file_exists(exe) && is_supermium(exe)) { wcscpy(found[nf++], exe); }
        if (depth < 6) {
            join_path(pat, MAX_PATH * 2, dir, L"*");
            h = FindFirstFileW(pat, &fd);
            if (h != INVALID_HANDLE_VALUE) {
                do {
                    int s = 0, k;
                    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
                    if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
                    for (k = 0; skip[k]; k++) if (!_wcsicmp(fd.cFileName, skip[k])) s = 1;
                    if (s) continue;
                    {
                        wchar_t child[MAX_PATH * 2];
                        join_path(child, MAX_PATH * 2, dir, fd.cFileName);
                        if (wcslen(child) >= MAX_PATH - 14) continue;
                        if (qn == qcap) { qcap *= 2; q = (wchar_t**)realloc(q, qcap * sizeof *q); qd = (int*)realloc(qd, qcap * sizeof *qd); }
                        q[qn] = _wcsdup(child); qd[qn] = depth + 1; qn++;
                    }
                } while (FindNextFileW(h, &fd));
                FindClose(h);
            }
        }
        free(dir);
    }
    for (; head < qn; head++) free(q[head]);
    free(q); free(qd);
    return nf;
}

/* a running browser keeps its files open, so a write lock fails */
int is_running(const wchar_t* exe)
{
    wchar_t folder[MAX_PATH], dll[MAX_PATH]; int k; const wchar_t* files[2];
    parent_of(exe, folder, MAX_PATH);
    join_path(dll, MAX_PATH, folder, L"chrome.dll");
    files[0] = exe; files[1] = dll;
    for (k = 0; k < 2; k++) {
        HANDLE h = CreateFileW(files[k], GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        else if (GetLastError() == ERROR_SHARING_VIOLATION) return 1;
    }
    return 0;
}

int is_win10(void)
{
    HKEY k; int r = 0; DWORD t, sz = 4, v;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", 0, KEY_READ | (is_wow64() ? KEY_WOW64_64KEY : 0), &k) == ERROR_SUCCESS) {
        if (RegQueryValueExW(k, L"CurrentMajorVersionNumber", NULL, &t, (LPBYTE)&v, &sz) == ERROR_SUCCESS) r = 1;
        RegCloseKey(k);
    }
    return r;
}

void default_folder(int bits, wchar_t* out, size_t n)
{
    wchar_t base[MAX_PATH];
    if (bits == 64) { env_folder(L"ProgramW6432", base, MAX_PATH); if (!base[0]) env_folder(L"ProgramFiles", base, MAX_PATH); }
    else { env_folder(L"ProgramFiles(x86)", base, MAX_PATH); if (!base[0]) env_folder(L"ProgramFiles", base, MAX_PATH); }
    if (!base[0]) wcscpy(base, L"C:\\Program Files");
    join_path(out, n, base, L"Supermium");
}

/* ------------------------------------------------------------------ remembered state */

static void state_dir(wchar_t* out)
{
    out[0] = 0;
    if (g_state_dir_override[0]) { wcscpy(out, g_state_dir_override); return; }
    {
        wchar_t base[MAX_PATH];
        if (SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, base) == S_OK) join_path(out, MAX_PATH, base, L"SupermiumUpdater");
    }
}

static int read_text(const wchar_t* file, wchar_t* out, size_t n)
{
    HANDLE h = CreateFileW(file, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    char buf[2048]; DWORD got = 0; size_t i; char* b = buf;
    out[0] = 0;
    if (h == INVALID_HANDLE_VALUE) return 0;
    if (!ReadFile(h, buf, sizeof buf - 1, &got, NULL)) got = 0;
    CloseHandle(h);
    buf[got] = 0;
    if (got >= 3 && (unsigned char)b[0] == 0xEF && (unsigned char)b[1] == 0xBB && (unsigned char)b[2] == 0xBF) b += 3;
    utf8_to_wide(b, out, n);
    for (i = wcslen(out); i > 0 && (out[i - 1] == L'\r' || out[i - 1] == L'\n' || out[i - 1] == L' '); ) out[--i] = 0;
    return out[0] != 0;
}

static void write_text(const wchar_t* name, const wchar_t* text)
{
    wchar_t dir[MAX_PATH], file[MAX_PATH]; char buf[2048]; HANDLE h; DWORD put;
    state_dir(dir);
    if (!dir[0]) return;
    make_dirs(dir);
    join_path(file, MAX_PATH, dir, name);
    wide_to_utf8(text, buf, sizeof buf);
    h = CreateFileW(file, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    WriteFile(h, buf, (DWORD)strlen(buf), &put, NULL);
    CloseHandle(h);
}

/* "tag|version|path of chrome.exe" */
int load_state(const wchar_t* exe, char* out, size_t n)
{
    wchar_t dir[MAX_PATH], file[MAX_PATH], text[1024]; wchar_t* p1; wchar_t* p2;
    state_dir(dir);
    if (!dir[0]) return 0;
    join_path(file, MAX_PATH, dir, L"last.txt");
    if (!read_text(file, text, 1024)) return 0;
    p1 = wcschr(text, L'|');
    if (!p1) return 0;
    p2 = wcschr(p1 + 1, L'|');
    if (p2) { if (_wcsicmp(p2 + 1, exe) != 0) return 0; *p2 = 0; }
    wide_to_utf8(text, out, n);
    return 1;
}

void save_state(const Release* r, const wchar_t* exe)
{
    wchar_t text[1024], v[64], tag[128];
    ver_text(&r->version, v, 64);
    utf8_to_wide(r->tag, tag, 128);
    _snwprintf(text, 1023, L"%ls|%ls|%ls", tag, v, exe); text[1023] = 0;
    write_text(L"last.txt", text);
}

int load_saved_exe(wchar_t* out, size_t n)
{
    wchar_t dir[MAX_PATH], file[MAX_PATH];
    state_dir(dir);
    if (!dir[0]) { out[0] = 0; return 0; }
    join_path(file, MAX_PATH, dir, L"path.txt");
    return read_text(file, out, n);
}

void save_exe(const wchar_t* exe) { write_text(L"path.txt", exe); }

/* ------------------------------------------------------------------ downloads */

int create_download_folder(wchar_t* out, size_t n)
{
    wchar_t base[MAX_PATH], name[64]; LARGE_INTEGER qpc; PSECURITY_DESCRIPTOR sd = NULL; SECURITY_ATTRIBUTES sa; int ok;
    if (SHGetFolderPathW(NULL, CSIDL_COMMON_APPDATA, NULL, 0, base) != S_OK) GetTempPathW(MAX_PATH, base);
    QueryPerformanceCounter(&qpc);
    _snwprintf(name, 63, L"SupermiumUpdater-%08lx%08lx%08lx", (unsigned long)qpc.LowPart, (unsigned long)GetTickCount(), (unsigned long)GetCurrentProcessId()); name[63] = 0;
    join_path(out, n, base, name);
    memset(&sa, 0, sizeof sa); sa.nLength = sizeof sa;
    /* only administrators and the system may touch the installer that is about to run elevated */
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;OICI;GA;;;BA)(A;OICI;GA;;;SY)", SDDL_REVISION_1, &sd, NULL)) sa.lpSecurityDescriptor = sd;
    ok = CreateDirectoryW(out, sd ? &sa : NULL);
    if (sd) LocalFree(sd);
    return ok || dir_exists(out);
}

int sha256_file(const wchar_t* file, char hex[65])
{
    HANDLE h = CreateFileW(file, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    br_sha256_context c; unsigned char* buf; unsigned char out[32]; DWORD got; int i;
    if (h == INVALID_HANDLE_VALUE) return 0;
    buf = (unsigned char*)malloc(1 << 20);
    if (!buf) { CloseHandle(h); return 0; }
    br_sha256_init(&c);
    while (ReadFile(h, buf, 1 << 20, &got, NULL) && got) br_sha256_update(&c, buf, got);
    br_sha256_out(&c, out);
    CloseHandle(h); free(buf);
    for (i = 0; i < 32; i++) _snprintf(hex + i * 2, 3, "%02x", out[i]);
    hex[64] = 0;
    return 1;
}

/* ------------------------------------------------------------------ zip */

static unsigned rd16(const unsigned char* p) { return p[0] | (p[1] << 8); }
static unsigned rd32(const unsigned char* p) { return p[0] | (p[1] << 8) | ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24); }

static int seek_to(HANDLE h, unsigned __int64 pos)
{
    LARGE_INTEGER li; li.QuadPart = (LONGLONG)pos;
    return SetFilePointerEx(h, li, NULL, FILE_BEGIN);
}

static int read_exact(HANDLE h, void* buf, DWORD n)
{
    DWORD got = 0;
    return ReadFile(h, buf, n, &got, NULL) && got == n;
}

static int safe_zip_name(const char* name)
{
    const char* p = name;
    if (!*p || *p == '/' || *p == '\\' || strchr(name, ':')) return 0;
    while (*p) {
        const char* s = p; size_t l;
        while (*p && *p != '/' && *p != '\\') p++;
        l = (size_t)(p - s);
        if (l == 2 && s[0] == '.' && s[1] == '.') return 0;
        if (*p) p++;
    }
    return 1;
}

int unzip(const wchar_t* zip, const wchar_t* dest, char* err, size_t errlen)
{
    HANDLE h = CreateFileW(zip, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, NULL);
    LARGE_INTEGER fsz; unsigned char* tail = NULL; unsigned char* cd = NULL; unsigned char* inb = NULL; unsigned char* outb = NULL;
    unsigned entries = 0, cdsize = 0, cdoff = 0, i; DWORD tlen; int ok = 0; size_t pos = 0;
    err[0] = 0;
    if (h == INVALID_HANDLE_VALUE) { _snprintf(err, errlen - 1, "Cannot open the zip file."); return 0; }
    if (!GetFileSizeEx(h, &fsz) || fsz.QuadPart < 22) { _snprintf(err, errlen - 1, "The zip file is damaged."); goto done; }
    tlen = (DWORD)(fsz.QuadPart < 70000 ? fsz.QuadPart : 70000);
    tail = (unsigned char*)malloc(tlen);
    if (!tail || !seek_to(h, (unsigned __int64)(fsz.QuadPart - tlen)) || !read_exact(h, tail, tlen)) { _snprintf(err, errlen - 1, "Cannot read the zip file."); goto done; }
    {
        int e = -1, k;
        for (k = (int)tlen - 22; k >= 0; k--) if (rd32(tail + k) == 0x06054b50) { e = k; break; }
        if (e < 0) { _snprintf(err, errlen - 1, "The zip file is damaged (no directory)."); goto done; }
        entries = rd16(tail + e + 10); cdsize = rd32(tail + e + 12); cdoff = rd32(tail + e + 16);
        if (entries == 0xFFFF || cdoff == 0xFFFFFFFFu || cdsize == 0xFFFFFFFFu) { _snprintf(err, errlen - 1, "ZIP64 archives are not supported."); goto done; }
    }
    cd = (unsigned char*)malloc(cdsize ? cdsize : 1);
    inb = (unsigned char*)malloc(65536); outb = (unsigned char*)malloc(65536);
    if (!cd || !inb || !outb || !seek_to(h, cdoff) || !read_exact(h, cd, cdsize)) { _snprintf(err, errlen - 1, "Cannot read the zip directory."); goto done; }
    make_dirs(dest);
    for (i = 0; i < entries; i++) {
        unsigned flags, method, crc, csize, usize, nlen, elen, clen, lho; char name[1024]; wchar_t wname[1024], path[MAX_PATH * 2]; size_t k;
        unsigned char lh[30]; unsigned __int64 dataoff; HANDLE out = INVALID_HANDLE_VALUE; z_stream zs; int zinit = 0, zr = Z_OK; unsigned long c = 0; unsigned remaining;
        if (pos + 46 > cdsize || rd32(cd + pos) != 0x02014b50) { _snprintf(err, errlen - 1, "The zip directory is damaged."); goto done; }
        flags = rd16(cd + pos + 8); method = rd16(cd + pos + 10); crc = rd32(cd + pos + 16); csize = rd32(cd + pos + 20); usize = rd32(cd + pos + 24);
        nlen = rd16(cd + pos + 28); elen = rd16(cd + pos + 30); clen = rd16(cd + pos + 32); lho = rd32(cd + pos + 42);
        if (nlen == 0 || nlen >= sizeof name || pos + 46 + nlen > cdsize) { _snprintf(err, errlen - 1, "The zip directory is damaged."); goto done; }
        memcpy(name, cd + pos + 46, nlen); name[nlen] = 0;
        pos += 46 + (size_t)nlen + elen + clen;
        if (!safe_zip_name(name)) { _snprintf(err, errlen - 1, "The zip contains an unsafe file name. Nothing was installed."); goto done; }
        if (flags & 1) { _snprintf(err, errlen - 1, "The zip is encrypted."); goto done; }
        {   /* names are UTF-8 or plain ASCII in these archives */
            utf8_to_wide(name, wname, 1024);
            for (k = 0; wname[k]; k++) if (wname[k] == L'/') wname[k] = L'\\';
            join_path(path, MAX_PATH * 2, dest, wname);
            if (wcslen(path) >= MAX_PATH - 2) { _snprintf(err, errlen - 1, "A path inside the zip is too long."); goto done; }
        }
        if (name[nlen - 1] == '/') { make_dirs(path); continue; }
        {   /* parent folder */
            wchar_t par[MAX_PATH * 2]; parent_of(path, par, MAX_PATH * 2); make_dirs(par);
        }
        if (!seek_to(h, lho) || !read_exact(h, lh, 30) || rd32(lh) != 0x04034b50) { _snprintf(err, errlen - 1, "A zip entry is damaged."); goto done; }
        dataoff = (unsigned __int64)lho + 30 + rd16(lh + 26) + rd16(lh + 28);
        if (!seek_to(h, dataoff)) { _snprintf(err, errlen - 1, "A zip entry is damaged."); goto done; }
        out = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (out == INVALID_HANDLE_VALUE) { _snprintf(err, errlen - 1, "Cannot write %s (error %lu).", name, GetLastError()); goto done; }
        remaining = csize;
        if (method == 8) { memset(&zs, 0, sizeof zs); if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) { CloseHandle(out); _snprintf(err, errlen - 1, "Cannot start unpacking."); goto done; } zinit = 1; }
        else if (method != 0) { CloseHandle(out); _snprintf(err, errlen - 1, "Unsupported zip method %u.", method); goto done; }
        c = crc32(0L, Z_NULL, 0);
        while (remaining > 0 || (method == 8 && zr != Z_STREAM_END)) {
            DWORD chunk = remaining > 65536 ? 65536 : remaining, put;
            if (chunk) { if (!read_exact(h, inb, chunk)) { _snprintf(err, errlen - 1, "A zip entry is cut short."); if (zinit) inflateEnd(&zs); CloseHandle(out); goto done; } remaining -= chunk; }
            if (method == 0) {
                c = crc32(c, inb, chunk);
                if (!WriteFile(out, inb, chunk, &put, NULL) || put != chunk) { _snprintf(err, errlen - 1, "Cannot write %s (disk full?).", name); CloseHandle(out); goto done; }
            } else {
                zs.next_in = inb; zs.avail_in = chunk;
                do {
                    zs.next_out = outb; zs.avail_out = 65536;
                    zr = inflate(&zs, Z_NO_FLUSH);
                    if (zr != Z_OK && zr != Z_STREAM_END && zr != Z_BUF_ERROR) { _snprintf(err, errlen - 1, "Cannot unpack %s.", name); inflateEnd(&zs); CloseHandle(out); goto done; }
                    {
                        DWORD have = 65536 - zs.avail_out;
                        if (have) {
                            c = crc32(c, outb, have);
                            if (!WriteFile(out, outb, have, &put, NULL) || put != have) { _snprintf(err, errlen - 1, "Cannot write %s (disk full?).", name); inflateEnd(&zs); CloseHandle(out); goto done; }
                        }
                    }
                } while (zs.avail_in > 0 && zr != Z_STREAM_END);
                if (zr != Z_STREAM_END && remaining == 0) { _snprintf(err, errlen - 1, "%s is cut short.", name); inflateEnd(&zs); CloseHandle(out); goto done; }
            }
        }
        if (zinit) { if (zs.total_out != usize) { _snprintf(err, errlen - 1, "%s has the wrong size.", name); inflateEnd(&zs); CloseHandle(out); goto done; } inflateEnd(&zs); }
        CloseHandle(out);
        if ((unsigned)c != crc) { _snprintf(err, errlen - 1, "%s is damaged (checksum).", name); goto done; }
    }
    ok = 1;
done:
    err[errlen - 1] = 0;
    CloseHandle(h); free(tail); free(cd); free(inb); free(outb);
    return ok;
}

static int move_item(const wchar_t* from, const wchar_t* to)
{
    return MoveFileExW(from, to, MOVEFILE_WRITE_THROUGH);
}

/* Portable update: only what is in the new zip is replaced. The profile and other files stay,
   and the old files are kept in updater-backup. */
int update_from_zip(const wchar_t* zip, const wchar_t* target, char* err, size_t errlen)
{
    wchar_t staging[MAX_PATH * 2], backup[MAX_PATH * 2], source[MAX_PATH * 2], tmp[MAX_PATH * 2];
    wchar_t** queue; int qn = 0, qh = 0, found = 0, ok = 0;
    wchar_t** replaced = NULL; wchar_t** added = NULL; int nrep = 0, nadd = 0, i; WIN32_FIND_DATAW fd; HANDLE h; wchar_t pat[MAX_PATH * 2];
    err[0] = 0;
    join_path(staging, MAX_PATH * 2, target, L"updater-new");
    join_path(backup, MAX_PATH * 2, target, L"updater-backup");
    delete_tree(staging);
    if (!unzip(zip, staging, err, errlen)) { delete_tree(staging); return 0; }

    queue = (wchar_t**)calloc(2048, sizeof(wchar_t*));
    replaced = (wchar_t**)calloc(4096, sizeof(wchar_t*)); added = (wchar_t**)calloc(4096, sizeof(wchar_t*));
    if (!queue || !replaced || !added) { _snprintf(err, errlen - 1, "Out of memory."); goto cleanup; }
    queue[qn++] = _wcsdup(staging);
    while (qh < qn && !found) {
        wchar_t* folder = queue[qh++];
        join_path(tmp, MAX_PATH * 2, folder, L"chrome.exe");
        if (file_exists(tmp)) { wcscpy(source, folder); found = 1; break; }
        join_path(pat, MAX_PATH * 2, folder, L"*");
        h = FindFirstFileW(pat, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L"..") && qn < 2048) {
                    join_path(tmp, MAX_PATH * 2, folder, fd.cFileName); queue[qn++] = _wcsdup(tmp);
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    if (!found) { _snprintf(err, errlen - 1, "There is no chrome.exe in the downloaded zip. Nothing was changed."); goto cleanup; }

    delete_tree(backup);
    make_dirs(backup);
    join_path(pat, MAX_PATH * 2, source, L"*");
    h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) { _snprintf(err, errlen - 1, "The zip is empty."); goto cleanup; }
    {
        int failed = 0;
        do {
            wchar_t from[MAX_PATH * 2], dest[MAX_PATH * 2], bk[MAX_PATH * 2];
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..") || !_wcsicmp(fd.cFileName, L"User Data")) continue;
            if (nadd >= 4096) { failed = 1; _snprintf(err, errlen - 1, "Too many files."); break; }
            if (g_before_move && g_before_move(fd.cFileName)) { failed = 1; _snprintf(err, errlen - 1, "Forced failure."); break; }
            join_path(from, MAX_PATH * 2, source, fd.cFileName);
            join_path(dest, MAX_PATH * 2, target, fd.cFileName);
            join_path(bk, MAX_PATH * 2, backup, fd.cFileName);
            if (file_exists(dest) || dir_exists(dest)) {
                if (!move_item(dest, bk)) { failed = 1; _snprintf(err, errlen - 1, "Cannot replace %ls (error %lu). Is Supermium still running?", fd.cFileName, GetLastError()); break; }
                replaced[nrep++] = _wcsdup(fd.cFileName);
            }
            if (!move_item(from, dest)) { failed = 1; _snprintf(err, errlen - 1, "Cannot write %ls (error %lu).", fd.cFileName, GetLastError()); added[nadd++] = NULL; break; }
            added[nadd++] = _wcsdup(fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        if (failed) {
            if (!err[0]) _snprintf(err, errlen - 1, "Update failed.");
            for (i = 0; i < nadd; i++) if (added[i]) {
                wchar_t a[MAX_PATH * 2], b[MAX_PATH * 2];
                join_path(a, MAX_PATH * 2, target, added[i]); join_path(b, MAX_PATH * 2, source, added[i]); move_item(a, b);
            }
            for (i = 0; i < nrep; i++) {
                wchar_t a[MAX_PATH * 2], b[MAX_PATH * 2];
                join_path(a, MAX_PATH * 2, backup, replaced[i]); join_path(b, MAX_PATH * 2, target, replaced[i]); move_item(a, b);
            }
            goto cleanup;
        }
    }
    ok = 1;
cleanup:
    for (i = 0; i < qn; i++) free(queue[i]);
    for (i = 0; i < nrep; i++) free(replaced[i]);
    for (i = 0; i < nadd; i++) free(added[i]);
    free(queue); free(replaced); free(added);
    delete_tree(staging);
    err[errlen - 1] = 0;
    return ok;
}
