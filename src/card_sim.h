/* card_sim.h - software model of one input card's service registers, for the
 * PC simulator and the host tests ONLY (never built into the recorder).
 * It follows the card firmware's calibration protocol (iUAI_8CH app_main.c):
 * select a channel (HR 160), capture LOW / HIGH (HR 162 / 163) or a single
 * offset trim (HR 165); the result is stored per input TYPE. */
#ifndef CARD_SIM_H
#define CARD_SIM_H

#include <stdint.h>

#define CARD_SIM_CARDS 5

void card_sim_reset(void);
/* same contract as mb_service_read / mb_service_write; card = 0-based */
int  card_sim_read(int card, int fc, int addr, int n, uint16_t *out);
int  card_sim_write(int card, int addr, uint16_t val);

/* test hooks */
void  card_sim_set_type(int card, int ch, int type);
void  card_sim_set_input(int card, int ch, float value);  /* in calibration units */
void  card_sim_set_open(int card, int ch, int open);
void  card_sim_set_noise(int counts);                     /* +/- ADC counts */
void  card_sim_fail(int n);           /* the next n bus transactions get no answer */
void  card_sim_set_bitmap(int on);    /* 0 = no calibrated-types bitmap (old firmware) */
float card_sim_reading(int card, int ch);                 /* calibrated reading */
int   card_sim_cal_valid(int card, int type);
int   card_sim_selected(int card);                        /* cal channel or -1 */

#endif
