/* main.c - entry point.
 * RECORDER_SIM: opens an 800x480 SDL window on the PC (mouse = touch).
 * RECORDER_PI : renders to the DSI panel via DRM, touch via evdev. */
#include "lvgl.h"
#include "data_model.h"
#include "config.h"
#include "comm.h"
#include "logger.h"
#include "events.h"
#include "modbus_tcp.h"
#include "webserver.h"
#include "email.h"
#include "diag.h"
#include "cardfw.h"
#include "update.h"
#include "leds.h"
#include "ui/ui.h"
#include <time.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <direct.h>
static void sleep_ms(uint32_t ms) { Sleep(ms); }
/* run from the exe's own folder so recorder.ini and logs/ are always
 * found there, regardless of how the app was launched */
static void chdir_to_exe(void)
{
    char p[MAX_PATH];
    if (GetModuleFileNameA(NULL, p, MAX_PATH)) {
        char *s = strrchr(p, '\\');
        if (s) { *s = 0; _chdir(p); }
    }
}
#else
#include <unistd.h>
static void sleep_ms(uint32_t ms) { usleep(ms * 1000); }
static void chdir_to_exe(void)
{
    char p[512];
    ssize_t n = readlink("/proc/self/exe", p, sizeof(p) - 1);
    if (n > 0) {
        p[n] = 0;
        char *s = strrchr(p, '/');
        if (s) { *s = 0; if (chdir(p) != 0) { /* keep cwd */ } }
    }
}
#endif

static uint32_t tick_cb(void)
{
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

static void recorder_stop_log(void)
{
    leds_off();
    event_log("SYSTEM", "Recorder stopped");
}

/* systemd stops the service with SIGTERM: leave through exit() so the
 * "Recorder stopped" audit entry is written (the default action would
 * end the process without it) */
static volatile sig_atomic_t stop_req;
static void on_term(int sig) { (void)sig; stop_req = 1; }

/* a polling / storage thread silent for this long counts as hung (a
 * healthy pass takes well under 10 s even with every card unplugged) */
#define HB_STALL_S 120

/* Minimal, dependency-free sd_notify(3): lets systemd's software watchdog
 * (WatchdogSec=) detect a hung UI thread and restart us - no libsystemd. */
#ifndef _WIN32
#include <sys/socket.h>
#include <sys/un.h>
#include <stddef.h>
static void sd_notify_raw(const char *state)
{
    const char *path = getenv("NOTIFY_SOCKET");
    if (!path || !*path) return;                 /* not run under systemd */
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) return;
    struct sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    size_t pl = strlen(path);
    if (pl >= sizeof(a.sun_path)) { close(fd); return; }
    memcpy(a.sun_path, path, pl + 1);
    if (a.sun_path[0] == '@') a.sun_path[0] = '\0';   /* abstract namespace */
    socklen_t len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + pl);
    (void)sendto(fd, state, strlen(state), 0, (struct sockaddr *)&a, len);
    close(fd);
}
#else
static void sd_notify_raw(const char *state) { (void)state; }
#endif

#ifdef RECORDER_SIM
/* ---- scripted UI check (PC simulator only) --------------------------------
 * PR40_SCRIPT="menu;cal;ch 3;start2;wait;shot a.bmp;quit" runs one command
 * every 700 ms: "menu" opens the menu view, "shot <file>" saves the screen
 * as a BMP, "wait" does nothing, "quit" exits; anything else goes to
 * scr_menu_debug(). Lets a UI change be checked without clicking through. */
static char  script_buf[1024];
static char *script_pos;

/* scripted finger: "touch X Y" presses the screen there, "release" lifts it.
 * A second pointer device, so a tap goes through the same LVGL input path as
 * a real touch (press, release, click), not a faked event. */
static int tp_x, tp_y, tp_down;
static void tp_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    LV_UNUSED(indev);
    data->point.x = tp_x;
    data->point.y = tp_y;
    data->state = tp_down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void script_shot_obj(lv_obj_t *obj, const char *file)
{
    lv_draw_buf_t *snap = lv_snapshot_take(obj, LV_COLOR_FORMAT_ARGB8888);
    if (!snap) return;
    uint32_t w = snap->header.w, h = snap->header.h;
    FILE *f = fopen(file, "wb");
    if (f) {
        uint32_t size = w * h * 4;
        uint8_t hd[54] = { 'B', 'M' };
        uint32_t v;
        v = 54 + size; memcpy(hd + 2, &v, 4);
        v = 54;        memcpy(hd + 10, &v, 4);
        v = 40;        memcpy(hd + 14, &v, 4);
        memcpy(hd + 18, &w, 4);
        int32_t nh = -(int32_t)h;       /* top-down rows */
        memcpy(hd + 22, &nh, 4);
        hd[26] = 1; hd[28] = 32;
        memcpy(hd + 34, &size, 4);
        fwrite(hd, 1, 54, f);
        for (uint32_t y = 0; y < h; y++)
            fwrite(snap->data + y * snap->header.stride, 1, w * 4, f);
        fclose(f);
    }
    lv_draw_buf_destroy(snap);
}

static void script_shot(const char *file)
{
    script_shot_obj(lv_screen_active(), file);
}

static unsigned long perf_n;
static double perf_sum, perf_max;

void scr_polar_debug(const char *cmd);
void scr_digital_debug(const char *cmd);
static void script_tick(lv_timer_t *t)
{
    LV_UNUSED(t);
    if (!script_pos || !*script_pos) return;
    char *cmd = script_pos;
    char *end = strchr(cmd, ';');
    if (end) { *end = 0; script_pos = end + 1; } else script_pos = NULL;
    while (*cmd == ' ') cmd++;

    int vn;
    if (!strcmp(cmd, "menu"))              ui_debug_view(VIEW_MENU);
    else if (sscanf(cmd, "view %d", &vn) == 1) ui_debug_view(vn);
    else if (!strncmp(cmd, "hdr", 3))     ui_debug_header(cmd);
    else if (sscanf(cmd, "touch %d %d", &tp_x, &tp_y) == 2) tp_down = 1;
    else if (!strcmp(cmd, "release"))      tp_down = 0;
    else if (!strcmp(cmd, "perf")) {       /* UI loop cost since last "perf" */
        printf("PERF loops %lu  avg %.2f ms  max %.2f ms\n", perf_n,
               perf_n ? perf_sum / (double)perf_n : 0.0, perf_max);
        fflush(stdout);
        perf_n = 0; perf_sum = 0; perf_max = 0;
    }
    else if (!strncmp(cmd, "shot ", 5))    script_shot(cmd + 5);
    /* overlays (start-up self diagnostic) live on the top layer */
    else if (!strncmp(cmd, "shottop ", 8)) script_shot_obj(lv_layer_top(), cmd + 8);
    else if (!strcmp(cmd, "wait"))         { }
    else if (!strcmp(cmd, "quit"))         exit(0);
    else if (!strncmp(cmd, "polar", 5))    scr_polar_debug(cmd);
    else if (!strncmp(cmd, "dfocus", 6) || !strncmp(cmd, "dtap", 4) ||
             !strncmp(cmd, "ddtap", 5))
                                           scr_digital_debug(cmd);
    else                                   scr_menu_debug(cmd);
}
#endif

int main(int argc, char **argv)
{
    chdir_to_exe();
    srand((unsigned)time(NULL));

    data_model_init();
    config_load();     /* recorder.ini: comm, channels, brand */
#ifdef RECORDER_SIM
    /* a scripted UI check always runs against the simulated cards, whatever
     * recorder.ini says (in memory only - nothing is saved) */
    if (getenv("PR40_SCRIPT")) { g_cfg.source = SRC_SIM; g_cfg.cards = 2; }
#endif

    lv_init();
    lv_tick_set_cb(tick_cb);

#ifdef RECORDER_SIM
    LV_UNUSED(argc); LV_UNUSED(argv);
    lv_display_t *disp = lv_sdl_window_create(800, 480);
    char title[80];
    snprintf(title, sizeof(title), "%s  %s", g_cfg.brand, g_cfg.model);
    lv_sdl_window_set_title(disp, title);
    lv_sdl_mouse_create();
    if (getenv("PR40_SCRIPT")) {            /* the scripted finger */
        lv_indev_t *tp = lv_indev_create();
        lv_indev_set_type(tp, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(tp, tp_read);
    }
#else
    /* Usage: recorder_ui [drm-card] [input-event]
     * HDMI + mouse:   ./recorder_ui /dev/dri/card1 /dev/input/event0
     * DSI + touch:    ./recorder_ui /dev/dri/card0 /dev/input/event4
     * Defaults below; find devices with `ls /dev/dri` and `evtest`. */
    const char *drm_path = (argc > 1) ? argv[1] : "/dev/dri/card0";
    const char *inp_path = (argc > 2) ? argv[2] : "/dev/input/event0";

    lv_display_t *disp = lv_linux_drm_create();
    lv_linux_drm_set_file(disp, drm_path, -1);
    lv_evdev_create(LV_INDEV_TYPE_POINTER, inp_path);
#endif

    event_log("SYSTEM", "Recorder started (%s)",
              g_cfg.source == SRC_MODBUS ? "input cards" : "demo mode");
    update_boot_note();   /* a rolled-back software update goes in the log */
    atexit(recorder_stop_log);
    signal(SIGTERM, on_term);
    signal(SIGINT,  on_term);
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);   /* a web/TCP client closing early is normal */
#endif

    ui_init();
    comm_init();       /* demo data or Modbus RTU thread per config */
    logger_init();     /* data storage thread */
    modbus_tcp_init(); /* Modbus TCP server + Card link gateway thread */
    webserver_init();  /* read-only dashboard + CSV download        */
    email_init();      /* alarm email notification sender           */
    diag_boot();       /* boot self test (background, results in log) */
#ifdef CARDFW_BENCH
    cardfw_bench_start();
#endif
    event_log("SYSTEM", "Logging started; interval %d s",
              g_cfg.store_interval);

    leds_init();                       /* front status lamps */
    sd_notify_raw("READY=1");          /* tell systemd we are up */
    time_t last_wd = 0;

#ifdef RECORDER_SIM
    {
        const char *sc = getenv("PR40_SCRIPT");
        if (sc && *sc) {
            snprintf(script_buf, sizeof(script_buf), "%s", sc);
            script_pos = script_buf;
            lv_timer_create(script_tick, 700, NULL);
        }
    }
#endif

    while (1) {
#ifdef RECORDER_SIM
        struct timespec p0, p1;
        timespec_get(&p0, TIME_UTC);
#endif
        uint32_t wait = lv_timer_handler();
#ifdef RECORDER_SIM
        timespec_get(&p1, TIME_UTC);
        {
            double ms = (double)(p1.tv_sec - p0.tv_sec) * 1000.0 +
                        (double)(p1.tv_nsec - p0.tv_nsec) / 1e6;
            perf_n++; perf_sum += ms; if (ms > perf_max) perf_max = ms;
        }
#endif
        leds_tick();
        if (wait > 30) wait = 30;
        if (wait < 1)  wait = 1;
        sleep_ms(wait);

        /* watchdog heartbeat from the UI loop: if lv_timer_handler ever
         * hangs, these stop and systemd restarts us (WatchdogSec) */
        /* (a clock set backwards must not stop the heartbeat) */
        time_t nowt = time(NULL);
        if (nowt - last_wd >= 10 || nowt < last_wd) {
            last_wd = nowt;
            /* ...and only while the card-polling and storage threads are
             * alive too: a recorder with a working screen that no longer
             * measures or stores must be restarted as well. Both threads
             * pass their heartbeat at least every few seconds; HB_STALL_S
             * is far above anything a healthy pass can take. */
            static int stall_told;
            int ca = hb_age(HB_COMM), la = hb_age(HB_LOGGER);
            if (ca < HB_STALL_S && la < HB_STALL_S) {
                sd_notify_raw("WATCHDOG=1");
                update_note_healthy();
            } else if (!stall_told) {
                stall_told = 1;
                fprintf(stderr, "recorder: %s thread silent for %d s - "
                        "watchdog heartbeat stopped, restart expected\n",
                        ca >= HB_STALL_S ? "card polling" : "data storage",
                        ca >= HB_STALL_S ? ca : la);
                fflush(stderr);
            }
        }
        if (stop_req) exit(0);
    }
    return 0;
}
