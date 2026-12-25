/*
 * Wi-Fi bring-up for the rr1 timer: provisions credentials through Espressif's
 * network_provisioning manager (SoftAP or BLE transport, protocomm security 2),
 * then keeps the station connected and reports link state to the rest of the
 * firmware.
 */

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>

#include <esp_event.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_netif.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <nvs_flash.h>

#include <button_gpio.h>
#include <iot_button.h>
#include <network_provisioning/manager.h>
#include <qrcode.h>
#if CONFIG_RR1_PROV_TRANSPORT_BLE
#include <network_provisioning/scheme_ble.h>
#else
#include <network_provisioning/scheme_softap.h>
#endif

#include "rr1_blink.h"
#include "rr1_wifi.h"
#include "rr1_wifi_sec2_dev.h"
#include "timer_mqtt.h"

#define PROV_QR_VERSION "v1"
#define QRCODE_BASE_URL "https://espressif.github.io/esp-jumpstart/qrcode.html"
/* Failed connection attempts before the manager resets and restarts
 * provisioning (wrong password / AP not found). */
#define PROV_CONN_ATTEMPTS 5

#if CONFIG_RR1_PROV_TRANSPORT_BLE
#define PROV_TRANSPORT "ble"
#else
#define PROV_TRANSPORT "softap"
#endif

static const char *TAG = "rr1_wifi";
static EventGroupHandle_t wifi_event_group;
#define WIFI_CONNECTED_BIT BIT0
#define PROV_DONE_BIT BIT1
/* Wi-Fi and BLE share the radio, and coexistence needs Wi-Fi modem sleep. */
static bool ble_provisioning_active = false;

char wifi_ip[20] = {0};
/* Set by the reset button so the resulting disconnect is not retried. */
static bool wifi_provisioning_reset_pending = false;
/* While set, the provisioning manager owns connection attempts. A reconnect
 * from here would stop it clearing bad credentials after a failure. */
static bool wifi_provisioning_pending = false;

static void apply_wifi_link_settings(void) {
  /*
   * ESP32-C5 defaults can negotiate 802.11ax/HE. The test fixture has shown
   * missing ACK disconnects on that link, so cap STA mode at 11n/11ac. With
   * WIFI_BAND_MODE_AUTO, IDF requires esp_wifi_set_protocols() instead of the
   * older esp_wifi_set_protocol() API.
   */
  wifi_protocols_t protocols = {
      .ghz_2g = WIFI_PROTOCOL_11N,
      .ghz_5g = WIFI_PROTOCOL_11AC,
  };
  const wifi_ps_type_t ps =
      ble_provisioning_active ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE;
  ESP_ERROR_CHECK(esp_wifi_set_ps(ps));
  ESP_ERROR_CHECK(esp_wifi_set_protocols(WIFI_IF_STA, &protocols));
  ESP_LOGI(TAG,
           "Wi-Fi STA link settings: power_save=%s protocol=2g<=11n 5g<=11ac",
           ps == WIFI_PS_NONE ? "none" : "min_modem");
}

static void on_prov_event(int32_t event_id, void *event_data) {
  switch (event_id) {
  case NETWORK_PROV_START:
    ESP_LOGI(TAG, "Provisioning started");
    break;
  case NETWORK_PROV_WIFI_CRED_RECV: {
    wifi_sta_config_t *sta = event_data;
    ESP_LOGI(TAG, "Received Wi-Fi credentials for SSID '%.*s'",
             (int)sizeof(sta->ssid), (const char *)sta->ssid);
    break;
  }
  case NETWORK_PROV_WIFI_CRED_FAIL: {
    network_prov_wifi_sta_fail_reason_t *reason = event_data;
    ESP_LOGE(TAG, "Provisioning failed: %s",
             (*reason == NETWORK_PROV_WIFI_STA_AUTH_ERROR)
                 ? "Wi-Fi station authentication failed"
                 : "Wi-Fi access point not found");
    /* Retry provisioning once the connection attempts are exhausted. */
    network_prov_mgr_reset_wifi_sm_state_on_failure();
    break;
  }
  case NETWORK_PROV_WIFI_CRED_SUCCESS:
    ESP_LOGI(TAG, "Provisioning successful");
    wifi_provisioning_pending = false;
    set_error_priority(ERROR_PRI_WIFI_PROVISIONING, false);
    /* A drop before this event was ignored by both us and the manager. */
    if (!(xEventGroupGetBits(wifi_event_group) & WIFI_CONNECTED_BIT)) {
      esp_wifi_connect();
    }
    break;
  case NETWORK_PROV_END:
    /* Release the manager once provisioning is finished. */
    network_prov_mgr_deinit();
    wifi_provisioning_pending = false;
    if (ble_provisioning_active) {
      ble_provisioning_active = false;
      apply_wifi_link_settings();
    }
    xEventGroupSetBits(wifi_event_group, PROV_DONE_BIT);
    break;
  default:
    break;
  }
}

static void on_wifi_event(int32_t event_id, void *event_data) {
  switch (event_id) {
  /* TEMPORARY scan diagnostics, remove before merging. */
  case WIFI_EVENT_SCAN_DONE: {
    wifi_event_sta_scan_done_t *scan = event_data;
    ESP_LOGI(TAG, "Scan done: status=%u networks=%u", (unsigned)scan->status,
             (unsigned)scan->number);
    break;
  }
  case WIFI_EVENT_STA_START:
    apply_wifi_link_settings();
    if (!wifi_provisioning_pending) {
      esp_wifi_connect();
    }
    break;
  case WIFI_EVENT_STA_DISCONNECTED: {
    wifi_event_sta_disconnected_t *e = event_data;
    set_error_priority(ERROR_PRI_WIFI_CONNECTION, true);
    ESP_LOGI(
        TAG,
        "Disconnected from AP. reason=%u rssi=%d bssid=" MACSTR " ssid=%.*s",
        e->reason, e->rssi, MAC2STR(e->bssid), e->ssid_len, (char *)e->ssid);
    wifi_ip[0] = 0;
    xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT);
    timerMqttWifiDisconnected("wifi disconnected");
    if (wifi_provisioning_reset_pending) {
      ESP_LOGW(TAG, "Skipping Wi-Fi reconnect during provisioning reset");
      break;
    }
    if (wifi_provisioning_pending) {
      break;
    }
    esp_wifi_connect();
    break;
  }
  default:
    break;
  }
}

static void event_handler(void *arg, esp_event_base_t base, int32_t event_id,
                          void *event_data) {
  if (base == NETWORK_PROV_EVENT) {
    on_prov_event(event_id, event_data);
  } else if (base == WIFI_EVENT) {
    on_wifi_event(event_id, event_data);
  } else if (base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
    ip_event_got_ip_t *e = event_data;
    set_error_priority(ERROR_PRI_WIFI_CONNECTION, false);
    snprintf(wifi_ip, sizeof(wifi_ip), IPSTR, IP2STR(&e->ip_info.ip));
    ESP_LOGI(TAG, "Connected with IP address %s", wifi_ip);
    timerMqttWifiIpReady();
    xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_BIT);
  }
}

static void print_prov_qr(const char *name) {
  char payload[150];
  snprintf(payload, sizeof(payload),
           "{\"ver\":\"%s\",\"name\":\"%s\",\"username\":\"%s\","
           "\"pop\":\"%s\",\"transport\":\"%s\"}",
           PROV_QR_VERSION, name, RR1_PROV_SEC2_USERNAME,
           RR1_PROV_SEC2_PASSWORD, PROV_TRANSPORT);
#if CONFIG_RR1_PROV_SHOW_QR
  ESP_LOGI(TAG, "Scan this QR code from the provisioning app:");
  esp_qrcode_config_t cfg = ESP_QRCODE_CONFIG_DEFAULT();
  esp_qrcode_generate(&cfg, payload);
#endif
  ESP_LOGI(TAG, "If the QR code is not visible, open: %s?data=%s",
           QRCODE_BASE_URL, payload);
}

static void start_provisioning(void) {
  ESP_LOGI(TAG, "Starting provisioning");
  /* TEMPORARY scan diagnostics, remove before merging: shows each scan request
   * from the app and the channel being scanned. */
  esp_log_level_set("network_prov_mgr", ESP_LOG_DEBUG);
  esp_log_level_set("proto_network_scan", ESP_LOG_DEBUG);
  wifi_provisioning_pending = true;

  /* Service name is the SoftAP SSID or BLE device name. */
  uint8_t mac[6];
  char service_name[12];
  esp_wifi_get_mac(WIFI_IF_STA, mac);
  snprintf(service_name, sizeof(service_name), "PROV_%02X%02X%02X", mac[3],
           mac[4], mac[5]);

  /* Must stay valid until NETWORK_PROV_END. */
  static network_prov_security2_params_t sec2 = {
      .salt = sec2_salt,
      .salt_len = sizeof(sec2_salt),
      .verifier = sec2_verifier,
      .verifier_len = sizeof(sec2_verifier),
  };

#if CONFIG_RR1_PROV_TRANSPORT_BLE
  uint8_t service_uuid[] = {
      0xb4, 0xdf, 0x5a, 0x1c, 0x3f, 0x6b, 0xf4, 0xbf,
      0xea, 0x4a, 0x82, 0x03, 0x04, 0x90, 0x1a, 0x02,
  };
  network_prov_scheme_ble_set_service_uuid(service_uuid);
  ble_provisioning_active = true;
#endif

  ESP_ERROR_CHECK(network_prov_mgr_start_provisioning(
      NETWORK_PROV_SECURITY_2, &sec2, service_name, NULL));
  print_prov_qr(service_name);
}

/* Factory-reset the stored Wi-Fi credentials and reboot into provisioning. */
static void reset_button_cb(void *arg, void *usr_data) {
  ESP_LOGW(TAG, "Reset button pressed, clearing Wi-Fi credentials");
  wifi_provisioning_reset_pending = true;
  network_prov_mgr_reset_wifi_provisioning();
  set_error_priority(ERROR_PRI_WIFI_PROVISIONING, true);
  vTaskDelay(pdMS_TO_TICKS(10000)); /* leave the status LED visible */
  esp_restart();
}

static void hook_reset_button(void) {
  const button_config_t btn_cfg = {0};
  const button_gpio_config_t gpio_cfg = {
      .gpio_num = CONFIG_RR1_PROV_RESET_BUTTON_GPIO,
      .active_level = 0,
  };
  button_handle_t btn = NULL;
  iot_button_new_gpio_device(&btn_cfg, &gpio_cfg, &btn);
  if (!btn) {
    ESP_LOGE(TAG, "Reset button create failed");
    return;
  }
  iot_button_register_cb(btn, BUTTON_SINGLE_CLICK, NULL, reset_button_cb, NULL);
}

void rr1WifiProv(void) {
  hook_reset_button();

  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
      ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ESP_ERROR_CHECK(nvs_flash_init());
  }

  /* The default event loop is created by the caller. */
  ESP_ERROR_CHECK(esp_netif_init());
  wifi_event_group = xEventGroupCreate();

  ESP_ERROR_CHECK(esp_event_handler_register(
      NETWORK_PROV_EVENT, ESP_EVENT_ANY_ID, event_handler, NULL));
  ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                             event_handler, NULL));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                             event_handler, NULL));

  esp_netif_create_default_wifi_sta();
#if !CONFIG_RR1_PROV_TRANSPORT_BLE
  esp_netif_create_default_wifi_ap();
#endif
  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));

  network_prov_mgr_config_t mgr_cfg = {
      .network_prov_wifi_conn_cfg = {.wifi_conn_attempts = PROV_CONN_ATTEMPTS},
#if CONFIG_RR1_PROV_TRANSPORT_BLE
      .scheme = network_prov_scheme_ble,
      .scheme_event_handler = NETWORK_PROV_SCHEME_BLE_EVENT_HANDLER_FREE_BTDM,
#else
      .scheme = network_prov_scheme_softap,
      .scheme_event_handler = NETWORK_PROV_EVENT_HANDLER_NONE,
#endif
  };
  ESP_ERROR_CHECK(network_prov_mgr_init(mgr_cfg));

  bool provisioned = false;
  ESP_ERROR_CHECK(network_prov_mgr_is_wifi_provisioned(&provisioned));

  EventBits_t wait_bits = WIFI_CONNECTED_BIT;
  if (!provisioned) {
    /* Also wait for the provisioning service (and BLE) to shut down, so callers
     * can safely change Wi-Fi power save afterwards. */
    wait_bits |= PROV_DONE_BIT;
    start_provisioning();
  } else {
    ESP_LOGI(TAG, "Already provisioned, starting Wi-Fi STA");
    set_error_priority(ERROR_PRI_WIFI_PROVISIONING, false);
    network_prov_mgr_deinit();

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    apply_wifi_link_settings();
    ESP_ERROR_CHECK(esp_wifi_start());
  }

  /* Block until we have an IP address. */
  xEventGroupWaitBits(wifi_event_group, wait_bits, pdTRUE, pdTRUE,
                      portMAX_DELAY);
}
