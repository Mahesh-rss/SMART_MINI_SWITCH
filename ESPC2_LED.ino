#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_http_server.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_crt_bundle.h"
#include "esp_system.h"
#include "nvs_flash.h"

#define BTN_GPIO        GPIO_NUM_4
#define RELAY1_GPIO     GPIO_NUM_5   /* IO5 */
#define RELAY2_GPIO     GPIO_NUM_6   /* IO6 */
#define RELAY3_GPIO     GPIO_NUM_7   /* IO7 */
#define RELAY4_GPIO     GPIO_NUM_10  /* IO10 */

#define RELAY_ON_LEVEL  1
#define RELAY_OFF_LEVEL 0

#define WIFI_SSID       "ESP-RELAY"
#define WIFI_CHANNEL    6

/* Home network, used only to download firmware. The phone still joins ESP-RELAY. */
#define STA_SSID        "Technotouch"
#define STA_PASS        "5135Innova"

/* Bump this before building a bin you upload as espc2_led.bin.
   espc2_version.txt on GitHub must contain the same number. */
#define FW_VERSION      "1.3"
#define VERSION_URL     "https://raw.githubusercontent.com/Mahesh-rss/SMART_MINI_SWITCH/master/espc2_version.txt"
#define FIRMWARE_URL    "https://raw.githubusercontent.com/Mahesh-rss/SMART_MINI_SWITCH/master/espc2_led.bin"

#define WIFI_CONNECTED_BIT BIT0

static const char *TAG = "DS1311";
static EventGroupHandle_t wifi_evt;
static esp_netif_t *sta_netif;
static httpd_handle_t server;
static TaskHandle_t ota_task_h;
static volatile bool ota_busy;
static char ota_msg[40] = "idle";
static int r_on[4] = {0, 0, 0, 0};
static const gpio_num_t r_gpio[4] = {
    RELAY1_GPIO, RELAY2_GPIO, RELAY3_GPIO, RELAY4_GPIO
};

static void apply_outputs(void)
{
    for (int i = 0; i < 4; i++) {
        gpio_set_level(r_gpio[i], r_on[i] ? RELAY_ON_LEVEL : RELAY_OFF_LEVEL);
    }
    ESP_LOGI(TAG, "IO5=%s IO6=%s IO7=%s IO10=%s",
             r_on[0] ? "ON" : "OFF", r_on[1] ? "ON" : "OFF",
             r_on[2] ? "ON" : "OFF", r_on[3] ? "ON" : "OFF");
}

static void set_relay(int idx, int on)
{
    if (idx < 0 || idx > 3) {
        return;
    }
    r_on[idx] = on ? 1 : 0;
    apply_outputs();
}

static void toggle_relay(int idx)
{
    if (idx < 0 || idx > 3) {
        return;
    }
    r_on[idx] = !r_on[idx];
    apply_outputs();
}

static void gpio_init_pins(void)
{
    gpio_config_t out = {
        .pin_bit_mask = (1ULL << RELAY1_GPIO) | (1ULL << RELAY2_GPIO) |
                        (1ULL << RELAY3_GPIO) | (1ULL << RELAY4_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&out);
    memset(r_on, 0, sizeof(r_on));
    apply_outputs();

    gpio_config_t btn = {
        .pin_bit_mask = 1ULL << BTN_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&btn);
}

static void button_task(void *arg)
{
    int last = gpio_get_level(BTN_GPIO);
    while (1) {
        int now = gpio_get_level(BTN_GPIO);
        if (last == 1 && now == 0) {
            vTaskDelay(pdMS_TO_TICKS(40));
            now = gpio_get_level(BTN_GPIO);
            if (now == 0) {
                toggle_relay(0); /* button toggles IO5 */
            }
        }
        last = now;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

static const char *HTML_PAGE =
    "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>4 Relays</title>"
    "<style>"
    "body{font-family:sans-serif;text-align:center;margin:1rem;background:#111;color:#eee}"
    "h1{font-size:1.3rem}h2{font-size:1.05rem;margin:1.2rem 0 .3rem}"
    "button{font-size:1rem;padding:.7rem 1.2rem;margin:.3rem;border:0;border-radius:8px}"
    ".on{background:#2ecc71;color:#000}.off{background:#e74c3c;color:#fff}.tog{background:#3498db;color:#fff}"
    ".st{font-size:1.05rem}"
    "</style></head><body>"
    "<h1>WiFi Relay Control</h1>"
    "<p class='st' id='fw'>Firmware</p>"
    "<p><button class='tog' onclick='upd()'>Update firmware</button></p>"
    "<p class='st' id='om'></p>"
    "<h2>Relay 1 (IOV)</h2><div class='st' id='s0'>...</div>"
    "<p><button class='on' onclick=\"go('/r1/on')\">ON</button>"
    "<button class='off' onclick=\"go('/r1/off')\">OFF</button>"
    "<button class='tog' onclick=\"go('/r1/toggle')\">TOGGLE</button></p>"
    "<h2>Relay 2 (IOVI)</h2><div class='st' id='s1'>...</div>"
    "<p><button class='on' onclick=\"go('/r2/on')\">ON</button>"
    "<button class='off' onclick=\"go('/r2/off')\">OFF</button>"
    "<button class='tog' onclick=\"go('/r2/toggle')\">TOGGLE</button></p>"
    "<h2>Relay 3 (IOVII)</h2><div class='st' id='s2'>...</div>"
    "<p><button class='on' onclick=\"go('/r3/on')\">ON</button>"
    "<button class='off' onclick=\"go('/r3/off')\">OFF</button>"
    "<button class='tog' onclick=\"go('/r3/toggle')\">TOGGLE</button></p>"
    "<h2>Relay 4 (IOX)</h2><div class='st' id='s3'>...</div>"
    "<p><button class='on' onclick=\"go('/r4/on')\">ON</button>"
    "<button class='off' onclick=\"go('/r4/off')\">OFF</button>"
    "<button class='tog' onclick=\"go('/r4/toggle')\">TOGGLE</button></p>"
    "<script>"
    "async function refresh(){try{const r=await fetch('/status');const j=await r.json();"
    "document.getElementById('s0').textContent='IO5: '+(j.r1?'ON':'OFF');"
    "document.getElementById('s1').textContent='IO6: '+(j.r2?'ON':'OFF');"
    "document.getElementById('s2').textContent='IO7: '+(j.r3?'ON':'OFF');"
    "document.getElementById('s3').textContent='IO10: '+(j.r4?'ON':'OFF');"
    "document.getElementById('fw').textContent='Firmware v'+j.fw;"
    "document.getElementById('om').textContent=j.ota;"
    "}catch(e){document.getElementById('om').textContent='Reconnecting... join WiFi ESP-RELAY';}}"
    "async function go(p){await fetch(p);refresh();}"
    "async function upd(){document.getElementById('om').textContent='Checking...';await fetch('/ota');refresh();}"
    "refresh();setInterval(refresh,2000);"
    "</script></body></html>";

static esp_err_t root_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, HTML_PAGE, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t send_status(httpd_req_t *req)
{
    char buf[128];
    snprintf(buf, sizeof(buf),
             "{\"r1\":%d,\"r2\":%d,\"r3\":%d,\"r4\":%d,\"fw\":\"%s\",\"ota\":\"%s\"}",
             r_on[0], r_on[1], r_on[2], r_on[3], FW_VERSION, ota_msg);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t status_get(httpd_req_t *req) { return send_status(req); }

static esp_err_t r1_on(httpd_req_t *req)  { set_relay(0, 1); return send_status(req); }
static esp_err_t r1_off(httpd_req_t *req) { set_relay(0, 0); return send_status(req); }
static esp_err_t r1_tog(httpd_req_t *req) { toggle_relay(0); return send_status(req); }
static esp_err_t r2_on(httpd_req_t *req)  { set_relay(1, 1); return send_status(req); }
static esp_err_t r2_off(httpd_req_t *req) { set_relay(1, 0); return send_status(req); }
static esp_err_t r2_tog(httpd_req_t *req) { toggle_relay(1); return send_status(req); }
static esp_err_t r3_on(httpd_req_t *req)  { set_relay(2, 1); return send_status(req); }
static esp_err_t r3_off(httpd_req_t *req) { set_relay(2, 0); return send_status(req); }
static esp_err_t r3_tog(httpd_req_t *req) { toggle_relay(2); return send_status(req); }
static esp_err_t r4_on(httpd_req_t *req)  { set_relay(3, 1); return send_status(req); }
static esp_err_t r4_off(httpd_req_t *req) { set_relay(3, 0); return send_status(req); }
static esp_err_t r4_tog(httpd_req_t *req) { toggle_relay(3); return send_status(req); }

static esp_err_t ota_start(httpd_req_t *req)
{
    if (!ota_busy && ota_task_h) {
        ota_busy = true;
        snprintf(ota_msg, sizeof(ota_msg), "checking");
        xTaskNotifyGive(ota_task_h);
    }
    return send_status(req);
}

static void start_webserver(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 20;
    if (httpd_start(&server, &config) != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed");
        server = NULL;
        return;
    }

    const httpd_uri_t uris[] = {
        { .uri = "/",          .method = HTTP_GET, .handler = root_get },
        { .uri = "/status",    .method = HTTP_GET, .handler = status_get },
        { .uri = "/r1/on",     .method = HTTP_GET, .handler = r1_on },
        { .uri = "/r1/off",    .method = HTTP_GET, .handler = r1_off },
        { .uri = "/r1/toggle", .method = HTTP_GET, .handler = r1_tog },
        { .uri = "/r2/on",     .method = HTTP_GET, .handler = r2_on },
        { .uri = "/r2/off",    .method = HTTP_GET, .handler = r2_off },
        { .uri = "/r2/toggle", .method = HTTP_GET, .handler = r2_tog },
        { .uri = "/r3/on",     .method = HTTP_GET, .handler = r3_on },
        { .uri = "/r3/off",    .method = HTTP_GET, .handler = r3_off },
        { .uri = "/r3/toggle", .method = HTTP_GET, .handler = r3_tog },
        { .uri = "/r4/on",     .method = HTTP_GET, .handler = r4_on },
        { .uri = "/r4/off",    .method = HTTP_GET, .handler = r4_off },
        { .uri = "/r4/toggle", .method = HTTP_GET, .handler = r4_tog },
        { .uri = "/ota",       .method = HTTP_GET, .handler = ota_start },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(server, &uris[i]);
    }
    ESP_LOGI(TAG, "Web UI: http://192.168.4.1/");
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t *e = event_data;
        ESP_LOGI(TAG, "phone joined " MACSTR, MAC2STR(e->mac));
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t *e = event_data;
        ESP_LOGI(TAG, "phone left " MACSTR, MAC2STR(e->mac));
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(wifi_evt, WIFI_CONNECTED_BIT);
        ESP_LOGW(TAG, "home WiFi disconnected, retrying");
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = event_data;
        ESP_LOGI(TAG, "home WiFi IP: " IPSTR, IP2STR(&e->ip_info.ip));
        if (sta_netif) {
            esp_netif_set_default_netif(sta_netif);
        }
        xEventGroupSetBits(wifi_evt, WIFI_CONNECTED_BIT);
    }
}

static void wifi_init(void)
{
    wifi_evt = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    sta_netif = esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    wifi_config_t ap = { 0 };
    strncpy((char *)ap.ap.ssid, WIFI_SSID, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = strlen(WIFI_SSID);
    ap.ap.channel = WIFI_CHANNEL;
    ap.ap.max_connection = 4;
    ap.ap.ssid_hidden = 0;
    ap.ap.beacon_interval = 100;
    ap.ap.authmode = WIFI_AUTH_OPEN;
    ap.ap.password[0] = 0;
    ap.ap.pmf_cfg.required = false;

    wifi_config_t sta = { 0 };
    strncpy((char *)sta.sta.ssid, STA_SSID, sizeof(sta.sta.ssid));
    strncpy((char *)sta.sta.password, STA_PASS, sizeof(sta.sta.password));
    sta.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    wifi_country_t country = {
        .cc = "01",
        .schan = 1,
        .nchan = 11,
        .policy = WIFI_COUNTRY_POLICY_MANUAL,
    };
    ESP_ERROR_CHECK(esp_wifi_set_country(&country));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT20);
    esp_wifi_set_protocol(WIFI_IF_AP, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);
    esp_wifi_set_max_tx_power(80);

    ESP_LOGI(TAG, "WiFi AP OPEN SSID=%s ch=%d", WIFI_SSID, WIFI_CHANNEL);
    ESP_LOGI(TAG, "WiFi STA joining %s for firmware updates", STA_SSID);
}

typedef struct {
    char buf[24];
    int len;
} ver_buf_t;

static esp_err_t ver_http_event(esp_http_client_event_t *evt)
{
    ver_buf_t *v = evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_DATA && v && evt->data_len > 0) {
        int copy = evt->data_len;
        if (v->len + copy >= (int)sizeof(v->buf)) {
            copy = (int)sizeof(v->buf) - 1 - v->len;
        }
        if (copy > 0) {
            memcpy(v->buf + v->len, evt->data, copy);
            v->len += copy;
            v->buf[v->len] = 0;
        }
    }
    return ESP_OK;
}

static int version_code(const char *s);

static struct ifreq sta_ifr;

static void use_home_wifi(esp_http_client_config_t *cfg)
{
    if (!sta_netif) {
        return;
    }
    memset(&sta_ifr, 0, sizeof(sta_ifr));
    if (esp_netif_get_netif_impl_name(sta_netif, sta_ifr.ifr_name) == ESP_OK) {
        cfg->if_name = &sta_ifr;
    }
}

static int fetch_server_version(void)
{
    ver_buf_t vb = { 0 };
    esp_http_client_config_t cfg = {
        .url = VERSION_URL,
        .timeout_ms = 20000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .event_handler = ver_http_event,
        .user_data = &vb,
        .user_agent = "espc2-relay",
        .buffer_size = 1024,
        .buffer_size_tx = 512,
    };
    use_home_wifi(&cfg);
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        return -1;
    }
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    if (err != ESP_OK || status != 200 || vb.len <= 0) {
        ESP_LOGW(TAG, "version check %s http %d", esp_err_to_name(err), status);
        return -1;
    }
    char *p = vb.buf;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    return version_code(p);
}

/* "1.3" is newer than "1" or "1.0". The part after the dot counts. */
static int version_code(const char *s)
{
    int major = 0;
    int minor = 0;
    if (!s) {
        return -1;
    }
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    if (*s < '0' || *s > '9') {
        return -1;
    }
    while (*s >= '0' && *s <= '9') {
        major = major * 10 + (*s - '0');
        s++;
    }
    if (*s == '.') {
        s++;
        while (*s >= '0' && *s <= '9') {
            minor = minor * 10 + (*s - '0');
            s++;
        }
    }
    if (minor > 99) {
        minor = 99;
    }
    return major * 100 + minor;
}

static esp_err_t download_firmware(void)
{
    esp_http_client_config_t http_cfg = {
        .url = FIRMWARE_URL,
        .timeout_ms = 60000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .user_agent = "espc2-relay",
        .buffer_size = 2048,
        .buffer_size_tx = 512,
        .keep_alive_enable = true,
    };
    use_home_wifi(&http_cfg);
    esp_https_ota_config_t ota_cfg = {
        .http_config = &http_cfg,
        .partial_http_download = true,
        .max_http_request_size = 4096,
    };
    ESP_LOGI(TAG, "free heap %lu", (unsigned long)esp_get_free_heap_size());
    return esp_https_ota(&ota_cfg);
}

static void ota_run(void)
{
    EventBits_t bits = xEventGroupWaitBits(wifi_evt, WIFI_CONNECTED_BIT,
                                            pdFALSE, pdTRUE, pdMS_TO_TICKS(20000));
    if ((bits & WIFI_CONNECTED_BIT) == 0) {
        snprintf(ota_msg, sizeof(ota_msg), "home WiFi not connected");
        ota_busy = false;
        return;
    }

    int server_ver = fetch_server_version();
    ESP_LOGI(TAG, "firmware running %s, server code %d", FW_VERSION, server_ver);
    if (server_ver < 0) {
        snprintf(ota_msg, sizeof(ota_msg), "cannot reach GitHub");
        ota_busy = false;
        return;
    }
    if (server_ver <= version_code(FW_VERSION)) {
        snprintf(ota_msg, sizeof(ota_msg), "up to date");
        ota_busy = false;
        return;
    }

    snprintf(ota_msg, sizeof(ota_msg), "downloading");
    esp_err_t err = download_firmware();
    if (err == ESP_ERR_NO_MEM && server) {
        ESP_LOGW(TAG, "low memory, stopping web page and retrying");
        httpd_stop(server);
        server = NULL;
        err = download_firmware();
    }
    if (err == ESP_OK) {
        snprintf(ota_msg, sizeof(ota_msg), "restarting");
        ESP_LOGI(TAG, "OTA successful, restarting");
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
    }

    ESP_LOGE(TAG, "OTA failed: %s", esp_err_to_name(err));
    if (!server) {
        esp_restart();
    }
    snprintf(ota_msg, sizeof(ota_msg), "update failed");
    ota_busy = false;
}

static void ota_task(void *arg)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        ota_run();
    }
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    gpio_init_pins();
    xTaskCreate(button_task, "btn", 2048, NULL, 5, NULL);
    xTaskCreate(ota_task, "ota", 12288, NULL, 5, &ota_task_h);

    wifi_init();
    start_webserver();

    ESP_LOGI(TAG, "Firmware v%s", FW_VERSION);
    ESP_LOGI(TAG, "Relays: IO5 IO6 IO7 IO10  (button toggles IO5)");
    ESP_LOGI(TAG, "Phone: WiFi '%s' -> http://192.168.4.1/", WIFI_SSID);
}
