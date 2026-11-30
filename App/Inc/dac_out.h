#pragma once
/* DAC1 OUT1 (PA4) / OUT2 (PA5) waveform generator: TIM2 (ch1) / TIM4 (ch2)
 * TRGO -> DAC trigger, DMA1 Stream1/2 circular from tables in .dma_buffer.
 * Wire layouts: docs/protocol.md H7_DAC_COMMAND / H7_DAC_STATUS. */
#include <stddef.h>
#include <stdint.h>

#define DAC_OUT_STATUS_WIRE_SIZE 48u

void dac_out_init(void);
int dac_out_submit_command(const uint8_t *payload, size_t len);
void dac_out_service(uint32_t now_ms);
void dac_out_encode_status(uint8_t out[DAC_OUT_STATUS_WIRE_SIZE]);
/* Drive both outputs to 0 V and stop DMA (any thread). */
void dac_out_all_off(void);
