/* leds.h - the three status lamps on the front of the recorder
 * (RECORDER_PI4_BASE, light guide; the 4th lamp, 5V, is wired to the supply).
 *
 *   RUN   (GPIO21)  on      = recording normally
 *                   blinks  = recording problem (storage fault / clock held)
 *                   off     = recorder program not running
 *   ALARM (GPIO20)  blinks  = an alarm is waiting to be acknowledged
 *                   on      = alarm(s) present, all acknowledged
 *                   off     = no alarm
 *   LINK  (GPIO16)  on      = every fitted input card answers
 *                   blinks  = one or more cards not answering
 *                   fast    = card firmware being loaded
 *                   off     = no card link (or demo mode)
 *
 * leds_tick() is called from the screen loop; it rate-limits itself. */
#ifndef LEDS_H
#define LEDS_H

void leds_init(void);
void leds_tick(void);
void leds_off(void);     /* all lamps off (program stops) */

#endif
