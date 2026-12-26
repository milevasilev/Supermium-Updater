#include <winsock2.h>
#include <ws2tcpip.h>
#include "net.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

HttpConfig g_http = { NULL, 0, NULL };

int github_host_allowed(const char* host)
{
    size_t n = strlen(host);
    static const char* ok[] = { "github.com", "githubusercontent.com", NULL };
    int i;
    for (i = 0; ok[i]; i++) {
        size_t l = strlen(ok[i]);
        if (n == l && _stricmp(host, ok[i]) == 0) return 1;
        if (n > l && host[n - l - 1] == '.' && _stricmp(host + n - l, ok[i]) == 0) return 1;
    }
    return 0;
}

typedef struct {
    SOCKET sock;
    br_ssl_client_context cc;
    br_x509_minimal_context xc;
    br_sslio_context ioc;
    unsigned char iobuf[BR_SSL_BUFSIZE_BIDI];
    unsigned char in[16384]; size_t inpos, inlen;
    int eof; int tls_error;
} Conn;

static int sock_read(void* ctx, unsigned char* buf, size_t len)
{
    int n = recv(((Conn*)ctx)->sock, (char*)buf, (int)len, 0);
    return n <= 0 ? -1 : n;
}

static int sock_write(void* ctx, const unsigned char* buf, size_t len)
{
    int n = send(((Conn*)ctx)->sock, (const char*)buf, (int)len, 0);
    return n <= 0 ? -1 : n;
}

static const char* tls_error_text(int e)
{
    switch (e) {
    case BR_ERR_X509_EXPIRED: return "the server certificate is expired or not valid yet. Check the date and time of this PC.";
    case BR_ERR_X509_NOT_TRUSTED: case BR_ERR_X509_BAD_SERVER_NAME: return "the server certificate is not trusted.";
    case BR_ERR_X509_INVALID_VALUE: case BR_ERR_X509_TRUNCATED: case BR_ERR_X509_EMPTY_CHAIN: return "the server certificate could not be checked.";
    case BR_ERR_IO: return "the connection was closed unexpectedly.";
    default: return "secure connection failed.";
    }
}

/* refill the receive buffer; returns 0 at end of data, -1 on error */
static int fill(Conn* c)
{
    int n;
    if (c->eof) return 0;
    n = br_sslio_read(&c->ioc, c->in, sizeof c->in);
    if (n > 0) { c->inpos = 0; c->inlen = (size_t)n; return 1; }
    {
        int e = br_ssl_engine_last_error(&c->cc.eng);
        c->eof = 1;
        if (e == BR_ERR_OK || e == BR_ERR_IO) { c->tls_error = e; return 0; }
        c->tls_error = e;
        return -1;
    }
}

static int get_byte(Conn* c)
{
    if (c->inpos >= c->inlen) { int r = fill(c); if (r <= 0) return r == 0 ? -1 : -2; }
    return c->in[c->inpos++];
}

typedef struct {
    unsigned char* mem; size_t len, cap, max; HANDLE file;
    unsigned __int64 total, got; HttpProgress cb; void* ctx; int cancelled;
} Sink;

static int sink_write(Sink* s, const unsigned char* d, size_t n)
{
    if (s->file != INVALID_HANDLE_VALUE) {
        DWORD put;
        while (n > 0) {
            DWORD chunk = n > (1u << 20) ? (1u << 20) : (DWORD)n;
            if (!WriteFile(s->file, d, chunk, &put, NULL) || put != chunk) return 0;
            d += chunk; n -= chunk;
        }
    } else {
        if (s->len + n > s->max) return 0;
        if (s->len + n + 1 > s->cap) {
            size_t nc = s->cap ? s->cap * 2 : 65536; unsigned char* nm;
            while (nc < s->len + n + 1) nc *= 2;
            nm = (unsigned char*)realloc(s->mem, nc);
            if (!nm) return 0;
            s->mem = nm; s->cap = nc;
        }
        memcpy(s->mem + s->len, d, n); s->len += n; s->mem[s->len] = 0;
    }
    return 1;
}

static void set_err(char* err, size_t n, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf(err, n - 1, fmt, ap);
    va_end(ap);
    err[n - 1] = 0;
}

static int parse_url(const char* url, char* host, size_t hn, unsigned short* port, char* path, size_t pn)
{
    const char* p; const char* he; size_t l;
    if (_strnicmp(url, "https://", 8) != 0) return 0;
    p = url + 8;
    he = p; while (*he && *he != '/' && *he != ':' && *he != '?' && *he != '#') he++;
    l = (size_t)(he - p);
    if (l == 0 || l >= hn) return 0;
    memcpy(host, p, l); host[l] = 0;
    *port = 443;
    if (*he == ':') { *port = (unsigned short)atoi(he + 1); while (*he && *he != '/') he++; if (*port == 0) return 0; }
    if (*he == 0) strcpy(path, "/");
    else { if (strlen(he) >= pn) return 0; strcpy(path, he); }
    return 1;
}

static int connect_to(const char* host, unsigned short port, SOCKET* out, char* err, size_t en)
{
    struct addrinfo hints, *res = NULL, *a; char ps[8]; DWORD tmo = 30000;
    memset(&hints, 0, sizeof hints); hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM;
    _snprintf(ps, 7, "%u", port); ps[7] = 0;
    if (getaddrinfo(host, ps, &hints, &res) != 0) { set_err(err, en, "Cannot find %s. Check the internet connection.", host); return 0; }
    for (a = res; a; a = a->ai_next) {
        SOCKET s = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (s == INVALID_SOCKET) continue;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tmo, sizeof tmo);
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tmo, sizeof tmo);
        if (connect(s, a->ai_addr, (int)a->ai_addrlen) == 0) { *out = s; freeaddrinfo(res); return 1; }
        closesocket(s);
    }
    freeaddrinfo(res);
    set_err(err, en, "Cannot connect to %s. Check the internet connection.", host);
    return 0;
}

static int header_is(const char* line, const char* name)
{
    size_t n = strlen(name);
    return _strnicmp(line, name, n) == 0 && line[n] == ':';
}

/* one request; returns 1 done, 2 redirect (location filled), 0 error */
static int one_request(const char* host, unsigned short port, const char* path, Sink* sink, char* location, size_t ln, char* err, size_t en)
{
    Conn* c = (Conn*)calloc(1, sizeof(Conn)); char req[4608]; char line[4300]; int status = 0, result = 0;
    int chunked = 0, have_len = 0, ch; unsigned __int64 clen = 0; size_t ll; int first = 1;
    if (!c) { set_err(err, en, "Out of memory."); return 0; }
    c->sock = INVALID_SOCKET;
    if (!connect_to(host, port, &c->sock, err, en)) goto out;

    br_ssl_client_init_full(&c->cc, &c->xc, g_http.anchors, g_http.nanchors);
    br_ssl_engine_set_versions(&c->cc.eng, BR_TLS12, BR_TLS12);
    br_ssl_engine_set_buffer(&c->cc.eng, c->iobuf, sizeof c->iobuf, 1);
    br_ssl_client_reset(&c->cc, host, 0);
    br_sslio_init(&c->ioc, &c->cc.eng, sock_read, c, sock_write, c);

    if (port == 443) _snprintf(req, sizeof req - 1, "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: Unofficial-Supermium-Updater\r\nAccept: */*\r\nAccept-Encoding: identity\r\nConnection: close\r\n\r\n", path, host);
    else _snprintf(req, sizeof req - 1, "GET %s HTTP/1.1\r\nHost: %s:%u\r\nUser-Agent: Unofficial-Supermium-Updater\r\nAccept: */*\r\nAccept-Encoding: identity\r\nConnection: close\r\n\r\n", path, host, port);
    req[sizeof req - 1] = 0;
    if (br_sslio_write_all(&c->ioc, req, strlen(req)) < 0 || br_sslio_flush(&c->ioc) < 0) {
        set_err(err, en, "Secure connection to %s failed: %s", host, tls_error_text(br_ssl_engine_last_error(&c->cc.eng)));
        goto out;
    }

    /* status line and headers */
    for (;;) {
        ll = 0;
        for (;;) {
            ch = get_byte(c);
            if (ch == -2) { set_err(err, en, "Secure connection to %s failed: %s", host, tls_error_text(c->tls_error)); goto out; }
            if (ch < 0) { set_err(err, en, "The server closed the connection early."); goto out; }
            if (ch == '\n') break;
            if (ch != '\r' && ll < sizeof line - 1) line[ll++] = (char)ch;
        }
        line[ll] = 0;
        if (first) {
            first = 0;
            if (_strnicmp(line, "HTTP/1.", 7) != 0) { set_err(err, en, "The server answered in an unexpected way."); goto out; }
            status = atoi(line + 9);
            continue;
        }
        if (ll == 0) break;
        if (header_is(line, "Content-Length")) { clen = (unsigned __int64)_strtoui64(line + 15, NULL, 10); have_len = 1; }
        else if (header_is(line, "Transfer-Encoding")) { if (strstr(line + 18, "chunked") || strstr(line + 18, "Chunked")) chunked = 1; }
        else if (header_is(line, "Location")) { const char* v = line + 9; while (*v == ' ') v++; if (strlen(v) < ln) strcpy(location, v); else location[0] = 0; }
    }

    if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) { result = 2; goto out; }
    if (status != 200) { set_err(err, en, "The server answered with error %d.", status); goto out; }

    sink->total = have_len ? clen : 0;
    if (chunked) {
        for (;;) {
            unsigned __int64 size = 0; int digits = 0;
            ll = 0;
            for (;;) { ch = get_byte(c); if (ch < 0) { set_err(err, en, "The download was cut short."); goto out; } if (ch == '\n') break; if (ll < sizeof line - 1 && ch != '\r') line[ll++] = (char)ch; }
            line[ll] = 0;
            { const char* p = line; while (isxdigit((unsigned char)*p)) { size = size * 16 + (unsigned)(isdigit((unsigned char)*p) ? *p - '0' : (tolower(*p) - 'a' + 10)); p++; digits++; } }
            if (!digits) { set_err(err, en, "The server sent something unexpected."); goto out; }
            if (size == 0) break;
            while (size > 0) {
                size_t take;
                if (c->inpos >= c->inlen) { int r = fill(c); if (r <= 0) { set_err(err, en, "The download was cut short."); goto out; } }
                take = c->inlen - c->inpos; if ((unsigned __int64)take > size) take = (size_t)size;
                if (!sink_write(sink, c->in + c->inpos, take)) { set_err(err, en, "Cannot store the download (disk full or too large)."); goto out; }
                c->inpos += take; size -= take; sink->got += take;
                if (sink->cb && sink->cb(sink->got, sink->total, sink->ctx)) { sink->cancelled = 1; set_err(err, en, "Cancelled."); goto out; }
            }
            get_byte(c); get_byte(c); /* CRLF after the chunk */
        }
        result = 1;
    } else {
        for (;;) {
            size_t take;
            if (have_len && sink->got >= clen) { result = 1; break; }
            if (c->inpos >= c->inlen) {
                int r = fill(c);
                if (r < 0) { set_err(err, en, "Secure connection to %s failed: %s", host, tls_error_text(c->tls_error)); goto out; }
                if (r == 0) { if (have_len) { set_err(err, en, "The download was cut short."); goto out; } result = 1; break; }
            }
            take = c->inlen - c->inpos;
            if (have_len && (unsigned __int64)take > clen - sink->got) take = (size_t)(clen - sink->got);
            if (!sink_write(sink, c->in + c->inpos, take)) { set_err(err, en, "Cannot store the download (disk full or too large)."); goto out; }
            c->inpos += take; sink->got += take;
            if (sink->cb && sink->cb(sink->got, sink->total, sink->ctx)) { sink->cancelled = 1; set_err(err, en, "Cancelled."); goto out; }
        }
    }
out:
    if (c->sock != INVALID_SOCKET) closesocket(c->sock);
    free(c);
    return result;
}

int http_get(const char* url0, unsigned char** mem, size_t* memlen, size_t maxmem, const wchar_t* file,
             HttpProgress cb, void* ctx, char* err, size_t errlen)
{
    char url[4300], host[256], path[4300], loc[4300]; unsigned short port; int hop, r; Sink sink; WSADATA wsa;
    if (mem) { *mem = NULL; *memlen = 0; }
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { set_err(err, errlen, "Network is not available."); return 0; }
    strncpy(url, url0, sizeof url - 1); url[sizeof url - 1] = 0;
    for (hop = 0; hop < 7; hop++) {
        if (!parse_url(url, host, sizeof host, &port, path, sizeof path)) { set_err(err, errlen, "Only https addresses are allowed."); WSACleanup(); return 0; }
        if (g_http.host_allowed && !g_http.host_allowed(host)) { set_err(err, errlen, "Refused to connect to %s.", host); WSACleanup(); return 0; }
        memset(&sink, 0, sizeof sink);
        sink.file = INVALID_HANDLE_VALUE; sink.max = maxmem; sink.cb = cb; sink.ctx = ctx;
        if (file) {
            sink.file = CreateFileW(file, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (sink.file == INVALID_HANDLE_VALUE) { set_err(err, errlen, "Cannot create the download file (error %lu).", GetLastError()); WSACleanup(); return 0; }
        }
        loc[0] = 0;
        r = one_request(host, port, path, &sink, loc, sizeof loc, err, errlen);
        if (sink.file != INVALID_HANDLE_VALUE) CloseHandle(sink.file);
        if (r == 1) { if (mem) { *mem = sink.mem; *memlen = sink.len; } WSACleanup(); return 1; }
        free(sink.mem);
        if (r != 2) { if (file) DeleteFileW(file); WSACleanup(); return 0; }
        if (!loc[0]) { set_err(err, errlen, "The server sent a bad redirect."); WSACleanup(); return 0; }
        if (loc[0] == '/') {
            char tmp[4300];
            if (port == 443) _snprintf(tmp, sizeof tmp - 1, "https://%s%s", host, loc); else _snprintf(tmp, sizeof tmp - 1, "https://%s:%u%s", host, port, loc);
            tmp[sizeof tmp - 1] = 0; strcpy(url, tmp);
        }
        else strcpy(url, loc);
    }
    set_err(err, errlen, "Too many redirects.");
    WSACleanup();
    return 0;
}
