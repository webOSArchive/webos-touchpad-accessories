/*
 * ds4.h -- DualShock 4 report-rate control.
 *
 * Some DS4s (seen: the v2, 054c:09cc) stream their Bluetooth "simple" report
 * 0x01 at ~260 reports/s, about 3x the v1.  Palm's PmBtStack cannot sustain
 * that: it serialises every report to PmBtEngine, its 500 KB memory pool fills
 * with the backlog, and it aborts with "pm mem alloc limit" -- dropping the pad
 * (and, until then, making input lag).  See ../docs/DS4-REPORT-RATE.md.
 *
 * The fix is to ask the pad for fewer reports.  A DS4 takes a poll interval in
 * its Bluetooth output report 0x11 (byte 1 = 0xC0 | interval_ms, as Linux's
 * hid-sony and DS4Windows send).  That also switches it to "full" input report
 * 0x11, which carries the same fields two bytes further in -- so DS4s get a
 * profile that decodes both 0x01 and 0x11.
 *
 * The command is only sent when a pad is measured flooding (> DS4_FLOOD_RPS),
 * so a pad that already reports at a sane rate (the v1) is never touched and
 * behaves exactly as before.
 */
#ifndef WEBOS_BT_SHIM_DS4_H
#define WEBOS_BT_SHIM_DS4_H

#include <stdint.h>
#include <sys/time.h>
#include "hid_parser.h"

#define DS4_FLOOD_RPS      150   /* reports/s above which we throttle      */
#define DS4_INTERVAL_MS    10    /* requested interval -> ~100 reports/s   */
#define DS4_MAX_ATTEMPTS   3

struct ds4_state {
    int            active;       /* this managed device is a DS4           */
    int            handle;       /* HIDH device id                         */
    struct timeval win_start;    /* 1 s counting window                    */
    int            win_count;
    int            attempts;     /* rate commands sent                     */
    int            gave_up;
};

int  ds4_match(uint16_t vid, uint16_t pid);
/* parse the dual (0x01 + 0x11) DS4 descriptor; 0 on success */
int  ds4_profile(struct hid_profile *prof);
void ds4_init(struct ds4_state *s, int handle);
/* call once per input report; sends the rate command when the pad floods */
void ds4_on_report(struct ds4_state *s);

#endif
