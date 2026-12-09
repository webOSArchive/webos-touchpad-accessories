/*
 * hidj.c -- keep /var/hid.j readable by PmBtEngine.
 *
 * PmBtEngine stores one JSON line per paired HID device in /var/hid.j and, at
 * every Bluetooth start, reads it back with fgets(buf, 1024, f)
 * (PmBtHidhIpcGetDevicInfo / PmBtHidhIpcGetNumberOfDevices).  A line of 1024+
 * bytes is cut in half, PmBtJsonCreate fails ("Faild to open json"), and the
 * stack forgets the device: it will not accept a reconnect, so the pad has to
 * be removed and re-paired every time.  The line is long when the device's HID
 * descriptor is long -- the DS4 v2's 453-byte one makes a 1033-byte line.
 *
 * We interpose fopen() for exactly "/var/hid.j" opened for reading.  If any
 * line would not fit, PmBtEngine is handed a private copy in which each
 * over-long record has its descriptor emptied ("length":0,"descriptor":"");
 * every other field is kept.  The file on disk is not modified, and a file
 * with no over-long line is opened untouched.
 *
 * Losing the stored descriptor costs nothing: the stack's own read-back of it
 * is lossy anyway (see the recovery-ladder comment in shim.c), so on reconnect
 * the shim already rebuilds the descriptor from /var/btshim.d/ or its built-in
 * table rather than trusting these bytes.
 */
#define _GNU_SOURCE
#include "log.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define HIDJ_PATH     "/var/hid.j"
#define HIDJ_LINE_MAX 1022            /* fgets(…,1024) holds 1022 chars + '\n' */
#define HIDJ_FILE_MAX (64 * 1024)

typedef FILE *(*fopen_fn)(const char *, const char *);

static fopen_fn real_fopen_fn(void)
{
    static fopen_fn fn;
    if (!fn) fn = (fopen_fn)dlsym(RTLD_NEXT, "fopen");
    return fn;
}

/* Empty the descriptor of one record line in place (line is NUL-terminated,
 * without its '\n').  Returns 1 if shortened. */
static int shrink_record(char *line)
{
    static const char LKEY[] = "\"length\":";
    static const char DKEY[] = "\"descriptor\":\"";
    char *l = strstr(line, LKEY), *d = strstr(line, DKEY), *dend, *lend;

    if (!l || !d) return 0;
    d += sizeof(DKEY) - 1;
    dend = strchr(d, '"');
    if (!dend) return 0;
    /* descriptor value -> "" */
    memmove(d, dend, strlen(dend) + 1);
    /* length value -> 0 (the length key precedes the descriptor; recompute) */
    l = strstr(line, LKEY);
    l += sizeof(LKEY) - 1;
    lend = l;
    while (*lend >= '0' && *lend <= '9') lend++;
    if (lend == l) return 1;
    *l = '0';
    memmove(l + 1, lend, strlen(lend) + 1);
    return 1;
}

static FILE *open_sanitised(FILE *in)
{
    static char buf[HIDJ_FILE_MAX + 1];
    char tmp[64];
    size_t n;
    char *line, *next;
    int shrunk = 0, toolong = 0;
    FILE *out;

    n = fread(buf, 1, HIDJ_FILE_MAX, in);
    if (n >= HIDJ_FILE_MAX) return NULL;   /* implausibly large: leave alone */
    buf[n] = 0;

    for (line = buf; *line; line = next) {
        char *nl = strchr(line, '\n');
        next = nl ? nl + 1 : line + strlen(line);
        if ((size_t)(next - line) - (nl ? 1 : 0) > HIDJ_LINE_MAX) { toolong = 1; break; }
    }
    if (!toolong) return NULL;

    snprintf(tmp, sizeof(tmp), "/tmp/btshim-hid.j.%d", (int)getpid());
    out = real_fopen_fn()(tmp, "w+");
    if (!out) return NULL;
    unlink(tmp);                      /* anonymous once open */

    for (line = buf; *line; line = next) {
        char *nl = strchr(line, '\n');
        next = nl ? nl + 1 : line + strlen(line);
        if (nl) *nl = 0;
        if (strlen(line) > HIDJ_LINE_MAX && shrink_record(line)) shrunk++;
        fputs(line, out);
        if (nl) fputc('\n', out);
    }
    rewind(out);
    shim_log("hid.j: %d record(s) too long for PmBtEngine's 1024-byte reader "
             "-> served with the stored descriptor emptied", shrunk);
    return out;
}

__attribute__((visibility("default")))
FILE *fopen(const char *path, const char *mode)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    fopen_fn rf = real_fopen_fn();
    FILE *f, *s;

    if (!rf) return NULL;
    f = rf(path, mode);
    if (!f || !path || strcmp(path, HIDJ_PATH) != 0 ||
        !mode || mode[0] != 'r' || strchr(mode, '+'))
        return f;

    pthread_mutex_lock(&lock);
    s = open_sanitised(f);
    pthread_mutex_unlock(&lock);
    if (!s) { rewind(f); return f; }
    fclose(f);
    return s;
}
