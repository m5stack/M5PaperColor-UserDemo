/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "apps/app_server/app_server.h"
#include "hal/papercolor_interval.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <cstdint>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#include <errno.h>
#include <strings.h>

#include "esp_log.h"
#include "esp_netif.h"
#include "lwip/inet.h"
#include "esp_http_server.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "esp_vfs_fat.h"
#include "tinyusb_msc.h"

#include "hal/wifi/hal_wifi.h"
#include "hal/storage/hal_storage.h"
#include "apps/local_photo_slideshow/local_photo_slideshow.h"
#include "apps/ezdata_photo_push/ezdata_photo_push.h"
#include "hal/utils/dns_server/dns_server.h"
#include "hal/hal.h"
#include "hal/papercolor_model.h"
#include "hal/papercolor_rotation.h"
#include "hal/utils/image/image_utils.h"
#include "hal/utils/image/epd_calibration.h"
#include "mdns.h"
#include "apps/app_manager/app_manager.h"
#include "hal/ezdata/hal_ezdata.h"

using namespace hal_wifi;

extern PhotoSlideshow photo_slideshow;

#define TAG "app_server"

/* ==== Constants ==== */
#define BASE_PATH "/data"

#ifndef APP_ASSETS_USE_EMBEDDED
#define APP_ASSETS_USE_EMBEDDED 0
#endif

#if APP_ASSETS_USE_EMBEDDED
extern const char _binary_index_html_start[] asm("_binary_index_html_start");
extern const char _binary_index_html_end[] asm("_binary_index_html_end");
#endif

#include "upload_limits.h"

#define SCAN_TIMEOUT_MS          (8000)
#define CONNECT_TIMEOUT_MS       (15000)
#define DISPLAY_CALIBRATION_SIZE (331776)
#define UPLOAD_TEMP_PATH         BASE_PATH "/.upload.tmp"
#define PHOTOS_PER_PAGE          (16)
#define MAX_PHOTOS               (500)

static size_t upload_max_size(void)
{
    return papercolor_is_max() ? UPLOAD_MAX_SIZE_MAX : UPLOAD_MAX_SIZE_C151;
}

static void add_device_capabilities(cJSON *r)
{
    const bool is_max = papercolor_is_max();
    cJSON *display    = cJSON_AddObjectToObject(r, "display");
    cJSON *landscape  = cJSON_AddObjectToObject(display, "landscape");
    cJSON *portrait   = cJSON_AddObjectToObject(display, "portrait");
    cJSON *limits     = cJSON_AddObjectToObject(r, "limits");

    cJSON_AddStringToObject(r, "model", is_max ? "PaperColor MAX" : "PaperColor");
    cJSON_AddNumberToObject(landscape, "width", is_max ? 1600 : 600);
    cJSON_AddNumberToObject(landscape, "height", is_max ? 1200 : 400);
    cJSON_AddNumberToObject(portrait, "width", is_max ? 1200 : 400);
    cJSON_AddNumberToObject(portrait, "height", is_max ? 1600 : 600);
    cJSON_AddNumberToObject(limits, "upload_max_bytes", (double)upload_max_size());
}

/* ==== Static state ==== */
static httpd_handle_t g_srv         = NULL;
static wifi_network_t *g_scan_cache = NULL;
static int g_scan_n                 = 0;

typedef struct {
    char name[64];
    char url[320];
    size_t size;
} photo_entry_t;

static device_state_t g_dev_state = {0};

static const struct {
    const char *id;
    const char *name;
} k_supported_modes[] = {
    {MODE_ID_LOCAL, "AP"},
    {MODE_ID_EZDATA, "INTERNET"},
};

static const char *get_mime(const char *path)
{
    const char *d = strrchr(path, '.');
    if (!d) {
        return "application/octet-stream";
    }
    if (strcasecmp(d, ".jpg") == 0 || strcasecmp(d, ".jpeg") == 0) {
        return "image/jpeg";
    }
    if (strcasecmp(d, ".png") == 0) {
        return "image/png";
    }
    if (strcasecmp(d, ".bmp") == 0) {
        return "image/bmp";
    }
    if (strcasecmp(d, ".webp") == 0) {
        return "image/webp";
    }
    if (strcasecmp(d, ".gif") == 0) {
        return "image/gif";
    }
    if (strcasecmp(d, ".html") == 0) {
        return "text/html";
    }
    if (strcasecmp(d, ".css") == 0) {
        return "text/css";
    }
    if (strcasecmp(d, ".js") == 0) {
        return "application/javascript";
    }
    return "application/octet-stream";
}

static bool is_image_file(const char *name)
{
    const char *d = strrchr(name, '.');
    if (!d) {
        return false;
    }
    const char *ext[] = {"png", "jpg", "jpeg", "bmp", "webp", "gif", NULL};
    for (int i = 0; ext[i]; i++) {
        if (strcasecmp(d + 1, ext[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool url_encode_component(const char *src, char *dst, size_t dst_sz)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t j                = 0;

    if (!src || !dst || dst_sz == 0) {
        return false;
    }

    for (size_t i = 0; src[i]; i++) {
        unsigned char c = (unsigned char)src[i];

        bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
                    c == '_' || c == '.' || c == '~';

        if (safe) {
            if (j + 1 >= dst_sz) {
                return false;
            }
            dst[j++] = (char)c;
        } else {
            if (j + 3 >= dst_sz) {
                return false;
            }
            dst[j++] = '%';
            dst[j++] = hex[(c >> 4) & 0x0F];
            dst[j++] = hex[c & 0x0F];
        }
    }

    dst[j] = 0;
    return true;
}

static bool url_decode_component(const char *src, char *dst, size_t dst_sz)
{
    size_t j = 0;

    if (!src || !dst || dst_sz == 0) {
        return false;
    }

    for (size_t i = 0; src[i]; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '%') {
            if (!src[i + 1] || !src[i + 2]) {
                return false;
            }
            char hex[3] = {src[i + 1], src[i + 2], 0};
            char *end   = NULL;
            long value  = strtol(hex, &end, 16);
            if (end != hex + 2) {
                return false;
            }
            if (j + 1 >= dst_sz) {
                return false;
            }
            dst[j++] = (char)value;
            i += 2;
        } else if (c == '+') {
            if (j + 1 >= dst_sz) {
                return false;
            }
            dst[j++] = ' ';
        } else {
            if (j + 1 >= dst_sz) {
                return false;
            }
            dst[j++] = (char)c;
        }
    }

    dst[j] = 0;
    return true;
}

static void send_json_response(httpd_req_t *req, cJSON *root)
{
    char *s = cJSON_PrintUnformatted(root);
    if (!s) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"status\":\"error\",\"message\":\"oom\"}");
        return;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, s);
    app_manager_mark_activity();
    free(s);
}

static esp_err_t send_error_response(httpd_req_t *req, int code, const char *msg)
{
    httpd_resp_set_status(req, code == 400   ? "400 Bad Request"
                               : code == 403 ? "403 Forbidden"
                               : code == 404 ? "404 Not Found"
                               : code == 413 ? "413 Payload Too Large"
                               : code == 507 ? "507 Insufficient Storage"
                                             : "500 Internal Server Error");
    httpd_resp_set_type(req, "application/json");
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "status", "error");
    cJSON_AddStringToObject(r, "message", msg);
    char *s = cJSON_PrintUnformatted(r);
    if (s) {
        httpd_resp_sendstr(req, s);
        free(s);
    } else {
        httpd_resp_sendstr(req, "{\"status\":\"error\",\"message\":\"oom\"}");
    }
    cJSON_Delete(r);
    return ESP_FAIL;
}

static esp_err_t send_file_locked(httpd_req_t *req, const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return send_error_response(req, 404, "not found");
    }
    httpd_resp_set_type(req, get_mime(path));

    char buf[2048];
    esp_err_t err = ESP_OK;
    while (true) {
        size_t n = fread(buf, 1, sizeof(buf), f);
        if (n > 0) {
            err = httpd_resp_send_chunk(req, buf, n);
            if (err != ESP_OK) break;
        }
        if (n < sizeof(buf)) {
            if (ferror(f)) {
                err = ESP_FAIL;
            }
            break;
        }
    }
    fclose(f);
    if (err != ESP_OK) {
        return err;
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t send_file_response(httpd_req_t *req, const char *path)
{
    if (hal_storage_app_lock() != ESP_OK) {
        return send_error_response(req, 503, "storage unavailable");
    }
    esp_err_t err = send_file_locked(req, path);
    hal_storage_app_unlock();
    return err;
}

/* ==== Image naming (image001.jpg … image999.jpg) ==== */
static esp_err_t generate_next_photo_name(const char *ext, const char *algorithm, char *out, size_t sz)
{
    char prefix     = (algorithm && strcmp(algorithm, "nearest") == 0) ? 'N' : 'd';
    bool used[1000] = {0};
    DIR *d          = opendir(BASE_PATH);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            unsigned n;
            char pf;
            if (e->d_type == DT_REG && sscanf(e->d_name, "image%c%3u", &pf, &n) == 2 && pf == prefix) {
                used[n] = true;
            }
        }
        closedir(d);
    }
    for (unsigned n = 1; n <= 999; n++) {
        if (!used[n]) {
            snprintf(out, sz, "image%c%03u.%s", prefix, n, ext);
            return ESP_OK;
        }
    }
    return ESP_FAIL;
}

/* ==== WiFi (via hal_wifi library) ==== */
static int perform_wifi_scan(void)
{
    // Pause auto-reconnect to avoid scan contention causing esp_wifi_scan_start to fail
    app_manager_pause_wifi_reconnect();

    std::vector<hal_wifi::WiFiScanResult> results;
    esp_err_t err = WiFi.scanNetworks(results, false, SCAN_TIMEOUT_MS);

    app_manager_resume_wifi_reconnect();

    if (err != ESP_OK) {
        return -1;
    }

    wifi_network_t *cache = (wifi_network_t *)malloc(results.size() * sizeof(wifi_network_t));
    int cnt               = 0;
    if (cache) {
        for (size_t i = 0; i < results.size(); i++) {
            strlcpy(cache[i].ssid, results[i].ssid.c_str(), sizeof(cache[i].ssid));
            cache[i].rssi   = results[i].rssi;
            cache[i].secure = results[i].authmode != WIFI_AUTH_OPEN;
            cnt++;
        }
    }
    if (g_scan_cache) {
        free(g_scan_cache);
    }
    g_scan_cache = cache;
    g_scan_n     = cnt;
    return cnt;
}

static void app_server_set_requested_mode(const char *mode_id)
{
    if (mode_id && mode_id[0]) {
        strlcpy(g_dev_state.requested_mode, mode_id, sizeof(g_dev_state.requested_mode));
    } else {
        g_dev_state.requested_mode[0] = 0;
    }
}

static void app_server_set_connecting_state(const char *mode_id)
{
    if (mode_id && mode_id[0]) {
        strlcpy(g_dev_state.requested_mode, mode_id, sizeof(g_dev_state.requested_mode));
    }
    strlcpy(g_dev_state.conn_err, "connecting", sizeof(g_dev_state.conn_err));
}

static void app_server_clear_connecting_state(void)
{
    g_dev_state.conn_err[0] = 0;
}

static void app_server_set_mode_state(const char *mode_id)
{
    strlcpy(g_dev_state.current_mode, mode_id, sizeof(g_dev_state.current_mode));
    if (mode_id && mode_id[0]) {
        strlcpy(g_dev_state.requested_mode, mode_id, sizeof(g_dev_state.requested_mode));
    }
    g_dev_state.conn_err[0] = 0;
}

static void app_server_set_mode_pending_state(const char *mode_id)
{
    app_server_set_requested_mode(mode_id);
}

static void app_server_set_connect_failed_state(const char *message)
{
    strlcpy(g_dev_state.conn_err, message, sizeof(g_dev_state.conn_err));
}

static int perform_wifi_connect(const char *ssid, const char *pass)
{
    // Pause auto-reconnect to avoid connection contention
    app_manager_pause_wifi_reconnect();
    WiFi.disconnect();
    vTaskDelay(pdMS_TO_TICKS(200));

    esp_err_t err = WiFi.connect(ssid, pass ? pass : "", CONNECT_TIMEOUT_MS);

    app_manager_resume_wifi_reconnect();
    if (papercolor_is_max()) {
        hal.playPromptSound(err == ESP_OK ? audio::PromptSound::WifiSuccess : audio::PromptSound::WifiFail);
    }

    if (err == ESP_OK) {
        app_server_clear_connecting_state();
        return 0;
    }

    if (err == ESP_ERR_TIMEOUT) {
        app_server_set_connect_failed_state("connection timeout");
    } else {
        app_server_set_connect_failed_state("connection failed");
    }
    return -1;
}

/* ==== Route handlers ==== */
static esp_err_t h_get_modes(httpd_req_t *req)
{
    cJSON *r = cJSON_CreateObject();
    cJSON *a = cJSON_AddArrayToObject(r, "modes");

    for (size_t i = 0; i < sizeof(k_supported_modes) / sizeof(k_supported_modes[0]); ++i) {
        cJSON *m = cJSON_CreateObject();
        cJSON_AddStringToObject(m, "id", k_supported_modes[i].id);
        cJSON_AddStringToObject(m, "name", k_supported_modes[i].name);
        cJSON_AddItemToArray(a, m);
    }

    send_json_response(req, r);
    cJSON_Delete(r);
    return ESP_OK;
}

static esp_err_t h_wifi_scan(httpd_req_t *req)
{
    perform_wifi_scan();
    cJSON *r = cJSON_CreateObject();
    cJSON *a = cJSON_AddArrayToObject(r, "networks");

    for (int i = 0; i < g_scan_n; i++) {
        cJSON *n = cJSON_CreateObject();
        cJSON_AddStringToObject(n, "ssid", g_scan_cache[i].ssid);
        cJSON_AddNumberToObject(n, "rssi", g_scan_cache[i].rssi);
        cJSON_AddBoolToObject(n, "secure", g_scan_cache[i].secure);
        cJSON_AddItemToArray(a, n);
    }

    send_json_response(req, r);
    cJSON_Delete(r);
    return ESP_OK;
}

static esp_err_t h_wifi_config(httpd_req_t *req)
{
    char buf[512];
    int len = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (len <= 0) {
        return send_error_response(req, 400, "no body");
    }
    buf[len] = 0;

    cJSON *j = cJSON_Parse(buf);
    if (!j) {
        return send_error_response(req, 400, "bad json");
    }

    cJSON *ssid_j         = cJSON_GetObjectItem(j, "ssid");
    cJSON *pass_j         = cJSON_GetObjectItem(j, "password");
    cJSON *mode_j         = cJSON_GetObjectItem(j, "mode");
    cJSON *boot_sound_j   = cJSON_GetObjectItem(j, "boot_sound");
    cJSON *prompt_sound_j = cJSON_GetObjectItem(j, "prompt_sound");
    cJSON *device_name_j  = cJSON_GetObjectItem(j, "device_name");

    const bool has_ssid           = cJSON_IsString(ssid_j) && ssid_j->valuestring;
    const bool has_boot_sound     = cJSON_IsBool(boot_sound_j);
    const bool has_prompt_sound   = cJSON_IsBool(prompt_sound_j);
    const bool apply_prompt_sound = has_prompt_sound && papercolor_is_max();
    const bool has_device_name    = cJSON_IsString(device_name_j) && device_name_j->valuestring;
    const bool boot_sound         = has_boot_sound && cJSON_IsTrue(boot_sound_j);
    const bool prompt_sound       = apply_prompt_sound && cJSON_IsTrue(prompt_sound_j);

    if (!has_ssid && !has_boot_sound && !has_prompt_sound && !has_device_name &&
        !(cJSON_IsString(mode_j) && mode_j->valuestring && mode_j->valuestring[0])) {
        cJSON_Delete(j);
        return send_error_response(req, 400, "ssid required");
    }

    char ssid_buf[64]        = {0};
    char pass_buf[64]        = {0};
    char mode_buf[32]        = {0};
    char device_name_buf[64] = {0};

    if (has_ssid) {
        strlcpy(ssid_buf, ssid_j->valuestring, sizeof(ssid_buf));
    }
    if (cJSON_IsString(pass_j) && pass_j->valuestring) {
        strlcpy(pass_buf, pass_j->valuestring, sizeof(pass_buf));
    }
    if (cJSON_IsString(mode_j) && mode_j->valuestring && mode_j->valuestring[0]) {
        strlcpy(mode_buf, mode_j->valuestring, sizeof(mode_buf));
    }
    if (has_device_name) {
        normalize_device_name(device_name_j->valuestring, device_name_buf, sizeof(device_name_buf));
    }
    cJSON_Delete(j);

    if (mode_buf[0]) {
        app_server_set_mode_pending_state(mode_buf);
    }

    if (has_ssid) {
        char connect_pass[sizeof(hal.settings.wifi_password)] = {0};
        if (pass_buf[0]) {
            strlcpy(connect_pass, pass_buf, sizeof(connect_pass));
        } else {
            hal.settingsLock();
            strlcpy(connect_pass, hal.settings.wifi_password, sizeof(connect_pass));
            hal.settingsUnlock();
        }

        // Skip reconnect if the SSID and password are unchanged and already connected
        bool skip_connect = false;
        if (WiFi.isConnected()) {
            hal.settingsLock();
            skip_connect = (strcmp(ssid_buf, hal.settings.wifi_ssid) == 0 &&
                            strcmp(connect_pass, hal.settings.wifi_password) == 0);
            hal.settingsUnlock();
        }

        strlcpy(hal.settings.wifi_ssid, ssid_buf, sizeof(hal.settings.wifi_ssid));
        if (pass_buf[0]) {
            strlcpy(hal.settings.wifi_password, pass_buf, sizeof(hal.settings.wifi_password));
        }
        hal.settingsSave(SETTING_WIFI_SSID);
        if (pass_buf[0]) {
            hal.settingsSave(SETTING_WIFI_PASSWORD);
        }

        if (!skip_connect) {
            app_server_set_connecting_state(mode_buf[0] ? mode_buf : nullptr);
            if (perform_wifi_connect(ssid_buf, connect_pass) != 0) {
                return send_error_response(req, 500, "wifi connect failed");
            }
        } else {
            app_server_clear_connecting_state();
        }
    }

    if (mode_buf[0]) {
        esp_err_t mode_err = app_manager_apply_mode(mode_buf);
        if (mode_err != ESP_OK) {
            return send_error_response(req, 500, "mode switch failed");
        }
        app_server_set_mode_state(mode_buf);
    }

    if (has_boot_sound || apply_prompt_sound || has_device_name) {
        hal.settingsLock();
        if (has_boot_sound) {
            hal.settings.boot_sound = boot_sound;
        }
        if (apply_prompt_sound) {
            hal.settings.prompt_sound = prompt_sound;
        }
        if (has_device_name) {
            cstring_copy(hal.settings.device_name, device_name_buf, sizeof(hal.settings.device_name));
        }
        hal.settingsUnlock();

        if (has_boot_sound) {
            hal.settingsSave(SETTING_BOOT_SOUND);
        }
        if (apply_prompt_sound) {
            hal.settingsSave(SETTING_PROMPT_SOUND);
        }
        if (has_device_name) {
            hal.settingsSave(SETTING_DEVICE_NAME);
            if (mdns_hostname_set(device_name_buf) != ESP_OK) {
                ESP_LOGW(TAG, "Failed to update mDNS hostname immediately");
            }
        }
    }

    bool saved_boot_sound                                    = false;
    bool saved_prompt_sound                                  = true;
    char saved_device_name[sizeof(hal.settings.device_name)] = {0};
    hal.settingsLock();
    saved_boot_sound   = hal.settings.boot_sound;
    saved_prompt_sound = hal.settings.prompt_sound;
    cstring_copy(saved_device_name, hal.settings.device_name, sizeof(saved_device_name));
    hal.settingsUnlock();
    if (!saved_device_name[0]) {
        cstring_copy(saved_device_name, papercolor_default_device_name(), sizeof(saved_device_name));
    }

    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "status", "ok");
    cJSON_AddStringToObject(r, "model", papercolor_is_max() ? "PaperColor MAX" : "PaperColor");
    cJSON_AddBoolToObject(r, "boot_sound", saved_boot_sound);
    cJSON_AddBoolToObject(r, "prompt_sound", saved_prompt_sound);
    cJSON_AddStringToObject(r, "device_name", saved_device_name);
    send_json_response(req, r);
    cJSON_Delete(r);
    return ESP_OK;
}

static esp_err_t h_wifi_status(httpd_req_t *req)
{
    cJSON *r                                                = cJSON_CreateObject();
    std::string ssid                                        = WiFi.SSID();
    bool boot_sound                                         = false;
    bool prompt_sound                                       = true;
    char device_name[sizeof(hal.settings.device_name)]      = {0};
    char current_mode[sizeof(g_dev_state.current_mode)]     = {0};
    char requested_mode[sizeof(g_dev_state.requested_mode)] = {0};
    char conn_err[sizeof(g_dev_state.conn_err)]             = {0};
    bool connected                                          = WiFi.isConnected();

    hal.settingsLock();
    boot_sound   = hal.settings.boot_sound;
    prompt_sound = hal.settings.prompt_sound;
    cstring_copy(device_name, hal.settings.device_name, sizeof(device_name));
    hal.settingsUnlock();

    strlcpy(current_mode, g_dev_state.current_mode, sizeof(current_mode));
    strlcpy(requested_mode, g_dev_state.requested_mode, sizeof(requested_mode));
    strlcpy(conn_err, g_dev_state.conn_err, sizeof(conn_err));
    if (!device_name[0]) {
        strlcpy(device_name, papercolor_default_device_name(), sizeof(device_name));
    }

    cJSON_AddStringToObject(r, "model", papercolor_is_max() ? "PaperColor MAX" : "PaperColor");
    cJSON_AddBoolToObject(r, "connected", connected);
    cJSON_AddStringToObject(r, "mode", current_mode);
    cJSON_AddStringToObject(r, "requested_mode", requested_mode);
    cJSON_AddStringToObject(r, "ssid", ssid.c_str());
    cJSON_AddStringToObject(r, "error", conn_err[0] ? conn_err : NULL);

    if (connected) {
        std::string ip = WiFi.localIP();
        cJSON_AddStringToObject(r, "ip", ip.c_str());
    }
    cJSON_AddBoolToObject(r, "boot_sound", boot_sound);
    cJSON_AddBoolToObject(r, "prompt_sound", prompt_sound);
    cJSON_AddStringToObject(r, "device_name", device_name);
    send_json_response(req, r);
    cJSON_Delete(r);
    return ESP_OK;
}

static esp_err_t h_device_ready(httpd_req_t *req)
{
    cJSON *r    = cJSON_CreateObject();
    cJSON *wifi = cJSON_AddObjectToObject(r, "wifi");
    cJSON *mode = cJSON_AddObjectToObject(r, "mode");
    cJSON *ui   = cJSON_AddObjectToObject(r, "ui");

    bool connected                                          = WiFi.isConnected();
    std::string ssid                                        = WiFi.SSID();
    std::string ip                                          = connected ? WiFi.localIP() : std::string();
    char current_mode[sizeof(g_dev_state.current_mode)]     = {0};
    char requested_mode[sizeof(g_dev_state.requested_mode)] = {0};
    char conn_err[sizeof(g_dev_state.conn_err)]             = {0};

    strlcpy(current_mode, g_dev_state.current_mode, sizeof(current_mode));
    strlcpy(requested_mode, g_dev_state.requested_mode, sizeof(requested_mode));
    strlcpy(conn_err, g_dev_state.conn_err, sizeof(conn_err));

    const bool mode_ready     = requested_mode[0] && strcmp(current_mode, requested_mode) == 0;
    const bool is_local_mode  = strcmp(current_mode, MODE_ID_LOCAL) == 0;
    const bool can_enter_mode = mode_ready && (is_local_mode || connected);

    const char *wifi_state = "disconnected";
    if (conn_err[0]) {
        wifi_state = strcmp(conn_err, "connecting") == 0 ? "connecting" : "failed";
    } else if (connected) {
        wifi_state = "connected";
    }

    cJSON_AddStringToObject(wifi, "state", wifi_state);
    cJSON_AddStringToObject(wifi, "ssid", ssid.c_str());
    cJSON_AddStringToObject(wifi, "ip", connected ? ip.c_str() : "");
    cJSON_AddStringToObject(wifi, "error", (conn_err[0] && strcmp(conn_err, "connecting") != 0) ? conn_err : NULL);
    cJSON_AddStringToObject(mode, "requested", requested_mode);
    cJSON_AddStringToObject(mode, "current", current_mode);
    cJSON_AddBoolToObject(mode, "ready", mode_ready);
    cJSON_AddBoolToObject(ui, "can_enter_mode", can_enter_mode);

    send_json_response(req, r);
    cJSON_Delete(r);
    return ESP_OK;
}

static esp_err_t h_wifi_disconnect(httpd_req_t *req)
{
    app_manager_disconnect_sta_keep_ap();
    g_dev_state.current_mode[0]   = 0;
    g_dev_state.requested_mode[0] = 0;
    g_dev_state.conn_err[0]       = 0;
    cJSON *r                      = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "status", "disconnected");
    send_json_response(req, r);
    cJSON_Delete(r);
    return ESP_OK;
}

static esp_err_t h_photos_list(httpd_req_t *req)
{
    int page = 1, per = PHOTOS_PER_PAGE;
    char query_buffer[64];
    if (httpd_req_get_url_query_str(req, query_buffer, sizeof(query_buffer)) == ESP_OK) {
        char page_buffer[16];
        if (httpd_query_key_value(query_buffer, "page", page_buffer, sizeof(page_buffer)) == ESP_OK) {
            int page_value = atoi(page_buffer);
            if (page_value >= 1) {
                page = page_value;
            }
        }
        if (httpd_query_key_value(query_buffer, "per_page", page_buffer, sizeof(page_buffer)) == ESP_OK) {
            int per_page_value = atoi(page_buffer);
            if (per_page_value >= 1) {
                per = per_page_value;
            }
        }
    }

    photo_entry_t *photos = (photo_entry_t *)calloc(MAX_PHOTOS, sizeof(photo_entry_t));
    if (!photos) {
        return send_error_response(req, 500, "oom");
    }

    int total = 0;
    if (hal_storage_app_lock() != ESP_OK) {
        free(photos);
        return send_error_response(req, 503, "storage unavailable");
    }
    DIR *directory = opendir(BASE_PATH);
    if (directory) {
        struct dirent *entry;
        while ((entry = readdir(directory)) != NULL && total < MAX_PHOTOS) {
            if (entry->d_type != DT_REG || !is_image_file(entry->d_name)) {
                continue;
            }
            char file_path[PATH_MAX];
            snprintf(file_path, sizeof(file_path), "%s/%s", BASE_PATH, entry->d_name);
            struct stat st;
            if (stat(file_path, &st) != 0) {
                continue;
            }
            strlcpy(photos[total].name, entry->d_name, sizeof(photos[total].name));
            char encoded_name[sizeof(photos[total].url) - sizeof("/data/")] = {0};
            if (!url_encode_component(entry->d_name, encoded_name, sizeof(encoded_name))) {
                continue;
            }
            if (snprintf(photos[total].url, sizeof(photos[total].url), "/data/%s", encoded_name) >=
                (int)sizeof(photos[total].url)) {
                continue;
            }
            photos[total].size = st.st_size;
            total++;
        }
        closedir(directory);
    }
    hal_storage_app_unlock();

    for (int i = 1; i < total; i++) {
        photo_entry_t current_photo = photos[i];
        int insert_index            = i - 1;
        while (insert_index >= 0 && strcmp(photos[insert_index].name, current_photo.name) > 0) {
            photos[insert_index + 1] = photos[insert_index];
            insert_index--;
        }
        photos[insert_index + 1] = current_photo;
    }

    int pages = total > 0 ? (total + per - 1) / per : 1;
    if (page > pages) {
        page = pages;
    }
    int start = (page - 1) * per;
    int end   = start + per;
    if (end > total) {
        end = total;
    }

    cJSON *r = cJSON_CreateObject();
    cJSON *a = cJSON_AddArrayToObject(r, "photos");
    for (int i = start; i < end; i++) {
        cJSON *p = cJSON_CreateObject();
        cJSON_AddStringToObject(p, "name", photos[i].name);
        cJSON_AddStringToObject(p, "url", photos[i].url);
        cJSON_AddNumberToObject(p, "size", (double)photos[i].size);
        cJSON_AddItemToArray(a, p);
    }
    cJSON_AddNumberToObject(r, "total", total);
    cJSON_AddNumberToObject(r, "page", page);
    cJSON_AddNumberToObject(r, "per_page", per);
    cJSON_AddNumberToObject(r, "total_pages", pages);
    send_json_response(req, r);
    cJSON_Delete(r);
    free(photos);
    return ESP_OK;
}

static const char *mem_find_bytes(const char *hay, size_t hlen, const char *needle, size_t nlen)
{
    if (!hay || !needle || nlen == 0 || nlen > hlen) {
        return NULL;
    }
    for (size_t i = 0; i <= hlen - nlen; i++) {
        if (memcmp(hay + i, needle, nlen) == 0) {
            return hay + i;
        }
    }
    return NULL;
}

static bool extract_part_attr(const char *headers, size_t hlen, const char *key, char *out, size_t out_sz)
{
    const size_t klen = strlen(key);
    const char *p     = mem_find_bytes(headers, hlen, key, klen);
    if (!p) {
        out[0] = 0;
        return false;
    }
    p += klen;
    const char *end = headers + hlen;
    const char *e   = p;
    while (e < end && *e != '"' && *e != '\r' && *e != '\n') {
        e++;
    }
    size_t n = (size_t)(e - p);
    if (n >= out_sz) {
        n = out_sz - 1;
    }
    memcpy(out, p, n);
    out[n] = 0;
    return true;
}

static bool validate_image_file(const char *path, const char *ext)
{
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        return false;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    uint8_t *buf = (uint8_t *)malloc(65536);
    if (!buf) {
        fclose(f);
        return false;
    }
    size_t n = fread(buf, 1, 65536, f);
    bool ok  = false;
    if (n > 0) {
        char ext_dot[16];
        snprintf(ext_dot, sizeof(ext_dot), ".%s", ext);
        int width = 0, height = 0;
        if (get_image_size_from_memory(buf, n, &width, &height, ext_dot) && width > 0 && height > 0) {
            ok = true;
        } else if (strcasecmp(ext, "webp") == 0) {
            ok = n >= 12 && memcmp(buf, "RIFF", 4) == 0 && memcmp(buf + 8, "WEBP", 4) == 0;
        } else if (strcasecmp(ext, "gif") == 0) {
            ok = n >= 6 && (memcmp(buf, "GIF87a", 6) == 0 || memcmp(buf, "GIF89a", 6) == 0);
        }
    }
    free(buf);

    if (ok && strcasecmp(ext, "png") == 0) {
        if (st.st_size < 12) {
            ok = false;
        } else {
            uint8_t tail[12];
            if (fseek(f, -(long)sizeof(tail), SEEK_END) == 0 && fread(tail, 1, sizeof(tail), f) == sizeof(tail)) {
                ok = memcmp(tail + 4, "IEND", 4) == 0;
            } else {
                ok = false;
            }
        }
    } else if (ok && (strcasecmp(ext, "jpg") == 0 || strcasecmp(ext, "jpeg") == 0)) {
        if (st.st_size < 2) {
            ok = false;
        } else {
            uint8_t tail[2];
            if (fseek(f, -2, SEEK_END) == 0 && fread(tail, 1, sizeof(tail), f) == sizeof(tail)) {
                ok = tail[0] == 0xFF && tail[1] == 0xD9;
            } else {
                ok = false;
            }
        }
    }
    fclose(f);
    return ok;
}

static esp_err_t h_photos_upload(httpd_req_t *req)
{
    const size_t max_size = upload_max_size();
    if (req->content_len == 0) {
        return send_error_response(req, 400, "no file");
    }
    if (!upload_content_length_allowed(req->content_len, max_size)) {
        return send_error_response(req, 413, "file too large");
    }

    char ct[256];
    const char *p = NULL;
    if (httpd_req_get_hdr_value_str(req, "Content-Type", ct, sizeof(ct)) == ESP_OK) {
        p = strstr(ct, "boundary=");
    }
    if (!p) {
        return send_error_response(req, 400, "no boundary");
    }
    p += 9;
    if (*p == '"') {
        p++;
    }
    char bd[128];
    int bi = 0;
    while (*p && *p != ' ' && *p != ';' && *p != '"' && bi < (int)sizeof(bd) - 1) {
        bd[bi++] = *p++;
    }
    bd[bi] = 0;
    if (bi == 0) {
        return send_error_response(req, 400, "no boundary");
    }
    char bd_marker[132];
    snprintf(bd_marker, sizeof(bd_marker), "--%s", bd);
    char bd_sep[136];
    snprintf(bd_sep, sizeof(bd_sep), "\r\n--%s", bd);
    const size_t bdl  = strlen(bd_marker);
    const size_t bdsl = strlen(bd_sep);

    const size_t cap = UPLOAD_CHUNK_SIZE + bdsl + 512;
    char *inbuf      = (char *)malloc(cap);
    if (!inbuf) {
        return send_error_response(req, 500, "oom");
    }

    size_t blen        = 0;
    size_t received    = 0;
    const size_t total = req->content_len;
    FILE *tmpf         = NULL;
    bool write_err     = false;
    bool parse_err     = false;
    bool recv_err      = false;
    bool commit_err    = false;
    bool too_large     = false;
    bool finished      = false;
    bool have_file     = false;
    size_t flen        = 0;
    char ext[16]       = "jpg";
    char action[32]    = "upload_only";
    char algorithm[16] = "dither";

    auto fill_more = [&]() -> int {
        if (received >= total) {
            return 0;
        }
        size_t room = cap - blen;
        if (room == 0) {
            return 0;
        }
        size_t want = total - received;
        if (want > room) {
            want = room;
        }
        int ret = httpd_req_recv(req, inbuf + blen, want);
        if (ret <= 0) {
            recv_err = true;
            return -1;
        }
        received += (size_t)ret;
        blen += (size_t)ret;
        return ret;
    };
    auto consume_prefix = [&](size_t n) {
        if (n >= blen) {
            blen = 0;
            return;
        }
        memmove(inbuf, inbuf + n, blen - n);
        blen -= n;
    };
    auto ensure_bytes = [&](size_t need) -> bool {
        while (blen < need) {
            if (fill_more() <= 0) {
                return false;
            }
        }
        return true;
    };

    if (hal_storage_app_lock() != ESP_OK) {
        free(inbuf);
        return send_error_response(req, 503, "storage unavailable");
    }
    unlink(UPLOAD_TEMP_PATH);

    uint64_t storage_total        = 0;
    uint64_t storage_free         = 0;
    const bool storage_free_known = (esp_vfs_fat_info(BASE_PATH, &storage_total, &storage_free) == ESP_OK);
    bool storage_full             = false;
    auto note_write_failure       = [&]() {
        write_err = true;
        if (errno == ENOSPC) storage_full = true;
    };
    auto write_file_chunk = [&](const char *data, size_t len) {
        if (len == 0 || write_err) return;
        if (storage_free_known && ((uint64_t)flen + (uint64_t)len > storage_free)) {
            storage_full = true;
            write_err    = true;
            return;
        }
        errno = 0;
        if (fwrite(data, 1, len, tmpf) != len) {
            note_write_failure();
        }
    };

    const char *bm = NULL;
    while (!(bm = mem_find_bytes(inbuf, blen, bd_marker, bdl))) {
        if (blen >= cap || fill_more() <= 0) {
            parse_err = true;
            break;
        }
    }
    if (!parse_err) {
        consume_prefix((size_t)(bm - inbuf) + bdl);
        if (!ensure_bytes(2)) {
            parse_err = true;
        } else if (inbuf[0] == '-' && inbuf[1] == '-') {
            consume_prefix(2);
            finished = true;
        } else if (inbuf[0] == '\r' && inbuf[1] == '\n') {
            consume_prefix(2);
        } else {
            parse_err = true;
        }
    }

    while (!parse_err && !finished) {
        char hdr[1024];
        size_t hlen    = 0;
        bool hdr_found = false;
        while (true) {
            const char *he = mem_find_bytes(inbuf, blen, "\r\n\r\n", 4);
            if (he) {
                hlen = (size_t)(he - inbuf);
                if (hlen >= sizeof(hdr)) {
                    parse_err = true;
                    break;
                }
                memcpy(hdr, inbuf, hlen);
                hdr[hlen] = 0;
                consume_prefix(hlen + 4);
                hdr_found = true;
                break;
            }
            if (blen >= cap || fill_more() <= 0) {
                parse_err = true;
                break;
            }
        }
        if (parse_err || !hdr_found) {
            parse_err = true;
            break;
        }

        char part_name[32] = {0};
        char orig_fn[128]  = {0};
        extract_part_attr(hdr, hlen, "name=\"", part_name, sizeof(part_name));
        extract_part_attr(hdr, hlen, "filename=\"", orig_fn, sizeof(orig_fn));
        const bool is_file_part = strcmp(part_name, "file") == 0;

        if (is_file_part) {
            if (have_file) {
                parse_err = true;
                break;
            }
            if (orig_fn[0]) {
                const char *dot = strrchr(orig_fn, '.');
                if (dot) {
                    const char *e = dot + 1;
                    int ei        = 0;
                    while (*e && ei < (int)sizeof(ext) - 1) {
                        ext[ei++] = (*e >= 'A' && *e <= 'Z') ? *e + 32 : *e;
                        e++;
                    }
                    ext[ei] = 0;
                    if (strcmp(ext, "jpeg") == 0) {
                        strcpy(ext, "jpg");
                    }
                } else {
                    strcpy(ext, "jpg");
                }
            } else {
                strcpy(ext, "jpg");
            }
            tmpf = fopen(UPLOAD_TEMP_PATH, "wb");
            if (!tmpf) {
                write_err = true;
                parse_err = true;
                break;
            }
            have_file = true;
        }

        char field_val[64] = {0};
        size_t field_len   = 0;
        bool part_done     = false;
        while (!parse_err && !part_done) {
            const char *sep = mem_find_bytes(inbuf, blen, bd_sep, bdsl);
            if (sep) {
                const size_t dlen = (size_t)(sep - inbuf);
                if (is_file_part) {
                    if (!upload_file_append_allowed(flen, dlen, max_size)) {
                        too_large = true;
                        parse_err = true;
                        break;
                    }
                    if (dlen > 0) {
                        write_file_chunk(inbuf, dlen);
                    }
                    flen += dlen;
                } else {
                    size_t copy             = dlen;
                    const size_t remain_cap = field_len < sizeof(field_val) ? sizeof(field_val) - 1 - field_len : 0;
                    if (copy > remain_cap) {
                        copy = remain_cap;
                    }
                    memcpy(field_val + field_len, inbuf, copy);
                    field_len += copy;
                    field_val[field_len] = 0;
                }
                consume_prefix(dlen + bdsl);
                part_done = true;
            } else {
                const size_t keep = bdsl - 1;
                if (blen > keep) {
                    const size_t writable = blen - keep;
                    if (is_file_part) {
                        if (!upload_file_append_allowed(flen, writable, max_size)) {
                            too_large = true;
                            parse_err = true;
                            break;
                        }
                        if (writable > 0) {
                            write_file_chunk(inbuf, writable);
                        }
                        flen += writable;
                    } else {
                        if (field_len + writable >= sizeof(field_val)) {
                            parse_err = true;
                            break;
                        }
                        memcpy(field_val + field_len, inbuf, writable);
                        field_len += writable;
                        field_val[field_len] = 0;
                    }
                    consume_prefix(writable);
                }
                if (fill_more() <= 0) {
                    parse_err = true;
                    break;
                }
            }
        }
        if (parse_err || !part_done) {
            parse_err = true;
            break;
        }

        if (!is_file_part) {
            if (strcmp(part_name, "action") == 0) {
                strlcpy(action, field_val, sizeof(action));
            } else if (strcmp(part_name, "algorithm") == 0) {
                strlcpy(algorithm, field_val, sizeof(algorithm));
            }
        }

        if (!ensure_bytes(2)) {
            parse_err = true;
            break;
        }
        if (inbuf[0] == '-' && inbuf[1] == '-') {
            consume_prefix(2);
            finished = true;
        } else if (inbuf[0] == '\r' && inbuf[1] == '\n') {
            consume_prefix(2);
        } else {
            parse_err = true;
            break;
        }
    }

    if (tmpf) {
        errno = 0;
        if (fflush(tmpf) != 0) {
            note_write_failure();
        }
        errno = 0;
        if (fclose(tmpf) != 0) {
            note_write_failure();
        }
        tmpf = NULL;
    }

    {
        char drain[256];
        while (received < total) {
            size_t want = total - received;
            if (want > sizeof(drain)) {
                want = sizeof(drain);
            }
            int ret = httpd_req_recv(req, drain, want);
            if (ret <= 0) {
                break;
            }
            received += (size_t)ret;
        }
    }

    bool ok = !parse_err && !write_err && have_file && finished && flen > 0;
    if (ok) {
        struct stat st;
        if (stat(UPLOAD_TEMP_PATH, &st) != 0 || !S_ISREG(st.st_mode) || (size_t)st.st_size != flen ||
            !validate_image_file(UPLOAD_TEMP_PATH, ext)) {
            ok = false;
        }
    }

    char fname[64] = {0};
    char path[PATH_MAX];
    if (ok) {
        bool renamed = false;
        for (int attempt = 0; attempt < 4 && !renamed; ++attempt) {
            if (generate_next_photo_name(ext, algorithm, fname, sizeof(fname)) != ESP_OK) {
                commit_err = true;
                ok         = false;
                break;
            }
            snprintf(path, sizeof(path), "%s/%s", BASE_PATH, fname);
            struct stat dst_st;
            errno = 0;
            if (stat(path, &dst_st) == 0) {
                continue;
            }
            if (errno != ENOENT) {
                commit_err = true;
                ok         = false;
                break;
            }
            if (rename(UPLOAD_TEMP_PATH, path) != 0) {
                if (errno == ENOSPC) storage_full = true;
                commit_err = true;
                ok         = false;
                break;
            }
            renamed = true;
        }
        if (!renamed) {
            commit_err = true;
            ok         = false;
        }
    }

    if (!ok) {
        unlink(UPLOAD_TEMP_PATH);
        hal_storage_app_unlock();
        free(inbuf);
        if (too_large) {
            return send_error_response(req, 413, "file too large");
        }
        if (recv_err) {
            return send_error_response(req, 500, "read err");
        }
        if (storage_full) {
            return send_error_response(req, 507, "storage full");
        }
        if (write_err || commit_err) {
            return send_error_response(req, 500, "write fail");
        }
        if (!have_file || flen == 0) {
            return send_error_response(req, 400, "no file");
        }
        if (parse_err || !finished) {
            return send_error_response(req, 400, "bad form");
        }
        return send_error_response(req, 400, "invalid image");
    }
    hal_storage_app_unlock();
    free(inbuf);

    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "status", "ok");
    cJSON_AddStringToObject(r, "name", fname);

    if (strcmp(action, "upload_display") == 0) {
        if (!photo_slideshow.displayPhotoByPath(path)) {
            cJSON_Delete(r);
            return send_error_response(req, 500, "Photo saved but display failed");
        }
        strlcpy(g_dev_state.current_image, fname, sizeof(g_dev_state.current_image));
        cJSON_AddStringToObject(r, "displaying", fname);
    }

    send_json_response(req, r);
    cJSON_Delete(r);
    return ESP_OK;
}

static esp_err_t h_photos_delete(httpd_req_t *req)
{
    char query_buffer[128];
    if (httpd_req_get_url_query_str(req, query_buffer, sizeof(query_buffer)) != ESP_OK) {
        return send_error_response(req, 400, "name required");
    }
    char name[64];
    if (httpd_query_key_value(query_buffer, "name", name, sizeof(name)) != ESP_OK) {
        return send_error_response(req, 400, "name required");
    }

    char decoded_name[64];
    if (!url_decode_component(name, decoded_name, sizeof(decoded_name))) {
        return send_error_response(req, 400, "invalid name");
    }
    if (strstr(decoded_name, "..") || strchr(decoded_name, '/') || strchr(decoded_name, '\\')) {
        return send_error_response(req, 403, "invalid path");
    }

    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", BASE_PATH, decoded_name);
    if (hal_storage_app_lock() != ESP_OK) {
        return send_error_response(req, 503, "storage unavailable");
    }
    int rc = unlink(path);
    hal_storage_app_unlock();
    if (rc != 0) {
        return send_error_response(req, 404, "not found");
    }

    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "status", "deleted");
    send_json_response(req, r);
    cJSON_Delete(r);
    return ESP_OK;
}

static esp_err_t h_storage(httpd_req_t *req)
{
    uint64_t total = 0;
    uint64_t free  = 0;
    uint64_t used  = 0;

    if (hal_storage_app_lock() != ESP_OK) {
        return send_error_response(req, 503, "storage unavailable");
    }
    if (esp_vfs_fat_info(BASE_PATH, &total, &free) == ESP_OK) {
        used = total - free;
    } else {
        ESP_LOGW(TAG, "esp_vfs_fat_info failed");
    }
    hal_storage_app_unlock();

    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "total", (double)total);
    cJSON_AddNumberToObject(r, "used", (double)used);
    cJSON_AddNumberToObject(r, "free", (double)free);

    send_json_response(req, r);
    cJSON_Delete(r);

    return ESP_OK;
}

static esp_err_t h_battery(httpd_req_t *req)
{
    uint16_t mv = 0;

    // read battery voltage via PM1 driver
    m5pm1_err_t err = hal.pm1.readVbat(&mv);
    if (err != M5PM1_OK) {
        mv = 0;
    }

    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "voltage_mv", (double)mv);

    send_json_response(req, r);
    cJSON_Delete(r);

    return ESP_OK;
}

static esp_err_t h_mode_cfg_get(httpd_req_t *req)
{
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "orientation", papercolor::rotation_orientation_name(hal.settings.rotation));
    cJSON_AddNumberToObject(r, "rotation", hal.settings.rotation);
    cJSON_AddBoolToObject(r, "auto_slideshow", hal.settings.auto_slideshow);
    cJSON_AddNumberToObject(r, "interval_minutes", hal.settings.interval_minutes);
    cJSON_AddBoolToObject(r, "low_power_mode", hal.settings.low_power_mode);
    add_device_capabilities(r);
    send_json_response(req, r);
    cJSON_Delete(r);
    return ESP_OK;
}

static esp_err_t h_mode_cfg_set(httpd_req_t *req)
{
    char buf[256];
    int len = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (len <= 0) {
        return send_error_response(req, 400, "no body");
    }
    buf[len] = 0;
    cJSON *j = cJSON_Parse(buf);
    if (!j) {
        return send_error_response(req, 400, "bad json");
    }

    bool orientation_changed = false;
    bool slideshow_changed   = false;
    bool interval_changed    = false;
    bool low_power_changed   = false;

    hal.settingsLock();
    cJSON *value_item = cJSON_GetObjectItem(j, "rotation");
    bool has_rotation = false;
    if (cJSON_IsNumber(value_item)) {
        const double raw = value_item->valuedouble;
        const int r      = (int)raw;
        const int max_r  = papercolor_is_max() ? 3 : 1;
        if ((double)r == raw && r >= 0 && r <= max_r) {
            has_rotation = true;
            if ((uint8_t)r != hal.settings.rotation) {
                hal.settings.rotation = (uint8_t)r;
                orientation_changed   = true;
            }
        }
    }
    if (!has_rotation) {
        value_item = cJSON_GetObjectItem(j, "orientation");
        if (cJSON_IsString(value_item)) {
            uint8_t new_rotation = (strcmp(value_item->valuestring, "portrait") == 0) ? 1 : 0;
            if (new_rotation != hal.settings.rotation) {
                hal.settings.rotation = new_rotation;
                orientation_changed   = true;
            }
        }
    }
    value_item = cJSON_GetObjectItem(j, "auto_slideshow");
    if (cJSON_IsBool(value_item) && (cJSON_IsTrue(value_item) != hal.settings.auto_slideshow)) {
        hal.settings.auto_slideshow = cJSON_IsTrue(value_item);
        slideshow_changed           = true;
    }
    value_item = cJSON_GetObjectItem(j, "interval_minutes");
    if (cJSON_IsNumber(value_item)) {
        const double raw = value_item->valuedouble;
        if (raw >= (double)papercolor::kIntervalMinMinutes && raw <= (double)papercolor::kIntervalMaxMinutes) {
            const int parsed = (int)raw;
            if ((double)parsed == raw && papercolor::interval_minutes_valid(parsed) &&
                parsed != hal.settings.interval_minutes) {
                hal.settings.interval_minutes = parsed;
                interval_changed              = true;
            }
        }
    }
    value_item = cJSON_GetObjectItem(j, "low_power_mode");
    if (cJSON_IsBool(value_item) && (cJSON_IsTrue(value_item) != hal.settings.low_power_mode)) {
        hal.settings.low_power_mode = cJSON_IsTrue(value_item);
        low_power_changed           = true;
    }

    char orientation_response[16];
    uint8_t rotation_response;
    bool slideshow_response;
    int interval_response;
    bool low_power_response;
    strlcpy(orientation_response, papercolor::rotation_orientation_name(hal.settings.rotation),
            sizeof(orientation_response));
    rotation_response  = hal.settings.rotation;
    slideshow_response = hal.settings.auto_slideshow;
    interval_response  = hal.settings.interval_minutes;
    low_power_response = hal.settings.low_power_mode;
    hal.settingsUnlock();
    cJSON_Delete(j);

    if (orientation_changed) {
        hal.settingsSave(SETTING_ROTATION);
    }
    if (slideshow_changed) {
        hal.settingsSave(SETTING_AUTO_SLIDESHOW);
    }
    if (interval_changed) {
        hal.settingsSave(SETTING_INTERVAL);
    }
    if (low_power_changed) {
        hal.settingsSave(SETTING_LOW_POWER_MODE);
    }

    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "orientation", orientation_response);
    cJSON_AddNumberToObject(r, "rotation", rotation_response);
    cJSON_AddBoolToObject(r, "auto_slideshow", slideshow_response);
    cJSON_AddNumberToObject(r, "interval_minutes", interval_response);
    cJSON_AddBoolToObject(r, "low_power_mode", low_power_response);
    add_device_capabilities(r);
    send_json_response(req, r);
    cJSON_Delete(r);
    return ESP_OK;
}

static esp_err_t h_mode2_cfg_get(httpd_req_t *req)
{
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "orientation", papercolor::rotation_orientation_name(hal.settings.rotation));
    cJSON_AddNumberToObject(r, "rotation", hal.settings.rotation);
    cJSON_AddBoolToObject(r, "auto_slideshow", hal.settings.auto_slideshow);
    cJSON_AddNumberToObject(r, "interval_minutes", hal.settings.interval_minutes);
    cJSON_AddBoolToObject(r, "low_power_mode", hal.settings.low_power_mode);

    add_device_capabilities(r);

    // EzData connection status
    cJSON_AddBoolToObject(r, "connected", ezdata_is_connected());
    cJSON_AddStringToObject(r, "device_token", hal.device_token.c_str());

    send_json_response(req, r);
    cJSON_Delete(r);
    return ESP_OK;
}

static esp_err_t h_mode_switch(httpd_req_t *req)
{
    char buf[256];
    int len = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (len <= 0) {
        return send_error_response(req, 400, "no body");
    }
    buf[len] = 0;
    cJSON *j = cJSON_Parse(buf);
    if (!j) {
        return send_error_response(req, 400, "bad json");
    }
    cJSON *mode_item = cJSON_GetObjectItem(j, "mode");
    if (!cJSON_IsString(mode_item)) {
        cJSON_Delete(j);
        return send_error_response(req, 400, "mode required");
    }

    char normalized_mode[16] = {0};
    normalize_mode_id(mode_item->valuestring, normalized_mode, sizeof(normalized_mode));
    if (!is_supported_mode_id(normalized_mode) || strcmp(mode_item->valuestring, normalized_mode) != 0) {
        cJSON_Delete(j);
        return send_error_response(req, 400, "invalid mode");
    }

    esp_err_t err = app_manager_apply_mode(normalized_mode);
    if (err != ESP_OK) {
        cJSON_Delete(j);
        return send_error_response(req, 500, "mode switch failed");
    }

    app_server_set_mode_state(normalized_mode);

    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "status", "ok");
    cJSON_AddStringToObject(r, "mode", normalized_mode);
    send_json_response(req, r);
    cJSON_Delete(r);
    cJSON_Delete(j);
    return ESP_OK;
}

static esp_err_t h_data_serve(httpd_req_t *req)
{
    const char *fp = req->uri + 6; /* Skip "/data/" */
    if (!*fp || strstr(fp, "..")) {
        return send_error_response(req, 404, "not found");
    }

    char decoded[PATH_MAX];
    if (!url_decode_component(fp, decoded, sizeof(decoded))) {
        return send_error_response(req, 404, "not found");
    }
    if (!decoded[0] || strstr(decoded, "..") || strchr(decoded, '/') || strchr(decoded, '\\')) {
        return send_error_response(req, 404, "not found");
    }

    char full[PATH_MAX];
    if (snprintf(full, sizeof(full), "%s/%s", BASE_PATH, decoded) >= (int)sizeof(full)) {
        return send_error_response(req, 404, "not found");
    }
    return send_file_response(req, full);
}

static esp_err_t h_photos_display(httpd_req_t *req)
{
    char buf[256];
    int len = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (len <= 0) return send_error_response(req, 400, "no body");
    buf[len] = 0;

    cJSON *j = cJSON_Parse(buf);
    if (!j) return send_error_response(req, 400, "bad json");

    cJSON *name_j = cJSON_GetObjectItem(j, "name");
    if (!cJSON_IsString(name_j) || !name_j->valuestring[0]) {
        cJSON_Delete(j);
        return send_error_response(req, 400, "name required");
    }
    const char *name = name_j->valuestring;

    /* Path traversal protection */
    if (strstr(name, "..") || strchr(name, '/') || strchr(name, '\\')) {
        cJSON_Delete(j);
        return send_error_response(req, 403, "invalid path");
    }

    /* Check whether the file exists under a short storage critical section. */
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", BASE_PATH, name);
    bool photo_found = false;
    {
        struct stat st;
        if (hal_storage_app_lock() != ESP_OK) {
            cJSON_Delete(j);
            return send_error_response(req, 503, "storage unavailable");
        }
        photo_found = (stat(path, &st) == 0 && S_ISREG(st.st_mode));
        hal_storage_app_unlock();
    }
    if (!photo_found) {
        cJSON_Delete(j);
        return send_error_response(req, 404, "not found");
    }

    /* Release storage before taking _album_mutex inside displayPhotoByPath(). */
    if (!photo_slideshow.displayPhotoByPath(path)) {
        cJSON_Delete(j);
        return send_error_response(req, 500, "Photo display failed");
    }

    strlcpy(g_dev_state.current_image, name, sizeof(g_dev_state.current_image));

    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "status", "ok");
    cJSON_AddStringToObject(r, "displaying", name);
    cJSON_Delete(j);
    send_json_response(req, r);
    cJSON_Delete(r);
    return ESP_OK;
}

static esp_err_t h_display_calibration(httpd_req_t *req)
{
    if (!papercolor_is_max()) {
        return send_error_response(req, 404, "not found");
    }
    const uint8_t *data = papercolor_calibration_data();
    if (!data) {
        return send_error_response(req, 404, "not found");
    }
    httpd_resp_set_type(req, "application/octet-stream");
    return httpd_resp_send(req, (const char *)data, DISPLAY_CALIBRATION_SIZE);
}

static esp_err_t h_device_status(httpd_req_t *req)
{
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "status", "ok");
    cJSON_AddBoolToObject(r, "refreshing", hal.runtime_refreshing);
    cJSON_AddStringToObject(r, "event", hal.runtime_event);
    cJSON_AddStringToObject(r, "error", hal.runtime_error);
    bool prompt_sound = true;
    hal.settingsLock();
    prompt_sound = hal.settings.prompt_sound;
    hal.settingsUnlock();
    cJSON_AddBoolToObject(r, "prompt_sound", prompt_sound);
    send_json_response(req, r);
    cJSON_Delete(r);
    return ESP_OK;
}

/* ==== Static files (SPA frontend) ==== */
static esp_err_t send_builtin_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
    httpd_resp_set_hdr(req, "Pragma", "no-cache");
    httpd_resp_set_hdr(req, "Expires", "0");
#if APP_ASSETS_USE_EMBEDDED
    size_t len = (size_t)(_binary_index_html_end - _binary_index_html_start);
    return httpd_resp_send(req, _binary_index_html_start, len);
#else
    return send_file_response(req, "/data/index.html");
#endif
}

static esp_err_t h_static_serve(httpd_req_t *req)
{
    const char *u = req->uri;
    if (strcmp(u, "/") == 0 || strcmp(u, "") == 0 || strcmp(u, "/index.html") == 0) {
        return send_builtin_index(req);
    }

    if (u[0] == '/') {
        u++;
    }

#if APP_ASSETS_USE_EMBEDDED
    return send_builtin_index(req);
#else
    char full[PATH_MAX];
    snprintf(full, sizeof(full), "%s/%s", BASE_PATH, u);
    struct stat st;
    if (hal_storage_app_lock() != ESP_OK) {
        return send_builtin_index(req);
    }
    bool static_found = (stat(full, &st) == 0 && S_ISREG(st.st_mode));
    esp_err_t err     = static_found ? send_file_locked(req, full) : ESP_FAIL;
    hal_storage_app_unlock();
    if (!static_found) {
        return send_builtin_index(req);
    }
    return err;
#endif
}

static esp_err_t h_system_reset(httpd_req_t *req)
{
    app_manager_factory_reset_machine();
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "status", "ok");
    send_json_response(req, r);
    cJSON_Delete(r);
    return ESP_OK;
}

static void dhcp_set_captiveportal_url(void)
{
    // get the IP of the access point to redirect to
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (!netif) {
        ESP_LOGW(TAG, "AP netif not ready, skip captive portal url");
        return;
    }

    esp_netif_ip_info_t ip_info;
    if (esp_netif_get_ip_info(netif, &ip_info) != ESP_OK) {
        ESP_LOGW(TAG, "AP netif not ready, skip captive portal url");
        return;
    }

    char ip_addr[16];
    inet_ntoa_r(ip_info.ip.addr, ip_addr, 16);
    ESP_LOGI(TAG, "Set up softAP with IP: %s", ip_addr);

    // turn the IP into a URI
    static char captiveportal_uri[32];
    assert(captiveportal_uri && "Failed to allocate captiveportal_uri");
    strcpy(captiveportal_uri, "http://");
    strcat(captiveportal_uri, ip_addr);

    // set the DHCP option 114
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_dhcps_stop(netif));
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_dhcps_option(netif, ESP_NETIF_OP_SET, ESP_NETIF_CAPTIVEPORTAL_URI,
                                                         captiveportal_uri, strlen(captiveportal_uri)));
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_dhcps_start(netif));
}

// HTTP Error (404) Handler - Redirects all requests to the root page
esp_err_t http_404_error_handler(httpd_req_t *req, httpd_err_code_t err)
{
    // Set status
    httpd_resp_set_status(req, "303 See Other");
    // Redirect to the "/" root directory
    httpd_resp_set_hdr(req, "Location", "/");
    // iOS requires content in the response to detect a captive portal, simply redirecting is not sufficient.
    httpd_resp_send(req, "Redirect to the captive portal", HTTPD_RESP_USE_STRLEN);

    // ESP_LOGI(TAG, "Redirecting to root");
    return ESP_OK;
}

/* ==== Route table ==== */
static const httpd_uri_t routes[] = {
    {"/api/modes", HTTP_GET, h_get_modes},
    {"/api/wifi/scan", HTTP_GET, h_wifi_scan},
    {"/api/wifi/config", HTTP_POST, h_wifi_config},
    {"/api/wifi/status", HTTP_GET, h_wifi_status},
    {"/api/device/ready", HTTP_GET, h_device_ready},
    {"/api/device/status", HTTP_GET, h_device_status},
    {"/api/wifi/disconnect", HTTP_POST, h_wifi_disconnect},
    {"/api/photos/list", HTTP_GET, h_photos_list},
    {"/api/photos/upload", HTTP_POST, h_photos_upload},
    {"/api/photos/delete", HTTP_DELETE, h_photos_delete},
    {"/api/storage", HTTP_GET, h_storage},
    {"/api/battery", HTTP_GET, h_battery},
    {"/api/mode/mode_1/config", HTTP_GET, h_mode_cfg_get},
    {"/api/mode/mode_1/config", HTTP_POST, h_mode_cfg_set},
    {"/api/mode/mode_2/config", HTTP_GET, h_mode2_cfg_get},
    {"/api/mode/mode_2/config", HTTP_POST, h_mode_cfg_set},
    {"/api/mode/switch", HTTP_POST, h_mode_switch},
    {"/api/display/calibration.bin", HTTP_GET, h_display_calibration},
    {"/data/*", HTTP_GET, h_data_serve},
    {"/api/photos/display", HTTP_POST, h_photos_display},
    {"/api/system/reset", HTTP_POST, h_system_reset},
    {"/", HTTP_GET, h_static_serve},

};

esp_err_t app_server_init(void)
{
    // Initialize device state from persisted settings
    strlcpy(g_dev_state.current_mode, hal.settings.current_mode, sizeof(g_dev_state.current_mode));
    if (hal.settings.current_mode[0]) {
        strlcpy(g_dev_state.requested_mode, hal.settings.current_mode, sizeof(g_dev_state.requested_mode));
    }

    /* WiFi events — additional listener, does not own the WiFi lifecycle. */
    WiFi.onEvent([](WiFiEvent ev, void *data) {
        switch (ev) {
            case WiFiEvent::STA_GOT_IP:
                ESP_LOGI(TAG, ">>> STA GOT IP");
                hal.statusEventSend(OPERATION_EVENT_STARTUP_SUCCESS);
                break;
            case WiFiEvent::AP_STA_CONNECTED:
                ESP_LOGI(TAG, ">>> AP: station connected");
                break;
            case WiFiEvent::AP_STA_DISCONNECTED:
                ESP_LOGI(TAG, ">>> AP: station leaved");
                break;
            default:
                break;
        }
    });

    esp_log_level_set("wifi", ESP_LOG_ERROR);
    esp_log_level_set("httpd", ESP_LOG_ERROR);
    esp_log_level_set("httpd_uri", ESP_LOG_ERROR);
    esp_log_level_set("httpd_txrx", ESP_LOG_ERROR);
    esp_log_level_set("httpd_parse", ESP_LOG_ERROR);
    esp_log_level_set("example_dns_redirect_server", ESP_LOG_ERROR);

    dhcp_set_captiveportal_url();

    /* HTTP server */
    httpd_config_t hc   = HTTPD_DEFAULT_CONFIG();
    hc.max_uri_handlers = 24;
    hc.stack_size       = 1024 * 20;
    hc.lru_purge_enable = true;
    hc.uri_match_fn     = httpd_uri_match_wildcard;
    hc.max_req_hdr_len  = 2048;
    hc.max_open_sockets = 13;
    hc.lru_purge_enable = true;
    esp_err_t err       = httpd_start(&g_srv, &hc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd start fail");
        return err;
    }

    for (unsigned i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        httpd_register_uri_handler(g_srv, &routes[i]);
    }
    httpd_register_err_handler(g_srv, HTTPD_404_NOT_FOUND, http_404_error_handler);

    /* Initialize mDNS once at boot so the device is reachable as
     * <device_name>.local on any active interface. Previously this only
     * ran inside the AP_STA_CONNECTED event handler, which meant mDNS was
     * only initialized when a station joined the device's softAP — so in
     * STA-only operation (or before any phone ever joined the AP)
     * <device_name>.local never resolved on the LAN. The mdns component
     * subscribes to netif up/down events itself; calling mdns_init() once
     * here is enough for both STA and AP traffic, and the hostname is
     * already re-applied on rename from h_wifi_config. */
    {
        esp_err_t merr = mdns_init();
        if (merr != ESP_OK) {
            ESP_LOGW(TAG, "mdns_init failed: %s", esp_err_to_name(merr));
        } else {
            char device_name[sizeof(hal.settings.device_name)] = {0};
            hal.settingsLock();
            cstring_copy(device_name, hal.settings.device_name, sizeof(device_name));
            hal.settingsUnlock();
            if (!device_name[0]) {
                cstring_copy(device_name, papercolor_default_device_name(), sizeof(device_name));
            }
            mdns_hostname_set(device_name);
            mdns_instance_name_set(papercolor_is_max() ? "PaperColor Max - Config Panel" : "PaperColor - Config Panel");
            /* Advertise an HTTP service so Bonjour-aware clients (Finder's
             * Network sidebar, dns-sd -B _http._tcp, etc.) discover the
             * device without needing to know its hostname. */
            mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
        }
    }

    /* ==== Captive Portal Handlers ==== */
    // Reference: https://github.com/espressif/esp-idf/tree/v5.5/examples/protocols/http_server/captive_portal

    // Start the DNS server that will redirect all queries to the softAP IP
    dns_server_config_t config = DNS_SERVER_CONFIG_SINGLE("*" /* all A queries */, "WIFI_AP_DEF" /* softAP netif ID */);
    start_dns_server(&config);

    ESP_LOGI(TAG, "papercolor server ready, %u routes", sizeof(routes) / sizeof(routes[0]));
    return ESP_OK;
}

esp_err_t app_server_stop(void)
{
    if (g_srv) {
        httpd_stop(g_srv);
        g_srv = NULL;
    }
    return ESP_OK;
}

void app_server_sync_mode(const char *mode_id)
{
    strlcpy(g_dev_state.current_mode, mode_id, sizeof(g_dev_state.current_mode));
    if (mode_id && mode_id[0]) {
        strlcpy(g_dev_state.requested_mode, mode_id, sizeof(g_dev_state.requested_mode));
    } else {
        g_dev_state.requested_mode[0] = 0;
    }
}

device_state_t app_server_get_state(void)
{
    device_state_t s = {};
    s.wifi_connected = WiFi.isConnected();
    if (s.wifi_connected) {
        std::string ip = WiFi.localIP();
        strlcpy(s.ip_address, ip.c_str(), sizeof(s.ip_address));
    }
    strlcpy(s.current_mode, g_dev_state.current_mode, sizeof(s.current_mode));
    strlcpy(s.requested_mode, g_dev_state.requested_mode, sizeof(s.requested_mode));
    strlcpy(s.current_image, g_dev_state.current_image, sizeof(s.current_image));
    strlcpy(s.connected_ssid, WiFi.SSID().c_str(), sizeof(s.connected_ssid));
    strlcpy(s.conn_err, g_dev_state.conn_err, sizeof(s.conn_err));
    return s;
}

mode1_config_t app_server_get_mode1_config(void)
{
    mode1_config_t c;
    strlcpy(c.orientation, papercolor::rotation_orientation_name(hal.settings.rotation), sizeof(c.orientation));
    c.auto_slideshow   = hal.settings.auto_slideshow;
    c.interval_minutes = hal.settings.interval_minutes;
    c.low_power_mode   = hal.settings.low_power_mode;
    return c;
}
