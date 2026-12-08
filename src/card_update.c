/******************************************************************************
 * card_update.c - firmware update of an iUAI_8CH card over RS-485 (master side)
 * See card_update.h. Protocol: boot_shared.h (include path must reach it).
 *****************************************************************************/
#define BL_WANT_CRC16
#define BL_WANT_CRC32
#include "boot_shared.h"
#include "card_update.h"

#define T_SHORT_MS        300      /* INFO, Modbus read / write                           */
#define T_DATA_MS        1500      /* DATA: block erase + write + read back               */
#define T_BEGIN_MS       2000
#define T_END_MS         6000      /* CRC over the image twice + internal verify          */
#define ENTER_WAIT_MS    8000      /* firmware -> record -> reset -> bootloader answers   */
#define BACK_WAIT_MS    25000      /* bootloader -> reset -> firmware has scanned 8 ch    */
#define DATA_TRIES          5
#define MAX_RESTARTS        2

static void put32be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static uint32_t get32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint32_t get32le(const uint8_t *p)
{
    return ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | (uint32_t)p[0];
}

static void progress(const cu_port_t *p, int stage, uint32_t done, uint32_t total)
{
    if (p->progress != 0) { p->progress(p->ctx, stage, done, total); }
}

/* add the CRC, exchange one frame. Returns the answer length (CRC checked, address checked), 0 = none / damaged */
static int exchange(const cu_port_t *p, uint8_t *tx, int n, uint8_t *rx, int rxmax, int timeout_ms)
{
    uint16_t crc = bl_crc16(tx, (uint16_t)n);
    int      got;

    tx[n]     = (uint8_t)crc;
    tx[n + 1] = (uint8_t)(crc >> 8);
    got = p->xfer(p->ctx, tx, n + 2, rx, rxmax, timeout_ms);
    if ((got < 5) || (rx[0] != tx[0]) || (bl_crc16(rx, (uint16_t)got) != 0U)) { return 0; }
    return got;
}

/* one bootloader command.
   returns  >= 0  status byte of the bootloader (answer payload in out[0..*outlen-1])
            -1    no answer
            -2    the firmware answered (Modbus exception): the card is not in boot mode */
static int boot_cmd(const cu_port_t *p, uint8_t addr, uint8_t cmd, const uint8_t *payload, int plen,
                    uint8_t *out, int *outlen, int timeout_ms, int tries, cu_result_t *res)
{
    uint8_t tx[8 + 5 + BL_MAX_DATA];
    uint8_t rx[64];
    int     t;
    int     i;
    int     got;

    for (t = 0; t < tries; t++)
    {
        tx[0] = addr; tx[1] = BL_FC; tx[2] = cmd;
        for (i = 0; i < plen; i++) { tx[3 + i] = payload[i]; }
        got = exchange(p, tx, 3 + plen, rx, (int)sizeof(rx), timeout_ms);
        if ((got == 5) && (rx[1] == (uint8_t)(BL_FC | 0x80U))) { return -2; }
        if ((got >= 6) && (rx[1] == BL_FC) && (rx[2] == cmd))
        {
            if (outlen != 0)
            {
                *outlen = got - 6;
                for (i = 0; i < got - 6; i++) { out[i] = rx[4 + i]; }
            }
            return (int)rx[3];
        }
        if ((t + 1 < tries) && (res != 0)) { res->retries++; }
        p->sleep_ms(p->ctx, 20);
    }
    return -1;
}

int cu_image_check(const uint8_t *file, uint32_t len, cu_image_t *img)
{
    uint32_t crc = BL_CRC32_INIT;
    uint32_t i;

    if ((len < 16UL) || (file[0] != 'J') || (file[1] != 'F') || (file[2] != 'W') || (file[3] != '1')) { return CU_E_FILE; }
    img->product = (uint16_t)(file[4] | ((uint16_t)file[5] << 8));
    img->version = (uint16_t)(file[6] | ((uint16_t)file[7] << 8));
    img->size    = get32le(&file[8]);
    img->crc     = get32le(&file[12]);
    img->data    = &file[16];
    if ((img->size != (len - 16UL)) || (img->size < BL_APP_MIN_SIZE) || (img->size > BL_APP_MAX_SIZE) ||
        ((img->size & 3UL) != 0UL) || (img->data[0] != BL_BR_OPCODE)) { return CU_E_FILE; }
    for (i = 0UL; i < img->size; i++) { crc = bl_crc32_byte(crc, img->data[i]); }
    if (bl_crc32_final(crc) != img->crc) { return CU_E_FILE; }
    if (img->product != BL_PRODUCT_ID) { return CU_E_PRODUCT; }
    return CU_OK;
}

int cu_info(const cu_port_t *p, uint8_t addr, cu_info_t *info)
{
    uint8_t out[64];
    int     n  = 0;
    int     st = boot_cmd(p, addr, BL_CMD_INFO, 0, 0, out, &n, T_SHORT_MS, 2, 0);

    if (st == -2) { return 1; }
    if ((st != BL_ST_OK) || (n != (int)BL_INFO_LEN)) { return CU_E_NO_ANSWER; }
    info->boot_version = (uint16_t)(((uint16_t)out[0] << 8) | out[1]);
    info->product      = (uint16_t)(((uint16_t)out[2] << 8) | out[3]);
    info->app_valid    = out[4];
    info->app_version  = (uint16_t)(((uint16_t)out[5] << 8) | out[6]);
    info->app_size     = get32be(&out[7]);
    info->app_crc      = get32be(&out[11]);
    info->state        = out[15];
    info->next_off     = get32be(&out[16]);
    info->max_data     = out[20];
    return CU_OK;
}

int cu_read_versions(const cu_port_t *p, uint8_t addr, uint16_t *fw, uint16_t *boot)
{
    uint8_t tx[10];
    uint8_t rx[16];
    int     got;

    tx[0] = addr; tx[1] = 0x04U;
    tx[2] = 0U;   tx[3] = (uint8_t)BL_IR_FW_VERSION;
    tx[4] = 0U;   tx[5] = 2U;
    got = exchange(p, tx, 6, rx, (int)sizeof(rx), T_SHORT_MS);
    if ((got != 9) || (rx[1] != 0x04U) || (rx[2] != 4U)) { return CU_E_NO_ANSWER; }
    *fw   = (uint16_t)(((uint16_t)rx[3] << 8) | rx[4]);
    *boot = (uint16_t)(((uint16_t)rx[5] << 8) | rx[6]);
    return CU_OK;
}

/* firmware running -> boot mode. CU_OK when the bootloader answers INFO. */
static int enter_boot(const cu_port_t *p, uint8_t addr, cu_info_t *info, cu_result_t *res)
{
    uint8_t  tx[10];
    uint8_t  rx[16];
    uint16_t fw = 0U;
    uint16_t boot = 0U;
    int      waited;
    int      r;
    int      got;

    /* the firmware is silent for the first seconds after power-up: keep asking for a while */
    for (waited = 0; ; waited += 500)
    {
        r = cu_info(p, addr, info);
        if (r == CU_OK) { return CU_OK; }                       /* already in boot mode */
        if (cu_read_versions(p, addr, &fw, &boot) == CU_OK) { break; }
        if (waited >= ENTER_WAIT_MS) { return CU_E_NO_ANSWER; }
        p->sleep_ms(p->ctx, 500);
    }
    res->old_version  = fw;
    res->boot_version = boot;
    if (boot == 0U) { return CU_E_NO_BOOTLOADER; }

    tx[0] = addr; tx[1] = 0x06U;
    tx[2] = (uint8_t)(BL_HR_BOOT_CMD >> 8); tx[3] = (uint8_t)(BL_HR_BOOT_CMD & 0xFFU);
    tx[4] = (uint8_t)(BL_BOOT_KEY >> 8);    tx[5] = (uint8_t)(BL_BOOT_KEY & 0xFFU);
    got = exchange(p, tx, 6, rx, (int)sizeof(rx), T_SHORT_MS);
    if ((got == 5) && (rx[1] == 0x86U)) { return CU_E_NO_BOOTLOADER; }      /* old firmware: no such register */
    /* a lost echo is not an error: the INFO below tells whether the card went */

    for (waited = 0; waited < ENTER_WAIT_MS; waited += 250)
    {
        p->sleep_ms(p->ctx, 250);
        if (cu_info(p, addr, info) == CU_OK) { return CU_OK; }
    }
    return CU_E_ENTER;
}

/* BEGIN + all DATA frames + END. CU_OK, or CU_E_x with res->last_status set; 1 = try the whole transfer again */
static int transfer(const cu_port_t *p, uint8_t addr, const cu_image_t *img, uint8_t max_data, cu_result_t *res)
{
    uint8_t   pl[5 + BL_MAX_DATA];
    uint8_t   out[64];
    cu_info_t info;
    uint32_t  off = 0UL;
    uint32_t  next;
    uint32_t  n;
    uint32_t  i;
    int       outlen = 0;
    int       st;
    int       resync = 0;
    int       odd = 0;

    progress(p, CU_STAGE_ERASE, 0UL, img->size);
    pl[0] = (uint8_t)(img->product >> 8); pl[1] = (uint8_t)img->product;
    pl[2] = (uint8_t)(img->version >> 8); pl[3] = (uint8_t)img->version;
    put32be(&pl[4], img->size);
    put32be(&pl[8], img->crc);
    st = boot_cmd(p, addr, BL_CMD_BEGIN, pl, 12, out, &outlen, T_BEGIN_MS, 3, res);
    if (st != BL_ST_OK)
    {
        res->last_status = (uint8_t)((st < 0) ? 0xFFU : (unsigned)st);
        return (st == BL_ST_FLASH) ? 1 : CU_E_BEGIN;
    }

    while (off < img->size)
    {
        n = img->size - off;
        if (n > (uint32_t)max_data) { n = (uint32_t)max_data; }
        put32be(&pl[0], off);
        pl[4] = (uint8_t)n;
        for (i = 0UL; i < n; i++) { pl[5 + i] = img->data[off + i]; }
        st = boot_cmd(p, addr, BL_CMD_DATA, pl, (int)(5UL + n), out, &outlen, T_DATA_MS, DATA_TRIES, res);
        if (((st == BL_ST_OK) || (st == BL_ST_SEQ)) && (outlen == 4))
        {
            /* the card says where it is: follow it (a frame whose answer was lost is not sent twice) */
            next = get32be(out);
            if ((next > img->size) || ((next & 3UL) != 0UL)) { res->last_status = (uint8_t)st; return CU_E_DATA; }
            if (st == BL_ST_SEQ)
            {
                resync++;
                if (resync > 20) { res->last_status = BL_ST_SEQ; return CU_E_DATA; }
            }
            off = next;
            progress(p, CU_STAGE_DATA, off, img->size);
            continue;
        }
        if ((st == BL_ST_OK) && (odd < 20))
        {
            /* "done" without the 4 bytes of the next offset: not a whole answer (a transport that cut it
               short). The same frame again: the card answers where it is, nothing is written twice. */
            odd++;
            res->retries++;
            continue;
        }
        res->last_status = (uint8_t)((st < 0) ? 0xFFU : (unsigned)st);
        /* session lost (card restarted, e.g. supply dip) or a flash error: start again from BEGIN */
        if ((st == BL_ST_STATE) || (st == BL_ST_FLASH) || (st == BL_ST_VERIFY)) { return 1; }
        return CU_E_DATA;
    }

    progress(p, CU_STAGE_VERIFY, img->size, img->size);
    st = boot_cmd(p, addr, BL_CMD_END, 0, 0, out, &outlen, T_END_MS, 1, res);
    if (st == BL_ST_OK) { return CU_OK; }
    if (st < 0)
    {
        /* answer lost: the card itself tells whether the image is in and good */
        if ((cu_info(p, addr, &info) == CU_OK) && (info.app_valid != 0U) &&
            (info.app_crc == img->crc) && (info.app_size == img->size)) { return CU_OK; }
        res->last_status = 0xFFU;
        return 1;
    }
    res->last_status = (uint8_t)st;
    return ((st == BL_ST_CRC) || (st == BL_ST_VERIFY) || (st == BL_ST_FLASH) || (st == BL_ST_STATE)) ? 1 : CU_E_END;
}

int cu_update(const cu_port_t *p, uint8_t addr, const uint8_t *file, uint32_t len, cu_result_t *res)
{
    cu_image_t img;
    cu_info_t  info;
    cu_result_t local;
    uint16_t   fw = 0U;
    uint16_t   boot = 0U;
    uint8_t    max_data;
    int        r;
    int        waited;
    int        st;

    if (res == 0) { res = &local; }
    res->old_version = 0U; res->new_version = 0U; res->boot_version = 0U;
    res->last_status = 0U; res->retries = 0U;     res->restarts = 0U;

    /* nothing is sent to the card before the file has been checked completely */
    r = cu_image_check(file, len, &img);
    if (r != CU_OK) { return r; }

    progress(p, CU_STAGE_ENTER, 0UL, img.size);
    r = enter_boot(p, addr, &info, res);
    if (r != CU_OK) { return r; }
    res->boot_version = info.boot_version;
    if (info.product != img.product) { return CU_E_PRODUCT; }
    max_data = (uint8_t)(info.max_data & 0xFCU);
    if ((max_data == 0U) || (max_data > BL_MAX_DATA)) { max_data = BL_MAX_DATA; }

    for (;;)
    {
        r = transfer(p, addr, &img, max_data, res);
        if (r != 1) { break; }
        if (res->restarts >= MAX_RESTARTS) { r = CU_E_DATA; break; }
        res->restarts++;
        p->sleep_ms(p->ctx, 500);
        if (cu_info(p, addr, &info) != CU_OK)                   /* card restarted: wait until it is back in boot mode */
        {
            for (waited = 0; waited < ENTER_WAIT_MS; waited += 250)
            {
                p->sleep_ms(p->ctx, 250);
                if (cu_info(p, addr, &info) == CU_OK) { break; }
            }
        }
    }
    if (r != CU_OK) { return r; }

    progress(p, CU_STAGE_START, 0UL, 0UL);
    st = boot_cmd(p, addr, BL_CMD_RUN, 0, 0, 0, 0, T_SHORT_MS, 2, res);
    if (st > 0) { res->last_status = (uint8_t)st; return CU_E_RUN; }
    /* st < 0: answer lost or the card is already on its way - the version check decides */

    for (waited = 0; waited < BACK_WAIT_MS; waited += 500)
    {
        p->sleep_ms(p->ctx, 500);
        if (cu_read_versions(p, addr, &fw, &boot) == CU_OK)
        {
            res->new_version = fw;
            return (fw == img.version) ? CU_OK : CU_E_VERSION;
        }
    }
    return CU_E_NOT_BACK;
}

const char *cu_strerror(int code)
{
    if (code == CU_OK)              { return "done"; }
    if (code == CU_E_FILE)          { return "not a valid firmware file (header, length or check sum)"; }
    if (code == CU_E_PRODUCT)       { return "firmware file is for another product"; }
    if (code == CU_E_NO_ANSWER)     { return "no answer from the card"; }
    if (code == CU_E_NO_BOOTLOADER) { return "card has no bootloader (or old firmware): program it by cable once"; }
    if (code == CU_E_ENTER)         { return "card did not enter boot mode"; }
    if (code == CU_E_BEGIN)         { return "bootloader refused the firmware"; }
    if (code == CU_E_DATA)          { return "transfer failed (card stays in boot mode, repeat the update)"; }
    if (code == CU_E_END)           { return "check of the loaded firmware failed (card stays in boot mode, repeat the update)"; }
    if (code == CU_E_RUN)           { return "bootloader would not start the firmware"; }
    if (code == CU_E_VERSION)       { return "card answers again, but not with the new firmware version"; }
    if (code == CU_E_NOT_BACK)      { return "firmware loaded and verified, but the card did not answer afterwards"; }
    return "unknown error";
}
