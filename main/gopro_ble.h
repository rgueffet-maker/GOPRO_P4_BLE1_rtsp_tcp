#pragma once

#include <stdbool.h>
#include "esp_err.h"

esp_err_t gopro_ble_init(void);

bool gopro_ble_is_connected(void);
bool gopro_ble_is_ready(void);

esp_err_t gopro_ble_start_livestream(void);
esp_err_t gopro_ble_stop_livestream(void);

esp_err_t gopro_ble_request_wifi_reconnect(void);
esp_err_t gopro_ble_force_shutter_off(void);

void gopro_ble_mark_wifi_lost(void);

void gopro_mark_livestream_started(void);
void gopro_mark_livestream_failed(void);