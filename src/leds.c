/* leds.c - status lamps, see leds.h */
#include "leds.h"
#include "config.h"
#include "data_model.h"
#include "alarm.h"
#include "comm.h"
#include "logger.h"
#include "cardfw.h"
#include "events.h"
#include <string.h>
#include <time.h>

enum { L_RUN = 0, L_ALARM, L_LINK, L_N };

/* lamp state from the recorder state; phase = 0..7, 125 ms steps */
static int lamp_want(int lamp, int phase)
{
    int slow = phase < 4;            /* 1 Hz blink   */
    int fast = (phase & 1) == 0;     /* 4 Hz blink   */

    switch (lamp) {
    case L_RUN:
        return (storage_fault() || clock_suspect()) ? slow : 1;
    case L_ALARM:
        if (alarm_unacked_count() > 0) return slow;
        return alarm_active_count() > 0;
    case L_LINK: {
        if (g_cfg.source != SRC_MODBUS) return 0;
        if (cardfw_state() == CF_INSTALLING) return fast;
        if (!comm_link_ok()) return 0;
        /* a single card can be silent while the bus is up */
        int down = 0, n = g_cfg.cards * CH_PER_GROUP;
        if (n > CH_TOTAL) n = CH_TOTAL;
        data_lock();
        for (int i = 0; i < n; i += CH_PER_GROUP)
            if (g_ch[i].status == CH_COMM) down = 1;
        data_unlock();
        return down ? slow : 1;
    }
    }
    return 0;
}

#ifdef _WIN32
/* PC simulator: no lamps */
void leds_init(void) { }
void leds_off(void)  { }
void leds_tick(void) { (void)lamp_want; }
#else
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/gpio.h>

#define LED_CHIP "/dev/gpiochip0"           /* pinctrl-bcm2711 */
static const int led_line[L_N] = { 21, 20, 16 };   /* RUN, ALARM, LINK */

static int led_fd = -1;
static int cur_bits = -1;

void leds_init(void)
{
    if (led_fd >= 0) return;
    int chip = open(LED_CHIP, O_RDONLY | O_CLOEXEC);
    if (chip >= 0) {
        struct gpio_v2_line_request rq;
        memset(&rq, 0, sizeof(rq));
        for (int i = 0; i < L_N; i++) rq.offsets[i] = (unsigned)led_line[i];
        rq.num_lines    = L_N;
        rq.config.flags = GPIO_V2_LINE_FLAG_OUTPUT;     /* starts low = off */
        strncpy(rq.consumer, "pr40-lamps", sizeof(rq.consumer) - 1);
        if (ioctl(chip, GPIO_V2_GET_LINE_IOCTL, &rq) == 0 && rq.fd >= 0)
            led_fd = rq.fd;
        close(chip);
    }
    if (led_fd < 0)
        event_log("SYSTEM", "Status lamps (GPIO 21/20/16) not available");
}

static void leds_set(int bits)
{
    if (led_fd < 0 || bits == cur_bits) return;
    struct gpio_v2_line_values v;
    v.mask = (1u << L_N) - 1;
    v.bits = (unsigned)bits;
    if (ioctl(led_fd, GPIO_V2_LINE_SET_VALUES_IOCTL, &v) == 0) cur_bits = bits;
}

void leds_off(void)
{
    leds_set(0);
}

void leds_tick(void)
{
    if (led_fd < 0) return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    long ms = (long)(ts.tv_sec % 100000) * 1000 + ts.tv_nsec / 1000000;
    static long last = -1000;
    if (ms - last < 100 && ms >= last) return;   /* ~10 updates a second */
    last = ms;
    int phase = (int)((ms / 125) % 8);
    int bits = 0;
    for (int i = 0; i < L_N; i++)
        if (lamp_want(i, phase)) bits |= 1 << i;
    leds_set(bits);
}
#endif
