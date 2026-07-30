#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

void rtsp_bridge_start(const char *ip);

bool rtsp_bridge_has_clients(void);

void rtsp_bridge_send_h264_au(
    const uint8_t *data,
    size_t len
);

#ifdef __cplusplus
}
#endif