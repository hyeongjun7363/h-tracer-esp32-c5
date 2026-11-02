#include "cJSON.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include <stdio.h>
#include <string.h>

// =========================================================================
// [사용자 수정 구간] 보드별로 "N1", "N2", "N3", "N4" 로만 변경하여
// 업로드하세요! 윈도우 노트북 모바일 핫스팟의 기본 고정 IP는 192.168.137.1
// 입니다.
// =========================================================================
#define MY_NODE_NAME "N1" // N1 / N2 / N3 / N4
#define LAPTOP_AP_SSID "YOUR_HOTSPOT_SSID"
#define LAPTOP_AP_PASS "YOUR_HOTSPOT_PASSWORD"
#define LAPTOP_SERVER_URL "http://192.168.137.1:8000/api/rssi"
#define MAX_SCAN_APS 20
// =========================================================================

static const char *TAG = "HTRACER_NODE";
static EventGroupHandle_t s_wifi_event_group;
#define WIFI_CONNECTED_BIT BIT0

// 노트북 UI에서 타이핑한 수집 주기 (기본값 500ms)
static uint32_t g_delay_ms = 500;

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data) {
  if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
    esp_wifi_connect();
  } else if (event_base == WIFI_EVENT &&
             event_id == WIFI_EVENT_STA_DISCONNECTED) {
    xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    ESP_LOGW(TAG, "[%s] 노트북 핫스팟(%s) 재연결 시도 중...", MY_NODE_NAME,
             LAPTOP_AP_SSID);
    esp_wifi_connect();
  } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
    ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
    ESP_LOGI(TAG, "[%s] 노트북 연결 완료! 할당받은 IP: " IPSTR, MY_NODE_NAME,
             IP2STR(&event->ip_info.ip));
    xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
  }
}

// 노트북 서버 응답으로부터 UI에서 변경한 수집 주기(delay_ms) 실시간 반영
static esp_err_t http_event_handler(esp_http_client_event_t *evt) {
  if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data_len > 0) {
    char buf[128] = {0};
    int copy_len =
        (evt->data_len < sizeof(buf) - 1) ? evt->data_len : (sizeof(buf) - 1);
    memcpy(buf, evt->data, copy_len);

    cJSON *resp = cJSON_Parse(buf);
    if (resp) {
      cJSON *delay_item = cJSON_GetObjectItem(resp, "delay_ms");
      if (cJSON_IsNumber(delay_item) && delay_item->valueint >= 50) {
        if (g_delay_ms != (uint32_t)delay_item->valueint) {
          g_delay_ms = (uint32_t)delay_item->valueint;
          ESP_LOGI(TAG, "⏱️ 노트북 UI 수집 주기 변경 적용: %lu ms", g_delay_ms);
        }
      }
      cJSON_Delete(resp);
    }
  }
  return ESP_OK;
}

static void wifi_init_sta(void) {
  s_wifi_event_group = xEventGroupCreate();
  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  esp_netif_create_default_wifi_sta();

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));

  ESP_ERROR_CHECK(esp_event_handler_instance_register(
      WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
  ESP_ERROR_CHECK(esp_event_handler_instance_register(
      IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

  wifi_config_t wifi_config = {
      .sta =
          {
              .ssid = LAPTOP_AP_SSID,
              .password = LAPTOP_AP_PASS,
              .threshold.authmode = WIFI_AUTH_WPA2_PSK,
          },
  };
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
  ESP_ERROR_CHECK(esp_wifi_start());
}

// 주변 핫스팟 스캔 -> JSON 패키징 -> 노트북(192.168.137.1) 전송 태스크
static void rssi_scan_and_send_task(void *pvParameters) {
  while (1) {
    xEventGroupWaitBits(s_wifi_event_group, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE,
                        portMAX_DELAY);

    wifi_scan_config_t scan_cfg = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = true,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active.min = 30,
        .scan_time.active.max = 60,
    };

    if (esp_wifi_scan_start(&scan_cfg, true) == ESP_OK) {
      uint16_t ap_num = MAX_SCAN_APS;
      wifi_ap_record_t ap_records[MAX_SCAN_APS];

      if (esp_wifi_scan_get_ap_records(&ap_num, ap_records) == ESP_OK &&
          ap_num > 0) {
        cJSON *root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "node_id", MY_NODE_NAME);

        cJSON *aps_arr = cJSON_CreateArray();
        int valid_count = 0;

        for (int i = 0; i < ap_num; i++) {
          char *ssid_str = (char *)ap_records[i].ssid;

          // 노트북 자체 핫스팟(HTRACER_HUB)은 측정 목록에서 자동 제외
          if (strcmp(ssid_str, LAPTOP_AP_SSID) == 0) {
            continue;
          }

          cJSON *ap_obj = cJSON_CreateObject();
          char bssid_str[18];
          snprintf(bssid_str, sizeof(bssid_str),
                   "%02X:%02X:%02X:%02X:%02X:%02X", ap_records[i].bssid[0],
                   ap_records[i].bssid[1], ap_records[i].bssid[2],
                   ap_records[i].bssid[3], ap_records[i].bssid[4],
                   ap_records[i].bssid[5]);

          cJSON_AddStringToObject(ap_obj, "ssid",
                                  (strlen(ssid_str) > 0) ? ssid_str
                                                         : "(Hidden_AP)");
          cJSON_AddStringToObject(ap_obj, "bssid", bssid_str);
          cJSON_AddNumberToObject(ap_obj, "rssi", ap_records[i].rssi);
          cJSON_AddNumberToObject(ap_obj, "channel", ap_records[i].primary);
          cJSON_AddItemToArray(aps_arr, ap_obj);
          valid_count++;
        }
        cJSON_AddItemToObject(root, "aps", aps_arr);

        char *json_payload = cJSON_PrintUnformatted(root);

        esp_http_client_config_t http_cfg = {
            .url = LAPTOP_SERVER_URL,
            .method = HTTP_METHOD_POST,
            .event_handler = http_event_handler,
            .timeout_ms = 1500,
        };
        esp_http_client_handle_t client = esp_http_client_init(&http_cfg);
        esp_http_client_set_header(client, "Content-Type", "application/json");
        esp_http_client_set_post_field(client, json_payload,
                                       strlen(json_payload));

        if (esp_http_client_perform(client) == ESP_OK) {
          ESP_LOGI(TAG, "[%s -> 노트북] 핫스팟 %d개 전송 완료 (주기: %lu ms)",
                   MY_NODE_NAME, valid_count, g_delay_ms);
        } else {
          ESP_LOGW(TAG, "[%s] 노트북 서버 전송 실패 (노트북 방화벽/IP 확인)",
                   MY_NODE_NAME);
        }

        esp_http_client_cleanup(client);
        free(json_payload);
        cJSON_Delete(root);
      }
    }

    vTaskDelay(pdMS_TO_TICKS(g_delay_ms));
  }
}

void app_main(void) {
  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
      ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
  ESP_ERROR_CHECK(ret);

  ESP_LOGI(TAG, "=== H-Tracer [%s] 시작 (노트북 직결 모드) ===", MY_NODE_NAME);
  wifi_init_sta();
  xTaskCreate(rssi_scan_and_send_task, "rssi_scan_task", 8192, NULL, 5, NULL);
}