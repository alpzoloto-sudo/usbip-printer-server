/*
 * USB/IP printer server for ESP32-S3: Wi-Fi manager (station + setup access point),
 * status page and diagnostics. The USB/IP server itself is in usbip.c.
 */
#include <stdbool.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include "cJSON.h"
#include "esp_event.h"
#include "esp_check.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "nvs_flash.h"
#include "usbip.h"
#include "wifi_credentials.h"

#define HTTP_MAX_BODY_BYTES     512
#define WIFI_CONFIG_NAMESPACE   "wifi_cfg"
#define WIFI_SSID_KEY           "ssid"
#define WIFI_PASSWORD_KEY       "password"
#define WIFI_CONNECT_TIMEOUT_MS 20000
#define WIFI_SETUP_AP_PREFIX    "USBIP-Setup-"
static const char *TAG = "printserver";
static SemaphoreHandle_t state_mutex;
static bool wifi_connected;
static bool wifi_setup_mode;
static esp_netif_ip_info_t wifi_ip_info;
static httpd_handle_t http_server;
static esp_netif_t *wifi_sta_netif;
static esp_netif_t *wifi_ap_netif;
static char configured_wifi_ssid[33];
static char configured_wifi_password[65];
static TaskHandle_t wifi_connect_waiter;
#define WIFI_MANAGER_EVENT_CONNECTED       (1U << 0)
#define WIFI_MANAGER_EVENT_DISCONNECTED    (1U << 1)
#define WIFI_MANAGER_EVENT_NEW_CREDENTIALS (1U << 2)

static const char WIFI_SETUP_HTML[] =
    "<!doctype html><html><head><meta name=viewport content='width=device-width,initial-scale=1'><title>Wi-Fi Setup</title>"
    "<style>body{font:16px system-ui;max-width:34rem;margin:2rem auto;padding:0 1rem;color:#172033}input,button{box-sizing:border-box;width:100%;padding:.8rem;margin:.4rem 0;font:inherit}button{background:#1459c7;color:white;border:0;border-radius:.4rem}.card{padding:1rem;border:1px solid #ccd3df;border-radius:.6rem}pre{white-space:pre-wrap}</style></head><body>"
    "<h1>Printer Wi-Fi setup</h1><section class=card><p>Enter the 2.4 GHz Wi-Fi name and password. Credentials are saved on the printer and are never displayed back.</p>"
    "<form id=f><label>Wi-Fi name (SSID)</label><input id=s maxlength=32 required autocomplete=off><label>Wi-Fi password</label><input id=p type=password maxlength=64 autocomplete=new-password><button>Save and connect</button></form><pre id=r></pre><a href='/'>Back to printer</a></section>"
    "<script>document.getElementById('f').onsubmit=async e=>{e.preventDefault();let r=document.getElementById('r');r.textContent='Saving and connecting...';try{let q=await fetch('/wifi/config',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({ssid:document.getElementById('s').value,password:document.getElementById('p').value})});let d=await q.json();r.textContent=d.message||d.error||('Request failed '+q.status);}catch(x){r.textContent='The connection attempt started. Reconnect to the printer setup Wi-Fi if this page stops responding.';}};</script></body></html>";

static esp_err_t send_json_error(httpd_req_t *request, const char *status, const char *message)
{
    httpd_resp_set_status(request, status);
    httpd_resp_set_type(request, "application/json");
    cJSON *json = cJSON_CreateObject();
    if (json == NULL) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "JSON allocation failed");
    cJSON_AddStringToObject(json, "error", message);
    char *body = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    if (body == NULL) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "JSON allocation failed");
    esp_err_t err = httpd_resp_send(request, body, HTTPD_RESP_USE_STRLEN);
    cJSON_free(body);
    return err;
}

static const char QUEUE_HTML[] =
"<!doctype html><html lang=\"ru\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
"<title>Принтер</title><style>"
":root{--bg:#f5f6f8;--fg:#14171c;--card:#fff;--mut:#5b6472;--ok:#1a8a4a;--busy:#c2410c;--wait:#a16207}"
"@media(prefers-color-scheme:dark){:root{--bg:#0f1318;--fg:#eef1f5;--card:#1a2029;--mut:#9aa4b2;--ok:#4ade80;--busy:#fb923c;--wait:#facc15}}"
"body{margin:0;font:18px/1.4 system-ui,sans-serif;background:var(--bg);color:var(--fg);padding:20px}"
".c{max-width:520px;margin:0 auto;background:var(--card);border-radius:16px;padding:22px}"
"h1{margin:0 0 6px;font-size:26px}.s{font-size:22px;font-weight:700}.m{color:var(--mut);font-size:15px;margin-top:6px}"
"ol{padding-left:22px;margin:10px 0 0}li{margin:4px 0}"
"</style></head><body><div class=\"c\"><h1>Сетевой принтер</h1><div class=\"s\" id=\"s\">…</div><div class=\"m\" id=\"d\"></div>"
"<div id=\"q\"></div><div class=\"m\" id=\"y\"></div></div><script>"
"var e=function(i){return document.getElementById(i)};"
"function u(){fetch('/api/queue',{cache:'no-store'}).then(function(r){return r.json()}).then(function(j){"
"var s=e('s'),d=e('d'),q=e('q'),me=function(ip){return ip==j.you?ip+' (вы)':ip};"
"if(!j.present){s.textContent='Принтер не подключён к плате';s.style.color='var(--busy)';}"
"else if(j.owner&&j.job){s.textContent='Печатает: '+me(j.owner);s.style.color='var(--busy)';}"
"else if(j.owner){s.textContent='Свободен (принтер у '+me(j.owner)+')';s.style.color='var(--ok)';}"
"else{s.textContent='Свободен — можно печатать';s.style.color='var(--ok)';}"
"d.textContent=j.clients.length?'Подключены ПК: '+j.clients.map(me).join(', '):'Ни один ПК не подключён.';"
"q.innerHTML=j.queue.length?'<div class=\"m\">Ждут очереди:</div><ol>'+j.queue.map(function(x){return '<li style=\"color:var(--wait)\">'+me(x.ip)+' — ждёт '+x.wait_s+' с</li>'}).join('')+'</ol>':'';"
"e('y').textContent='Ваш адрес: '+j.you;}).catch(function(){e('s').textContent='Нет связи с платой';});}"
"u();setInterval(u,2000);</script></body></html>";

static esp_err_t queue_state_handler(httpd_req_t *request)
{
    struct sockaddr_storage peer;
    memset(&peer, 0, sizeof(peer));
    socklen_t plen = sizeof(peer);
    uint32_t you = 0;
    if (getpeername(httpd_req_to_sockfd(request), (struct sockaddr *)&peer, &plen) == 0) {
        if (peer.ss_family == AF_INET) {
            you = (uint32_t)((struct sockaddr_in *)&peer)->sin_addr.s_addr;
        } else if (peer.ss_family == AF_INET6) {
            /* The HTTP server may use a dual-stack socket: IPv4 clients appear as ::ffff:a.b.c.d */
            const uint8_t *a6 = ((struct sockaddr_in6 *)&peer)->sin6_addr.s6_addr;
            memcpy(&you, a6 + 12, 4);
        }
    }
    char buf[640];
    if (usbip_state_json(buf, sizeof(buf), you) == 0) return httpd_resp_send_500(request);
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_sendstr(request, buf);
}

static esp_err_t root_handler(httpd_req_t *request)
{
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_send(request, QUEUE_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t read_json_body(httpd_req_t *request, char *body, size_t capacity);

static esp_err_t wifi_setup_page_handler(httpd_req_t *request)
{
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_send(request, WIFI_SETUP_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t send_wifi_json(httpd_req_t *request, const char *status, const char *key, const char *value)
{
    cJSON *json = cJSON_CreateObject();
    if (json == NULL) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "JSON allocation failed");
    cJSON_AddStringToObject(json, key, value);
    char *body = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    if (body == NULL) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "JSON allocation failed");
    httpd_resp_set_status(request, status);
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(request, body, HTTPD_RESP_USE_STRLEN);
    cJSON_free(body);
    return err;
}

static bool valid_wifi_ssid(const char *ssid)
{
    size_t length = strlen(ssid);
    if (length == 0 || length > 32) return false;
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)ssid[i];
        if (c < 0x20 || c == 0x7f) return false;
    }
    return true;
}

static bool request_came_via_setup_ap(httpd_req_t *request)
{
    bool setup_mode;
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    setup_mode = wifi_setup_mode;
    xSemaphoreGive(state_mutex);
    if (!setup_mode || wifi_ap_netif == NULL) return false;

    esp_netif_ip_info_t ap_ip = {0};
    if (esp_netif_get_ip_info(wifi_ap_netif, &ap_ip) != ESP_OK) return false;
    struct sockaddr_in local_address = {0};
    socklen_t address_length = sizeof(local_address);
    int socket_fd = httpd_req_to_sockfd(request);
    return getsockname(socket_fd, (struct sockaddr *)&local_address, &address_length) == 0 &&
           local_address.sin_family == AF_INET && local_address.sin_addr.s_addr == ap_ip.ip.addr;
}

static esp_err_t wifi_config_handler(httpd_req_t *request)
{
    char body[HTTP_MAX_BODY_BYTES + 1];
    esp_err_t err = read_json_body(request, body, sizeof(body));
    if (err != ESP_OK) return err;
    cJSON *json = cJSON_ParseWithLength(body, (size_t)request->content_len);
    if (json == NULL || !cJSON_IsObject(json)) {
        cJSON_Delete(json);
        return send_json_error(request, "400 Bad Request", "Body must be a JSON object");
    }
    cJSON *ssid_item = cJSON_GetObjectItemCaseSensitive(json, "ssid");
    cJSON *password_item = cJSON_GetObjectItemCaseSensitive(json, "password");
    if (!cJSON_IsString(ssid_item) || ssid_item->valuestring == NULL ||
        !cJSON_IsString(password_item) || password_item->valuestring == NULL ||
        !valid_wifi_ssid(ssid_item->valuestring) || strlen(password_item->valuestring) > 64) {
        cJSON_Delete(json);
        return send_json_error(request, "400 Bad Request", "SSID must be 1-32 characters and password 0-64 characters");
    }
    const char *ssid = ssid_item->valuestring;
    const char *password = password_item->valuestring;
    size_t password_length = strlen(password);
    if (password_length != 0 && password_length < 8) {
        cJSON_Delete(json);
        return send_json_error(request, "400 Bad Request", "Wi-Fi passwords must be empty for an open network or at least 8 characters");
    }

    if (!request_came_via_setup_ap(request)) {
        cJSON_Delete(json);
        return send_json_error(request, "403 Forbidden", "Join the printer setup Wi-Fi to change network settings");
    }

    nvs_handle_t nvs = 0;
    err = nvs_open(WIFI_CONFIG_NAMESPACE, NVS_READWRITE, &nvs);
    if (err == ESP_OK) err = nvs_set_str(nvs, WIFI_SSID_KEY, ssid);
    if (err == ESP_OK) err = nvs_set_str(nvs, WIFI_PASSWORD_KEY, password);
    if (err == ESP_OK) err = nvs_commit(nvs);
    if (err == ESP_OK) nvs_close(nvs);
    else {
        if (nvs != 0) nvs_close(nvs);
        cJSON_Delete(json);
        ESP_LOGE(TAG, "Failed to save Wi-Fi settings (error %s)", esp_err_to_name(err));
        return send_json_error(request, "500 Internal Server Error", "Could not save Wi-Fi settings");
    }

    strlcpy(configured_wifi_ssid, ssid, sizeof(configured_wifi_ssid));
    strlcpy(configured_wifi_password, password, sizeof(configured_wifi_password));
    cJSON_Delete(json);
    ESP_LOGI(TAG, "New Wi-Fi settings saved; starting station connection attempt");
    // Reply before switching networks so the browser can display the result.
    err = send_wifi_json(request, "202 Accepted", "message", "Credentials saved. Connecting to Wi-Fi; the setup page may disconnect when connection succeeds.");
    if (wifi_connect_waiter != NULL) xTaskNotifyGive(wifi_connect_waiter);
    return err;
}

static esp_err_t read_json_body(httpd_req_t *request, char *body, size_t capacity)
{
    if (request->content_len <= 0) return send_json_error(request, "400 Bad Request", "Request body is required");
    if ((size_t)request->content_len > HTTP_MAX_BODY_BYTES || (size_t)request->content_len >= capacity) {
        return send_json_error(request, "413 Payload Too Large", "Request body exceeds 512 bytes");
    }
    size_t content_type_length = httpd_req_get_hdr_value_len(request, "Content-Type");
    if (content_type_length == 0 || content_type_length >= 64) {
        return send_json_error(request, "415 Unsupported Media Type", "Use Content-Type: application/json");
    }
    char content_type[64];
    if (httpd_req_get_hdr_value_str(request, "Content-Type", content_type, sizeof(content_type)) != ESP_OK ||
        strncasecmp(content_type, "application/json", 16) != 0 ||
        (content_type[16] != '\0' && content_type[16] != ';' && content_type[16] != ' ')) {
        return send_json_error(request, "415 Unsupported Media Type", "Use Content-Type: application/json");
    }
    int received = 0;
    while (received < request->content_len) {
        int count = httpd_req_recv(request, body + received, request->content_len - received);
        if (count == HTTPD_SOCK_ERR_TIMEOUT) return send_json_error(request, "408 Request Timeout", "Timed out reading request body");
        if (count <= 0) return send_json_error(request, "400 Bad Request", "Incomplete request body");
        received += count;
    }
    body[received] = '\0';
    return ESP_OK;
}

static esp_err_t capt_log_handler(httpd_req_t *request)
{
    char *buf = malloc(4608);
    if (!buf) return httpd_resp_send_500(request);
    usbip_dump_log(buf, 4608);
    httpd_resp_set_type(request, "text/plain; charset=utf-8");
    esp_err_t e = httpd_resp_sendstr(request, buf);
    free(buf);
    return e;
}

static esp_err_t start_http_server(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.max_uri_handlers = 12;
    config.max_open_sockets = 4;
    config.recv_wait_timeout = 5;
    config.send_wait_timeout = 5;
    config.uri_match_fn = httpd_uri_match_wildcard;
    esp_err_t err = httpd_start(&http_server, &config);
    if (err != ESP_OK) return err;
    const httpd_uri_t routes[] = {
        { .uri = "/", .method = HTTP_GET, .handler = root_handler },
        { .uri = "/wifi", .method = HTTP_GET, .handler = wifi_setup_page_handler },
        { .uri = "/wifi/config", .method = HTTP_POST, .handler = wifi_config_handler },
        { .uri = "/capt", .method = HTTP_GET, .handler = capt_log_handler },
        { .uri = "/api/queue", .method = HTTP_GET, .handler = queue_state_handler },
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); ++i) {
        err = httpd_register_uri_handler(http_server, &routes[i]);
        if (err != ESP_OK) {
            httpd_stop(http_server);
            http_server = NULL;
            return err;
        }
    }
    ESP_LOGI(TAG, "HTTP server started on port 80; use only on the trusted local network");
    return ESP_OK;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        xSemaphoreTake(state_mutex, portMAX_DELAY);
        wifi_connected = false;
        memset(&wifi_ip_info, 0, sizeof(wifi_ip_info));
        xSemaphoreGive(state_mutex);
        ESP_LOGW(TAG, "Wi-Fi disconnected; retrying saved credentials");
        if (wifi_connect_waiter != NULL) xTaskNotify(wifi_connect_waiter, WIFI_MANAGER_EVENT_DISCONNECTED, eSetBits);
        (void)esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        xSemaphoreTake(state_mutex, portMAX_DELAY);
        wifi_connected = true;
        wifi_ip_info = event->ip_info;
        xSemaphoreGive(state_mutex);
        ESP_LOGI(TAG, "Wi-Fi connected; IP=" IPSTR, IP2STR(&event->ip_info.ip));
        ESP_LOGI(TAG, "Open http://" IPSTR "/", IP2STR(&event->ip_info.ip));
        if (wifi_connect_waiter != NULL) xTaskNotify(wifi_connect_waiter, WIFI_MANAGER_EVENT_CONNECTED, eSetBits);
    }
}

static void load_wifi_credentials(void)
{
    configured_wifi_ssid[0] = '\0';
    configured_wifi_password[0] = '\0';
    nvs_handle_t nvs = 0;
    if (nvs_open(WIFI_CONFIG_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        size_t ssid_size = sizeof(configured_wifi_ssid);
        size_t password_size = sizeof(configured_wifi_password);
        esp_err_t ssid_err = nvs_get_str(nvs, WIFI_SSID_KEY, configured_wifi_ssid, &ssid_size);
        esp_err_t password_err = nvs_get_str(nvs, WIFI_PASSWORD_KEY, configured_wifi_password, &password_size);
        nvs_close(nvs);
        if (ssid_err == ESP_OK && password_err == ESP_OK && valid_wifi_ssid(configured_wifi_ssid) && strlen(configured_wifi_password) <= 64) {
            ESP_LOGI(TAG, "Loaded Wi-Fi settings from local NVS storage");
            return;
        }
    }
    strlcpy(configured_wifi_ssid, WIFI_SSID, sizeof(configured_wifi_ssid));
    strlcpy(configured_wifi_password, WIFI_PASSWORD, sizeof(configured_wifi_password));
    if (valid_wifi_ssid(configured_wifi_ssid) && strlen(configured_wifi_password) <= 64) {
        ESP_LOGI(TAG, "Using initial Wi-Fi settings from ignored project-local credentials header");
        nvs_handle_t write_nvs = 0;
        if (nvs_open(WIFI_CONFIG_NAMESPACE, NVS_READWRITE, &write_nvs) == ESP_OK) {
            if (nvs_set_str(write_nvs, WIFI_SSID_KEY, configured_wifi_ssid) == ESP_OK &&
                nvs_set_str(write_nvs, WIFI_PASSWORD_KEY, configured_wifi_password) == ESP_OK) {
                (void)nvs_commit(write_nvs);
            }
            nvs_close(write_nvs);
        }
    } else {
        configured_wifi_ssid[0] = '\0';
        configured_wifi_password[0] = '\0';
    }
}

static esp_err_t apply_station_credentials(void)
{
    if (!valid_wifi_ssid(configured_wifi_ssid) || strlen(configured_wifi_password) > 64) return ESP_ERR_INVALID_ARG;
    wifi_config_t wifi_config = {0};
    memcpy(wifi_config.sta.ssid, configured_wifi_ssid, strlen(configured_wifi_ssid));
    memcpy(wifi_config.sta.password, configured_wifi_password, strlen(configured_wifi_password));
    wifi_config.sta.threshold.authmode = strlen(configured_wifi_password) == 0 ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    return esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
}

static esp_err_t enable_wifi_setup_ap(void)
{
    uint8_t mac[6] = {0};
    ESP_RETURN_ON_ERROR(esp_read_mac(mac, ESP_MAC_WIFI_STA), TAG, "read Wi-Fi MAC failed");
    char ap_ssid[33];
    char ap_password[16];
    snprintf(ap_ssid, sizeof(ap_ssid), WIFI_SETUP_AP_PREFIX "%02X%02X%02X", mac[3], mac[4], mac[5]);
    snprintf(ap_password, sizeof(ap_password), "USBIP%02X%02X%02X", mac[3], mac[4], mac[5]);

    wifi_config_t ap_config = {0};
    strlcpy((char *)ap_config.ap.ssid, ap_ssid, sizeof(ap_config.ap.ssid));
    strlcpy((char *)ap_config.ap.password, ap_password, sizeof(ap_config.ap.password));
    ap_config.ap.ssid_len = strlen(ap_ssid);
    ap_config.ap.channel = 1;
    ap_config.ap.max_connection = 4;
    ap_config.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &ap_config), TAG, "configure setup AP failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_APSTA), TAG, "enable setup AP failed");
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    wifi_setup_mode = true;
    xSemaphoreGive(state_mutex);
    esp_netif_ip_info_t ap_ip = {0};
    if (wifi_ap_netif != NULL) (void)esp_netif_get_ip_info(wifi_ap_netif, &ap_ip);
    ESP_LOGW(TAG, "Wi-Fi setup AP started; SSID=%s password=%s", ap_ssid, ap_password);
    ESP_LOGI(TAG, "Join this AP, then open http://" IPSTR "/wifi", IP2STR(&ap_ip.ip));
    return ESP_OK;
}

static bool wait_for_station_connection(TickType_t timeout_ticks)
{
    TickType_t started = xTaskGetTickCount();
    for (;;) {
        bool connected;
        xSemaphoreTake(state_mutex, portMAX_DELAY);
        connected = wifi_connected;
        xSemaphoreGive(state_mutex);
        if (connected) return true;
        TickType_t elapsed = xTaskGetTickCount() - started;
        if (elapsed >= timeout_ticks) return false;
        uint32_t events = 0;
        TickType_t remaining = timeout_ticks - elapsed;
        (void)xTaskNotifyWait(0, UINT32_MAX, &events, remaining);
        if ((events & WIFI_MANAGER_EVENT_NEW_CREDENTIALS) != 0) return false;
    }
}

static void wifi_manager_task(void *arg)
{
    (void)arg;
    wifi_connect_waiter = xTaskGetCurrentTaskHandle();
    if (valid_wifi_ssid(configured_wifi_ssid)) {
        ESP_ERROR_CHECK(apply_station_credentials());
        ESP_LOGI(TAG, "Trying configured Wi-Fi for %u seconds", WIFI_CONNECT_TIMEOUT_MS / 1000);
        if (wait_for_station_connection(pdMS_TO_TICKS(WIFI_CONNECT_TIMEOUT_MS))) {
            for (;;) {
                uint32_t events = 0;
                (void)xTaskNotifyWait(0, UINT32_MAX, &events, portMAX_DELAY);
                if ((events & WIFI_MANAGER_EVENT_NEW_CREDENTIALS) != 0) {
                    events &= ~WIFI_MANAGER_EVENT_CONNECTED;
                    ESP_ERROR_CHECK(apply_station_credentials());
                    (void)esp_wifi_disconnect();
                    (void)esp_wifi_connect();
                }
                if ((events & WIFI_MANAGER_EVENT_DISCONNECTED) != 0) {
                    if (!wait_for_station_connection(pdMS_TO_TICKS(WIFI_CONNECT_TIMEOUT_MS))) {
                        ESP_ERROR_CHECK(enable_wifi_setup_ap());
                    } else {
                        bool setup_mode;
                        xSemaphoreTake(state_mutex, portMAX_DELAY);
                        setup_mode = wifi_setup_mode;
                        wifi_setup_mode = false;
                        xSemaphoreGive(state_mutex);
                        if (setup_mode) {
                            ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
                            ESP_LOGI(TAG, "Station reconnected; setup AP disabled");
                        }
                    }
                }
                if ((events & WIFI_MANAGER_EVENT_CONNECTED) != 0) break;
            }
        } else {
            ESP_ERROR_CHECK(enable_wifi_setup_ap());
        }
    } else {
        ESP_LOGW(TAG, "No configured Wi-Fi network; starting setup AP");
        ESP_ERROR_CHECK(enable_wifi_setup_ap());
    }

    for (;;) {
        uint32_t events = 0;
        (void)xTaskNotifyWait(0, UINT32_MAX, &events, portMAX_DELAY);
        if ((events & WIFI_MANAGER_EVENT_NEW_CREDENTIALS) != 0) {
            events &= ~WIFI_MANAGER_EVENT_CONNECTED;
            ESP_ERROR_CHECK(apply_station_credentials());
            (void)esp_wifi_disconnect();
            (void)esp_wifi_connect();
        }
        if ((events & WIFI_MANAGER_EVENT_CONNECTED) != 0) {
            bool setup_mode;
            xSemaphoreTake(state_mutex, portMAX_DELAY);
            setup_mode = wifi_setup_mode;
            wifi_setup_mode = false;
            xSemaphoreGive(state_mutex);
            if (setup_mode) {
                ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
                ESP_LOGI(TAG, "Station connected; setup AP disabled");
            }
        }
        if ((events & WIFI_MANAGER_EVENT_DISCONNECTED) != 0) {
            if (!wait_for_station_connection(pdMS_TO_TICKS(WIFI_CONNECT_TIMEOUT_MS))) {
                bool setup_mode;
                xSemaphoreTake(state_mutex, portMAX_DELAY);
                setup_mode = wifi_setup_mode;
                xSemaphoreGive(state_mutex);
                if (!setup_mode) ESP_ERROR_CHECK(enable_wifi_setup_ap());
            } else {
                bool setup_mode;
                xSemaphoreTake(state_mutex, portMAX_DELAY);
                setup_mode = wifi_setup_mode;
                wifi_setup_mode = false;
                xSemaphoreGive(state_mutex);
                if (setup_mode) {
                    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
                    ESP_LOGI(TAG, "Station reconnected; setup AP disabled");
                }
            }
        }
    }
}

static esp_err_t start_wifi_station(void)
{
    // The ESP-IDF Wi-Fi driver can include the SSID in informational logs.
    // Keep driver/WPA logs suppressed; our application logs only state and IP.
    esp_log_level_set("wifi", ESP_LOG_NONE);
    esp_log_level_set("wifi_init", ESP_LOG_NONE);
    esp_log_level_set("wpa", ESP_LOG_NONE);
    wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_config));
    wifi_sta_netif = esp_netif_create_default_wifi_sta();
    wifi_ap_netif = esp_netif_create_default_wifi_ap();
    if (wifi_sta_netif == NULL || wifi_ap_netif == NULL) return ESP_FAIL;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL));
    load_wifi_credentials();
    if (valid_wifi_ssid(configured_wifi_ssid)) ESP_ERROR_CHECK(apply_station_credentials());
    ESP_ERROR_CHECK(esp_wifi_start());
    BaseType_t task = xTaskCreate(wifi_manager_task, "wifi_manager", 4096, NULL, 4, &wifi_connect_waiter);
    if (task != pdPASS) return ESP_ERR_NO_MEM;
    return ESP_OK;
}

void app_main(void)
{
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES || nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs_err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(nvs_err);

    state_mutex = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(state_mutex == NULL ? ESP_ERR_NO_MEM : ESP_OK);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(start_http_server());
    ESP_ERROR_CHECK(start_wifi_station());

    (void)esp_wifi_set_ps(WIFI_PS_NONE); /* lower latency for USB/IP */
    usbip_start();
}
