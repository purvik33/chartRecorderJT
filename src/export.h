/* export.h - time-range data export to a connected USB drive.
 *
 * Every export covers at most DD_MAX_DAYS (31) days and runs on its own
 * worker thread: the touch screen stays live, shows progress and can
 * cancel. A month of 1 s records is ~1.3 GB of CSV, so the data CSV is
 * split into parts of EXPORT_PART_ROWS rows (a spreadsheet opens about a
 * million rows). Every file is flushed to the stick and checked; a file
 * that could not be written completely is deleted, never left half done. */
#ifndef EXPORT_H
#define EXPORT_H

#include <time.h>
#include <stddef.h>

#define EXPORT_PART_ROWS 1000000L

/* find first removable/USB drive; returns 1 and fills path if found */
int usb_find(char *out, size_t n);

/* the same answer for the SCREEN thread: never blocks. A background thread
 * probes about once a second and this returns its last result (the real
 * probe can stall for a long time on a pulled or failing stick). */
int usb_present(char *out, size_t n);

enum { EXPORT_DATA = 0, EXPORT_ALARMS, EXPORT_EVENTS, EXPORT_PDF };

/* start an export of [t0, t1] in the background.
 * 0 = started; -1 = refused (busy / range too long / no USB: msg says) */
int  export_job_start(int kind, time_t t0, time_t t1, char *msg, size_t msglen);
/* 1 = running (permille 0..1000 and a progress text in msg);
 * 2 = just finished (result in msg / *rc; reported once);
 * 0 = idle */
int  export_job_poll(int *permille, char *msg, size_t msglen, int *rc);
void export_job_cancel(void);
int  export_job_busy(void);

/* the exports themselves (blocking; run them from the job thread).
 * Return the record count (>0), 0 = nothing in range, -1 = error. */
int export_range(time_t t0, time_t t1, char *msg, size_t msglen);
int export_alarms_range(time_t t0, time_t t1, char *msg, size_t msglen);
int export_events_range(time_t t0, time_t t1, char *msg, size_t msglen);
int export_report_pdf(time_t t0, time_t t1, char *msg, size_t msglen);

#endif
