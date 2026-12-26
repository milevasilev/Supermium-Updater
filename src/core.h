/* Unofficial Updater for Supermium - core logic (no user interface). Targets Windows XP and newer. */
#ifndef CORE_H
#define CORE_H
#include <windows.h>
#include <stddef.h>

typedef struct { unsigned v[4]; } Ver;
int  ver_cmp(const Ver* a, const Ver* b);
void ver_text(const Ver* v, wchar_t* out, size_t n);
int  parse_version_text(const char* s, Ver* out);

typedef struct { char name[160]; char url[1024]; char sha256[65]; unsigned __int64 size; } Asset;
#define MAX_ASSETS 40
typedef struct { char tag[96]; Ver version; int count; Asset assets[MAX_ASSETS]; } Release;
int  parse_release(const char* json, size_t len, Release* out, char* err, size_t errlen);
const Asset* select_setup(const Release* r, int bits, int win10);
const Asset* select_zip(const Release* r, int bits);

typedef enum { ST_NOT_INSTALLED, ST_UPDATE, ST_UP_TO_DATE, ST_SAME, ST_NEWER } State;
/* saved is "tag|version" or NULL */
State decide(const Ver* installed, const Ver* latest, const char* tag, const char* saved);

typedef struct { wchar_t exe[MAX_PATH]; Ver version; int registered; int bits; } Installed;

/* ---- file system helpers ---- */
int  dir_exists(const wchar_t* p);
int  file_exists(const wchar_t* p);
void join_path(wchar_t* out, size_t n, const wchar_t* a, const wchar_t* b);
int  delete_tree(const wchar_t* dir);
int  make_dirs(const wchar_t* dir);

/* ---- installed copies ---- */
int  exe_bits(const wchar_t* exe);
int  read_exe(const wchar_t* exe, wchar_t (*registered)[MAX_PATH], int nreg, Installed* out);
int  registered_folders(wchar_t (*out)[MAX_PATH], int max);
int  find_installed(Installed* out);
int  is_supermium(const wchar_t* exe);
typedef int (*SearchProgress)(const wchar_t* folder, void* ctx);
int  search_roots(const wchar_t** roots, int nroots, int seconds, wchar_t (*found)[MAX_PATH], int max, SearchProgress cb, void* ctx);
int  list_drive_roots(const wchar_t** roots, wchar_t* storage, int max);
int  newest_of(wchar_t (*exes)[MAX_PATH], int n, Installed* out);
int  is_running(const wchar_t* exe);
int  safe_to_replace(const wchar_t* folder);
int  is_win10(void);
void default_folder(int bits, wchar_t* out, size_t n);

/* ---- remembered state ---- */
int  load_state(const wchar_t* exe, char* out, size_t n);
void save_state(const Release* r, const wchar_t* exe);
int  load_saved_exe(wchar_t* out, size_t n);
void save_exe(const wchar_t* exe);
extern wchar_t g_state_dir_override[MAX_PATH]; /* tests only */

/* ---- downloads ---- */
int  create_download_folder(wchar_t* out, size_t n);
int  sha256_file(const wchar_t* file, char hex[65]);

/* ---- zip ---- */
int  unzip(const wchar_t* zip, const wchar_t* dest, char* err, size_t errlen);
extern int (*g_before_move)(const wchar_t* name); /* tests only: return nonzero to simulate a failure */
int  update_from_zip(const wchar_t* zip, const wchar_t* target, char* err, size_t errlen);

/* ---- conversion ---- */
void utf8_to_wide(const char* s, wchar_t* out, size_t n);
#endif
