/******************************************************************************
 * card_update.h - firmware update of an iUAI_8CH card over RS-485 (master side)
 *
 * Portable C, no operating-system calls: the caller supplies the serial port as
 * three functions. The same file is used by
 *   - card_update_cli.c  : command line tool for a PC / Raspberry Pi
 *   - the PC host test of the bootloader (iUAI_8CH_BOOT_V1.0/hosttest)
 *   - (intended) the recorder's communication thread, which owns the port
 * Protocol and numbers: boot_shared.h.
 *****************************************************************************/
#ifndef CARD_UPDATE_H
#define CARD_UPDATE_H

#include <stdint.h>

#define CU_OK                 0
#define CU_E_FILE            -1    /* not a firmware image / damaged file                         */
#define CU_E_PRODUCT         -2    /* image is for another product                                */
#define CU_E_NO_ANSWER       -3    /* nothing answers on this address                             */
#define CU_E_NO_BOOTLOADER   -4    /* firmware runs but reports no bootloader (program by cable)  */
#define CU_E_ENTER           -5    /* card did not come up in boot mode                           */
#define CU_E_BEGIN           -6    /* bootloader refused the image                                */
#define CU_E_DATA            -7    /* transfer failed                                             */
#define CU_E_END             -8    /* check of the complete image failed                          */
#define CU_E_RUN             -9    /* bootloader would not start the firmware                     */
#define CU_E_VERSION        -10    /* firmware answers again but not with the new version         */
#define CU_E_NOT_BACK       -11    /* image loaded and verified, firmware did not answer in time  */

#define CU_STAGE_ENTER        1
#define CU_STAGE_ERASE        2
#define CU_STAGE_DATA         3
#define CU_STAGE_VERIFY       4
#define CU_STAGE_START        5

typedef struct
{
    void *ctx;
    /* Send tx[0..txlen-1] (the bus must be quiet for a frame gap first), then collect the answer frame.
       Returns the number of bytes received, 0 = no answer within timeout_ms. */
    int  (*xfer)(void *ctx, const uint8_t *tx, int txlen, uint8_t *rx, int rxmax, int timeout_ms);
    void (*sleep_ms)(void *ctx, int ms);
    void (*progress)(void *ctx, int stage, uint32_t done, uint32_t total);     /* may be 0 */
} cu_port_t;

typedef struct
{
    uint16_t       product;
    uint16_t       version;
    uint32_t       size;
    uint32_t       crc;
    const uint8_t *data;
} cu_image_t;

typedef struct
{
    uint16_t boot_version;
    uint16_t product;
    uint8_t  app_valid;
    uint16_t app_version;
    uint32_t app_size;
    uint32_t app_crc;
    uint8_t  state;
    uint32_t next_off;
    uint8_t  max_data;
} cu_info_t;

typedef struct
{
    uint16_t old_version;        /* firmware version before (0 = unknown: card was already in boot mode) */
    uint16_t new_version;        /* firmware version read back after the update                          */
    uint16_t boot_version;
    uint8_t  last_status;        /* last status byte of the bootloader (BL_ST_x)                         */
    uint16_t retries;            /* frames that had to be repeated                                       */
    uint16_t restarts;           /* transfers started again from the beginning                           */
} cu_result_t;

/* check a .jfw file in memory (header, length, CRC-32 of the payload) */
int cu_image_check(const uint8_t *file, uint32_t len, cu_image_t *img);

/* ask a card in boot mode. CU_OK = it answered as a bootloader; 1 = the firmware answered (not in boot mode);
   CU_E_NO_ANSWER = nothing */
int cu_info(const cu_port_t *p, uint8_t addr, cu_info_t *info);

/* read firmware and bootloader version from the running firmware (input registers 30, 31) */
int cu_read_versions(const cu_port_t *p, uint8_t addr, uint16_t *fw, uint16_t *boot);

/* the complete update: enter boot mode, transfer, verify, start, check the new version */
int cu_update(const cu_port_t *p, uint8_t addr, const uint8_t *file, uint32_t len, cu_result_t *res);

const char *cu_strerror(int code);

#endif /* CARD_UPDATE_H */
