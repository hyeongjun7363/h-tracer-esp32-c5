#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "cJSON.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs_flash.h"

/* ========================================================================== */
/* H-TRACE ESP32-C5 node firmware                                             */
/*                                                                            */
/* Board-by-board changes:                                                    */
/*   N1 board -> MY_NODE_NAME "N1"                                           */
/*   N2 board -> MY_NODE_NAME "N2"                                           */
/*   N3 board -> MY_NODE_NAME "N3"                                           */
/*   N4 board -> MY_NODE_NAME "N4"                                           */
/*                                                                            */
/* Requires: ESP-IDF 5.5+ and ESP32-C5 hardware with FTM support.             */
/* menuconfig -> Component config -> Wi-Fi:                                   */
/*   FTM Initiator support = enabled                                          */
/*   FTM Responder support = enabled                                          */
/* ========================================================================== */

#define MY_NODE_NAME "N3"

#define HTRACE_AP_SSID "HTRACER_HUB"
#define HTRACE_AP_PASS "htracer1234"
#define HTRACE_SERVER_RSSI_URL "http://10.42.0.1:8000/api/rssi"
#define HTRACE_SERVER_FTM_URL "http://10.42.0.1:8000/api/ftm"

/* HTRACER_HUB is currently configured on channel 1. In APSTA mode the local
- SoftAP follows the STA home channel after association, so this is mainly a
- startup/default hint. */
#define HTRACE_CHANNEL 1

#define MAX_SCAN_APS 64
#define DEFAULT_DELAY_MS 500
#define HTTP_TIMEOUT_MS 2500
#define WIFI_RECONNECT_DELAY_MS 1000

/* Each node exposes a private SoftAP only as an FTM responder. */
#define FTM_AP_PASSWORD "htraceftm123"
#define FTM_FRAME_COUNT 32
#define FTM_BURST_PERIOD 2 /* 2 x 100 ms */
#define FTM_SESSIONS_PER_PAIR 3
#define FTM_SESSION_TIMEOUT_MS 8000
#define FTM_PEER_SCAN_RETRIES 4

/* Set 0 to calibrate once after boot. A non-zero value performs periodic
- recalibration after the initial pass. */
#define FTM_RECALIBRATION_PERIOD_MS 0

static const char *TAG = "HTRACE_C5";

static EventGroupHandle_t s_wifi_event_group;
static SemaphoreHandle_t s_wifi_op_mutex;
static SemaphoreHandle_t s_ftm_done;

#define WIFI_CONNECTED_BIT BIT0

static volatile uint32_t g_delay_ms = DEFAULT_DELAY_MS;

typedef struct {
  bool received;
  wifi_ftm_status_t status;
  uint32_t distance_cm;
  uint32_t rtt_est_ns;
  uint32_t rtt_raw_ns;
  uint8_t report_entries;
  uint8_t peer_mac[6];
} ftm_result_t;

static ftm_result_t s_ftm_result;

/* -------------------------------------------------------------------------- */
/* Utility                                                                    */
/* -------------------------------------------------------------------------- */

static bool is_internal_htrace_ssid(const char *ssid) {
  if (!ssid) {
    return false;
  }
  if (strcmp(ssid, HTRACE_AP_SSID) == 0) {
    return true;
  }
  return strncmp(ssid, "HTRACE_FTM_", strlen("HTRACE_FTM_")) == 0;
}

static const char *auth_mode_to_string(wifi_auth_mode_t mode) {
  switch (mode) {
  case WIFI_AUTH_OPEN:
    return "OPEN";
  case WIFI_AUTH_WEP:
    return "WEP";
  case WIFI_AUTH_WPA_PSK:
    return "WPA_PSK";
  case WIFI_AUTH_WPA2_PSK:
    return "WPA2_PSK";
  case WIFI_AUTH_WPA_WPA2_PSK:
    return "WPA_WPA2_PSK";
  case WIFI_AUTH_WPA2_ENTERPRISE:
    return "WPA2_ENTERPRISE";
  case WIFI_AUTH_WPA3_PSK:
    return "WPA3_PSK";
  case WIFI_AUTH_WPA2_WPA3_PSK:
    return "WPA2_WPA3_PSK";
  default:
    return "UNKNOWN";
  }
}

static int compare_u32(const void *a, const void *b) {
  uint32_t aa = *(const uint32_t *)a;
  uint32_t bb = *(const uint32_t *)b;
  return (aa > bb) - (aa < bb);
}

static uint32_t median_u32(uint32_t *values, int count) {
  if (!values || count <= 0) {
    return 0;
  }
  qsort(values, count, sizeof(uint32_t), compare_u32);
  if (count & 1) {
    return values[count / 2];
  }
  return (uint32_t)(((uint64_t)values[count / 2 - 1] + values[count / 2]) /
                    2ULL);
}

/* -------------------------------------------------------------------------- */
/* HTTP response handling                                                     */
/* -------------------------------------------------------------------------- */

typedef struct {
  char data[512];
  size_t len;
} http_response_ctx_t;

static esp_err_t http_event_handler(esp_http_client_event_t *evt) {
  http_response_ctx_t *ctx = (http_response_ctx_t *)evt->user_data;

  if (ctx && evt->event_id == HTTP_EVENT_ON_DATA && evt->data_len > 0) {
    size_t room = sizeof(ctx->data) - 1 - ctx->len;
    size_t copy_len =
        (size_t)evt->data_len < room ? (size_t)evt->data_len : room;
    if (copy_len > 0) {
      memcpy(ctx->data + ctx->len, evt->data, copy_len);
      ctx->len += copy_len;
      ctx->data[ctx->len] = '\0';
    }
  }
  return ESP_OK;
}

static void apply_server_delay_response(const http_response_ctx_t *ctx) {
  if (!ctx || ctx->len == 0) {
    return;
  }

  cJSON *resp = cJSON_Parse(ctx->data);
  if (!resp) {
    return;
  }

  cJSON *delay_item = cJSON_GetObjectItem(resp, "delay_ms");
  if (cJSON_IsNumber(delay_item) && delay_item->valueint >= 50 &&
      delay_item->valueint <= 60000) {
    uint32_t new_delay = (uint32_t)delay_item->valueint;
    if (new_delay != g_delay_ms) {
      g_delay_ms = new_delay;
      ESP_LOGI(TAG, "[%s] sampling delay updated: %lu ms", MY_NODE_NAME,
               (unsigned long)g_delay_ms);
    }
  }
  cJSON_Delete(resp);
}

static bool http_post_json(const char *url, const char *payload,
                           bool parse_delay) {
  if (!url || !payload) {
    return false;
  }

  http_response_ctx_t response = {0};
  esp_http_client_config_t cfg = {
      .url = url,
      .method = HTTP_METHOD_POST,
      .event_handler = http_event_handler,
      .user_data = &response,
      .timeout_ms = HTTP_TIMEOUT_MS,
      .keep_alive_enable = true,
  };

  esp_http_client_handle_t client = esp_http_client_init(&cfg);
  if (!client) {
    return false;
  }

  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_post_field(client, payload, strlen(payload));

  esp_err_t err = esp_http_client_perform(client);
  int status = esp_http_client_get_status_code(client);
  bool ok = (err == ESP_OK && status >= 200 && status < 300);

  if (ok && parse_delay) {
    apply_server_delay_response(&response);
  }

  if (!ok) {
    ESP_LOGW(TAG, "[%s] HTTP POST failed: err=%s status=%d url=%s",
             MY_NODE_NAME, esp_err_to_name(err), status, url);
  }

  esp_http_client_cleanup(client);
  return ok;
}

/* -------------------------------------------------------------------------- */
/* Wi-Fi / FTM events                                                         */
/* -------------------------------------------------------------------------- */

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data) {
  if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
    esp_wifi_connect();
    return;
  }

  if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
    xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    ESP_LOGW(TAG, "[%s] disconnected from %s; retrying...", MY_NODE_NAME,
             HTRACE_AP_SSID);
    vTaskDelay(pdMS_TO_TICKS(WIFI_RECONNECT_DELAY_MS));
    esp_wifi_connect();
    return;
  }

  if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
    ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
    ESP_LOGI(TAG, "[%s] HTRACER_HUB connected, IP=" IPSTR, MY_NODE_NAME,
             IP2STR(&event->ip_info.ip));
    xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    return;
  }

  if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_FTM_REPORT) {
    wifi_event_ftm_report_t *report = (wifi_event_ftm_report_t *)event_data;
    memset(&s_ftm_result, 0, sizeof(s_ftm_result));
    s_ftm_result.received = true;
    s_ftm_result.status = report->status;
    s_ftm_result.distance_cm = report->dist_est;
    s_ftm_result.rtt_est_ns = report->rtt_est;
    s_ftm_result.rtt_raw_ns = report->rtt_raw;
    s_ftm_result.report_entries = report->ftm_report_num_entries;
    memcpy(s_ftm_result.peer_mac, report->peer_mac,
           sizeof(s_ftm_result.peer_mac));

    /* We do not need the detailed per-frame report here. Explicitly free it. */
    esp_wifi_ftm_get_report(NULL, 0);

    if (s_ftm_done) {
      xSemaphoreGive(s_ftm_done);
    }
  }
}

static void wifi_init_apsta(void) {
  s_wifi_event_group = xEventGroupCreate();
  s_wifi_op_mutex = xSemaphoreCreateMutex();
  s_ftm_done = xSemaphoreCreateBinary();

  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  esp_netif_create_default_wifi_sta();
  esp_netif_create_default_wifi_ap();

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));

  ESP_ERROR_CHECK(esp_event_handler_instance_register(
      WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
  ESP_ERROR_CHECK(esp_event_handler_instance_register(
      IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

  wifi_config_t sta_cfg = {0};
  snprintf((char *)sta_cfg.sta.ssid, sizeof(sta_cfg.sta.ssid), "%s",
           HTRACE_AP_SSID);
  snprintf((char *)sta_cfg.sta.password, sizeof(sta_cfg.sta.password), "%s",
           HTRACE_AP_PASS);
  sta_cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
  sta_cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;

  char ftm_ssid[32];
  snprintf(ftm_ssid, sizeof(ftm_ssid), "HTRACE_FTM_%s", MY_NODE_NAME);

  wifi_config_t ap_cfg = {0};
  snprintf((char *)ap_cfg.ap.ssid, sizeof(ap_cfg.ap.ssid), "%s", ftm_ssid);
  snprintf((char *)ap_cfg.ap.password, sizeof(ap_cfg.ap.password), "%s",
           FTM_AP_PASSWORD);
  ap_cfg.ap.ssid_len = strlen(ftm_ssid);
  ap_cfg.ap.channel = HTRACE_CHANNEL;
  ap_cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
  ap_cfg.ap.max_connection = 4;
  ap_cfg.ap.beacon_interval = 100;
  ap_cfg.ap.ftm_responder = true;
  ap_cfg.ap.pmf_cfg.required = false;

  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
  ESP_ERROR_CHECK(esp_wifi_start());

  /* Fixed sensor nodes prioritize latency/stability over power saving. */
  ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

  uint8_t ap_mac[6] = {0};
  ESP_ERROR_CHECK(esp_wifi_get_mac(WIFI_IF_AP, ap_mac));
  ESP_LOGI(
      TAG,
      "[%s] FTM responder ready: SSID=%s AP-MAC=%02X:%02X:%02X:%02X:%02X:%02X",
      MY_NODE_NAME, ftm_ssid, ap_mac[0], ap_mac[1], ap_mac[2], ap_mac[3],
      ap_mac[4], ap_mac[5]);
}

/* -------------------------------------------------------------------------- */
/* RSSI scan -> Raspberry Pi                                                  */
/* -------------------------------------------------------------------------- */

static void rssi_scan_and_send_task(void *pvParameters) {
  while (1) {
    xEventGroupWaitBits(s_wifi_event_group, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE,
                        portMAX_DELAY);

    if (xSemaphoreTake(s_wifi_op_mutex, pdMS_TO_TICKS(15000)) != pdTRUE) {
      vTaskDelay(pdMS_TO_TICKS(200));
      continue;
    }

    wifi_scan_config_t scan_cfg = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = true,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active.min = 30,
        .scan_time.active.max = 60,
    };

    esp_err_t scan_err = esp_wifi_scan_start(&scan_cfg, true);
    if (scan_err != ESP_OK) {
      ESP_LOGW(TAG, "[%s] Wi-Fi scan start failed: %s", MY_NODE_NAME,
               esp_err_to_name(scan_err));
      xSemaphoreGive(s_wifi_op_mutex);
      vTaskDelay(pdMS_TO_TICKS(g_delay_ms));
      continue;
    }

    uint16_t ap_num = MAX_SCAN_APS;
    wifi_ap_record_t *records = calloc(MAX_SCAN_APS, sizeof(wifi_ap_record_t));
    if (!records) {
      ESP_LOGE(TAG, "[%s] AP record allocation failed", MY_NODE_NAME);
      xSemaphoreGive(s_wifi_op_mutex);
      vTaskDelay(pdMS_TO_TICKS(g_delay_ms));
      continue;
    }

    esp_err_t get_err = esp_wifi_scan_get_ap_records(&ap_num, records);
    if (get_err != ESP_OK) {
      ESP_LOGW(TAG, "[%s] scan result failed: %s", MY_NODE_NAME,
               esp_err_to_name(get_err));
      free(records);
      xSemaphoreGive(s_wifi_op_mutex);
      vTaskDelay(pdMS_TO_TICKS(g_delay_ms));
      continue;
    }

    uint64_t scan_uptime_ms = (uint64_t)(esp_timer_get_time() / 1000ULL);
    char scan_id[48];
    snprintf(scan_id, sizeof(scan_id), "%s-%llu", MY_NODE_NAME,
             (unsigned long long)scan_uptime_ms);

    cJSON *root = cJSON_CreateObject();
    cJSON *aps_arr = cJSON_CreateArray();
    if (!root || !aps_arr) {
      cJSON_Delete(root);
      cJSON_Delete(aps_arr);
      free(records);
      xSemaphoreGive(s_wifi_op_mutex);
      vTaskDelay(pdMS_TO_TICKS(g_delay_ms));
      continue;
    }

    cJSON_AddStringToObject(root, "node_id", MY_NODE_NAME);
    cJSON_AddStringToObject(root, "scan_id", scan_id);
    cJSON_AddNumberToObject(root, "node_uptime_ms", (double)scan_uptime_ms);

    int valid_count = 0;
    for (int i = 0; i < ap_num; ++i) {
      char *ssid_str = (char *)records[i].ssid;

      /* H-TRACE's own transport/FTM APs are infrastructure, not hotspot
       * candidates. */
      if (is_internal_htrace_ssid(ssid_str)) {
        continue;
      }

      char bssid_str[18];
      snprintf(bssid_str, sizeof(bssid_str), "%02X:%02X:%02X:%02X:%02X:%02X",
               records[i].bssid[0], records[i].bssid[1], records[i].bssid[2],
               records[i].bssid[3], records[i].bssid[4], records[i].bssid[5]);

      cJSON *ap_obj = cJSON_CreateObject();
      if (!ap_obj) {
        continue;
      }

      cJSON_AddStringToObject(
          ap_obj, "ssid",
          (ssid_str && strlen(ssid_str) > 0) ? ssid_str : "(Hidden_AP)");
      cJSON_AddStringToObject(ap_obj, "bssid", bssid_str);
      cJSON_AddNumberToObject(ap_obj, "rssi", records[i].rssi);
      cJSON_AddNumberToObject(ap_obj, "channel", records[i].primary);
      cJSON_AddStringToObject(ap_obj, "auth_mode",
                              auth_mode_to_string(records[i].authmode));
      cJSON_AddStringToObject(ap_obj, "scan_id", scan_id);
      cJSON_AddItemToArray(aps_arr, ap_obj);
      ++valid_count;
    }

    cJSON_AddItemToObject(root, "aps", aps_arr);
    char *json_payload = cJSON_PrintUnformatted(root);

    bool sent = false;
    if (json_payload) {
      sent = http_post_json(HTRACE_SERVER_RSSI_URL, json_payload, true);
    }

    if (sent) {
      ESP_LOGI(TAG, "[%s] scan=%s AP=%d sent; delay=%lu ms", MY_NODE_NAME,
               scan_id, valid_count, (unsigned long)g_delay_ms);
    }

    free(json_payload);
    cJSON_Delete(root);
    free(records);
    xSemaphoreGive(s_wifi_op_mutex);

    vTaskDelay(pdMS_TO_TICKS(g_delay_ms));
  }
}

/* -------------------------------------------------------------------------- */
/* FTM peer discovery / measurement                                           */
/* -------------------------------------------------------------------------- */

static bool find_ftm_peer(const char *peer_node, wifi_ap_record_t *out_record) {
  if (!peer_node || !out_record) {
    return false;
  }

  char target_ssid[32];
  snprintf(target_ssid, sizeof(target_ssid), "HTRACE_FTM_%s", peer_node);

  for (int attempt = 0; attempt < FTM_PEER_SCAN_RETRIES; ++attempt) {
    wifi_scan_config_t scan_cfg = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = true,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active.min = 40,
        .scan_time.active.max = 80,
    };

    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) {
      ESP_LOGW(TAG, "[%s] FTM peer scan failed: %s", MY_NODE_NAME,
               esp_err_to_name(err));
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }

    uint16_t count = MAX_SCAN_APS;
    wifi_ap_record_t *records = calloc(MAX_SCAN_APS, sizeof(wifi_ap_record_t));
    if (!records) {
      return false;
    }

    err = esp_wifi_scan_get_ap_records(&count, records);
    if (err == ESP_OK) {
      for (int i = 0; i < count; ++i) {
        const char *ssid = (const char *)records[i].ssid;
        if (ssid && strcmp(ssid, target_ssid) == 0) {
          *out_record = records[i];
          free(records);
          return true;
        }
      }
    }
    free(records);
    vTaskDelay(pdMS_TO_TICKS(700));
  }

  ESP_LOGW(TAG, "[%s] FTM responder not found: %s", MY_NODE_NAME, target_ssid);
  return false;
}

static bool ftm_measure_once(const wifi_ap_record_t *peer,
                             uint32_t *distance_cm, uint32_t *rtt_est_ns,
                             uint8_t *report_entries) {
  if (!peer || !distance_cm || !rtt_est_ns || !report_entries) {
    return false;
  }

  while (xSemaphoreTake(s_ftm_done, 0) == pdTRUE) {
    /* drain stale semaphore */
  }
  memset(&s_ftm_result, 0, sizeof(s_ftm_result));

  wifi_ftm_initiator_cfg_t cfg = {0};
  memcpy(cfg.resp_mac, peer->bssid, sizeof(cfg.resp_mac));
  cfg.channel = peer->primary;
  cfg.frm_count = FTM_FRAME_COUNT;
  cfg.burst_period = FTM_BURST_PERIOD;

  esp_err_t err = esp_wifi_ftm_initiate_session(&cfg);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "[%s] FTM start failed: %s", MY_NODE_NAME,
             esp_err_to_name(err));
    return false;
  }

  if (xSemaphoreTake(s_ftm_done, pdMS_TO_TICKS(FTM_SESSION_TIMEOUT_MS)) !=
      pdTRUE) {
    ESP_LOGW(TAG, "[%s] FTM timeout", MY_NODE_NAME);
    esp_wifi_ftm_end_session();
    return false;
  }

  if (!s_ftm_result.received || s_ftm_result.status != FTM_STATUS_SUCCESS ||
      s_ftm_result.distance_cm == 0) {
    ESP_LOGW(
        TAG, "[%s] FTM invalid result: status=%d distance=%lu cm entries=%u",
        MY_NODE_NAME, (int)s_ftm_result.status,
        (unsigned long)s_ftm_result.distance_cm, s_ftm_result.report_entries);
    return false;
  }

  *distance_cm = s_ftm_result.distance_cm;
  *rtt_est_ns = s_ftm_result.rtt_est_ns;
  *report_entries = s_ftm_result.report_entries;
  return true;
}

static bool send_ftm_result(const char *target_node, uint32_t distance_cm,
                            uint32_t rtt_ns, int successful_sessions,
                            uint8_t median_report_entries) {
  cJSON *root = cJSON_CreateObject();
  if (!root) {
    return false;
  }

  cJSON_AddStringToObject(root, "source_node", MY_NODE_NAME);
  cJSON_AddStringToObject(root, "target_node", target_node);
  cJSON_AddNumberToObject(root, "distance_cm", distance_cm);
  cJSON_AddNumberToObject(root, "rtt_ns", rtt_ns);
  cJSON_AddNumberToObject(root, "successful_sessions", successful_sessions);
  cJSON_AddNumberToObject(root, "report_entries", median_report_entries);

  char *payload = cJSON_PrintUnformatted(root);
  bool ok = payload && http_post_json(HTRACE_SERVER_FTM_URL, payload, false);

  free(payload);
  cJSON_Delete(root);
  return ok;
}

static bool measure_ftm_pair(const char *target_node) {
  wifi_ap_record_t peer = {0};
  if (!find_ftm_peer(target_node, &peer)) {
    return false;
  }

  ESP_LOGI(
      TAG, "[%s] FTM -> %s, BSSID=%02X:%02X:%02X:%02X:%02X:%02X ch=%u rssi=%d",
      MY_NODE_NAME, target_node, peer.bssid[0], peer.bssid[1], peer.bssid[2],
      peer.bssid[3], peer.bssid[4], peer.bssid[5], peer.primary, peer.rssi);

  uint32_t distances[FTM_SESSIONS_PER_PAIR] = {0};
  uint32_t rtts[FTM_SESSIONS_PER_PAIR] = {0};
  uint32_t entries[FTM_SESSIONS_PER_PAIR] = {0};
  int good = 0;

  for (int i = 0; i < FTM_SESSIONS_PER_PAIR; ++i) {
    uint32_t dist = 0;
    uint32_t rtt = 0;
    uint8_t report_count = 0;

    if (ftm_measure_once(&peer, &dist, &rtt, &report_count)) {
      distances[good] = dist;
      rtts[good] = rtt;
      entries[good] = report_count;
      ++good;
      ESP_LOGI(TAG, "[%s] FTM %s sample %d/%d: %lu cm, RTT=%lu ns",
               MY_NODE_NAME, target_node, good, FTM_SESSIONS_PER_PAIR,
               (unsigned long)dist, (unsigned long)rtt);
    }
    vTaskDelay(pdMS_TO_TICKS(250));
  }

  if (good == 0) {
    ESP_LOGW(TAG, "[%s] FTM %s: no valid session", MY_NODE_NAME, target_node);
    return false;
  }

  uint32_t median_dist = median_u32(distances, good);
  uint32_t median_rtt = median_u32(rtts, good);
  uint32_t median_entries = median_u32(entries, good);

  ESP_LOGI(TAG, "[%s] FTM %s median: %.2f m (%d/%d sessions)", MY_NODE_NAME,
           target_node, median_dist / 100.0, good, FTM_SESSIONS_PER_PAIR);

  return send_ftm_result(target_node, median_dist, median_rtt, good,
                         (uint8_t)median_entries);
}

static uint32_t ftm_start_delay_for_this_node(void) {
  if (strcmp(MY_NODE_NAME, "N1") == 0)
    return 10000;
  if (strcmp(MY_NODE_NAME, "N2") == 0)
    return 35000;
  if (strcmp(MY_NODE_NAME, "N3") == 0)
    return 55000;
  return 0;
}

static int ftm_targets_for_this_node(const char **targets, int capacity) {
  if (!targets || capacity < 3) {
    return 0;
  }
  if (strcmp(MY_NODE_NAME, "N1") == 0) {
    targets[0] = "N2";
    targets[1] = "N3";
    targets[2] = "N4";
    return 3;
  }
  if (strcmp(MY_NODE_NAME, "N2") == 0) {
    targets[0] = "N3";
    targets[1] = "N4";
    return 2;
  }
  if (strcmp(MY_NODE_NAME, "N3") == 0) {
    targets[0] = "N4";
    return 1;
  }
  return 0;
}

static void run_ftm_calibration_pass(void) {
  const char *targets[3] = {0};
  int target_count = ftm_targets_for_this_node(targets, 3);
  if (target_count == 0) {
    ESP_LOGI(TAG, "[%s] FTM responder-only node; no pair assigned as initiator",
             MY_NODE_NAME);
    return;
  }

  for (int i = 0; i < target_count; ++i) {
    xEventGroupWaitBits(s_wifi_event_group, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE,
                        portMAX_DELAY);

    if (xSemaphoreTake(s_wifi_op_mutex, pdMS_TO_TICKS(30000)) != pdTRUE) {
      ESP_LOGW(TAG, "[%s] could not acquire Wi-Fi mutex for FTM", MY_NODE_NAME);
      continue;
    }

    bool ok = measure_ftm_pair(targets[i]);
    xSemaphoreGive(s_wifi_op_mutex);

    ESP_LOGI(TAG, "[%s] FTM pair %s-%s %s", MY_NODE_NAME, MY_NODE_NAME,
             targets[i], ok ? "DONE" : "FAILED");
    vTaskDelay(pdMS_TO_TICKS(800));
  }
}

static void ftm_calibration_task(void *pvParameters) {
  uint32_t start_delay = ftm_start_delay_for_this_node();
  if (start_delay == 0) {
    vTaskDelete(NULL);
    return;
  }

  vTaskDelay(pdMS_TO_TICKS(start_delay));
  run_ftm_calibration_pass();

#if FTM_RECALIBRATION_PERIOD_MS > 0
  while (1) {
    vTaskDelay(pdMS_TO_TICKS(FTM_RECALIBRATION_PERIOD_MS));
    run_ftm_calibration_pass();
  }
#else
  vTaskDelete(NULL);
#endif
}

/* -------------------------------------------------------------------------- */
/* app_main                                                                   */
/* -------------------------------------------------------------------------- */

void app_main(void) {
  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
      ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
  ESP_ERROR_CHECK(ret);

  ESP_LOGI(TAG, "====================================================");
  ESP_LOGI(TAG, "H-TRACE ESP32-C5 node %s start", MY_NODE_NAME);
  ESP_LOGI(TAG, "RSSI server: %s", HTRACE_SERVER_RSSI_URL);
  ESP_LOGI(TAG, "FTM server : %s", HTRACE_SERVER_FTM_URL);
  ESP_LOGI(TAG, "====================================================");

  wifi_init_apsta();

  xTaskCreate(rssi_scan_and_send_task, "rssi_scan_task", 10240, NULL, 5, NULL);

  xTaskCreate(ftm_calibration_task, "ftm_calibration_task", 8192, NULL, 4,
              NULL);
}