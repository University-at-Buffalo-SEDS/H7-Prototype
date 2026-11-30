#pragma once
/*
 * Register-level HyperBus driver for the H7 Prototype:
 *   OCTOSPI1 Port1 -> Infineon S26HL512T HyperFlash (memory mapped at 0x90000000)
 *   OCTOSPI2 Port2 -> ISSI IS66WVH64M8 HyperRAM     (memory mapped at 0x70000000)
 *
 * Shared by the bootloader (runs from internal flash) and the application
 * (executes in place from the HyperFlash).  Any routine that executes while
 * OCTOSPI1 is out of memory-mapped mode must not fetch code from 0x90000000:
 * the application build defines HB_FASTCODE to place those routines in ITCM
 * and calls them with interrupts masked (see App/Src/hyperflash_app.c).
 *
 * Command set (S26HL512T datasheet 002-23658, HyperBus transaction table):
 *   word program  555h<-AAh 2AAh<-55h 555h<-A0h  addr<-data
 *   write buffer  555h<-AAh 2AAh<-55h  SA<-25h  SA<-(words-1)  data...  SA<-29h
 *   sector erase  555h<-AAh 2AAh<-55h 555h<-80h 555h<-AAh 2AAh<-55h SA<-30h
 *   status        555h<-70h, read any address; clear 555h<-71h
 *   suspend/resume erase: any<-B0h / any<-30h, program: any<-51h / any<-50h
 *   ID-CFI entry  555h<-AAh 2AAh<-55h 555h<-90h; word SA+800h = 0034h (Infineon),
 *                 SA+801h = 006Ah (HL-T), SA+802h = 001Ah (512 Mb); exit any<-F0h
 * Addresses above are 16-bit word addresses; OCTOSPI AR takes byte addresses.
 *
 * Which byte of a 16-bit command word the OCTOSPI puts on DQ[7:0] is not
 * assumed: hb_flash_probe() tries both orders (and both latency modes) and
 * accepts the combination whose ID read returns the datasheet values.
 */
#include <stdbool.h>
#include <stdint.h>

#ifndef HB_FASTCODE
#define HB_FASTCODE
#endif

/* Status register bits (HyperBus STRV). */
#define HB_SR_DRB   (1u << 7) /* device ready */
#define HB_SR_ESSB  (1u << 6) /* erase suspended */
#define HB_SR_ESB   (1u << 5) /* erase error */
#define HB_SR_PSB   (1u << 4) /* program error */
#define HB_SR_WBASB (1u << 3) /* write buffer abort */
#define HB_SR_PSSB  (1u << 2) /* program suspended */
#define HB_SR_SLSB  (1u << 1) /* sector locked */

typedef enum {
    HB_OK = 0,
    HB_ERR_TIMEOUT,
    HB_ERR_PROGRAM,
    HB_ERR_ERASE,
    HB_ERR_LOCKED,
    HB_ERR_ARG,
    HB_ERR_PROBE,
    HB_ERR_VERIFY,
    HB_BUSY, /* erase slice ended with the operation suspended */
} hb_status_t;

typedef struct {
    bool probed;
    uint8_t cmd_lo_index;   /* index (0/1) of DQ[7:0] within a 2-byte command write */
    uint8_t read_lo_index;  /* index (0/1) of the low byte in a 2-byte status/ID read */
    bool variable_latency;
    uint16_t id[3];
    uint32_t hlcr;
} hb_flash_info_t;

typedef struct {
    bool ok;
    uint8_t cmd_lo_index;
    uint16_t cr0;
    uint32_t hlcr;
} hb_ram_info_t;

extern hb_flash_info_t g_hb_flash;
extern hb_ram_info_t g_hb_ram;

/* Probe HyperFlash protocol details (indirect mode). Leaves OCTOSPI1 indirect. */
hb_status_t hb_flash_probe(void);
/* Configure HyperRAM CR0 (6-clock fixed latency) and verify with a memory test.
 * Leaves OCTOSPI2 memory mapped on success. */
hb_status_t hb_ram_configure(void);

/* Mode switching. */
HB_FASTCODE void hb_flash_enter_mmap(void);
HB_FASTCODE void hb_flash_exit_mmap(void);
HB_FASTCODE bool hb_flash_is_mmap(void);
void hb_ram_enter_mmap(void);

/* Indirect-mode primitives (caller guarantees OCTOSPI1 is not memory mapped). */
HB_FASTCODE uint16_t hb_flash_read_status(void);
HB_FASTCODE void hb_flash_clear_status(void);
HB_FASTCODE void hb_flash_reset_asm(void);
HB_FASTCODE hb_status_t hb_flash_wait_ready(uint32_t timeout_cycles, uint16_t *status_out);
HB_FASTCODE void hb_flash_erase_start(uint32_t byte_offset);
HB_FASTCODE void hb_flash_erase_suspend(void);
HB_FASTCODE void hb_flash_erase_resume(void);
/* Program up to one 512-byte page. byte_offset and len are multiples of 2;
 * the range must not cross a page boundary. data must be in RAM. */
HB_FASTCODE hb_status_t hb_flash_program_page(uint32_t byte_offset, const uint8_t *data,
                                              uint32_t len);
HB_FASTCODE void hb_flash_read_indirect(uint32_t byte_offset, uint8_t *data, uint32_t len);

/* Blocking helpers (bootloader; not for use while executing from HyperFlash). */
hb_status_t hb_flash_erase_sector_blocking(uint32_t byte_offset);

/* Cycle counter helpers (DWT), usable from FASTCODE. */
void hb_cycle_counter_init(void);
