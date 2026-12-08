/* cardfw.h - firmware update of the input cards (iUAI_8CH) from GitHub.
 *
 * Works like the software update (update.h): the card firmware file
 * (*.jfw) is downloaded from the GitHub repository - from its folder
 * card_firmware (a file that was simply pushed there; with several files
 * the last in name order), else from the newest release that carries one.
 * The file is checked (header, length, CRC-32, product), the
 * version it holds is compared with what each card runs, and on request it
 * is loaded onto the cards over the Card link, one card after the other.
 *
 * Repository: recorder.ini [update] card_repo; empty = update_repo.
 *
 * Both steps run in a worker thread; the screen polls cardfw_state() /
 * cardfw_message(). Every step is written to the event log. */
#ifndef CARDFW_H
#define CARDFW_H

typedef enum {
    CF_IDLE = 0,
    CF_CHECKING,     /* downloading the file / asking the cards        */
    CF_UPTODATE,     /* no card needs the file                         */
    CF_NEWER,        /* at least one card can be updated               */
    CF_INSTALLING,   /* loading the cards                              */
    CF_DONE,         /* all cards that needed it are updated           */
    CF_ERROR
} cf_state_t;

cf_state_t cardfw_state(void);
/* status text for the screen (several lines); copied under a lock */
void cardfw_message(char *out, int n);

void cardfw_check_async(void);    /* -> UPTODATE / NEWER / ERROR         */
void cardfw_apply_async(void);    /* only valid in CF_NEWER              */

#ifdef CARDFW_BENCH
void cardfw_bench_start(void);    /* bench build: see cardfw.c           */
#endif

#endif
