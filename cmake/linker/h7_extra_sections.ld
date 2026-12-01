/* H7 Prototype additions to the LaunchCore-generated slot linker scripts
 * (launchcore_generate_slot_linker_scripts(... SECTIONS_INCLUDE ...) in
 * cmake/launchcore_h7.cmake). HyperRAM after .ext_bss:
 *   .ext_heap      16 MiB: newlib malloc (App/Src/ext_heap.c) + SEDSnet TLSF
 *   .capture_ring  the rest: ADC capture ring (App/Src/capture_ring.c)
 */
__ext_heap_size = 16M;
.ext_heap (NOLOAD) : { . = ALIGN(32); __ext_heap_start = .; . = . + __ext_heap_size; __ext_heap_end = .; } > HYPERRAM
.capture_ring (NOLOAD) : { . = ALIGN(4096); __capture_ring_start = .; . = ORIGIN(HYPERRAM) + LENGTH(HYPERRAM); __capture_ring_end = .; } > HYPERRAM
ASSERT(__dma_buffer_end <= 0x30008000, "DMA buffers exceed the non-cacheable SRAM1/2 MPU region")
