/*
 * Application HyperFlash backend (writes the inactive A/B slot while the CPU
 * executes in place from the active one).
 *
 * The S26HL512T has no read-while-write banks, and leaving memory-mapped mode
 * to issue commands stops instruction fetch from the whole device.  So every
 * HyperFlash command sequence runs from ITCM (HB_FASTCODE) with interrupts
 * masked (interrupt vectors and handlers live in HyperFlash too):
 *
 *   - page program: one critical section, <= ~1 ms (512 B write buffer)
 *   - sector erase (~0.8 s): run in ~2 ms slices; between slices the erase
 *     is suspended (any<-B0h, datasheet max latency ~tens of us), the device
 *     returns to memory-mapped mode, interrupts are re-enabled and the calling
 *     thread sleeps one tick, then the erase is resumed (any<-30h).
 *
 * Nothing reachable from an HB_FASTCODE function may live in flash; the
 * build compiles this file with -fno-builtin -fno-tree-loop-distribute-patterns
 * and tests/test_itcm_isolation.py disassembles the ELF to prove it.
 */
#include "board_config.h"
#include "board_platform.h"
#include "hyperbus.h"
#include "hyperflash_app.h"
#include "hyperflash_backend.h"
#include "stm32h7xx.h"
#include "tx_api.h"

#include <string.h>

#define ERASE_SLICE_US 2000u
#define ERASE_TIMEOUT_MS 12000u
#define SUSPEND_WAIT_US 500u

static bool s_ready;
static uint32_t s_erase_slices_max;
hyperflash_app_stats_t g_hyperflash_stats;

void hyperflash_app_init(void)
{
    const board_boot_mailbox_t *mb = BOARD_BOOT_MAILBOX;
    if (mb->magic != BOARD_BOOT_MAILBOX_MAGIC || mb->checksum != board_boot_mailbox_checksum(mb) ||
        (mb->flags & BOARD_BOOT_FLAG_HYPERFLASH_OK) == 0u) {
        s_ready = false;
        return;
    }
    /* Reuse the protocol details the bootloader probed (byte order, latency). */
    g_hb_flash.cmd_lo_index = mb->flash_cmd_lo_index;
    g_hb_flash.read_lo_index = mb->flash_read_lo_index;
    g_hb_flash.hlcr = mb->flash_hlcr;
    g_hb_flash.probed = true;
    hb_cycle_counter_init();
    s_ready = true;
}

bool hf_available(void)
{
    return s_ready;
}

HB_FASTCODE static uint32_t crit_enter(void)
{
    const uint32_t primask = __get_PRIMASK();
    __disable_irq();
    __DSB();
    __ISB();
    return primask;
}

HB_FASTCODE static void crit_exit(uint32_t primask)
{
    __DSB();
    __ISB();
    if (primask == 0u) __enable_irq();
}

HB_FASTCODE static hb_status_t itcm_program(uint32_t offset, const uint8_t *buf, uint32_t len)
{
    const uint32_t p = crit_enter();
    hb_flash_exit_mmap();
    const hb_status_t st = hb_flash_program_page(offset, buf, len);
    hb_flash_enter_mmap();
    crit_exit(p);
    return st;
}

/* Poll an in-progress erase for at most `budget` cycles; suspend it if it is
 * still running.  Must be called with OCTOSPI1 indirect and IRQs masked. */
HB_FASTCODE static hb_status_t erase_slice(uint32_t budget, uint32_t suspend_wait)
{
    const uint32_t start = DWT->CYCCNT;
    for (;;) {
        const uint16_t sr = hb_flash_read_status();
        if ((sr & HB_SR_DRB) != 0u) {
            if ((sr & HB_SR_ESB) != 0u || (sr & HB_SR_SLSB) != 0u) {
                hb_flash_clear_status();
                return HB_ERR_ERASE;
            }
            return HB_OK;
        }
        if (DWT->CYCCNT - start > budget) break;
    }
    hb_flash_erase_suspend();
    uint16_t sr = 0u;
    /* Never return to XIP code while the device is busy: wait as long as the
     * suspend takes (bounded by the device, normally tens of microseconds). */
    (void)suspend_wait;
    (void)hb_flash_wait_ready(0u, &sr);
    if ((sr & HB_SR_ESSB) != 0u) return HB_BUSY; /* suspended, resume later */
    if ((sr & (HB_SR_ESB | HB_SR_SLSB)) != 0u) {
        hb_flash_clear_status();
        return HB_ERR_ERASE;
    }
    return HB_OK; /* finished before the suspend took effect */
}

HB_FASTCODE static hb_status_t itcm_erase_first(uint32_t offset, uint32_t budget, uint32_t suspend_wait)
{
    const uint32_t p = crit_enter();
    hb_flash_exit_mmap();
    hb_flash_erase_start(offset);
    hb_status_t st = erase_slice(budget, suspend_wait);
    hb_flash_enter_mmap();
    crit_exit(p);
    return st;
}

HB_FASTCODE static hb_status_t itcm_erase_resume(uint32_t budget, uint32_t suspend_wait)
{
    const uint32_t p = crit_enter();
    hb_flash_exit_mmap();
    hb_flash_erase_resume();
    hb_status_t st = erase_slice(budget, suspend_wait);
    hb_flash_enter_mmap();
    crit_exit(p);
    return st;
}

int hf_erase_sector(uint32_t offset)
{
    if (!s_ready) return -1;
    const uint32_t per_us = SystemCoreClock / 1000000u;
    const uint32_t budget = ERASE_SLICE_US * per_us;
    const uint32_t suspend_wait = SUSPEND_WAIT_US * per_us;
    const bool in_thread = tx_thread_identify() != TX_NULL;
    const uint32_t t0 = HAL_GetTick();
    uint32_t slices = 1u;

    hb_status_t st = itcm_erase_first(offset, budget, suspend_wait);
    while (st == HB_BUSY) {
        if (in_thread)
            tx_thread_sleep(1);
        if (HAL_GetTick() - t0 > ERASE_TIMEOUT_MS) {
            st = HB_ERR_TIMEOUT;
            break;
        }
        st = itcm_erase_resume(budget, suspend_wait);
        ++slices;
    }
    if (st == HB_ERR_TIMEOUT) {
        /* The erase is left suspended; the next erase command cannot start
         * while one is suspended, so report the failure loudly. */
        g_hyperflash_stats.erase_timeouts++;
        return -1;
    }
    if (slices > s_erase_slices_max) s_erase_slices_max = slices;
    g_hyperflash_stats.erase_slices_max = s_erase_slices_max;
    g_hyperflash_stats.sectors_erased++;
    return st == HB_OK ? 0 : -1;
}

int hf_program(uint32_t offset, const void *data, uint32_t len)
{
    if (!s_ready || len == 0u || len > BOARD_HYPERFLASH_PAGE_BYTES) return -1;
    /* Copy into RAM first: the source must stay readable while memory-mapped
     * mode is off, and the final ECC unit is padded with 0xFF. */
    uint8_t buf[BOARD_HYPERFLASH_PAGE_BYTES] __attribute__((aligned(4)));
    const uint32_t padded = (len + BOARD_HYPERFLASH_ECC_UNIT_BYTES - 1u) &
                            ~(BOARD_HYPERFLASH_ECC_UNIT_BYTES - 1u);
    memset(buf, 0xFF, padded);
    memcpy(buf, data, len);
    const hb_status_t st = itcm_program(offset, buf, padded);
    if (st == HB_OK) g_hyperflash_stats.pages_programmed++;
    else g_hyperflash_stats.program_errors++;
    return st == HB_OK ? 0 : -1;
}

int hf_read(uint32_t offset, void *data, uint32_t len)
{
    if (!s_ready) return -1;
    memcpy(data, (const void *)(uintptr_t)(BOARD_HYPERFLASH_BASE + offset), len);
    return 0;
}

int hf_enable_mmap(void)
{
    return s_ready ? 0 : -1;
}
