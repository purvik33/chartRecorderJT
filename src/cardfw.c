/* cardfw.c - input card firmware from GitHub onto the cards. See cardfw.h. */
#include "cardfw.h"
#include "update.h"
#include "comm.h"
#include "config.h"
#include "data_model.h"
#include "events.h"
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>

#define CF_MAX_CARDS  5
#define CF_FILE       "card_fw.jfw"     /* downloaded file, working directory */
#define CF_DL         "card_fw.jfw.dl"  /* download in progress; becomes CF_FILE
                                           only once it has passed the check */
#define CF_REPO_DIR   "card_firmware"   /* folder of the repository        */
#define CF_FILE_MAX   65536             /* firmware area of the card: 56304 */

/* what to do with one card */
enum { A_NONE = 0, A_UPDATE, A_SAME, A_CARD_NEWER, A_NO_ANSWER, A_NO_BOOT };

static volatile cf_state_t st = CF_IDLE;
static pthread_mutex_t msg_mtx = PTHREAD_MUTEX_INITIALIZER;
static char  head[160];                 /* first line: the file          */
static char  line[CF_MAX_CARDS][120];   /* one line per card             */
static char  tail[160];                 /* closing line / error          */

static uint8_t  file_buf[CF_FILE_MAX];
static uint32_t file_len;
static uint16_t file_ver;
static int      action[CF_MAX_CARDS];
static uint16_t card_fw[CF_MAX_CARDS];
static int      cur_card;               /* card being loaded (progress)  */
static uint16_t cur_from;

cf_state_t cardfw_state(void) { return st; }

void cardfw_message(char *out, int n)
{
    int pos = 0;
    if (n <= 0) return;
    out[0] = 0;
    pthread_mutex_lock(&msg_mtx);
    if (head[0]) pos += snprintf(out + pos, (size_t)(n - pos), "%s", head);
    for (int i = 0; i < CF_MAX_CARDS && pos < n - 1; i++)
        if (line[i][0])
            pos += snprintf(out + pos, (size_t)(n - pos), "%s%s",
                            pos ? "\n" : "", line[i]);
    if (tail[0] && pos < n - 1)
        snprintf(out + pos, (size_t)(n - pos), "%s%s", pos ? "\n" : "", tail);
    pthread_mutex_unlock(&msg_mtx);
}

static void set_text(char *dst, int n, const char *fmt, ...)
{
    va_list ap;
    pthread_mutex_lock(&msg_mtx);
    va_start(ap, fmt);
    vsnprintf(dst, (size_t)n, fmt, ap);
    va_end(ap);
    pthread_mutex_unlock(&msg_mtx);
}

static void clear_text(void)
{
    pthread_mutex_lock(&msg_mtx);
    head[0] = 0;
    tail[0] = 0;
    for (int i = 0; i < CF_MAX_CARDS; i++) line[i][0] = 0;
    pthread_mutex_unlock(&msg_mtx);
}

/* 0x0214 -> "2.14" */
static const char *ver_str(uint16_t v, char *buf, int n)
{
    snprintf(buf, (size_t)n, "%u.%02X", (unsigned)(v >> 8),
             (unsigned)(v & 0xFF));
    return buf;
}

static int cards_n(void)
{
    int n = g_cfg.cards;
    if (n < 0) n = 0;
    if (n > CF_MAX_CARDS) n = CF_MAX_CARDS;
    return n;
}

/* the downloaded file -> file_buf, checked. 0 = good */
static int load_file(const char *path, char *err, int err_n)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        snprintf(err, (size_t)err_n, "Downloaded file cannot be read");
        return -1;
    }
    size_t got = fread(file_buf, 1, sizeof(file_buf), f);
    int more = (fgetc(f) != EOF);
    fclose(f);
    cu_image_t img;
    int r = more ? CU_E_FILE : cu_image_check(file_buf, (uint32_t)got, &img);
    if (r != CU_OK) {
        snprintf(err, (size_t)err_n, "File refused: %s", cu_strerror(r));
        return -1;
    }
    file_len = (uint32_t)got;
    file_ver = img.version;
    return 0;
}

static void *check_thread(void *a)
{
    (void)a;
    char err[160], name[80] = "", tag[40] = "", v1[12], v2[12];
    const char *repo = g_cfg.card_repo[0] ? g_cfg.card_repo
                                          : g_cfg.update_repo;
    /* Bench build / PC simulator only: PR40_CARDFW_FILE = a file on this
     * machine instead of the server, PR40_CARDFW_FORCE = load cards that
     * already run the file's version too. Not in the recorder's own build. */
#if defined(CARDFW_BENCH) || defined(RECORDER_SIM)
    const char *local = getenv("PR40_CARDFW_FILE");
    int force = (getenv("PR40_CARDFW_FORCE") != NULL);
#else
    const char *local = NULL;
    int force = 0;
#endif

    clear_text();
    set_text(head, sizeof(head), "Looking for card firmware on %s ...",
             local ? "this recorder" : "the update server");
    file_len = 0;
    int stored = 0;   /* 1 = server unreachable, the last good file is used */

    if (local) {
        if (load_file(local, err, sizeof(err)) != 0) goto fail;
    } else {
        /* 1. a file pushed into the folder card_firmware of the repository,
         * 2. else a file attached to one of its releases */
        remove(CF_DL);
        int r = update_fetch_repo_file(repo, CF_REPO_DIR, ".jfw", CF_DL,
                                       name, sizeof(name), err, sizeof(err));
        if (r > 0 &&
            update_fetch_asset(repo, ".jfw", CF_DL, name, sizeof(name),
                               tag, sizeof(tag), err, sizeof(err)) != 0) {
            snprintf(err, sizeof(err),
                     "No card firmware (.jfw) on github.com/%s: neither in"
                     " the folder %s nor on a release", repo, CF_REPO_DIR);
            r = -2;   /* server answered, but has no file */
        }
        if (r == 0) {
            /* a new download replaces the stored file only once it has
             * passed the image check - a bad download never destroys the
             * last good one */
            if (load_file(CF_DL, err, sizeof(err)) != 0) {
                remove(CF_DL);
                goto fail;
            }
            remove(CF_FILE);
            rename(CF_DL, CF_FILE);
        } else if (r == -1) {
            /* server not reachable: fall back to the last good download */
            char e2[160];
            remove(CF_DL);
            if (load_file(CF_FILE, e2, sizeof(e2)) != 0) goto fail;
            stored = 1;
            name[0] = tag[0] = 0;
        } else {
            remove(CF_DL);
            goto fail;
        }
    }

    ver_str(file_ver, v1, sizeof(v1));
    if (local)
        set_text(head, sizeof(head),
                 "Card firmware %s from a file on this recorder", v1);
    else if (stored)
        set_text(head, sizeof(head),
                 "Update server not reachable - card firmware %s from the"
                 " last download stored on this recorder", v1);
    else
        set_text(head, sizeof(head),
                 "Card firmware %s on the server (%s%s%s)",
                 v1, name, tag[0] ? ", release " : "", tag);

    int todo = 0, n = cards_n();
    for (int c = 0; c < n; c++) {
        uint16_t fw = 0, boot = 0;
        int bootmode = 0, slave = g_cfg.slave_base + c;
        action[c] = A_NONE;
        card_fw[c] = 0;
        if (comm_card_query(slave, &fw, &boot, &bootmode) != 0) {
            action[c] = A_NO_ANSWER;
            set_text(line[c], sizeof(line[c]), "Card %d: no answer", c + 1);
            continue;
        }
        card_fw[c] = fw;
        if (bootmode) {
            /* an update was cut short: the card waits for a firmware */
            action[c] = A_UPDATE;
            todo++;
            set_text(line[c], sizeof(line[c]),
                     "Card %d: waiting in boot mode - will be loaded with %s",
                     c + 1, v1);
        } else if (boot == 0) {
            action[c] = A_NO_BOOT;
            set_text(line[c], sizeof(line[c]),
                     "Card %d: %s, no bootloader - program it by cable once",
                     c + 1, ver_str(fw, v2, sizeof(v2)));
        } else if (fw < file_ver || (force && fw == file_ver)) {
            action[c] = A_UPDATE;
            todo++;
            set_text(line[c], sizeof(line[c]), "Card %d: %s - update to %s",
                     c + 1, ver_str(fw, v2, sizeof(v2)), v1);
        } else if (fw == file_ver) {
            action[c] = A_SAME;
            set_text(line[c], sizeof(line[c]), "Card %d: %s - up to date",
                     c + 1, ver_str(fw, v2, sizeof(v2)));
        } else {
            action[c] = A_CARD_NEWER;
            set_text(line[c], sizeof(line[c]),
                     "Card %d: %s - newer than the server file, left alone",
                     c + 1, ver_str(fw, v2, sizeof(v2)));
        }
    }
    if (todo) {
        set_text(tail, sizeof(tail),
                 "%d card%s can be updated. Each card takes about half a"
                 " minute; its channels show COMM meanwhile.",
                 todo, todo == 1 ? "" : "s");
        event_log("SYSTEM", "Card firmware %s available for %d card%s",
                  v1, todo, todo == 1 ? "" : "s");
        st = CF_NEWER;
    } else {
        set_text(tail, sizeof(tail), "No card needs this firmware.");
        st = CF_UPTODATE;
    }
    return NULL;

fail:
    clear_text();
    set_text(tail, sizeof(tail), "%s", err);
    st = CF_ERROR;
    return NULL;
}

static void progress_cb(void *ctx, int stage, uint32_t done, uint32_t total)
{
    char v1[12], v2[12];
    int c = cur_card;
    (void)ctx;
    ver_str(cur_from, v1, sizeof(v1));
    ver_str(file_ver, v2, sizeof(v2));
    if (stage == CU_STAGE_ENTER)
        set_text(line[c], sizeof(line[c]),
                 "Card %d: %s -> %s, switching to boot mode ...",
                 c + 1, v1, v2);
    else if (stage == CU_STAGE_ERASE)
        set_text(line[c], sizeof(line[c]),
                 "Card %d: %s -> %s, starting the transfer ...",
                 c + 1, v1, v2);
    else if (stage == CU_STAGE_DATA && total)
        set_text(line[c], sizeof(line[c]), "Card %d: %s -> %s, loading %d %%",
                 c + 1, v1, v2, (int)(done * 100UL / total));
    else if (stage == CU_STAGE_VERIFY)
        set_text(line[c], sizeof(line[c]),
                 "Card %d: %s -> %s, card checks the firmware ...",
                 c + 1, v1, v2);
    else if (stage == CU_STAGE_START)
        set_text(line[c], sizeof(line[c]),
                 "Card %d: %s -> %s, starting the new firmware ...",
                 c + 1, v1, v2);
}

static void *apply_thread(void *a)
{
    (void)a;
    char v1[12], v2[12];
    int n = cards_n(), done = 0, failed = 0;

    ver_str(file_ver, v2, sizeof(v2));
    set_text(tail, sizeof(tail), "Do not switch the recorder off.");

    for (int c = 0; c < n && !failed; c++) {
        if (action[c] != A_UPDATE) continue;
        int slave = g_cfg.slave_base + c;
        int ch1 = c * CH_PER_GROUP + 1, ch2 = ch1 + CH_PER_GROUP - 1;
        cu_result_t res;
        memset(&res, 0, sizeof(res));
        cur_card = c;
        cur_from = card_fw[c];
        ver_str(cur_from, v1, sizeof(v1));

        event_log("SYSTEM", "Card %d (slave %d) firmware update %s -> %s"
                  " started - CH%d-%d unmonitored",
                  c + 1, slave, v1, v2, ch1, ch2);
        time_t t0 = time(NULL);
        int r = comm_card_update(slave, file_buf, file_len, &res,
                                 progress_cb, NULL);
        int secs = (int)(time(NULL) - t0);

        if (r == CU_OK) {
            done++;
            action[c] = A_SAME;
            card_fw[c] = res.new_version;
            set_text(line[c], sizeof(line[c]),
                     "Card %d: updated %s -> %s (%d s)", c + 1, v1, v2, secs);
            event_log("SYSTEM", "Card %d (slave %d) firmware updated %s -> %s"
                      " in %d s; %u frames repeated - CH%d-%d monitored",
                      c + 1, slave, v1, v2, secs, (unsigned)res.retries,
                      ch1, ch2);
        } else {
            failed = 1;
            set_text(line[c], sizeof(line[c]), "Card %d: FAILED - %s",
                     c + 1, cu_strerror(r));
            event_log("SYSTEM", "Card %d (slave %d) firmware update %s -> %s"
                      " FAILED: %s (code %d; bootloader status %u)",
                      c + 1, slave, v1, v2, cu_strerror(r), r,
                      (unsigned)res.last_status);
        }
    }

    if (failed) {
        set_text(tail, sizeof(tail),
                 "Stopped after the failure; the cards after it were not"
                 " touched. Press \"Check card firmware\" and install"
                 " again.");
        st = CF_ERROR;
    } else {
        set_text(tail, sizeof(tail), "%d card%s updated to %s.",
                 done, done == 1 ? "" : "s", v2);
        st = CF_DONE;
    }
    return NULL;
}

#ifdef CARDFW_BENCH
/* Bench build only (cmake -DCARDFW_BENCH=ON): with PR40_CARDFW_AUTO set the
 * recorder checks and installs on its own after start and prints the result,
 * so an update can be tried without touching the screen. */
static void bench_wait(cf_state_t busy)
{
    char m[900], last[900] = "";
    while (st == busy) {
        cardfw_message(m, sizeof(m));
        if (strcmp(m, last) != 0) {
            printf("CARDFW %ld | %s\n", (long)time(NULL), m);
            fflush(stdout);
            snprintf(last, sizeof(last), "%s", m);
        }
        struct timespec ts = { 0, 200 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    cardfw_message(m, sizeof(m));
    printf("CARDFW %ld state=%d | %s\n", (long)time(NULL), (int)st, m);
    fflush(stdout);
}

static void *bench_thread(void *a)
{
    (void)a;
    struct timespec ts = { 10, 0 };          /* let the card link come up */
    nanosleep(&ts, NULL);
    cardfw_check_async();
    bench_wait(CF_CHECKING);
    if (st == CF_NEWER) {
        cardfw_apply_async();
        bench_wait(CF_INSTALLING);
    }
    printf("CARDFW finished\n");
    fflush(stdout);
    return NULL;
}

void cardfw_bench_start(void)
{
    pthread_t t;
    if (!getenv("PR40_CARDFW_AUTO")) return;
    if (pthread_create(&t, NULL, bench_thread, NULL) == 0) pthread_detach(t);
}
#endif

void cardfw_check_async(void)
{
    if (st == CF_CHECKING || st == CF_INSTALLING) return;
    if (update_state() == UPD_DOWNLOADING ||
        update_state() == UPD_RESTARTING) return;
    st = CF_CHECKING;
    pthread_t t;
    if (pthread_create(&t, NULL, check_thread, NULL) != 0) {
        set_text(tail, sizeof(tail), "Could not start the check");
        st = CF_ERROR;
        return;
    }
    pthread_detach(t);
}

void cardfw_apply_async(void)
{
    if (st != CF_NEWER) return;
    if (update_state() == UPD_DOWNLOADING ||
        update_state() == UPD_RESTARTING) return;
    st = CF_INSTALLING;
    pthread_t t;
    if (pthread_create(&t, NULL, apply_thread, NULL) != 0) {
        set_text(tail, sizeof(tail), "Could not start the installation");
        st = CF_ERROR;
        return;
    }
    pthread_detach(t);
}
