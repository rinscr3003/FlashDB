/*
 * Copyright (c) 2020, Armink, <armink.ztl@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief FAL porting example for WCH CH32 series MCUs (e.g., CH32F103, CH32V103, CH32V203,
 *        CH32V307, and other CH32-family devices) that support **fast page programming only**.
 *
 * ## Programming Mode
 *
 * Some WCH CH32 MCU variants (including those based on QingKe V2/V3 cores such as CH32V003)
 * expose only **fast page programming** (CTLR bit 16, CR_PAGE_PG), which programs an entire
 * 256-byte page in one burst.  Standard word programming (CTLR bit 0, CR_PG) is not available
 * on these devices.
 *
 * FlashDB requires incrementally updating small status fields (as little as 1 byte) inside
 * every sector header and KV/TSL node without erasing the surrounding data.  Naively, this
 * is incompatible with a 256-byte-at-a-time commit model.
 *
 * ## Read-Modify-Write Bridge
 *
 * This driver bridges the gap with a **read-modify-write** technique at the FAL layer:
 *
 * 1. For each 256-byte page touched by a write request, the current page contents are
 *    read from flash into a 256-byte RAM buffer.
 * 2. The new data is AND-merged into the buffer.  Flash bits can only transition 1→0
 *    (programming); they cannot go 0→1 without an erase.  FlashDB never attempts a 0→1
 *    transition without erasing first, so the AND operation is semantically correct.
 * 3. The merged buffer is written back to flash as a complete 256-byte page using fast
 *    page programming.
 *
 * From FlashDB's perspective, the flash behaves like a byte-addressable NOR device.
 * Set `write_gran = 8` in the device descriptor and `FDB_WRITE_GRAN = 8` in fdb_cfg.h.
 *
 * ## Address Consistency Note
 *
 * A common mistake when sharing flash between LittleFS and FlashDB is to calculate
 * addresses inconsistently.  For example:
 *
 *   LittleFS read:    addr = dataFlash_AddrOffset + block * blockSize + off
 *                            (no FLASH_BASE – likely a bug)
 *   LittleFS program: addr = FLASH_BASE + dataFlash_AddrOffset + block * blockSize
 *
 * Always use the full physical address (FLASH_BASE + offset) in every flash operation,
 * both in this FAL port and in the FAL partition table (.addr field).
 *
 * ## fdb_cfg.h configuration for this port
 *
 *   #define FDB_WRITE_GRAN  8   // 8-bit (byte) granularity; page alignment handled by driver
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
    volatile uint32_t KEYR;     /* 0x04 – standard unlock key register       */
    volatile uint32_t OBKEYR;   /* 0x08 */
    volatile uint32_t STATR;    /* 0x0C – status register                    */
    volatile uint32_t CTLR;     /* 0x10 – control register                   */
    volatile uint32_t ADDR;     /* 0x14 – address register                   */
    volatile uint32_t RESERVED; /* 0x18 */
    volatile uint32_t OBR;      /* 0x1C */
    volatile uint32_t WPR;      /* 0x20 */
    volatile uint32_t MODEKEYR; /* 0x24 – fast-mode unlock key register      */
} CH32_FLASH_TypeDef;

#define CH32_FLASH  ((CH32_FLASH_TypeDef *)(CH32_FLASH_BASE_ADDR))

/* Unlock key sequence (same for both standard and fast modes) */
#define FLASH_KEY1      0x45670123UL
#define FLASH_KEY2      0xCDEF89ABUL

/* CTLR bit definitions – fast programming mode */
#define CTLR_PAGE_ER    (1UL << 5)   /* Fast page erase                     */
#define CTLR_STRT       (1UL << 6)   /* Start operation                     */
#define CTLR_FLOCK      (1UL << 15)  /* Fast-mode lock bit                  */
#define CTLR_PAGE_PG    (1UL << 16)  /* Fast page program                   */
#define CTLR_BUF_LOAD   (1UL << 18)  /* Load one word into the page buffer  */
#define CTLR_BUF_RST    (1UL << 19)  /* Reset the page buffer               */

/* STATR bit definitions */
#define STATR_BSY       (1UL << 0)   /* Busy                                */
#define STATR_WRPRTERR  (1UL << 4)   /* Write-protection error              */

/* All CH32 variants use 256-byte pages for fast mode */
#define CH32_PAGE_SIZE  256U

/* --------------------------------------------------------------------------
 * Internal helpers
 * -------------------------------------------------------------------------- */

/** Unlock fast programming mode via MODEKEYR */
static void ch32_flash_unlock_fast(void)
{
    CH32_FLASH->MODEKEYR = FLASH_KEY1;
    CH32_FLASH->MODEKEYR = FLASH_KEY2;
}

/** Lock fast programming mode */
static void ch32_flash_lock_fast(void)
{
    CH32_FLASH->CTLR |= CTLR_FLOCK;
}

static void ch32_flash_wait_busy(void)
{
    while (CH32_FLASH->STATR & STATR_BSY)
        ;
}

/**
 * @brief Program one 256-byte page at @p page_addr using fast page programming.
 *
 * @p page_addr must be 256-byte aligned.  @p data must point to exactly
 * CH32_PAGE_SIZE (256) bytes.
 *
 * @return 0 on success, -1 on write-protection error.
 */
static int ch32_fast_program_page(uint32_t page_addr, const uint8_t *data)
{
    ch32_flash_unlock_fast();

    /* Clear any stale erase/program bits, select fast page-program mode */
    CH32_FLASH->CTLR &= ~(CTLR_PAGE_ER);
    CH32_FLASH->CTLR |= CTLR_PAGE_PG;

    /* Reset the internal 256-byte page buffer */
    CH32_FLASH->CTLR |= CTLR_BUF_RST;
    ch32_flash_wait_busy();

    /* Load 256 bytes (64 × 32-bit words) into the page buffer */
    for (uint32_t i = 0; i < CH32_PAGE_SIZE / 4U; i++) {
        uint32_t word;
        memcpy(&word, data + i * 4U, sizeof(uint32_t));
        *(volatile uint32_t *)(page_addr + i * 4U) = word;
        CH32_FLASH->CTLR |= CTLR_BUF_LOAD;
        ch32_flash_wait_busy();
    }

    /* Commit the buffer to flash */
    CH32_FLASH->ADDR   = page_addr;
    CH32_FLASH->CTLR  |= CTLR_STRT;
    ch32_flash_wait_busy();

    /* Clear fast page-program bit */
    CH32_FLASH->CTLR &= ~CTLR_PAGE_PG;

    if (CH32_FLASH->STATR & STATR_WRPRTERR) {
        CH32_FLASH->STATR |= STATR_WRPRTERR;  /* clear error flag (write 1 to clear) */
        ch32_flash_lock_fast();
        return -1;
    }

    ch32_flash_lock_fast();
    return 0;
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
 * Because this MCU only supports 256-byte fast page programming, a
 * **read-modify-write** technique is used:
 *
 * 1. Read the current 256-byte page into a RAM buffer.
 * 2. AND-merge the new bytes into the buffer (flash can only go 1→0,
 *    which is exactly what FlashDB requires when updating status fields).
 * 3. Commit the merged buffer via fast page programming.
 *
 * The caller (FlashDB via FAL) may pass any byte-aligned offset and size;
 * page alignment is handled entirely by this function.
 */
static int write(long offset, const uint8_t *buf, size_t size)
{
    uint8_t  page_buf[CH32_PAGE_SIZE];
    size_t   written = 0;

    while (written < size) {
        uint32_t abs_addr  = ch32_onchip_flash.addr + (uint32_t)offset + (uint32_t)written;
        uint32_t page_addr = abs_addr & ~((uint32_t)(CH32_PAGE_SIZE - 1U));
        uint32_t in_page   = abs_addr - page_addr;
        size_t   chunk     = CH32_PAGE_SIZE - in_page;
        if (chunk > size - written) {
            chunk = size - written;
        }

        /* Step 1: Read the existing page content */
        memcpy(page_buf, (const void *)page_addr, CH32_PAGE_SIZE);

        /* Step 2: AND-merge new data (only 1→0 transitions propagate) */
        for (size_t i = 0; i < chunk; i++) {
            page_buf[in_page + i] &= buf[written + i];
        }

        /* Step 3: Commit the merged page */
        if (ch32_fast_program_page(page_addr, page_buf) != 0) {
            return -1;
        }

        /* Verify */
        if (memcmp((const void *)page_addr, page_buf, CH32_PAGE_SIZE) != 0) {
            return -1;
        }

        written += chunk;
    }

    return (int)size;
}

/**
 * @brief Erase @p size bytes of flash starting at @p offset.
 *
 * Uses fast page erase (256 bytes per page), the only erase mode available
 * on fast-page-only CH32 variants.
 */
static int erase(long offset, size_t size)
{
    uint32_t addr        = ch32_onchip_flash.addr + (uint32_t)offset;
    size_t   erase_pages = size / CH32_PAGE_SIZE;

    if (size % CH32_PAGE_SIZE != 0U) {
        erase_pages++;
    }

    ch32_flash_unlock_fast();

    for (size_t i = 0; i < erase_pages; i++) {
        /* Select fast page-erase mode */
        CH32_FLASH->CTLR |= CTLR_PAGE_ER;

        /* Set the target page address and start erase */
        CH32_FLASH->ADDR  = addr + (uint32_t)(i * CH32_PAGE_SIZE);
        CH32_FLASH->CTLR |= CTLR_STRT;
        ch32_flash_wait_busy();

        /* Clear the page-erase bit */
        CH32_FLASH->CTLR &= ~CTLR_PAGE_ER;

        if (CH32_FLASH->STATR & STATR_WRPRTERR) {
            CH32_FLASH->STATR |= STATR_WRPRTERR;  /* clear error flag (write 1 to clear) */
            ch32_flash_lock_fast();
            return -1;
        }
    }

    ch32_flash_lock_fast();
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
 * write_gran is set to 8 (byte granularity) because the read-modify-write
 * technique in write() makes the flash appear byte-addressable to FlashDB.
 * Set FDB_WRITE_GRAN = 8 in fdb_cfg.h.
 * -------------------------------------------------------------------------- */
const struct fal_flash_dev ch32_onchip_flash =
{
    .name       = "ch32_onchip",
    .addr       = 0x08000000,          /* Start of on-chip flash            */
    .len        = 64 * 1024,           /* Adjust to your MCU's flash size   */
    .blk_size   = CH32_PAGE_SIZE,      /* 256-byte erase pages              */
    .ops        = {init, read, write, erase},
    .write_gran = 8                    /* byte granularity via RMW buffer   */
};
