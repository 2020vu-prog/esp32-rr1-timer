#pragma once

#include <stddef.h>

/* Persistent rr1 settings stored in NVS (host, API key, OTA etag). */

void nvs_dumprr1(void);
void nvs_set_rr1_apikey(char *api_key);
void nvs_get_rr1_apikey(char *out_value, size_t max_len);
void nvs_get_rr1_host(char *out_value, size_t max_len);

void nvs_set_firmware_etag(char *etag);
void nvs_get_firmware_etag(char *out_value, size_t max_len);
