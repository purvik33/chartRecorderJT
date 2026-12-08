/* comm_modbus.c - Modbus RTU master polling iAI_U8 cards over the Card link.
 * Portable serial: Win32 COM port or POSIX termios (USB serial dongle
 * on Windows, /dev/ttyUSB0 on the Pi).
 *
 * Assumed card map (adjust reg_base/word_order in recorder.ini):
 *   FC03, reg_base .. reg_base+15  =  8 x float32 channel values
 * Card N is Modbus slave (slave_base + N - 1). */
#include "comm.h"
#include "config.h"
#include "data_model.h"
#include "alarm.h"
#include "events.h"
#include "cal_logic.h"
#include "boot_shared.h"
#ifdef RECORDER_SIM
#include "card_sim.h"
#endif
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include <pthread.h>

#ifdef _WIN32
#include <windows.h>
typedef HANDLE serial_t;
#define SERIAL_BAD INVALID_HANDLE_VALUE
static void msleep(int ms) { Sleep(ms); }
static uint32_t now_ms(void) { return (uint32_t)GetTickCount(); }

static serial_t serial_open(const char *port, int baud)
{
    char path[48];
    snprintf(path, sizeof(path), "\\\\.\\%s", port);
    HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE,
                           0, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return SERIAL_BAD;

    DCB dcb = { .DCBlength = sizeof(DCB) };
    GetCommState(h, &dcb);
    dcb.BaudRate = baud;
    dcb.ByteSize = 8;
    dcb.Parity   = NOPARITY;
    dcb.StopBits = ONESTOPBIT;
    SetCommState(h, &dcb);

    COMMTIMEOUTS to = { .ReadIntervalTimeout = 20,
                        .ReadTotalTimeoutConstant = 200,
                        .ReadTotalTimeoutMultiplier = 2,
                        .WriteTotalTimeoutConstant = 200 };
    SetCommTimeouts(h, &to);
    return h;
}
static int serial_write(serial_t h, const uint8_t *buf, int n)
{
    DWORD w = 0;
    WriteFile(h, buf, (DWORD)n, &w, NULL);
    return (int)w;
}
static int serial_read(serial_t h, uint8_t *buf, int n)
{
    DWORD r = 0;
    ReadFile(h, buf, (DWORD)n, &r, NULL);
    return (int)r;
}
static void serial_flush(serial_t h) { PurgeComm(h, PURGE_RXCLEAR); }
static void serial_close(serial_t h) { CloseHandle(h); }
/* read whatever arrives within timeout_ms (returns at the first bytes);
 * serial_read_done() puts the normal poll time-outs back */
static int serial_read_some(serial_t h, uint8_t *buf, int max, int timeout_ms)
{
    COMMTIMEOUTS to = { .ReadIntervalTimeout = MAXDWORD,
                        .ReadTotalTimeoutMultiplier = MAXDWORD,
                        .ReadTotalTimeoutConstant = (DWORD)timeout_ms,
                        .WriteTotalTimeoutConstant = 200 };
    DWORD r = 0;
    SetCommTimeouts(h, &to);
    ReadFile(h, buf, (DWORD)max, &r, NULL);
    return (int)r;
}
static void serial_read_done(serial_t h)
{
    COMMTIMEOUTS to = { .ReadIntervalTimeout = 20,
                        .ReadTotalTimeoutConstant = 200,
                        .ReadTotalTimeoutMultiplier = 2,
                        .WriteTotalTimeoutConstant = 200 };
    SetCommTimeouts(h, &to);
}

#else /* POSIX */
#include <fcntl.h>
#include <termios.h>
#include <unistd.h>
#include <time.h>
#include <linux/gpio.h>
#include <linux/serial.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <string.h>
#include <stdlib.h>
typedef int serial_t;
#define SERIAL_BAD (-1)
static void msleep(int ms) { usleep(ms * 1000); }
static uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

/* ---- RS-485 DE/RE direction control ------------------------------------
 * The card link is half-duplex RS-485 on the RECORDER_PI4_BASE board:
 * UART3 (TX GPIO4, RX GPIO5) through an isolated transceiver whose combined
 * DE + /RE line is on GPIO7 (header pin 26) = RTS3. HIGH = transmit, LOW =
 * receive. Normally the kernel RS-485 mode switches it (see serial_open);
 * the GPIO character device below is only the fallback. */
#define DE_GPIO_CHIP "/dev/gpiochip0"   /* pinctrl-bcm2711 on the Pi 4 */
#define DE_GPIO_LINE 7                  /* BCM GPIO7 = 40-pin header pin 26 */

static int de_fd = -1;                  /* line-request fd; -1 = not available */
static int rs485_kernel = 0;            /* 1 = driver toggles RTS/DE itself */

static void mb_de_init(void)
{
    if (de_fd >= 0) return;             /* already set up */
    int chip = open(DE_GPIO_CHIP, O_RDONLY | O_CLOEXEC);
    if (chip < 0) return;
    struct gpio_v2_line_request rq;
    memset(&rq, 0, sizeof(rq));
    rq.offsets[0]   = DE_GPIO_LINE;
    rq.num_lines    = 1;
    rq.config.flags = GPIO_V2_LINE_FLAG_OUTPUT;   /* starts low = receive */
    strncpy(rq.consumer, "pr40-rs485-de", sizeof(rq.consumer) - 1);
    if (ioctl(chip, GPIO_V2_GET_LINE_IOCTL, &rq) == 0 && rq.fd >= 0)
        de_fd = rq.fd;
    close(chip);
    static int told;                 /* once per run, not per reopen */
    if (!told) {
        told = 1;
        event_log("COMM", de_fd >= 0 ? "RS-485 DE ready on GPIO%d"
                                     : "RS-485 DE GPIO%d unavailable", DE_GPIO_LINE);
    }
}

static void mb_de_set(int on)
{
    if (de_fd < 0) return;
    struct gpio_v2_line_values v;
    v.mask = 1;
    v.bits = on ? 1 : 0;
    ioctl(de_fd, GPIO_V2_LINE_SET_VALUES_IOCTL, &v);
}

static serial_t serial_open(const char *port, int baud)
{
    /* O_NONBLOCK for the open only: without it open() waits for the
     * modem "carrier" line when the port's saved settings lack CLOCAL -
     * for ever on a 3-wire RS-485 port. Blocking reads (with the VTIME
     * time-out below) are switched back on right after. */
    int fd = open(port, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return SERIAL_BAD;
    int fl = fcntl(fd, F_GETFL);
    if (fl < 0 || fcntl(fd, F_SETFL, fl & ~O_NONBLOCK) < 0) {
        close(fd);
        return SERIAL_BAD;
    }

    speed_t sp;
    switch (baud) {
    case 9600:   sp = B9600;   break;
    case 19200:  sp = B19200;  break;
    case 38400:  sp = B38400;  break;
    case 57600:  sp = B57600;  break;
    case 115200: sp = B115200; break;
    default: {
        static int told;             /* the port is reopened after errors */
        sp = B9600;
        if (!told) {
            told = 1;
            event_log("COMM", "Unknown baud %d - falling back to 9600", baud);
        }
        break;
    }
    }
    struct termios tio;
    tcgetattr(fd, &tio);
    cfmakeraw(&tio);
    cfsetispeed(&tio, sp);
    cfsetospeed(&tio, sp);
    tio.c_cflag |= CLOCAL | CREAD;
    /* no hardware / software flow control: with CRTSCTS left on from an
     * earlier user of the port, write() and tcdrain() wait for a CTS that
     * never comes and the polling thread (and any settings page waiting
     * for the bus) would hang */
    tio.c_cflag &= ~CRTSCTS;
    tio.c_iflag &= ~(IXON | IXOFF | IXANY);
    tio.c_cc[VMIN]  = 0;
    tio.c_cc[VTIME] = 2;   /* 200 ms read timeout */
    tcsetattr(fd, TCSANOW, &tio);

    /* Prefer kernel RS-485 mode: the UART driver raises RTS (= the DE/RE
     * line) during transmit and drops it right after the last bit, with
     * hardware timing - avoiding the userspace turnaround jitter that loses
     * the start of the card's reply. Needs the UART's RTS pin muxed:
     * "dtoverlay=uart3,ctsrts" in config.txt puts RTS3 on GPIO7. Falls
     * back to software GPIO DE. */
    struct serial_rs485 rs;
    memset(&rs, 0, sizeof rs);
    rs.flags = SER_RS485_ENABLED | SER_RS485_RTS_ON_SEND;
    if (ioctl(fd, TIOCSRS485, &rs) == 0) {
        rs485_kernel = 1;
    } else {
        rs485_kernel = 0;
        mb_de_init();               /* software GPIO direction fallback */
    }
    return fd;
}
static int serial_write(serial_t fd, const uint8_t *buf, int n)
{
    if (rs485_kernel) {           /* driver toggles DE via RTS with hw timing */
        int w = (int)write(fd, buf, (size_t)n);
        tcdrain(fd);
        return w;
    }
    /* software fallback: no kernel RS-485, so pulse DE around the frame.
     * Userspace turnaround has scheduling jitter - the kernel path above
     * is preferred whenever the driver supports TIOCSRS485. */
    mb_de_set(1);                 /* drive the RS-485 bus (DE high) */
    usleep(40);                   /* let the transceiver enable */
    int w = (int)write(fd, buf, (size_t)n);
    tcdrain(fd);                  /* wait until the last byte is on the wire */
    usleep(150);                  /* guard before releasing the driver */
    mb_de_set(0);                 /* release bus / enable receive (DE low) */
    return w;
}
static int serial_read(serial_t fd, uint8_t *buf, int n)
{
    int got = 0;
    while (got < n) {
        int r = (int)read(fd, buf + got, (size_t)(n - got));
        if (r <= 0) break;
        got += r;
    }
    return got;
}
static void serial_flush(serial_t fd) { tcflush(fd, TCIFLUSH); }
static void serial_close(serial_t fd) { close(fd); }
/* read whatever arrives within timeout_ms (returns at the first bytes) */
static int serial_read_some(serial_t fd, uint8_t *buf, int max, int timeout_ms)
{
    fd_set set;
    struct timeval tv;
    FD_ZERO(&set);
    FD_SET(fd, &set);
    tv.tv_sec  = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    if (select(fd + 1, &set, NULL, NULL, &tv) <= 0) return 0;
    int r = (int)read(fd, buf, (size_t)max);
    return r > 0 ? r : 0;
}
static void serial_read_done(serial_t fd) { (void)fd; }
#endif

/* ---- Modbus RTU ------------------------------------------------------ */

static volatile int link_ok;
int comm_modbus_link_ok(void) { return link_ok; }

/* serial handle shared by the poll thread and the service API;
 * every bus transaction holds bus_mtx so they never interleave */
static serial_t bus = SERIAL_BAD;
static pthread_mutex_t bus_mtx = PTHREAD_MUTEX_INITIALIZER;

static uint16_t crc16(const uint8_t *p, int n)
{
    uint16_t crc = 0xFFFF;
    for (int i = 0; i < n; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++)
            crc = (crc & 1) ? (crc >> 1) ^ 0xA001 : crc >> 1;
    }
    return crc;
}

/* FC03/FC04 register read; returns 0 on success */
static int mb_read_regs(serial_t h, int slave, int fc, int addr, int nreg,
                        uint16_t *out)
{
    uint8_t req[8];
    req[0] = (uint8_t)slave;
    req[1] = (uint8_t)fc;
    req[2] = (uint8_t)(addr >> 8);
    req[3] = (uint8_t)(addr & 0xFF);
    req[4] = (uint8_t)(nreg >> 8);
    req[5] = (uint8_t)(nreg & 0xFF);
    uint16_t crc = crc16(req, 6);
    req[6] = (uint8_t)(crc & 0xFF);
    req[7] = (uint8_t)(crc >> 8);

    serial_flush(h);
    if (serial_write(h, req, 8) != 8) return -1;

    int explen = 5 + 2 * nreg;   /* id fc bc data.. crc2 */
    uint8_t rsp[256];
    if (explen > (int)sizeof(rsp)) return -1;
    if (serial_read(h, rsp, explen) != explen) return -1;

    if (rsp[0] != slave || rsp[1] != fc || rsp[2] != 2 * nreg) return -1;
    uint16_t rcrc = (uint16_t)(rsp[explen - 1] << 8 | rsp[explen - 2]);
    if (crc16(rsp, explen - 2) != rcrc) return -1;

    for (int i = 0; i < nreg; i++)
        out[i] = (uint16_t)(rsp[3 + 2 * i] << 8 | rsp[4 + 2 * i]);
    return 0;
}

/* FC06 write single register; returns 0 on success (echo verified) */
static int mb_write_reg(serial_t h, int slave, int addr, uint16_t val)
{
    uint8_t req[8];
    req[0] = (uint8_t)slave;
    req[1] = 0x06;
    req[2] = (uint8_t)(addr >> 8);
    req[3] = (uint8_t)(addr & 0xFF);
    req[4] = (uint8_t)(val >> 8);
    req[5] = (uint8_t)(val & 0xFF);
    uint16_t crc = crc16(req, 6);
    req[6] = (uint8_t)(crc & 0xFF);
    req[7] = (uint8_t)(crc >> 8);

    serial_flush(h);
    if (serial_write(h, req, 8) != 8) return -1;

    uint8_t rsp[8];
    if (serial_read(h, rsp, 8) != 8) return -1;
    if (memcmp(req, rsp, 8) != 0) return -1;   /* echo must match */
    return 0;
}

/* Cards the poll loop currently counts as not responding. The service API
 * does not retry towards those, so a settings page does not freeze the
 * screen for several time-outs per register when a card is unplugged. */
#define MB_MAX_CARDS 5
static volatile unsigned char card_silent[MB_MAX_CARDS];

/* A single frame is lost now and then on a healthy RS-485 link (the poll
 * loop measured a few per cent before it got its own retries). A settings
 * write that is sent once would then be dropped - "I set the input type but
 * it did not change". So every service transaction is tried up to three
 * times. FC06 writes are plain "set register" commands: repeating one that
 * did arrive (lost reply) sets the same value again. */
#define MB_SVC_TRIES 3

static int svc_tries(int slave)
{
    int card = slave - g_cfg.slave_base;
    if (card >= 0 && card < MB_MAX_CARDS && card_silent[card]) return 1;
    return MB_SVC_TRIES;
}

int mb_service_read(int slave, int fc, int addr, int n, uint16_t *out)
{
#ifdef RECORDER_SIM
    /* PC simulator in demo mode: the service pages talk to a simulated card */
    if (g_cfg.source != SRC_MODBUS) {
        int r = -1;
        for (int t = 0; t < MB_SVC_TRIES && r != 0; t++)
            r = card_sim_read(slave - g_cfg.slave_base, fc, addr, n, out);
        return r;
    }
#endif
    if (g_cfg.source != SRC_MODBUS || n < 1 || n > 32) return -1;
    int tries = svc_tries(slave), rc = -1;
    pthread_mutex_lock(&bus_mtx);
    for (int t = 0; t < tries && rc != 0; t++) {
        if (bus == SERIAL_BAD) break;
        if (t) msleep(5);                    /* bus turnaround before a retry */
        rc = mb_read_regs(bus, slave, fc, addr, n, out);
    }
    pthread_mutex_unlock(&bus_mtx);
    return rc;
}

int mb_service_write(int slave, int addr, uint16_t val)
{
#ifdef RECORDER_SIM
    if (g_cfg.source != SRC_MODBUS) {
        int r = -1;
        for (int t = 0; t < MB_SVC_TRIES && r != 0; t++)
            r = card_sim_write(slave - g_cfg.slave_base, addr, val);
        return r;
    }
#endif
    if (g_cfg.source != SRC_MODBUS) return -1;
    int tries = svc_tries(slave), rc = -1;
    pthread_mutex_lock(&bus_mtx);
    for (int t = 0; t < tries && rc != 0; t++) {
        if (bus == SERIAL_BAD) break;
        if (t) msleep(5);
        rc = mb_write_reg(bus, slave, addr, val);
    }
    pthread_mutex_unlock(&bus_mtx);
    return rc;
}

/* write a holding register and read it back: 0 only when the card really
 * holds the value. -1 = the card did not acknowledge the write, -2 = it
 * acknowledged but reads back something else (value refused), -3 = written
 * but the read-back failed (state unknown). */
int mb_service_write_verify(int slave, int addr, uint16_t val)
{
    uint16_t back;
    if (mb_service_write(slave, addr, val) != 0) return -1;
    if (mb_service_read(slave, 3, addr, 1, &back) != 0) return -3;
    return back == val ? 0 : -2;
}

/* Bus-wide baud change. Sequence per iAI_U8 firmware: the card replies
 * to the save-key write at the OLD baud, waits 50 ms for the response
 * to drain, then re-inits its UART at the new rate — so all cards are
 * programmed first, then our own port follows. The whole sequence runs
 * under bus_mtx so the poll thread can't interleave. */
static volatile int upd_slave;      /* (defined below: card loader) */

int comm_bus_baud_change(int new_baud, char *report, int rep_n)
{
    static const struct { int baud; uint16_t code; } tab[] = {
        { 9600, 1 }, { 19200, 2 }, { 38400, 3 }, { 57600, 4 }, { 115200, 5 }
    };
    uint16_t code = 0;
    for (int i = 0; i < 5; i++)
        if (tab[i].baud == new_baud) code = tab[i].code;

    if (report && rep_n > 0) report[0] = '\0';
    if (!code || g_cfg.source != SRC_MODBUS) {
        if (report) snprintf(report, rep_n, "Invalid rate / demo mode");
        return -1;
    }

    pthread_mutex_lock(&bus_mtx);

    if (bus == SERIAL_BAD) {
        pthread_mutex_unlock(&bus_mtx);
        if (report)
            snprintf(report, rep_n, "No card link - baud rate NOT changed");
        return -1;
    }
    if (upd_slave) {
        pthread_mutex_unlock(&bus_mtx);
        if (report)
            snprintf(report, rep_n, "A card firmware update is running - "
                                    "baud rate NOT changed");
        return -1;
    }

    /* phase 1: program every card at the current baud */
    int programmed = 0;
    for (int card = 0; card < g_cfg.cards; card++) {
        int slave = g_cfg.slave_base + card;
        if (mb_write_reg(bus, slave, REG_COMM_BAUD, code) == 0 &&
            mb_write_reg(bus, slave, REG_COMM_SAVE, 1221) == 0)
            programmed |= 1 << card;
    }
    if (!programmed) {
        /* no card took the new rate: the bus stays as it was */
        pthread_mutex_unlock(&bus_mtx);
        if (report)
            snprintf(report, rep_n, "No card accepted the new rate - "
                                    "baud rate NOT changed");
        return -1;
    }

    /* phase 2: let the cards re-init, then reopen our port to match */
    msleep(200);
    serial_close(bus);
    bus = serial_open(g_cfg.port, new_baud);
    if (bus == SERIAL_BAD) {
        /* the cards already run the new rate - keep it, report 0 verified */
        pthread_mutex_unlock(&bus_mtx);
        if (report) snprintf(report, rep_n, "Recorder port re-open failed");
        return 0;
    }

    /* phase 3: verify each card answers at the new rate */
    int pos = 0, ok_cnt = 0;
    for (int card = 0; card < g_cfg.cards; card++) {
        int slave = g_cfg.slave_base + card;
        uint16_t v = 0;
        int ok = 0;
        for (int try = 0; try < 2 && !ok; try++)
            ok = (mb_read_regs(bus, slave, 3, REG_COMM_BAUD, 1, &v) == 0 &&
                  v == code);
        if (ok) ok_cnt++;
        if (report && pos < rep_n)
            pos += snprintf(report + pos, (size_t)(rep_n - pos),
                            "%sCard %d: %s", card ? "   " : "", card + 1,
                            ok ? "OK" : (programmed & (1 << card))
                                        ? "no reply" : "not programmed");
    }

    pthread_mutex_unlock(&bus_mtx);
    return ok_cnt;
}

/* ---- card firmware update (RS-485 bootloader of the iUAI_8CH card) -------
 * The update core (card_update.c, a copy of the one in the card firmware
 * project) talks through upd_xfer(). Every exchange takes bus_mtx on its
 * own, so the poll loop goes on reading the OTHER cards between two frames;
 * the card being loaded is left alone by the poll loop (upd_slave) and its
 * channels show COMM. A card in boot mode ignores frames for other
 * addresses, and so do the other cards with ours. */
static volatile int upd_slave;      /* slave being loaded, 0 = none */

static int upd_xfer(void *ctx, const uint8_t *tx, int txlen, uint8_t *rx,
                    int rxmax, int timeout_ms)
{
    /* The end of an answer is SILENCE on the line, never "the CRC fits":
     * an answer whose last CRC byte is 00 already has a fitting CRC one
     * byte early (see the bootloader README). Same times as the bench
     * tool that passed on the real cards. */
    static uint8_t buf[320];
    int baud      = g_cfg.baud > 0 ? g_cfg.baud : 9600;
    int gap_ms    = 40 + 40000 / baud;
    int settle_ms = 30 + 22000 / baud;
    int n = 0, got, lim;
    (void)ctx;

    pthread_mutex_lock(&bus_mtx);
    if (bus == SERIAL_BAD) {
        pthread_mutex_unlock(&bus_mtx);
        return 0;
    }
    /* frame gap: the card in boot mode needs up to 4.1 ms of silence
     * after the poll traffic of the other cards */
    msleep(6);
    serial_flush(bus);
    if (serial_write(bus, tx, txlen) != txlen) {
        pthread_mutex_unlock(&bus_mtx);
        return 0;
    }
    lim = rxmax < (int)sizeof(buf) ? rxmax : (int)sizeof(buf);
    got = serial_read_some(bus, buf, lim, timeout_ms);
    while (got > 0) {
        n += got;
        if (n >= lim) break;
        got = serial_read_some(bus, buf + n, lim - n,
                               (n >= 5 && crc16(buf, n) == 0) ? settle_ms
                                                              : gap_ms);
    }
    serial_read_done(bus);
    if (n > 0) memcpy(rx, buf, (size_t)n);
    pthread_mutex_unlock(&bus_mtx);
    return n;
}

static void upd_sleep(void *ctx, int ms) { (void)ctx; msleep(ms); }

#ifdef RECORDER_SIM
/* PC simulator in demo mode: three pretend cards, so the update page can
 * be tried without hardware. Nothing here runs on the recorder. */
static uint16_t sim_card_fw[MB_MAX_CARDS] =
    { 0x0213, 0x0213, 0x0213, 0x0213, 0x0213 };
#endif

int comm_card_query(int slave, uint16_t *fw, uint16_t *boot, int *bootmode)
{
    uint16_t r[2];
    *fw = 0; *boot = 0; *bootmode = 0;
#ifdef RECORDER_SIM
    if (g_cfg.source != SRC_MODBUS) {
        int card = slave - g_cfg.slave_base;
        if (card < 0 || card >= MB_MAX_CARDS) return -1;
        *fw = sim_card_fw[card]; *boot = 0x0103;
        return 0;
    }
#endif
    if (g_cfg.source != SRC_MODBUS) return -1;
    if (mb_service_read(slave, 4, BL_IR_FW_VERSION, 2, r) == 0) {
        *fw = r[0]; *boot = r[1];
        return 0;
    }
    /* no Modbus answer: a card left in boot mode by an update that was
     * cut short answers the bootloader's own question */
    cu_port_t p = { NULL, upd_xfer, upd_sleep, NULL };
    cu_info_t info;
    if (cu_info(&p, (uint8_t)slave, &info) == CU_OK) {
        *bootmode = 1;
        *boot = info.boot_version;
        *fw   = info.app_valid ? info.app_version : 0;
        return 0;
    }
    return -1;
}

int comm_card_update(int slave, const uint8_t *file, uint32_t len,
                     cu_result_t *res,
                     void (*progress)(void *, int, uint32_t, uint32_t),
                     void *ctx)
{
    int card = slave - g_cfg.slave_base;
#ifdef RECORDER_SIM
    if (g_cfg.source != SRC_MODBUS) {
        cu_image_t img;
        int r = cu_image_check(file, len, &img);
        if (r != CU_OK) return r;
        if (card < 0 || card >= MB_MAX_CARDS) return CU_E_NO_ANSWER;
        if (progress) progress(ctx, CU_STAGE_ENTER, 0, img.size);
        msleep(600);
        for (uint32_t d = 0; d <= img.size; d += img.size / 25 + 1) {
            if (progress) progress(ctx, CU_STAGE_DATA, d, img.size);
            msleep(120);
        }
        if (progress) progress(ctx, CU_STAGE_START, 0, 0);
        msleep(600);
        if (res) {
            memset(res, 0, sizeof(*res));
            res->old_version = sim_card_fw[card];
            res->new_version = img.version;
            res->boot_version = 0x0103;
        }
        sim_card_fw[card] = img.version;
        return CU_OK;
    }
#endif
    if (g_cfg.source != SRC_MODBUS || slave < 1 || slave > 247)
        return CU_E_NO_ANSWER;

    cu_port_t p = { ctx, upd_xfer, upd_sleep, progress };
    upd_slave = slave;
    /* the card measures nothing while it is in boot mode */
    if (card >= 0 && card < g_cfg.cards) {
        data_lock();
        for (int c = 0; c < CH_PER_GROUP; c++)
            g_ch[card * CH_PER_GROUP + c].status = CH_COMM;
        data_unlock();
    }
    int r = cu_update(&p, (uint8_t)slave, file, len, res);
    upd_slave = 0;
    return r;
}

/* mINT-08AI input type table, document m25A/om/101 issue 11 */
const char *mb_type_name(unsigned code)
{
    static const char *names[] = {
        "Skip",      /* 0  channel off            */
        "TC E",      /* 1  -200..1000 C           */
        "TC J",      /* 2  -200..1200 C           */
        "TC K",      /* 3  -200..1350 C           */
        "TC T",      /* 4  -200..400 C            */
        "TC B",      /* 5   450..1800 C           */
        "TC R",      /* 6   0..1750 C             */
        "TC S",      /* 7   0..1750 C             */
        "TC N",      /* 8  -200..1300 C           */
        "Pt-100",    /* 9  -200..850 C, 3-wire    */
        "Cu-53",     /* 10 -210..210 C            */
        "Ni-120",    /* 11 -80..210 C             */
        "0-20 mA",   /* 12 */
        "4-20 mA",   /* 13 */
        "Ohms",      /* 14 0..2000 ohm            */
        "50 mV",     /* 15 -10..+50 mV            */
        "100 mV",    /* 16 0..100 mV              */
        "250 mV",    /* 17 0..250 mV              */
        "0-5 V",     /* 18 */
        "0-10 V",    /* 19 */
    };
    return code < 20 ? names[code] : "Unknown";
}

static void type_to_name(uint16_t code, char *out, int n)
{
    snprintf(out, n, "%s", mb_type_name(code));
}

void comm_refresh_types(int card)
{
    uint16_t t[CH_PER_GROUP], dec[CH_PER_GROUP];
    if (mb_service_read(g_cfg.slave_base + card, 3, REG_TYPE,
                        CH_PER_GROUP, t) != 0) return;
    int dec_ok = (mb_service_read(g_cfg.slave_base + card, 3, REG_DECIMALS,
                                  CH_PER_GROUP, dec) == 0);
    data_lock();
    for (int c = 0; c < CH_PER_GROUP; c++) {
        channel_t *ch = &g_ch[card * CH_PER_GROUP + c];
        type_to_name(t[c], ch->sensor, (int)sizeof(ch->sensor));
        /* scaling: temperature types are x10; V/I use the card's
         * decimals register (value = counts / 10^dec) */
        if (t[c] >= 12 && t[c] <= 19) {
            int d = (dec_ok && dec[c] <= 5) ? (int)dec[c] : 3;
            float dv = 1.0f;
            while (d-- > 0) dv *= 10.0f;
            ch->div = dv;
        } else {
            ch->div = 10.0f;
            /* RTD/TC always measure in degrees Celsius */
            if (t[c] >= 1 && t[c] <= 11)
                snprintf(ch->unit, sizeof(ch->unit), "\xC2\xB0""C");
        }
    }
    data_unlock();
}

/* ---- interrupted calibration: put the channel back (see comm.h) ---- */
static volatile int cal_hold;

void comm_cal_hold(int on) { cal_hold = on; }

static int rec_rd(void *ctx, int fc, int addr, int n, uint16_t *out)
{
    return mb_service_read(*(int *)ctx, fc, addr, n, out);
}
static int rec_wr(void *ctx, int addr, uint16_t val)
{
    return mb_service_write(*(int *)ctx, addr, val);
}

int comm_cal_recover(void)
{
    cal_home_t h;
    int card;
    if (cal_home_load(CAL_HOME_FILE, &card, &h) != 0) return 0;
    if (card >= g_cfg.cards) { remove(CAL_HOME_FILE); return 0; }

    int slave = g_cfg.slave_base + card;
    cal_io_t io = { rec_rd, rec_wr, &slave };
    mb_service_write(slave, REG_CAL_SELECT, 0);      /* end any cal session */
    if (cal_home_restore(&h, &io) != CAL_R_OK) return -1;

    remove(CAL_HOME_FILE);
    comm_refresh_types(card);
    event_log("CAL", "Card %d CH%d set back to %s after an interrupted"
              " calibration", card + 1, h.ch + 1,
              mb_type_name((unsigned)h.type));
    return 1;
}

static float regs_to_float(const uint16_t *r)
{
    union { uint32_t u; float f; } v;
    if (g_cfg.word_order == 1)          /* ABCD: high word first */
        v.u = ((uint32_t)r[0] << 16) | r[1];
    else                                /* CDAB: low word first */
        v.u = ((uint32_t)r[1] << 16) | r[0];
    return v.f;
}

/* COMM debounce. A single dropped / garbled RS-485 frame used to flip a
 * whole card (8 channels) to CH_COMM for one cycle and back the next, so a
 * ~2.5% frame-loss rate produced tens of thousands of false COMM alarms a
 * day. Now each card's read is retried a few times per cycle, and the card
 * is only declared CH_COMM after several consecutive cycles still fail - a
 * genuine, sustained link loss - while a brief blip keeps the last values. */
#define MB_TRIES     3   /* read attempts per card, per poll cycle */
#define MB_COMM_MISS 3   /* consecutive failed cycles before CH_COMM */

void *comm_modbus_thread(void *arg)
{
    (void)arg;
    int card_fail[5] = { 0 };   /* consecutive failed cycles, per card */
    int card_down[5] = { 0 };   /* 1 once logged as not-responding (edge) */
    int first_ok[5]  = { 0 };   /* types read since the card first answered */

    while (1) {
        hb_beat(HB_COMM);            /* the watchdog also covers this loop */
        serial_t cur;
        pthread_mutex_lock(&bus_mtx);
        cur = bus;
        pthread_mutex_unlock(&bus_mtx);

        if (cur == SERIAL_BAD) {
            /* open outside the lock - this may block for seconds and
             * must not stall the locked service API / teardown */
            serial_t h = serial_open(g_cfg.port, g_cfg.baud);
            if (h == SERIAL_BAD) {
                link_ok = 0;
                data_lock();
                for (int i = 0; i < g_cfg.cards * CH_PER_GROUP; i++)
                    g_ch[i].status = CH_COMM;
                data_unlock();
                alarm_eval();
                msleep(2000);
                continue;
            }
            /* publish the handle under the lock; if a baud change (or an
             * earlier pass) already installed one, keep that and drop ours
             * so the fd/handle isn't leaked and the read path can't race */
            pthread_mutex_lock(&bus_mtx);
            if (bus == SERIAL_BAD) {
                bus = h;
                h = SERIAL_BAD;
            }
            pthread_mutex_unlock(&bus_mtx);
            if (h != SERIAL_BAD) {
                serial_close(h);
            } else {
                /* new connection: fetch each card's input types
                 * (comm_refresh_types locks bus_mtx itself, so it must
                 * run without the lock held) */
                for (int card = 0; card < g_cfg.cards; card++)
                    comm_refresh_types(card);
            }
        }

        /* a calibration that was cut short (power off) left CH1 of a card
         * on another input type: put it back, retrying until it works */
        {
            static time_t rec_last;
            time_t tn = time(NULL);
            if (!cal_hold && tn - rec_last >= 10) {
                rec_last = tn;
                comm_cal_recover();
            }
        }

        int any_ok = 0;
        int nreg = (g_cfg.fmt == FMT_FLOAT) ? 16 : 8;
        float scale = (g_cfg.fmt == FMT_I16_10)  ? 10.0f :
                      (g_cfg.fmt == FMT_I16_100) ? 100.0f : 1.0f;

        uint32_t cycle_start = now_ms();

        /* channels of cards that are no longer fitted ("Cards fitted"
         * lowered) are not polled: show and store them as SKIP instead of
         * freezing at their last value / status */
        data_lock();
        for (int i = g_cfg.cards * CH_PER_GROUP; i < CH_TOTAL; i++)
            if (i >= 0) g_ch[i].status = CH_SKIP;
        data_unlock();

        for (int card = 0; card < g_cfg.cards; card++) {
            uint16_t regs[16];
            int slave = g_cfg.slave_base + card;

            /* a card that is taking new firmware is in boot mode: do not
             * poll it (its channels show COMM), and do not count the
             * silence as a lost link - the bus must stay open */
            if (slave == upd_slave) {
                any_ok = 1;
                continue;
            }

            /* retry a few times within the cycle to ride out transient
             * single-frame glitches before counting this cycle as a miss */
            pthread_mutex_lock(&bus_mtx);
            int ok = 0;
            for (int attempt = 0; attempt < MB_TRIES && !ok; attempt++) {
                if (bus == SERIAL_BAD) break;
                ok = (mb_read_regs(bus, slave, g_cfg.func,
                                   g_cfg.reg_base, nreg, regs) == 0);
                if (!ok && attempt < MB_TRIES - 1) msleep(2);
            }
            pthread_mutex_unlock(&bus_mtx);

            if (!ok) {
                /* debounce: a brief blip keeps the last good values; only
                 * after MB_COMM_MISS consecutive bad cycles is the card
                 * really gone, and its channels marked CH_COMM */
                if (card_fail[card] < 255) card_fail[card]++;
                if (card_fail[card] >= MB_COMM_MISS) {
                    data_lock();
                    for (int c = 0; c < CH_PER_GROUP; c++)
                        g_ch[card * CH_PER_GROUP + c].status = CH_COMM;
                    data_unlock();
                    /* audit the monitoring gap: a single card can fail while
                     * the bus (any_ok) still looks up, so this per-card edge
                     * is the only record that CH n..n+7 went unmonitored */
                    if (card < MB_MAX_CARDS) card_silent[card] = 1;
                    if (!card_down[card]) {
                        card_down[card] = 1;
                        event_log("COMM", "Card %d (slave %d) not responding"
                                  " - CH%d-%d unmonitored",
                                  card + 1, slave,
                                  card * CH_PER_GROUP + 1,
                                  card * CH_PER_GROUP + CH_PER_GROUP);
                    }
                }
                if (card < g_cfg.cards - 1) msleep(3);
                continue;
            }
            int came_back = card_down[card] || !first_ok[card];
            if (card_down[card]) {
                card_down[card] = 0;
                event_log("COMM", "Card %d (slave %d) responding again"
                          " - CH%d-%d monitored", card + 1, slave,
                          card * CH_PER_GROUP + 1,
                          card * CH_PER_GROUP + CH_PER_GROUP);
            }
            card_fail[card] = 0;
            if (card < MB_MAX_CARDS) card_silent[card] = 0;
            /* a card that was off when the link came up, or that was
             * swapped / power-cycled, may have other input types than the
             * ones read at start: read them again now (bus_mtx is free) */
            if (came_back) {
                first_ok[card] = 1;
                comm_refresh_types(card);
            }

            data_lock();
            for (int c = 0; c < CH_PER_GROUP; c++) {
                channel_t *ch = &g_ch[card * CH_PER_GROUP + c];
                float cnt;   /* raw reading from the card (count for linear) */
                if (g_cfg.fmt == FMT_FLOAT) {
                    cnt = regs_to_float(&regs[c * 2]);
                } else {
                    int16_t raw = (int16_t)regs[c];
                    if (raw == 32764) { ch->status = CH_SKIP;  continue; }
                    if (raw == 32765) { ch->status = CH_UNDER; continue; }
                    if (raw == 32766) { ch->status = CH_OVER;  continue; }
                    if (raw == 32767) { ch->status = CH_OPEN;  continue; }
                    cnt = (float)raw;
                }
                if (ch->lin && ch->cnt_hi != ch->cnt_lo) {
                    /* linear input: card sends raw ADC counts, scale to range.
                     * value = lo + (cnt - cnt_lo)*(hi-lo)/(cnt_hi-cnt_lo) */
                    ch->value = ch->lo +
                        (cnt - ch->cnt_lo) * (ch->hi - ch->lo) /
                        (ch->cnt_hi - ch->cnt_lo);
                } else if (g_cfg.fmt == FMT_FLOAT) {
                    ch->value = cnt;                 /* card pre-calculated */
                } else {
                    ch->value = cnt / (ch->div > 0 ? ch->div : scale);
                }
                ch->value += ch->offset;   /* calibration offset (PV trim) */
                if (!isfinite(ch->value)) {   /* garbage float from the card */
                    ch->value  = 0;
                    ch->status = CH_OPEN;
                    continue;
                }
                if (ch->status == CH_COMM || ch->status == CH_OPEN ||
                    ch->status == CH_SKIP || ch->status == CH_UNDER ||
                    ch->status == CH_OVER)
                    ch->status = CH_OK;
            }
            data_unlock();
            if (ok) any_ok = 1;

            /* short silent gap between frames for RS-485 bus turnaround
             * (Modbus needs >= 3.5 char times); keeps cards from colliding */
            if (card < g_cfg.cards - 1) msleep(3);
        }

        /* pace the WHOLE scan to poll_ms (default 200 ms) so every card
         * refreshes ~5x/s, instead of the old fixed ~1 s cycle. If the bus
         * transactions already took longer, poll again immediately. */
        {
            int target  = g_cfg.poll_ms > 0 ? g_cfg.poll_ms : 200;
            uint32_t el = now_ms() - cycle_start;
            if ((int)el < target) msleep(target - (int)el);
        }

        /* log link transitions to the event trail */
        {
            static int prev_link = -1;
            if (any_ok != prev_link) {
                if (prev_link != -1 || any_ok)
                    event_log("COMM", any_ok ? "Card link up"
                                             : "Card link down");
                prev_link = any_ok;
            }
        }

        link_ok = any_ok;
        if (!any_ok) {
            pthread_mutex_lock(&bus_mtx);
            if (bus != SERIAL_BAD) { serial_close(bus); bus = SERIAL_BAD; }
            pthread_mutex_unlock(&bus_mtx);
        }

        alarm_eval();   /* runs every scan so alarms react at the poll rate */

        /* the live ring is one sample per second (1 h history); push at 1 Hz
         * even though the bus now scans several times a second */
        {
            static uint32_t last_push = 0;
            uint32_t t = now_ms();
            if (t - last_push >= 1000) { last_push = t; data_live_push(); }
        }
    }
    return NULL;
}
