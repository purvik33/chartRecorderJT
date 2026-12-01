/* logger.h - periodic CSV data logging (logs/YYYY-MM-DD.csv) */
#ifndef LOGGER_H
#define LOGGER_H

void logger_init(void);   /* starts the logging thread */

/* ---- storage health -------------------------------------------------------
 * Every writer of a record (process data, alarm rows, audit events) reports
 * whether its write reached the medium. A recorder that shows live values
 * while nothing is being stored (SD card gone read-only, disk full) must say
 * so on the screen and on the web page - never fail silently. */
enum { STORE_DATA = 0, STORE_ALARM, STORE_EVENT, STORE_CLASSES };
void storage_note(int cls, int ok);
/* 1 while the last write of any record class failed */
int  storage_fault(void);

/* 1 when the wall clock was found to be earlier than the newest record on
 * disk at start (no RTC / no time server after a power cut): timestamps
 * cannot be trusted until the clock is set */
int  clock_suspect(void);

#endif
