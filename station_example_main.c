#include <string.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "esp_netif.h"

#include "lwip/ip4_addr.h"

#include "esp_http_server.h"
#include "driver/gpio.h"

/* ================= 配置区（必须和主机一致） ================= */

#define WIFI_SSID      "HAND_AP"
#define WIFI_PASS      "12345678"

/* 固定 IP：192.168.4.2（与你主机写死的一致） */
#define STATIC_IP_LAST_OCTET  2

/* 一个最简单的可见动作（LED 或将来换成舵机） */
#define LED_GPIO GPIO_NUM_2

static const char *TAG = "STATION_HTTP";

/* ================= FreeRTOS 事件 ================= */

static EventGroupHandle_t s_wifi_event_group;
static const int WIFI_CONNECTED_BIT = BIT0;

static esp_netif_t *s_sta_netif = NULL;

/* ================= 业务逻辑：执行指令 ================= */

static void apply_cmd(const char *cmd)
{
    if (!cmd) return;

    ESP_LOGI(TAG, "apply_cmd: %s", cmd);

    /* MVP：先用 LED 验证链路 */
    if (strcmp(cmd, "five") == 0 || strcmp(cmd, "ok") == 0) {
        gpio_set_level(LED_GPIO, 1);
    } else if (strcmp(cmd, "two") == 0 ||
               strcmp(cmd, "stop") == 0) {
        gpio_set_level(LED_GPIO, 0);
    }
}

/* ================= HTTP Handler ================= */
/* 访问方式：http://192.168.4.2/arm?cmd=five */

static esp_err_t arm_handler(httpd_req_t *req)
{
    char query[128] = {0};
    char cmd[32] = {0};

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "cmd", cmd, sizeof(cmd));
        apply_cmd(cmd);
    }

    char resp[64];
    snprintf(resp, sizeof(resp), "OK: cmd=%s\n", cmd[0] ? cmd : "(none)");
    httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* ================= 启动 HTTP Server ================= */

static void start_webserver(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.lru_purge_enable = true;

    httpd_handle_t server = NULL;
    ESP_ERROR_CHECK(httpd_start(&server, &config));

    httpd_uri_t arm_uri = {
        .uri      = "/arm",
        .method   = HTTP_GET,
        .handler  = arm_handler,
        .user_ctx = NULL
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &arm_uri));

    ESP_LOGI(TAG, "HTTP server started on port %d", config.server_port);
}

/* ================= Wi-Fi 事件处理 ================= */

static void wifi_event_handler(void *arg,
                               esp_event_base_t event_base,
                               int32_t event_id,
                               void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    }
    else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "Disconnected, retrying...");
        esp_wifi_connect();
    }
    else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

/* ================= 设置静态 IP ================= */

static void set_static_ip(void)
{
    esp_netif_dhcpc_stop(s_sta_netif);

    esp_netif_ip_info_t ip_info = {};
    IP4_ADDR(&ip_info.ip,      192, 168, 4, STATIC_IP_LAST_OCTET);
    IP4_ADDR(&ip_info.gw,      192, 168, 4, 1);
    IP4_ADDR(&ip_info.netmask, 255, 255, 255, 0);

    ESP_ERROR_CHECK(esp_netif_set_ip_info(s_sta_netif, &ip_info));

    esp_netif_ip_info_t now;
    esp_netif_get_ip_info(s_sta_netif, &now);
    ESP_LOGI(TAG, "Static IP set: " IPSTR, IP2STR(&now.ip));
}

/* ================= 初始化 Wi-Fi Station ================= */

static void wifi_init_sta(void)
{
    s_wifi_event_group = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    s_sta_netif = esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));

    wifi_config_t wifi_config = {};
    strncpy((char *)wifi_config.sta.ssid, WIFI_SSID,
            sizeof(wifi_config.sta.ssid));
    strncpy((char *)wifi_config.sta.password, WIFI_PASS,
            sizeof(wifi_config.sta.password));

    /* 兼容 WPA / WPA2 */
    wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    /* 等连接成功 */
    xEventGroupWaitBits(
        s_wifi_event_group,
        WIFI_CONNECTED_BIT,
        pdFALSE,
        pdTRUE,
        portMAX_DELAY);

    /* 连接成功后设置静态 IP */
    set_static_ip();
}

/* ================= app_main ================= */

void app_main(void)
{
    ESP_ERROR_CHECK(nvs_flash_init());

    /* LED 初始化（用于验证指令） */
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << LED_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = 0,
        .pull_down_en = 0,
        .intr_type = GPIO_INTR_DISABLE
    };
    gpio_config(&io);
    gpio_set_level(LED_GPIO, 0);

    ESP_LOGI(TAG, "Connecting to SoftAP...");
    wifi_init_sta();

    start_webserver();

    ESP_LOGI(TAG, "Ready. Try:");
    ESP_LOGI(TAG, "http://192.168.4.2/arm?cmd=five");

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
