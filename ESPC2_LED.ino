#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <ctype.h>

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
#include "nvs.h"
#include "nvs_flash.h"

#define BTN_GPIO        GPIO_NUM_4    /* S1/S2 wall switch and button P24 are this pin */
#define RELAY_GPIO      GPIO_NUM_7    /* relay IO7 */
#define LED_GPIO        GPIO_NUM_10   /* sheet P6, LED, IO10 */
#define RST_GPIO        GPIO_NUM_20   /* sheet P11, TXD, low: click toggles, hold 9s resets */

#define WIFI_SSID       "ESP-RELAY"
#define WIFI_CHANNEL    6
#define WIFI_JOIN_ATTEMPTS 10

/* Bump this before building a bin you upload as espc2_led.bin.
   espc2_version.txt on GitHub must contain the same number. */
#define FW_VERSION      "2.2"
#define VERSION_URL     "https://raw.githubusercontent.com/Mahesh-rss/SMART_MINI_SWITCH/master/espc2_version.txt"
#define FIRMWARE_URL    "https://raw.githubusercontent.com/Mahesh-rss/SMART_MINI_SWITCH/master/espc2_led.bin"

#define WIFI_CONNECTED_BIT BIT0

static const char *TAG = "DS1311";
static EventGroupHandle_t wifi_evt;
static esp_netif_t *sta_netif;
static httpd_handle_t server;
static TaskHandle_t ota_task_h;
static volatile bool ota_busy;
static volatile bool ota_blink;
static char ota_msg[40] = "idle";
static volatile int relay_on;
static char home_ssid[33];
static char home_pass[65];
static bool sta_connecting;
static bool wifi_retry = true;
static bool wifi_testing;
static bool wifi_hold = true;
static int wifi_fails;
static wifi_ap_record_t scan_recs[16];
static uint16_t scan_count;

static void relay_save(void)
{
    nvs_handle_t nvs;
    if (nvs_open("state", NVS_READWRITE, &nvs) != ESP_OK) {
        return;
    }
    nvs_set_u8(nvs, "relay", relay_on ? 1 : 0);
    nvs_commit(nvs);
    nvs_close(nvs);
}

static int relay_load(void)
{
    nvs_handle_t nvs;
    uint8_t saved = 0;
    if (nvs_open("state", NVS_READONLY, &nvs) != ESP_OK) {
        return 0;
    }
    nvs_get_u8(nvs, "relay", &saved);
    nvs_close(nvs);
    return saved ? 1 : 0;
}

static int home_wifi_up(void)
{
    if (!wifi_evt) {
        return 0;
    }
    return (xEventGroupGetBits(wifi_evt) & WIFI_CONNECTED_BIT) ? 1 : 0;
}

static void set_light(int on, const char *from)
{
    relay_on = on ? 1 : 0;
    gpio_set_level(RELAY_GPIO, relay_on ? 1 : 0);
    if (!ota_blink) {
        if (!home_wifi_up()) {
            gpio_set_level(LED_GPIO, 0);
        } else {
            gpio_set_level(LED_GPIO, relay_on ? 0 : 1);
        }
    }
    if (strcmp(from, "memory") != 0) {
        relay_save();
    }
    ESP_LOGI(TAG, "state %s  S1/S2 IO4  button P24  relay IO7  from %s",
             relay_on ? "ON" : "OFF", from);
}

static void toggle_light(const char *from)
{
    set_light(!relay_on, from);
}

static void gpio_init_pins(void)
{
    gpio_config_t out = {
        .pin_bit_mask = (1ULL << RELAY_GPIO) | (1ULL << LED_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&out);

    gpio_config_t in = {
        .pin_bit_mask = 1ULL << BTN_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&in);

    gpio_config_t rst = {
        .pin_bit_mask = 1ULL << RST_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&rst);
    set_light(relay_load(), "memory");
}

static void wifi_erase(void)
{
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_erase_all(nvs);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    home_ssid[0] = 0;
    home_pass[0] = 0;
}

static void factory_reset(const char *why)
{
    ESP_LOGI(TAG, "%s, clearing WiFi, light memory kept", why);
    wifi_erase();
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
}

/* Sheet: 3 power cycles, each stay shorter than 5 seconds, enters networking.
   A normal boot that stays up 5 seconds cancels the count (anti-error deletion). */
static void note_power_cycles(void)
{
    nvs_handle_t nvs;
    uint8_t count = 0;
    if (nvs_open("state", NVS_READWRITE, &nvs) != ESP_OK) {
        return;
    }
    nvs_get_u8(nvs, "pcnt", &count);
    count++;
    if (count >= 3) {
        nvs_set_u8(nvs, "pcnt", 0);
        nvs_commit(nvs);
        nvs_close(nvs);
        ESP_LOGI(TAG, "power cycled 3 times within 5s, clearing WiFi");
        wifi_erase();
        return;
    }
    nvs_set_u8(nvs, "pcnt", count);
    nvs_commit(nvs);
    nvs_close(nvs);
}

static void power_cycle_arm(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(5000));
    nvs_handle_t nvs;
    if (nvs_open("state", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_u8(nvs, "pcnt", 0);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    vTaskDelete(NULL);
}

static int flip_count;
static TickType_t flip_start;

static void note_switch_flip(void)
{
    TickType_t now = xTaskGetTickCount();
    if (flip_count == 0 || (now - flip_start) > pdMS_TO_TICKS(3000)) {
        flip_count = 1;
        flip_start = now;
        return;
    }
    flip_count++;
    if (flip_count >= 6) {
        factory_reset("switch flipped 6 times in 3s");
    }
}

static void reset_task(void *arg)
{
    int held_ms = 0;
    while (1) {
        if (gpio_get_level(RST_GPIO) == 0) {
            held_ms += 10;
            if (held_ms >= 9000) {
                factory_reset("TXD held low 9s");
            }
        } else {
            if (held_ms >= 50 && held_ms < 9000) {
                toggle_light("TXD");
                ESP_LOGI(TAG, "TXD click, light follows");
            }
            held_ms = 0;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

static void led_task(void *arg)
{
    int on = 0;
    while (1) {
        if (ota_blink) {
            on = !on;
            gpio_set_level(LED_GPIO, on ? 0 : 1);
            vTaskDelay(pdMS_TO_TICKS(200));
        } else if (!home_wifi_up()) {
            gpio_set_level(LED_GPIO, 0);
            vTaskDelay(pdMS_TO_TICKS(100));
        } else {
            gpio_set_level(LED_GPIO, relay_on ? 0 : 1);
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
}

static void button_task(void *arg)
{
    int last = gpio_get_level(BTN_GPIO);
    while (1) {
        int now = gpio_get_level(BTN_GPIO);
        if (now == last) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(15));
        now = gpio_get_level(BTN_GPIO);
        if (now == last) {
            toggle_light("P24");
            note_switch_flip();
            continue;
        }
        int held = now;
        toggle_light("S1/S2");
        note_switch_flip();
        bool released = false;
        for (int i = 0; i < 70; i++) {
            vTaskDelay(pdMS_TO_TICKS(10));
            if (gpio_get_level(BTN_GPIO) != held) {
                released = true;
                break;
            }
        }
        if (released) {
            note_switch_flip();
            vTaskDelay(pdMS_TO_TICKS(40));
            last = gpio_get_level(BTN_GPIO);
            ESP_LOGI(TAG, "P24 click, light follows");
        } else {
            last = held;
            ESP_LOGI(TAG, "S1/S2 flip, light follows");
        }
    }
}

static const char *HTML_PAGE =
    "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Switch</title>"
    "<style>"
    "body{margin:0;min-height:100vh;display:flex;flex-direction:column;align-items:center;justify-content:center;background:#111;font-family:sans-serif}"
    "#b{font-size:1.5rem;font-weight:700;padding:2rem 1rem;width:86%;max-width:340px;border:0;border-radius:16px}"
    ".off{background:#2ecc71;color:#111}.on{background:#e74c3c;color:#fff}"
    "p{color:#eee;text-align:center}"
    "#upd{display:none;margin-top:1rem;background:#3498db;color:#fff;font-size:1rem;padding:.7rem 1rem;width:86%;max-width:340px;border:0;border-radius:10px}"
    "#rst{display:none;margin-top:.5rem;background:transparent;color:#bbb;font-size:.8rem;padding:.35rem .7rem;border:1px solid #555;border-radius:8px}"
    "form{width:86%;max-width:340px;margin-top:2rem}"
    "input,form button{width:100%;box-sizing:border-box;margin:.35rem 0;padding:.75rem;font-size:1rem;border:0;border-radius:10px}"
    "form button{background:#3498db;color:#fff;font-weight:700}"
    "#nets button{background:#333;color:#eee}"
    "</style></head><body>"
    "<button id='b' class='off' style='display:none' onclick='tap()'>TAP TO TURN ON</button>"
    "<p id='fw' style='display:none'></p><p id='om'></p>"
    "<button id='upd' onclick='check()'>Update firmware</button>"
    "<button id='rst' onclick='doReset()'>Reset</button>"
    "<form id='wf' method='POST' action='/wifi'>"
    "<div id='nets'></div>"
    "<input id='ssid' name='ssid' maxlength='32' placeholder='WiFi name'>"
    "<input name='pass' type='password' maxlength='64' placeholder='WiFi password'>"
    "<button type='submit'>Save WiFi</button>"
    "</form>"
    "<script>"
    "let asked=false,listed=false;"
    "async function listNets(){const box=document.getElementById('nets');box.textContent='Scanning...';"
    "try{const nets=await(await fetch('/nets')).json();box.innerHTML='';"
    "if(!nets.length){box.textContent='no networks found';return;}"
    "nets.forEach(function(n){const b=document.createElement('button');b.type='button';"
    "b.textContent=n.s+' ('+n.r+')';b.onclick=function(){document.getElementById('ssid').value=n.s;};"
    "box.appendChild(b);});}catch(e){box.textContent='scan failed';}}"
    "async function refresh(){try{const j=await(await fetch('/status')).json();"
    "const b=document.getElementById('b');"
    "b.textContent=j.r1?'TAP TO TURN OFF':'TAP TO TURN ON';"
    "b.className=j.r1?'on':'off';"
    "document.getElementById('fw').textContent='Firmware v'+j.fw;"
    "document.getElementById('om').textContent=(j.net&&j.ota&&j.ota!=='idle')?j.ota:'';"
    "document.getElementById('b').style.display=j.net?'block':'none';"
    "document.getElementById('fw').style.display=j.net?'block':'none';"
    "document.getElementById('upd').style.display=j.net?'block':'none';"
    "document.getElementById('rst').style.display=j.net?'inline-block':'none';"
    "document.getElementById('wf').style.display=j.net?'none':'block';"
    "if(!j.net&&!listed){listed=true;listNets();}"
    "if(j.net&&!asked&&(!j.ota||j.ota==='idle')){asked=true;fetch('/ota');}"
    "}catch(e){}}"
    "async function tap(){await fetch('/r1/toggle');refresh();}"
    "async function check(){document.getElementById('om').textContent='checking';await fetch('/ota');refresh();}"
    "async function doReset(){if(!confirm('Clear saved WiFi?'))return;await fetch('/reset',{method:'POST'});}"
    "refresh();setInterval(refresh,500);"
    "</script></body></html>";

static esp_err_t root_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, HTML_PAGE, HTTPD_RESP_USE_STRLEN);
}

static void json_escape(const char *in, char *out, size_t outlen)
{
    size_t j = 0;
    if (outlen == 0) {
        return;
    }
    for (size_t i = 0; in[i] && j + 2 < outlen; i++) {
        if ((in[i] == '"' || in[i] == '\\') && j + 3 < outlen) {
            out[j++] = '\\';
        }
        out[j++] = in[i];
    }
    out[j] = 0;
}

static esp_err_t send_status(httpd_req_t *req)
{
    char ssid[70];
    char buf[220];
    int net = (wifi_evt && (xEventGroupGetBits(wifi_evt) & WIFI_CONNECTED_BIT)) ? 1 : 0;
    json_escape(home_ssid, ssid, sizeof(ssid));
    snprintf(buf, sizeof(buf),
             "{\"r1\":%d,\"fw\":\"%s\",\"ota\":\"%s\",\"ssid\":\"%s\",\"net\":%d}",
             relay_on, FW_VERSION, ota_msg, ssid, net);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t status_get(httpd_req_t *req) { return send_status(req); }

static esp_err_t r1_tog(httpd_req_t *req)
{
    toggle_light("phone");
    return send_status(req);
}

static esp_err_t phone_reset(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, "reset", HTTPD_RESP_USE_STRLEN);
    factory_reset("phone reset");
    return ESP_OK;
}

static esp_err_t ota_start(httpd_req_t *req)
{
    if (!ota_busy && ota_task_h) {
        ota_busy = true;
        snprintf(ota_msg, sizeof(ota_msg), "checking");
        xTaskNotifyGive(ota_task_h);
    }
    return send_status(req);
}

static void url_decode(char *s)
{
    char *w = s;
    for (char *r = s; *r; r++) {
        if (*r == '+' ) {
            *w++ = ' ';
        } else if (*r == '%' && isxdigit((unsigned char)r[1]) && isxdigit((unsigned char)r[2])) {
            int hi = isdigit((unsigned char)r[1]) ? r[1] - '0' : tolower((unsigned char)r[1]) - 'a' + 10;
            int lo = isdigit((unsigned char)r[2]) ? r[2] - '0' : tolower((unsigned char)r[2]) - 'a' + 10;
            *w++ = (char)((hi << 4) | lo);
            r += 2;
        } else {
            *w++ = *r;
        }
    }
    *w = 0;
}

static void form_value(const char *body, const char *key, char *out, size_t outlen)
{
    size_t klen = strlen(key);
    out[0] = 0;
    const char *p = body;
    while (p && *p) {
        const char *amp = strchr(p, '&');
        size_t len = amp ? (size_t)(amp - p) : strlen(p);
        if (len > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            size_t vlen = len - klen - 1;
            if (vlen >= outlen) {
                vlen = outlen - 1;
            }
            memcpy(out, p + klen + 1, vlen);
            out[vlen] = 0;
            url_decode(out);
            return;
        }
        if (!amp) {
            break;
        }
        p = amp + 1;
    }
}

static void wifi_load(void)
{
    nvs_handle_t nvs;
    size_t slen = sizeof(home_ssid);
    size_t plen = sizeof(home_pass);
    home_ssid[0] = 0;
    home_pass[0] = 0;
    if (nvs_open("wifi", NVS_READONLY, &nvs) != ESP_OK) {
        return;
    }
    nvs_get_str(nvs, "ssid", home_ssid, &slen);
    nvs_get_str(nvs, "pass", home_pass, &plen);
    nvs_close(nvs);
}

static void wifi_save(void)
{
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READWRITE, &nvs) != ESP_OK) {
        return;
    }
    nvs_set_str(nvs, "ssid", home_ssid);
    nvs_set_str(nvs, "pass", home_pass);
    nvs_commit(nvs);
    nvs_close(nvs);
}

static void trim_ends(char *s)
{
    char *start = s;
    while (*start == ' ' || *start == '\t') {
        start++;
    }
    if (start != s) {
        memmove(s, start, strlen(start) + 1);
    }
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t')) {
        s[--n] = 0;
    }
}

static const char *wifi_fail_text(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:
        return "network not found";
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
        return "security not compatible";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
        return "password rejected";
    default:
        return "not connected";
    }
}

static void wifi_connect_home(void)
{
    wifi_config_t sta = { 0 };
    if (home_ssid[0] == 0) {
        return;
    }
    memcpy(sta.sta.ssid, home_ssid, strlen(home_ssid) > 32 ? 32 : strlen(home_ssid));
    memcpy(sta.sta.password, home_pass, strlen(home_pass) > 64 ? 64 : strlen(home_pass));
    sta.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    sta.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    sta.sta.threshold.authmode = home_pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    sta.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    sta.sta.pmf_cfg.capable = true;
    sta.sta.pmf_cfg.required = false;
    esp_wifi_set_config(WIFI_IF_STA, &sta);
    if (sta_connecting) {
        return;
    }
    if (esp_wifi_connect() == ESP_OK) {
        sta_connecting = true;
        ESP_LOGI(TAG, "joining home WiFi %s", home_ssid);
    }
}

static int wifi_scan_list(void)
{
    wifi_scan_config_t scan = {
        .show_hidden = true,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };
    scan_count = 0;
    if (esp_wifi_scan_start(&scan, true) != ESP_OK) {
        ESP_LOGW(TAG, "scan failed");
        return -1;
    }
    uint16_t found = 16;
    if (esp_wifi_scan_get_ap_records(&found, scan_recs) != ESP_OK) {
        ESP_LOGI(TAG, "scan done");
        ESP_LOGI(TAG, "no networks found");
        return -1;
    }
    scan_count = found;
    ESP_LOGI(TAG, "scan done");
    if (found == 0) {
        ESP_LOGI(TAG, "no networks found");
        return 0;
    }
    ESP_LOGI(TAG, "%u networks found", found);
    for (int i = 0; i < found; i++) {
        ESP_LOGI(TAG, "%d: %s (%d)", i + 1, (char *)scan_recs[i].ssid, scan_recs[i].rssi);
    }
    return found;
}

static bool wifi_wait_join(void)
{
    for (int c = 0; c < WIFI_JOIN_ATTEMPTS; c++) {
        if (xEventGroupGetBits(wifi_evt) & WIFI_CONNECTED_BIT) {
            return true;
        }
        if (!sta_connecting) {
            wifi_connect_home();
        }
        vTaskDelay(pdMS_TO_TICKS(500));
        ESP_LOGI(TAG, "*");
    }
    return (xEventGroupGetBits(wifi_evt) & WIFI_CONNECTED_BIT) != 0;
}

static esp_err_t wifi_post(httpd_req_t *req)
{
    char body[200];
    char ssid[33];
    char pass[65];
    int len = req->content_len;
    int got = 0;

    if (len <= 0 || len >= (int)sizeof(body)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "too long");
        return ESP_OK;
    }
    while (got < len) {
        int n = httpd_req_recv(req, body + got, len - got);
        if (n <= 0) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad");
            return ESP_OK;
        }
        got += n;
    }
    body[got] = 0;
    form_value(body, "ssid", ssid, sizeof(ssid));
    form_value(body, "pass", pass, sizeof(pass));
    trim_ends(ssid);
    trim_ends(pass);
    if (ssid[0] == 0 || pass[0] == 0) {
        httpd_resp_set_type(req, "text/html");
        httpd_resp_sendstr(req,
            "<!DOCTYPE html><html><body style='font-family:sans-serif;text-align:center;padding-top:80px;background:#111;color:#eee'>"
            "<h2 style='color:#e53935'>Error!</h2>"
            "<p>Please fill all the fields.</p>"
            "<p><a href='/' style='color:#8cf'>Back</a></p></body></html>");
        return ESP_OK;
    }
    if (strlen(pass) < 8) {
        httpd_resp_set_type(req, "text/html");
        httpd_resp_sendstr(req, "<p>Password must be at least 8 characters.</p><p><a href='/'>Back</a></p>");
        return ESP_OK;
    }
    strncpy(home_ssid, ssid, sizeof(home_ssid) - 1);
    home_ssid[sizeof(home_ssid) - 1] = 0;
    strncpy(home_pass, pass, sizeof(home_pass) - 1);
    home_pass[sizeof(home_pass) - 1] = 0;

    wifi_testing = true;
    wifi_retry = false;
    wifi_fails = 0;
    xEventGroupClearBits(wifi_evt, WIFI_CONNECTED_BIT);
    sta_connecting = false;
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(100));

    bool joined = wifi_wait_join();
    wifi_testing = false;

    httpd_resp_set_type(req, "text/html");
    if (!joined) {
        ESP_LOGI(TAG, "Connect timed out, opening AP");
        sta_connecting = false;
        esp_wifi_disconnect();
        httpd_resp_sendstr(req,
            "<!DOCTYPE html><html><body style='font-family:sans-serif;text-align:center;padding-top:80px;background:#111;color:#eee'>"
            "<h2 style='color:#e53935'>WiFi Connection Failed!</h2>"
            "<p>Please check SSID and Password.</p>"
            "<p><a href='/' style='color:#8cf'>Back</a></p></body></html>");
        return ESP_OK;
    }

    wifi_save();
    ESP_LOGI(TAG, "home WiFi saved: %s", home_ssid);
    httpd_resp_sendstr(req,
        "<!DOCTYPE html><html><body style='font-family:sans-serif;text-align:center;padding-top:80px;background:#111;color:#eee'>"
        "<h2 style='color:#4CAF50'>Success!</h2>"
        "<p>Settings saved successfully.</p>"
        "<p>Device restarting...</p></body></html>");
    vTaskDelay(pdMS_TO_TICKS(5000));
    esp_restart();
    return ESP_OK;
}

static esp_err_t nets_get(httpd_req_t *req)
{
    char json[1100];
    size_t used = 0;

    json[0] = '[';
    used = 1;
    for (int i = 0; i < scan_count && used + 80 < sizeof(json); i++) {
        char name[70];
        if (scan_recs[i].ssid[0] == 0) {
            continue;
        }
        json_escape((char *)scan_recs[i].ssid, name, sizeof(name));
        int n = snprintf(json + used, sizeof(json) - used, "%s{\"s\":\"%s\",\"r\":%d}",
                         used > 1 ? "," : "", name, scan_recs[i].rssi);
        if (n < 0 || (size_t)n >= sizeof(json) - used) {
            break;
        }
        used += n;
    }
    if (used + 2 < sizeof(json)) {
        json[used++] = ']';
        json[used] = 0;
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static void start_webserver(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 20;
    config.stack_size = 8192;
    if (httpd_start(&server, &config) != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed");
        server = NULL;
        return;
    }

    const httpd_uri_t uris[] = {
        { .uri = "/",          .method = HTTP_GET, .handler = root_get },
        { .uri = "/status",    .method = HTTP_GET, .handler = status_get },
        { .uri = "/r1/toggle", .method = HTTP_GET, .handler = r1_tog },
        { .uri = "/wifi",      .method = HTTP_POST, .handler = wifi_post },
        { .uri = "/nets",      .method = HTTP_GET,  .handler = nets_get },
        { .uri = "/ota",       .method = HTTP_GET, .handler = ota_start },
        { .uri = "/reset",     .method = HTTP_POST, .handler = phone_reset },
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
        if (!wifi_hold) {
            wifi_connect_home();
        }
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = event_data;
        sta_connecting = false;
        xEventGroupClearBits(wifi_evt, WIFI_CONNECTED_BIT);
        ESP_LOGW(TAG, "home WiFi %s, reason %d", wifi_fail_text(d->reason), d->reason);
        if (!wifi_testing && wifi_retry) {
            wifi_fails++;
            if (wifi_fails >= WIFI_JOIN_ATTEMPTS) {
                ESP_LOGI(TAG, "Connect timed out, opening AP");
                wifi_retry = false;
            } else {
                wifi_connect_home();
            }
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = event_data;
        sta_connecting = false;
        wifi_fails = 0;
        wifi_retry = true;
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

    wifi_load();
    wifi_config_t sta = { 0 };
    if (home_ssid[0]) {
        memcpy(sta.sta.ssid, home_ssid, strlen(home_ssid) > 32 ? 32 : strlen(home_ssid));
        memcpy(sta.sta.password, home_pass, strlen(home_pass) > 64 ? 64 : strlen(home_pass));
        sta.sta.threshold.authmode = home_pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    }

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
    wifi_scan_list();
    wifi_hold = false;
    if (home_ssid[0]) {
        ESP_LOGI(TAG, "home WiFi saved: %s", home_ssid);
        wifi_connect_home();
    } else {
        ESP_LOGI(TAG, "home WiFi is not set. Type it on the phone page.");
    }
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
    esp_netif_set_default_netif(sta_netif);
    memset(&sta_ifr, 0, sizeof(sta_ifr));
    if (esp_netif_get_netif_impl_name(sta_netif, sta_ifr.ifr_name) == ESP_OK) {
        cfg->if_name = &sta_ifr;
    }
}

static int fetch_server_version_once(void)
{
    ver_buf_t vb = { 0 };
    esp_http_client_config_t cfg = {
        .url = VERSION_URL,
        .timeout_ms = 30000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .event_handler = ver_http_event,
        .user_data = &vb,
        .user_agent = "espc2-relay",
        .buffer_size = 1024,
        .buffer_size_tx = 512,
    };
    use_home_wifi(&cfg);
    ESP_LOGI(TAG, "version check heap %lu", (unsigned long)esp_get_free_heap_size());
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        ESP_LOGW(TAG, "version check no client");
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

static int fetch_server_version(void)
{
    for (int try = 0; try < 3; try++) {
        int code = fetch_server_version_once();
        if (code >= 0) {
            return code;
        }
        vTaskDelay(pdMS_TO_TICKS(1500));
    }
    return -1;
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
    if (server_ver < 0 && server) {
        ESP_LOGW(TAG, "version check failed, freeing web page and retrying");
        httpd_stop(server);
        server = NULL;
        server_ver = fetch_server_version();
    }
    ESP_LOGI(TAG, "firmware running %s, server code %d", FW_VERSION, server_ver);
    if (server_ver < 0) {
        snprintf(ota_msg, sizeof(ota_msg), "cannot reach GitHub");
        ota_busy = false;
        if (!server) {
            esp_restart();
        }
        return;
    }
    if (server_ver <= version_code(FW_VERSION)) {
        snprintf(ota_msg, sizeof(ota_msg), "up to date");
        ota_busy = false;
        return;
    }

    snprintf(ota_msg, sizeof(ota_msg), "downloading");
    ota_blink = true;
    ESP_LOGI(TAG, "LED blinking while firmware updates");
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
    ota_blink = false;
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
    note_power_cycles();

    ESP_LOGI(TAG, "Firmware v%s", FW_VERSION);
    ESP_LOGI(TAG, "TXD click toggles the light; hold TXD low 9s to clear WiFi");

    gpio_init_pins();
    xTaskCreate(power_cycle_arm, "pcnt", 2048, NULL, 5, NULL);
    xTaskCreate(led_task, "led", 2048, NULL, 5, NULL);
    xTaskCreate(button_task, "btn", 2048, NULL, 5, NULL);
    xTaskCreate(reset_task, "rst", 2048, NULL, 5, NULL);
    xTaskCreate(ota_task, "ota", 12288, NULL, 5, &ota_task_h);

    wifi_init();
    start_webserver();
}

