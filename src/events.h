/* events.h - persistent system event log (audit trail).
 * One CSV per day: logs/events-YYYY-MM-DD.csv
 * Categories: SYSTEM, CONFIG, COMM, ALARM, CAL, EXPORT */
#ifndef EVENTS_H
#define EVENTS_H

#include <stddef.h>
#include <time.h>

void event_log(const char *category, const char *fmt, ...);

/* one event-log row for on-screen viewing */
typedef struct {
    char ts[20];     /* "YYYY-MM-DD HH:MM:SS" */
    char cat[12];    /* category */
    char desc[200];  /* description (event_log writes up to 199) */
    char user[20];   /* user (or SYSTEM) */
} event_rec_t;

/* Load event rows whose timestamp falls in [t0,t1] into out[], newest-first.
 * filter: 0 = all, 1 = exclude COMM (operator view; also OFFSET while
 * event_offset_shown() is 0), 2 = only COMM (card-link diagnostics).
 * Returns the count. */
int events_load(time_t t0, time_t t1, event_rec_t *out, int max, int filter);

/* K Factor (the per-channel value added to the reading; called "offset"
 * in the code and the settings file) changes are logged under category
 * "KFACTOR" ("OFFSET" in files written before the rename). They are ALWAYS in
 * the event file and in exports; this only says whether the event views
 * (panel, web) list them: the "Show K Factor events" switch on
 * Display > K Factor clear, forced on while 21 CFR mode is on. */
int event_offset_shown(void);

/* verify the SHA-256 hash chain of a day's audit trail (date = "YYYY-MM-DD").
 * Returns 0 if intact, or the 1-based entry number where tampering is first
 * detected (-1 if the file is missing). `msg` gets a human-readable result. */
int event_audit_verify(const char *date, char *msg, size_t msglen);

#endif
