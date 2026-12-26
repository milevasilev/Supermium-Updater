/* HTTPS download using BearSSL (Windows XP has no TLS 1.2, which GitHub requires). */
#ifndef NET_H
#define NET_H
#include <windows.h>
#include <stddef.h>
#include "bearssl.h"

typedef int (*HttpProgress)(unsigned __int64 got, unsigned __int64 total, void* ctx); /* return nonzero to cancel */

typedef struct {
    const br_x509_trust_anchor* anchors; size_t nanchors;
    int (*host_allowed)(const char* host);
} HttpConfig;
extern HttpConfig g_http;

/* Downloads url into memory (mem, memlen; caller frees mem; limited to maxmem bytes) or into a file.
   Follows redirects to allowed hosts only. Returns 1 on success; err holds a readable message otherwise. */
int http_get(const char* url, unsigned char** mem, size_t* memlen, size_t maxmem, const wchar_t* file,
             HttpProgress cb, void* ctx, char* err, size_t errlen);

int github_host_allowed(const char* host);
extern const br_x509_trust_anchor* const g_default_anchors; /* Mozilla roots, built into the program */
extern const size_t g_default_anchor_count;
#endif
