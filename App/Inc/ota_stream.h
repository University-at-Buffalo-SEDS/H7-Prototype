#pragma once
/* OTA service over a SEDSnet P2P stream (docs/protocol.md section 4). */
#include <stdbool.h>
#include "sedsnet.h"

#define OTA_STREAM_PORT 4510u
#define OTA_STREAM_MAX_CHUNK 448u

void ota_stream_init(SedsRouter *router);
void ota_stream_poll(void);
bool ota_stream_busy(void);
