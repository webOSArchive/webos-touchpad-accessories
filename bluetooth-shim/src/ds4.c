#define _GNU_SOURCE
#include "ds4.h"
#include "log.h"
#include <dlfcn.h>
#include <string.h>

/* Report 0x01 ("simple" BT mode) and report 0x11 ("full" mode).  Both carry the
 * USB-layout fields: LX LY RX RY | hat(4) + 14 buttons + 6-bit counter | L2 R2.
 * Report 0x11 has two extra bytes (flags) before LX; the rest of its 77-byte
 * payload (timestamp, IMU, touch, battery) is left undeclared -- the parser and
 * emitter only need the declared bits to fit. */
#define DS4_FIELDS                                                            \
    0x05,0x01,                                                                \
    0x09,0x30, 0x09,0x31, 0x09,0x32, 0x09,0x35,                               \
    0x15,0x00, 0x26,0xFF,0x00, 0x75,0x08, 0x95,0x04, 0x81,0x02,               \
    0x09,0x39, 0x15,0x00, 0x25,0x07, 0x35,0x00, 0x46,0x3B,0x01, 0x65,0x14,    \
    0x75,0x04, 0x95,0x01, 0x81,0x42, 0x65,0x00,                               \
    0x05,0x09, 0x19,0x01, 0x29,0x0E,                                          \
    0x15,0x00, 0x25,0x01, 0x75,0x01, 0x95,0x0E, 0x81,0x02,                    \
    0x06,0x00,0xFF, 0x09,0x20, 0x75,0x06, 0x95,0x01, 0x15,0x00, 0x25,0x7F,    \
    0x81,0x02,                                                                \
    0x05,0x01, 0x09,0x33, 0x09,0x34,                                          \
    0x15,0x00, 0x26,0xFF,0x00, 0x75,0x08, 0x95,0x02, 0x81,0x02

static const uint8_t DS4_DUAL[] = {
    0x05,0x01, 0x09,0x05, 0xA1,0x01,
    0x85,0x01,
    DS4_FIELDS,
    0x85,0x11,
    0x75,0x08, 0x95,0x02, 0x81,0x01,          /* 2 flag bytes: constant pad */
    DS4_FIELDS,
    0xC0
};

int ds4_match(uint16_t vid, uint16_t pid)
{
    return vid == 0x054c && (pid == 0x05c4 || pid == 0x09cc);
}

int ds4_profile(struct hid_profile *prof)
{
    struct hid_profile p;
    memset(&p, 0, sizeof(p));
    if (hid_parse(DS4_DUAL, (int)sizeof(DS4_DUAL), &p) != 0 || !p.is_gamepad)
        return -1;
    *prof = p;
    return 0;
}

void ds4_init(struct ds4_state *s, int handle)
{
    memset(s, 0, sizeof(*s));
    s->active = 1;
    s->handle = handle;
}

/* ---- output report 0x11 ---- */

static uint32_t crc32_update(uint32_t crc, const uint8_t *p, int n)
{
    int k;
    while (n--) {
        crc ^= *p++;
        for (k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return crc;
}

/* libPmBtBsaif exports these; resolved lazily, in-process (PmBtEngine) */
typedef void *(*pmalloc_fn)(unsigned size, unsigned line, const char *file);
typedef void *(*datareq_fn)(uint8_t dev, uint8_t type, uint16_t len, void *data);
typedef void  (*putmsg_fn)(uint16_t q, uint16_t ev, void *msg);

#define HIDH_PRIM        0x11f    /* CSR_BT_HIDH_PRIM, as PmBtBsaifHidhSendReport uses */
#define HID_REPORT_OUT   2
#define DS4_OUT_LEN      78       /* report id + 73 bytes + crc32 */

static int ds4_send_rate(int handle, int interval_ms)
{
    static pmalloc_fn pmalloc;
    static datareq_fn datareq;
    static putmsg_fn  putmsg;
    static uint16_t  *queue;
    static int resolved;
    uint8_t r[DS4_OUT_LEN];
    uint8_t *buf;
    uint32_t crc;
    uint8_t hdr = 0xA2;           /* HIDP DATA|OUTPUT -- part of the CRC */
    void *msg;

    if (!resolved) {
        resolved = 1;
        pmalloc = (pmalloc_fn)dlsym(RTLD_DEFAULT, "CsrPmallocStringLog");
        datareq = (datareq_fn)dlsym(RTLD_DEFAULT, "CsrBtHidhDataReq_struct");
        putmsg  = (putmsg_fn) dlsym(RTLD_DEFAULT, "CsrPutMessage");
        queue   = (uint16_t *)dlsym(RTLD_DEFAULT, "CSR_BT_HIDH_IFACEQUEUE");
    }
    if (!pmalloc || !datareq || !putmsg || !queue) {
        shim_log("ds4: HIDH send API not found (pmalloc=%p datareq=%p put=%p q=%p)",
                 (void *)pmalloc, (void *)datareq, (void *)putmsg, (void *)queue);
        return -1;
    }

    memset(r, 0, sizeof(r));
    r[0] = 0x11;
    r[1] = (uint8_t)(0xC0 | (interval_ms & 0x3f));   /* HID + CRC | interval */
    r[3] = 0x02;                  /* flags: set lightbar (no rumble, no flash) */
    r[8] = 0x00; r[9] = 0x00; r[10] = 0x40;          /* dim blue = "throttled" */
    crc = crc32_update(0xFFFFFFFFu, &hdr, 1);
    crc = ~crc32_update(crc, r, DS4_OUT_LEN - 4);
    r[74] = (uint8_t)crc; r[75] = (uint8_t)(crc >> 8);
    r[76] = (uint8_t)(crc >> 16); r[77] = (uint8_t)(crc >> 24);

    /* the stack owns (and frees) the buffer; byte 0 is the HIDP header slot,
     * as in Palm's own PmBtBsaifHidhSendReport */
    buf = (uint8_t *)pmalloc(DS4_OUT_LEN + 1, __LINE__, "ds4.c");
    if (!buf) return -1;
    buf[0] = 0;
    memcpy(buf + 1, r, DS4_OUT_LEN);
    msg = datareq((uint8_t)handle, HID_REPORT_OUT, DS4_OUT_LEN + 1, buf);
    if (!msg) return -1;
    putmsg(*queue, HIDH_PRIM, msg);
    return 0;
}

void ds4_on_report(struct ds4_state *s)
{
    struct timeval now;
    long ms;

    if (!s->active || s->gave_up) return;
    gettimeofday(&now, NULL);
    if (s->win_start.tv_sec == 0) { s->win_start = now; s->win_count = 0; }
    s->win_count++;
    ms = (now.tv_sec - s->win_start.tv_sec) * 1000L +
         (now.tv_usec - s->win_start.tv_usec) / 1000L;
    if (ms < 1000) return;

    if (s->win_count * 1000L / ms > DS4_FLOOD_RPS) {
        if (s->attempts >= DS4_MAX_ATTEMPTS) {
            shim_log("ds4: still %ld reports/s after %d rate requests -- giving up",
                     s->win_count * 1000L / ms, s->attempts);
            s->gave_up = 1;
        } else {
            s->attempts++;
            shim_log("ds4: %ld reports/s (> %d) -> requesting %d ms interval (try %d)",
                     s->win_count * 1000L / ms, DS4_FLOOD_RPS, DS4_INTERVAL_MS, s->attempts);
            if (ds4_send_rate(s->handle, DS4_INTERVAL_MS) != 0)
                shim_log("ds4: rate request failed to send");
        }
    } else {
        if (s->attempts)
            shim_log("ds4: settled at %ld reports/s", s->win_count * 1000L / ms);
        s->active = 0;            /* calm: stop measuring (pads that never
                                     flood are never sent anything) */
    }
    s->win_start = now;
    s->win_count = 0;
}
