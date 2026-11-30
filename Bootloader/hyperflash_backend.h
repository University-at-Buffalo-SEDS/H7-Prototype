#pragma once
/* HyperFlash backend used by storage_board.c. Offsets are relative to
 * BOARD_HYPERFLASH_BASE. All return 0 on success. */
#include <stdbool.h>
#include <stdint.h>

bool hf_available(void);
int hf_erase_sector(uint32_t offset);
/* Program within one 512-byte page. offset is 16-byte aligned; a length that
 * is not a multiple of 16 is padded with 0xFF to the next 16-byte unit. */
int hf_program(uint32_t offset, const void *data, uint32_t len);
int hf_read(uint32_t offset, void *data, uint32_t len);
int hf_enable_mmap(void);
