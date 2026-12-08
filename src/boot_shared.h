/***********************************************************************************************************************
* File Name    : boot_shared.h
* Description  : Definitions shared by the RS-485 bootloader (iUAI_8CH_BOOT_V1.0), the card firmware
*                (iUAI_8CH_V2.1), the PC host tests and the update tool (tools\card_update).
*                KEEP THE COPIES IN BOTH PROJECTS IDENTICAL (hosttest\build.sh compares them).
*
* Code flash (RL78/G13 R5F100GE, 64 KB, 1 KB blocks)
*   0x0000-0x1FFF  blocks 0-7    bootloader: reset vector, forwarded vectors, option bytes, flash library.
*                                Never rewritten in the field. Identity record at 0x1FF0.
*   0x2000-0x20FF                firmware jump table: 64 entries x 4 bytes ("BR !!handler"); the bootloader's
*                                vector for interrupt v points to 0x2000 + 2*v, entry 0 is the firmware start
*   0x2100-0xFBEF  blocks 8-62   firmware code / constants
*   0xFBF0-0xFBFF                firmware trailer, written LAST after a good check sum: its presence marks a
*                                complete firmware
*   0xFC00-0xFFFF  block 63      on-chip debug monitor area (never touched)
*
* Data flash (4 blocks of 1 KB at 0xF1000)
*   block 0   NvBlob (configuration + factory calibration)   - never written by the bootloader
*   block 1   card options record                            - never written by the bootloader
*   block 2   boot request record, written by the firmware before it restarts into the bootloader
*
* Start-up rule of the bootloader
*   firmware good and no request record            -> start the firmware at once
*   firmware good and a request record             -> boot mode for BL_IDLE_TIMEOUT_S, then start the firmware
*   firmware missing / incomplete / bad check sum  -> boot mode until a firmware has been loaded
***********************************************************************************************************************/
#ifndef BOOT_SHARED_H
#define BOOT_SHARED_H

#include <stdint.h>

#define BL_PRODUCT_ID          0x8C21U          /* iUAI_8CH V2.x input card: an image for another product is refused */

/* ---- code flash layout ---- */
#define BL_APP_START           0x2000UL
#define BL_VECT_TABLE_LEN      0x100U
#define BL_BLOCK_SIZE          0x400UL
#define BL_APP_FIRST_BLOCK     8U
#define BL_APP_LAST_BLOCK      62U
#define BL_TRAILER_ADDR        0xFBF0UL
#define BL_TRAILER_LEN         16U
#define BL_APP_MAX_SIZE        (BL_TRAILER_ADDR - BL_APP_START)      /* 56304 bytes */
#define BL_APP_MIN_SIZE        0x200UL
#define BL_BR_OPCODE           0xECU            /* first byte of the jump table: BR !!addr20 */

/* trailer (little endian, as the CPU reads it): magic, size, crc32, version, product */
#define BL_TRAILER_MAGIC       0x50413855UL     /* bytes 55 38 41 50 = "U8AP" */
#define BL_TR_OFF_MAGIC        0U
#define BL_TR_OFF_SIZE         4U
#define BL_TR_OFF_CRC          8U
#define BL_TR_OFF_VERSION      12U
#define BL_TR_OFF_PRODUCT      14U

/* bootloader identity record (far constant in the bootloader image): 'J','B', version lo, hi, product lo, hi */
#define BL_ID_ADDR             0x1FF0UL
#define BL_ID_M0               0x4AU
#define BL_ID_M1               0x42U

/* ---- boot request record in data flash block 2 ---- */
#define BL_REQ_DF_BLOCK        2U
#define BL_REQ_DF_INDEX        0x0800U          /* PFDL index */
#define BL_REQ_ADDR            0xF1800UL        /* memory-mapped address (DFLEN = 1) */
#define BL_REQ_LEN             8U               /* 'B','R', address, baud code, parity, stop bits, crc16 lo, hi */
#define BL_REQ_M0              0x42U
#define BL_REQ_M1              0x52U

/* NvBlob (data flash block 0) fields the bootloader falls back to when there is no request record.
   The card firmware checks these offsets at compile time (app_main.c). */
#define BL_NV_ADDR             0xF1000UL
#define BL_NV_MAGIC_LO         0x5CU            /* NVS_MAGIC 0xA15C, little endian */
#define BL_NV_MAGIC_HI         0xA1U
#define BL_NV_OFF_COMM         132U             /* slave_addr, baud_code, parity, stop_bits */

/* ---- "start the firmware now" key: RAM survives the internal reset the bootloader uses to leave boot mode ---- */
#define BL_RAMKEY_NEAR         0xF3F0U          /* near address of 0xFF3F0 (8 bytes, outside every section) */
#define BL_RAMKEY_RUN          0x4E55524AUL     /* "JRUN" */

/* ---- protocol: Modbus RTU framing, private function code ----
   request : addr, BL_FC, command, payload...,          crc lo, crc hi
   response: addr, BL_FC, command, status, payload...,  crc lo, crc hi
   multi-byte fields in frames are big endian (Modbus style).
   Any other function code addressed to a card in boot mode is answered with exception 06 (busy).
   The card firmware answers BL_FC with exception 01 (illegal function): "the firmware is running".      */
#define BL_FC                  0x41U
#define BL_EXC_BUSY            0x06U

#define BL_CMD_INFO            0x01U   /* -                                   -> see BL_INFO_LEN                 */
#define BL_CMD_BEGIN           0x02U   /* product(2) version(2) size(4) crc32(4) -> -                            */
#define BL_CMD_DATA            0x03U   /* offset(4) len(1) data(len)          -> next offset(4)                   */
#define BL_CMD_END             0x04U   /* -                                   -> -                                */
#define BL_CMD_RUN             0x05U   /* -                                   -> -   (then the firmware starts)   */

/* INFO payload after the status byte:
   boot version(2) product(2) app valid(1) app version(2) app size(4) app crc(4) state(1) next offset(4) max data(1) */
#define BL_INFO_LEN            21U
#define BL_MAX_DATA            128U             /* data bytes per DATA frame: multiple of 4 */

#define BL_ST_OK               0x00U
#define BL_ST_BAD_FRAME        0x01U   /* length / unknown command                                   */
#define BL_ST_PRODUCT          0x02U   /* image is for another product                               */
#define BL_ST_SIZE             0x03U   /* image size not allowed                                     */
#define BL_ST_STATE            0x04U   /* command not allowed now (DATA / END without BEGIN)         */
#define BL_ST_SEQ              0x05U   /* wrong offset: the payload carries the offset expected next */
#define BL_ST_RANGE            0x06U   /* data beyond the announced size / bad length                */
#define BL_ST_FLASH            0x07U   /* erase or write failed                                      */
#define BL_ST_VERIFY           0x08U   /* read-back differs                                          */
#define BL_ST_CRC              0x09U   /* check sum of the complete image wrong                      */
#define BL_ST_NO_APP           0x0AU   /* RUN without a good firmware                                */

#define BL_STATE_IDLE          0U
#define BL_STATE_RECEIVING     1U

#define BL_IDLE_TIMEOUT_S      60U              /* boot mode with a good firmware and no boot frames */

/* ---- firmware side: Modbus registers (modbus_regs.h repeats the numbers) ---- */
#define BL_IR_FW_VERSION       30U              /* input register: firmware version, e.g. 0x0220 = 2.20        */
#define BL_IR_BOOT_VERSION     31U              /* input register: bootloader version, 0 = no bootloader       */
#define BL_HR_BOOT_CMD         208U             /* holding register: write BL_BOOT_KEY to enter the bootloader */
#define BL_BOOT_KEY            0xB007U

/* Line settings of a card that has nothing saved (new board, factory reset): address 1, 115200 8N1.
 * The firmware (nvstore_defaults) and the bootloader (comm_fallback) both take the baud code from here:
 * with two different values a new card would change its speed between boot mode and firmware. */
#define BL_DEFAULT_BAUD_CODE   5U               /* 1 = 9600, 2 = 19200, 3 = 38400, 4 = 57600, 5 = 115200 */

/* CRC-16 (Modbus): init 0xFFFF, poly 0xA001. A frame including its own CRC gives 0. */
#ifdef BL_WANT_CRC16
static uint16_t bl_crc16(const uint8_t *p, uint16_t n)
{
    uint16_t crc = 0xFFFFU;
    uint8_t  i;

    while (n-- != 0U)
    {
        crc ^= (uint16_t)(*p++);
        for (i = 0U; i < 8U; i++)
        {
            if ((crc & 1U) != 0U)
            {
                crc = (uint16_t)((crc >> 1) ^ 0xA001U);
            }
            else
            {
                crc >>= 1;
            }
        }
    }
    return crc;
}
#endif

/* CRC-32 (IEEE 802.3, zlib.crc32 in Python), bitwise: start with BL_CRC32_INIT, finish with bl_crc32_final() */
#define BL_CRC32_INIT          0xFFFFFFFFUL
#define bl_crc32_final(c)      ((c) ^ 0xFFFFFFFFUL)
#ifdef BL_WANT_CRC32
static uint32_t bl_crc32_byte(uint32_t crc, uint8_t b)
{
    uint8_t i;

    crc ^= (uint32_t)b;
    for (i = 0U; i < 8U; i++)
    {
        if ((crc & 1UL) != 0UL)
        {
            crc = (crc >> 1) ^ 0xEDB88320UL;
        }
        else
        {
            crc >>= 1;
        }
    }
    return crc;
}
#endif

#endif /* BOOT_SHARED_H */
