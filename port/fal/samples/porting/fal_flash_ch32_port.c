/*
 * Copyright (c) 2020, Armink, <armink.ztl@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief FAL porting example for WCH CH32 series MCUs (e.g., CH32F103, CH32V103, CH32V203,
 *        CH32V307, and other CH32-family devices).
 *
 * ## IMPORTANT: Write Granularity and Programming Mode
 *
 * WCH CH32 MCUs offer two internal-flash programming modes:
 *
 * 1. **Standard word programming** (bit 0 of CTLR – CR_PG):
 *    Programs one 32-bit word (4 bytes) at a time.  This mode is compatible
 *    with FlashDB and requires `FDB_WRITE_GRAN = 32` in your fdb_cfg.h.
 *
 * 2. **Fast page programming** (bit 16 of CTLR – CR_PAGE_PG):
 *    Programs an entire 256-byte page in one burst.  Although this mode is
 *    more efficient for large sequential writes (e.g., LittleFS), it is
 *    **NOT compatible with FlashDB**.  FlashDB manages status bytes inside
 *    every sector header and KV/TSL node by writing small amounts of data
 *    (as little as 4 bytes) to previously-erased flash regions.  Because
 *    fast page programming requires the full 256 bytes to be committed at
 *    once, those incremental status updates cannot be performed.
 *
 *    If you are also using LittleFS on the same MCU with fast page
 *    programming (prog_size = 256), note that FlashDB **must** still use the
 *    standard word-programming path shown below.
 *
 * ## Address Consistency Note
 *
 * A common mistake when sharing flash between LittleFS and FlashDB is to
 * calculate addresses inconsistently.  For example:
 *
 *   LittleFS read:    addr = dataFlash_AddrOffset + block * blockSize + off
 *                            (no FLASH_BASE – likely a bug)
 *   LittleFS program: addr = FLASH_BASE + dataFlash_AddrOffset + block * blockSize
 *
 * Always use the full physical address (FLASH_BASE + offset) in every flash
 * operation, both in this FAL port and in the FAL partition table.
 *
 * ## fdb_cfg.h configuration for this port
 *
 *   #define FDB_WRITE_GRAN  32   // 32-bit (4-byte) standard word programming
 */

#include <string.h>
#include <fal.h>

/* --------------------------------------------------------------------------
 * CH32 flash register map (matches WCH CH32F/V SDK definitions).
 * Remove the struct definition below and include your MCU header instead,
 * e.g.:  #include <ch32v30x.h>
 * -------------------------------------------------------------------------- */
#ifndef CH32_FLASH_BASE_ADDR
#define CH32_FLASH_BASE_ADDR    0x40022000UL
#endif

typedef struct {
    volatile uint32_t ACTLR;    /* 0x00 */
    volatile uint32_t KEYR;     /* 0x04 – unlock key register         */
    volatile uint32_t OBKEYR;   /* 0x08 */
    volatile uint32_t STATR;    /* 0x0C – status register             */
    volatile uint32_t CTLR;     /* 0x10 – control register            */
    volatile uint32_t ADDR;     /* 0x14 – address register            */
    volatile uint32_t RESERVED; /* 0x18 */
    volatile uint32_t OBR;      /* 0x1C */
    volatile uint32_t WPR;      /* 0x20 */
    volatile uint32_t MODEKEYR; /* 0x24 – fast-mode unlock key (not used here) */
} CH32_FLASH_TypeDef;

#define CH32_FLASH  ((CH32_FLASH_TypeDef *)(CH32_FLASH_BASE_ADDR))

/* Unlock key sequence */
#define FLASH_KEY1      0x45670123UL
#define FLASH_KEY2      0xCDEF89ABUL

/* CTLR bit definitions (standard programming mode only) */
#define CTLR_PG         (1UL << 0)  /* Page Program (standard word mode) */
#define CTLR_PER        (1UL << 1)  /* Page Erase                        */
#define CTLR_STRT       (1UL << 6)  /* Start operation                   */
#define CTLR_LOCK       (1UL << 7)  /* Lock flash                        */

/* STATR bit definitions */
#define STATR_BSY       (1UL << 0)  /* Busy                              */
#define STATR_WRPRTERR  (1UL << 4)  /* Write-protection error            */

/* Erase granularity: all CH32 variants use 256-byte pages */
#define CH32_PAGE_SIZE  256U

/* --------------------------------------------------------------------------
 * Internal helpers
 * -------------------------------------------------------------------------- */
static void ch32_flash_unlock(void)
{
    CH32_FLASH->KEYR = FLASH_KEY1;
    CH32_FLASH->KEYR = FLASH_KEY2;
}

static void ch32_flash_lock(void)
{
    CH32_FLASH->CTLR |= CTLR_LOCK;
}

static void ch32_flash_wait_busy(void)
{
    while (CH32_FLASH->STATR & STATR_BSY)
        ;
}

/* --------------------------------------------------------------------------
 * FAL operations
 * -------------------------------------------------------------------------- */
static int init(void)
{
    /* Nothing to initialize at runtime */
    return 1;
}

static int read(long offset, uint8_t *buf, size_t size)
{
    uint32_t addr = ch32_onchip_flash.addr + (uint32_t)offset;
    /* Flash is memory-mapped; a direct copy is sufficient. */
    memcpy(buf, (const void *)addr, size);
    return (int)size;
}

/**
 * @brief Write @p size bytes from @p buf to flash at @p offset.
 *
 * Uses **standard word (32-bit) programming** so that FlashDB can update
 * individual status bytes without having to commit a full 256-byte page.
 * Address and size must both be 4-byte aligned, which FAL guarantees when
 * write_gran = 32.
 */
static int write(long offset, const uint8_t *buf, size_t size)
{
    uint32_t addr = ch32_onchip_flash.addr + (uint32_t)offset;
    uint32_t word_data;

    if ((addr % 4 != 0) || (size % 4 != 0)) {
        return -1;
    }

    ch32_flash_unlock();

    for (size_t i = 0; i < size; i += 4, addr += 4, buf += 4) {
        /* Use memcpy to avoid undefined behavior from unaligned pointer cast */
        memcpy(&word_data, buf, sizeof(uint32_t));

        /* Skip 0xFFFFFFFF words to avoid unnecessary flash writes */
        if (word_data == 0xFFFFFFFFU) {
            continue;
        }

        /* Set standard page-program bit */
        CH32_FLASH->CTLR |= CTLR_PG;

        /* Write the 32-bit word */
        *(volatile uint32_t *)addr = word_data;

        /* Wait until the operation completes */
        ch32_flash_wait_busy();

        /* Clear PG bit */
        CH32_FLASH->CTLR &= ~CTLR_PG;

        /* Verify */
        if (*(volatile uint32_t *)addr != word_data) {
            ch32_flash_lock();
            return -1;
        }
    }

    ch32_flash_lock();
    return (int)size;
}

/**
 * @brief Erase @p size bytes of flash starting at @p offset.
 *
 * Uses standard page-erase (256 bytes per page).  Fast-page erase
 * (FLASH_ErasePage_Fast) would also work here, but standard erase is used for
 * consistency and to keep this driver self-contained.
 */
static int erase(long offset, size_t size)
{
    uint32_t addr = ch32_onchip_flash.addr + (uint32_t)offset;
    size_t   erase_pages;

    erase_pages = size / CH32_PAGE_SIZE;
    if (size % CH32_PAGE_SIZE != 0) {
        erase_pages++;
    }

    ch32_flash_unlock();

    for (size_t i = 0; i < erase_pages; i++) {
        /* Set standard page-erase bit */
        CH32_FLASH->CTLR |= CTLR_PER;

        /* Set the target page address */
        CH32_FLASH->ADDR = addr + (uint32_t)(i * CH32_PAGE_SIZE);

        /* Start the erase */
        CH32_FLASH->CTLR |= CTLR_STRT;

        /* Wait until done */
        ch32_flash_wait_busy();

        /* Clear PER bit */
        CH32_FLASH->CTLR &= ~CTLR_PER;

        if (CH32_FLASH->STATR & STATR_WRPRTERR) {
            /* Clear the error flag and abort */
            CH32_FLASH->STATR |= STATR_WRPRTERR;
            ch32_flash_lock();
            return -1;
        }
    }

    ch32_flash_lock();
    return (int)size;
}

/* --------------------------------------------------------------------------
 * FAL flash device descriptor
 *
 * Adjust .addr and .len to match your MCU and the flash region you allocate
 * for FlashDB.  The partition table in fal_cfg.h then maps individual
 * databases onto sub-regions of this device.
 *
 * Example for a device where the application reserves the top 4 KB
 * (0xE800–0xF7FF) of a 64 KB flash (flash base = 0x08000000):
 *
 *   .addr = 0x08000000   (start of the whole on-chip flash)
 *   .len  = 64 * 1024
 *
 * And in fal_cfg.h:
 *   {FAL_PART_MAGIC_WORD, "fdb_kvdb", "ch32_onchip", 0xE800, 0x1000, 0},
 *
 * write_gran MUST match FDB_WRITE_GRAN in fdb_cfg.h.  For this driver the
 * correct value is 32 (standard 32-bit word programming).
 * -------------------------------------------------------------------------- */
const struct fal_flash_dev ch32_onchip_flash =
{
    .name       = "ch32_onchip",
    .addr       = 0x08000000,          /* Start of on-chip flash            */
    .len        = 64 * 1024,           /* Adjust to your MCU's flash size   */
    .blk_size   = CH32_PAGE_SIZE,      /* 256-byte erase pages              */
    .ops        = {init, read, write, erase},
    .write_gran = 32                   /* 32-bit standard word programming  */
};
