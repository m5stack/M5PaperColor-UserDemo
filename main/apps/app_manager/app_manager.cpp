/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "app_manager.h"
#include "hal/hal.h"
#include "hal/wifi/hal_wifi.h"
#include "hal/utils/audio/audio.h"
#include "hal/utils/audio/prompt_policy.h"
#include "apps/local_photo_slideshow/local_photo_slideshow.h"
#include "apps/ezdata_photo_push/ezdata_photo_push.h"
#include "apps/app_server/app_server.h"
#include "hal/ezdata/hal_ezdata.h"
#include "esp_log.h"
#include <esp_timer.h>
#include <esp_system.h>
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <M5Unified.h>
#include "qrcode.h"
#include "hal/utils/image/image_utils.h"
#include "hal/utils/image/png_yield.h"
#include "hal/storage/hal_storage.h"
#include "hal/papercolor_model.h"
#include "hal/papercolor_interval.h"
#include "max_gesture.h"
#include "classic_buttons.h"

#ifndef APP_ASSETS_USE_EMBEDDED
#define APP_ASSETS_USE_EMBEDDED 0
#endif

#if APP_ASSETS_USE_EMBEDDED
extern const uint8_t _binary_PaperColor_png_start[] asm("_binary_PaperColor_png_start");
extern const uint8_t _binary_PaperColor_png_end[] asm("_binary_PaperColor_png_end");
extern const uint8_t _binary_arrowClickToPowerOn_png_start[] asm("_binary_arrowClickToPowerOn_png_start");
extern const uint8_t _binary_arrowClickToPowerOn_png_end[] asm("_binary_arrowClickToPowerOn_png_end");
extern const uint8_t _binary_PowerOn_firmware_png_start[] asm("_binary_PowerOn_firmware_png_start");
extern const uint8_t _binary_PowerOn_firmware_png_end[] asm("_binary_PowerOn_firmware_png_end");
extern const uint8_t _binary_WiFiConfig_png_start[] asm("_binary_WiFiConfig_png_start");
extern const uint8_t _binary_WiFiConfig_png_end[] asm("_binary_WiFiConfig_png_end");
#endif

using namespace hal_wifi;

static const char* g_tag = "AppMgr";

// ---- Global objects ----
PhotoSlideshow photo_slideshow;
EzdataPhotoPush ezdata_photo_push;

// ---- Mode state ----
static AppMode g_current_mode     = APP_MODE_LOCAL;
static uint32_t g_btn_press_start = 0;
static bool g_btn_long_pressed    = false;

// ---- WiFi AP auto-off timer ----
static uint32_t g_ap_auto_off_timer     = 0;
static bool g_ap_auto_off_timer_running = false;

// ---- WiFi auto-reconnect ----
static uint32_t g_wifi_reconnect_last_try_ms         = 0;
static constexpr uint32_t WIFI_RECONNECT_INTERVAL_MS = 10000;
static bool g_wifi_reconnect_paused                  = false;
static uint32_t g_low_power_last_activity_ms         = 0;
static bool g_refresh_in_progress                    = false;
static uint32_t g_low_power_retry_after_ms           = 0;
static int g_low_power_failure_count                 = 0;

// ---- millis() ----
static inline uint32_t millis_()
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

papercolor::ClassicButtons papercolor::ClassicButtonState::poll()
{
    // C151: G1 rotates, G9 selects the previous image and G10 the next.
    const bool rotate_pressed = M5.BtnC.wasPressed();
    ClassicButtons current{M5.BtnC.wasClicked(), M5.BtnB.wasPressed(), M5.BtnA.wasPressed()};
    if (M5.BtnC.isPressed()) {
        if (!_tracking_rotate) _rotate_start_ms = millis_();
        _tracking_rotate = true;
    } else if (_tracking_rotate) {
        if (millis_() - _rotate_start_ms >= 5000) current.rotate_clicked = false;
        _tracking_rotate = false;
    }
    if (current.prev_pressed) audio::play_tone_from_midi(119, 0.08);
    if (current.next_pressed) audio::play_tone_from_midi(120, 0.08);
    if (rotate_pressed) audio::play_tone_from_midi(121, 0.08);

    const ClassicButtons events{current.rotate_clicked && !_last.rotate_clicked,
                                current.prev_pressed && !_last.prev_pressed,
                                current.next_pressed && !_last.next_pressed};
    _last = current;
    return events;
}

static SemaphoreHandle_t canvas_mutex()
{
    static SemaphoreHandle_t mutex = xSemaphoreCreateRecursiveMutex();
    return mutex;
}

void app_manager_canvas_lock()
{
    SemaphoreHandle_t mutex = canvas_mutex();
    if (mutex) xSemaphoreTakeRecursive(mutex, portMAX_DELAY);
}

void app_manager_canvas_unlock()
{
    SemaphoreHandle_t mutex = canvas_mutex();
    if (mutex) xSemaphoreGiveRecursive(mutex);
}

static bool mode_requires_sta(AppMode mode)
{
    return mode == APP_MODE_EZDATA;
}

static const char* get_product_name()
{
    return papercolor_is_max() ? "PaperColor Max" : "PaperColor";
}

static void get_ap_name(char* ap_name, size_t ap_name_size)
{
    uint8_t mac[6];
    hal.getDeviceMac(mac);
    const char* prefix = papercolor_is_max() ? "PaperColorMax" : "PaperColor";
    snprintf(ap_name, ap_name_size, "%s-%02X%02X%02X", prefix, mac[3], mac[4], mac[5]);
}

static esp_err_t ensure_apsta_started()
{
    if (WiFi.getMode() == WiFiMode::APSTA) {
        return ESP_OK;
    }

    char ap_name[32];
    get_ap_name(ap_name, sizeof(ap_name));

    esp_err_t err = WiFi.setMode(WiFiMode::APSTA);
    if (err != ESP_OK) {
        return err;
    }

    err = WiFi.softAP(ap_name, "", 6);
    if (err != ESP_OK) {
        return err;
    }

    ESP_LOGI(g_tag, "AP SSID: %s", ap_name);
    ESP_LOGI(g_tag, "AP IP : %s", WiFi.softAPIP().c_str());
    ESP_LOGI(g_tag, "AP MAC : %s", WiFi.macAddressAP().c_str());
    return ESP_OK;
}

static esp_err_t disconnect_sta_keep_ap_internal()
{
    g_wifi_reconnect_last_try_ms = 0;
    g_ap_auto_off_timer_running  = false;

    esp_err_t err = ensure_apsta_started();
    if (err != ESP_OK) {
        return err;
    }

    err = WiFi.disconnect();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_CONNECT) {
        return err;
    }

    return ESP_OK;
}

static esp_err_t ensure_sta_connected_if_needed(bool wait_for_connect)
{
    esp_err_t err = ensure_apsta_started();
    if (err != ESP_OK) {
        return err;
    }

    if (!mode_requires_sta(g_current_mode) || !hal.settings.wifi_ssid[0]) {
        return ESP_OK;
    }

    uint32_t timeout_ms = wait_for_connect ? 15000 : 0;
    err                 = WiFi.connect(hal.settings.wifi_ssid, hal.settings.wifi_password, timeout_ms);
    if (err == ESP_OK && wait_for_connect) {
        ESP_LOGI(g_tag, "STA IP : %s", WiFi.localIP().c_str());
    }
    return err;
}

// ---- Mode management ----
static void apply_current_mode_setting()
{
    cstring_copy(hal.settings.current_mode, mode_id_from_app_mode(g_current_mode), sizeof(hal.settings.current_mode));
    app_manager_set_current_mode(hal.settings.current_mode);
}

static void start_current_mode()
{
    if (g_current_mode == APP_MODE_NONE) {
        return;
    } else if (g_current_mode == APP_MODE_EZDATA) {
        ezdata_photo_push.init(
            papercolor::slideshow_interval_minutes(hal.settings.auto_slideshow, hal.settings.interval_minutes));
        ezdata_photo_push.start();
        ESP_LOGI(g_tag, "Started EZDATA mode");
    } else {
        photo_slideshow.start();
        ESP_LOGI(g_tag, "Started LOCAL mode");
    }
}

static bool low_power_auto_schedule_enabled()
{
    return papercolor::low_power_wake_schedule_active(hal.lowPowerModeEnabled(), hal.settings.auto_slideshow,
                                                      hal.settings.interval_minutes);
}

static bool prepare_next_low_power_wake()
{
    if (!low_power_auto_schedule_enabled()) {
        return false;
    }

    if (!hal.configureRtcWakePin()) {
        ESP_LOGW(g_tag, "Failed to configure RTC wake pin (uptime=%u ms)", (unsigned)millis_());
        return false;
    }
    if (!hal.scheduleNextWakeMinutes(hal.settings.interval_minutes)) {
        ESP_LOGW(g_tag, "Failed to schedule next RTC wake (interval=%d, uptime=%u ms)", hal.settings.interval_minutes,
                 (unsigned)millis_());
        return false;
    }
    return true;
}

static bool has_user_activity()
{
    return M5.BtnA.wasPressed() || M5.BtnA.wasClicked() || M5.BtnA.isPressed() || M5.BtnB.wasPressed() ||
           M5.BtnB.wasClicked() || M5.BtnB.isPressed() || M5.BtnC.wasPressed() || M5.BtnC.wasClicked() ||
           M5.BtnC.isPressed();
}

void app_manager_mark_activity(void)
{
    g_low_power_last_activity_ms = millis_();
}

void app_manager_set_refresh_in_progress(bool in_progress)
{
    g_refresh_in_progress = in_progress;
}

static bool should_idle_power_off_in_low_power_mode()
{
    if (!hal.lowPowerModeEnabled()) {
        g_low_power_last_activity_ms = 0;
        g_refresh_in_progress        = false;
        return false;
    }

    WiFiMode current_wifi_mode = WiFi.getMode();
    bool ap_active             = (current_wifi_mode == WiFiMode::APSTA || current_wifi_mode == WiFiMode::AP);
    bool has_ap_clients        = ap_active && (WiFi.softAPgetStationNum() > 0);
    const bool user_activity   = has_user_activity();
    if (has_ap_clients || user_activity) {
        app_manager_mark_activity();
        return false;
    }

    uint32_t now = millis_();
    if (g_low_power_last_activity_ms == 0) {
        g_low_power_last_activity_ms = now;
        return false;
    }

    return papercolor::low_power_idle_shutdown_due(true, false, false, g_refresh_in_progress, now,
                                                   g_low_power_last_activity_ms);
}

[[noreturn]] static void wait_for_power_loss_or_restart(const char* reason)
{
    const uint32_t start_ms = millis_();
    ESP_LOGW(g_tag, "Power-off committed (%s): waiting up to %u ms for hardware power loss (uptime=%u ms)", reason,
             (unsigned)papercolor::kPowerOffWaitTimeoutMs, (unsigned)start_ms);
    while ((uint32_t)(millis_() - start_ms) < papercolor::kPowerOffWaitTimeoutMs) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    ESP_LOGE(g_tag, "Power-off timeout after %u ms (%s): hardware still powered, restarting to recover (uptime=%u ms)",
             (unsigned)papercolor::kPowerOffWaitTimeoutMs, reason, (unsigned)millis_());
    esp_restart();
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static bool shutdown_after_low_power_cycle(const char* reason)
{
    const uint32_t start_ms = millis_();
    bool wake_ready         = false;
    if (low_power_auto_schedule_enabled()) {
        wake_ready = prepare_next_low_power_wake();
        if (!wake_ready) {
            ESP_LOGW(g_tag,
                     "Low-power shutdown postponed before commit: wake scheduling failed (reason=%s, uptime=%u ms)",
                     reason, (unsigned)start_ms);
        }
    } else {
        wake_ready = hal.cancelRtcWake();
        if (!wake_ready) {
            ESP_LOGW(g_tag,
                     "Low-power shutdown postponed before commit: clearing RTC wake failed (reason=%s, uptime=%u ms)",
                     reason, (unsigned)start_ms);
        }
    }
    if (!wake_ready) {
        return false;
    }

    hal.clearWakeFlags();
    vTaskDelay(pdMS_TO_TICKS(50));
    const bool off       = hal.powerOff();
    const bool committed = off || hal.powerOffIssued();
    ESP_LOGI(g_tag,
             "Low-power shutdown attempt: reason=%s auto=%d interval=%d poweroff_issued=%d committed=%d uptime=%u ms "
             "elapsed=%u ms",
             reason, hal.settings.auto_slideshow ? 1 : 0, hal.settings.interval_minutes, (int)off, (int)committed,
             (unsigned)start_ms, (unsigned)(millis_() - start_ms));
    if (!committed) {
        return false;
    }
    wait_for_power_loss_or_restart(reason);
    return true;
}

static bool run_rtc_wake_one_shot_cycle()
{
    if (!hal.isRtcWakeBoot() || !hal.lowPowerModeEnabled() || !hal.settings.auto_slideshow ||
        !papercolor::interval_minutes_valid(hal.settings.interval_minutes)) {
        return false;
    }

    ESP_LOGI(g_tag, "RTC wake low-power cycle start, mode=%s auto=%d interval=%d uptime=%u ms",
             mode_id_from_app_mode(g_current_mode), hal.settings.auto_slideshow ? 1 : 0, hal.settings.interval_minutes,
             (unsigned)millis_());
    if (!hal.captureWakeAnchor()) {
        ESP_LOGW(g_tag, "RTC wake anchor unavailable, scheduling will use current RTC minute");
    }

    if (g_current_mode == APP_MODE_LOCAL) {
        photo_slideshow.init("/data", 0);
        vTaskDelay(pdMS_TO_TICKS(1000));
        const uint32_t refresh_start = millis_();
        bool refreshed               = photo_slideshow.runOneShotRefresh();
        if (!refreshed) {
            ESP_LOGW(g_tag, "RTC one-shot local refresh did not display a photo");
        }
        ESP_LOGI(g_tag, "RTC one-shot local refresh done: ok=%d elapsed=%u ms uptime=%u ms", (int)refreshed,
                 (unsigned)(millis_() - refresh_start), (unsigned)millis_());
        const bool issued = shutdown_after_low_power_cycle("rtc_local");
        return issued;
    }

    if (g_current_mode == APP_MODE_EZDATA) {
        ezdata_photo_push.init(0);

        ESP_ERROR_CHECK(WiFi.begin());
        ESP_ERROR_CHECK(ensure_apsta_started());
        if (hal.settings.wifi_ssid[0]) {
            esp_err_t connect_err = ensure_sta_connected_if_needed(true);
            if (connect_err != ESP_OK) {
                ESP_LOGW(g_tag, "RTC one-shot STA connect failed: %s (uptime=%u ms)", esp_err_to_name(connect_err),
                         (unsigned)millis_());
                const bool issued = shutdown_after_low_power_cycle("rtc_ezdata_sta_fail");
                return issued;
            }
        }

        const uint32_t deadline = millis_() + 30000;
        while (millis_() < deadline) {
            hal.update();
            ezdata_photo_push.update();
            if (ezdata_is_connected() && ezdata_initial_query_completed()) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(100));
        }

        const uint32_t refresh_start = millis_();
        bool refreshed               = ezdata_photo_push.runOneShotRefresh();
        if (!refreshed) {
            ESP_LOGW(g_tag, "RTC one-shot ezdata refresh did not display a photo");
        }
        ESP_LOGI(g_tag, "RTC one-shot ezdata refresh done: ok=%d elapsed=%u ms uptime=%u ms", (int)refreshed,
                 (unsigned)(millis_() - refresh_start), (unsigned)millis_());
        const bool issued = shutdown_after_low_power_cycle("rtc_ezdata");
        return issued;
    }

    const bool issued = shutdown_after_low_power_cycle("rtc_none");
    return issued;
}

static void stop_current_mode()
{
    if (g_current_mode == APP_MODE_NONE) {
        return;
    } else if (g_current_mode == APP_MODE_EZDATA) {
        ezdata_photo_push.deinit();
    } else {
        photo_slideshow.stop();
    }
}

static void switch_app_mode(AppMode target_mode)
{
    if (g_current_mode == target_mode) return;

    // The mode change below starts an async STA connect from this task. Mark the
    // reconnect window first so the update loop cannot issue a duplicate connect.
    g_wifi_reconnect_last_try_ms = millis_();
    stop_current_mode();
    g_current_mode = target_mode;

    if (mode_requires_sta(g_current_mode)) {
        esp_err_t err = ensure_sta_connected_if_needed(false);
        if (err != ESP_OK) {
            ESP_LOGW(g_tag, "Failed to bring up STA for EZDATA mode: %s", esp_err_to_name(err));
        }
    } else {
        esp_err_t err = disconnect_sta_keep_ap_internal();
        if (err != ESP_OK) {
            ESP_LOGW(g_tag, "Failed to disconnect STA while switching to LOCAL mode: %s", esp_err_to_name(err));
        }
    }

    if (g_current_mode == APP_MODE_LOCAL) {
        photo_slideshow.init("/data", papercolor::slideshow_interval_minutes(hal.settings.auto_slideshow,
                                                                             hal.settings.interval_minutes));
    }

    start_current_mode();
    apply_current_mode_setting();
}

// ---- Pause WiFi auto-reconnect (used during scanning/provisioning) ----

void app_manager_pause_wifi_reconnect(void)
{
    g_wifi_reconnect_paused = true;
}

void app_manager_resume_wifi_reconnect(void)
{
    g_wifi_reconnect_paused = false;
}

esp_err_t app_manager_disconnect_sta_keep_ap(void)
{
    return disconnect_sta_keep_ap_internal();
}

// ---- Mode interface (web calls) ----
esp_err_t app_manager_apply_mode(const char* mode_id)
{
    AppMode target = app_mode_from_mode_id(mode_id);
    if (g_current_mode == target) {
        apply_current_mode_setting();
        return ESP_OK;
    }
    switch_app_mode(target);
    return ESP_OK;
}

esp_err_t app_manager_set_current_mode(const char* mode_id)
{
    char normalized[sizeof(hal.settings.current_mode)] = {0};
    normalize_mode_id(mode_id, normalized, sizeof(normalized));
    if (!is_supported_mode_id(normalized) || cstring_compare(mode_id, normalized) != 0) {
        return ESP_ERR_INVALID_ARG;
    }

    cstring_copy(hal.settings.current_mode, normalized, sizeof(hal.settings.current_mode));
    hal.settingsSave(SETTING_CURRENT_MODE);

    // also update app_server's copy
    app_server_sync_mode(normalized);

    return ESP_OK;
}

// ---- MAX guide PNG input ----
// Time-gated wrapper so IDLE can run during long PNG inflate/render without relying on
// file-size or read-count pacing.
using YieldingPngData = png_yield::PointerWrapper;

// ---- WiFi QR code display ----
static char s_wifi_qr_ssid[32] = {};

static void wifi_qrcode_display_cb(esp_qrcode_handle_t qrcode)
{
    int size = esp_qrcode_get_size(qrcode);

    if (papercolor_is_max()) {
        const int center_x  = 600;
        const int center_y  = 425;
        const int max_side  = 518;
        const int quiet_mod = 4;
        const int total_mod = size + quiet_mod * 2;
        int scale           = max_side / total_mod;
        if (scale < 1) scale = 1;
        const int qr_px    = scale * size;
        const int offset_x = center_x - qr_px / 2;
        const int offset_y = center_y - qr_px / 2;
        ESP_LOGD(g_tag, "MAX WiFi QR: modules=%d scale=%d qr=%d rect=%d,%d", size, scale, qr_px, offset_x, offset_y);
        for (int y = 0; y < size; y++) {
            for (int x = 0; x < size; x++) {
                if (esp_qrcode_get_module(qrcode, x, y)) {
                    hal.Canvas->fillRect(offset_x + x * scale, offset_y + y * scale, scale, scale, TFT_BLACK);
                }
            }
            if ((y & 7) == 7) vTaskDelay(1);
        }
        hal.statusEventSend(OPERATION_EVENT_REFRESH_START);
        bool ok = hal.pushCanvas();
        hal.statusEventSend(ok ? OPERATION_EVENT_REFRESH_COMPLETE : OPERATION_EVENT_FAILED);
        return;
    }

    int scale = 4;
    if (scale < 1) scale = 1;

    int qr_px    = scale * size;
    int offset_x = 196 - qr_px / 2;
    int offset_y = 100 - qr_px / 2;

    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            if (esp_qrcode_get_module(qrcode, x, y)) {
                hal.Canvas->fillRect(offset_x + x * scale, offset_y + y * scale, scale, scale, TFT_BLACK);
            }
        }
    }

    hal.statusEventSend(OPERATION_EVENT_REFRESH_START);
    bool ok = hal.pushCanvas();
    hal.statusEventSend(ok ? OPERATION_EVENT_REFRESH_COMPLETE : OPERATION_EVENT_FAILED);
}

static void show_wifi_config_qrcode(const char* ap_ssid)
{
    bool is_max           = papercolor_is_max();
    uint8_t prev_rotation = hal.Canvas->getRotation();
    hal.Canvas->setRotation(1);
    snprintf(s_wifi_qr_ssid, sizeof(s_wifi_qr_ssid), "%s", ap_ssid);

    int img_w = 0;
    int img_h = 0;
    int scr_w = hal.Canvas->width();
    int scr_h = hal.Canvas->height();
    ESP_LOGD(g_tag, "show_wifi_config_qrcode: max=%d canvas=%dx%d rot=%d prev_rot=%d ssid=%s", (int)is_max, scr_w,
             scr_h, (int)hal.Canvas->getRotation(), (int)prev_rotation, ap_ssid);

    M5.Display.setEpdMode(epd_mode_t::epd_quality);

    if (is_max) {
        hal.Canvas->fillScreen(TFT_WHITE);
#if APP_ASSETS_USE_EMBEDDED
        const uint8_t* bg_data = _binary_WiFiConfig_png_start;
        size_t bg_len          = (size_t)(_binary_WiFiConfig_png_end - _binary_WiFiConfig_png_start);
        if (get_image_size_from_memory(bg_data, bg_len, &img_w, &img_h, ".png")) {
            float s = 1.0f;
            if (img_w != scr_w || img_h != scr_h) {
                s = std::min((float)scr_w / img_w, (float)scr_h / img_h);
            }
            int draw_x = (scr_w - (int)(img_w * s)) / 2;
            int draw_y = (scr_h - (int)(img_h * s)) / 2;
            ESP_LOGD(g_tag, "MAX WiFi config base: img=%dx%d canvas=%dx%d scale=%.3f at=%d,%d", img_w, img_h, scr_w,
                     scr_h, s, draw_x, draw_y);
            YieldingPngData png_data(bg_data, (uint32_t)bg_len);
            hal.Canvas->drawPng(&png_data, draw_x, draw_y, 0, 0, 0, 0, s, s);
        } else {
            ESP_LOGW(g_tag, "MAX WiFi config base decode header failed");
        }
#endif
        hal.Canvas->fillRect(341, 166, 518, 518, TFT_WHITE);
        hal.Canvas->setTextColor(TFT_BLACK, TFT_WHITE);
        hal.Canvas->setFont(&fonts::DejaVu40);
        hal.Canvas->setTextSize(1.0f);
        int text_w       = hal.Canvas->textWidth(s_wifi_qr_ssid, &fonts::DejaVu40);
        float ssid_scale = 1.0f;
        if (text_w > 500 && text_w > 0) ssid_scale = 500.0f / (float)text_w;
        hal.Canvas->setTextSize(ssid_scale);
        // DejaVu40 main glyph ink spans yOffset -29..0 around the baseline (visual center -14.5 px).
        // Static "SSID" label ink rows 735..766 -> visual center 750.5. Keep that center at
        // any shrink scale by anchoring baseline_center at 750.5 + 14.5 * scale.
        const int ssid_baseline_y = static_cast<int>(750.5f + 14.5f * ssid_scale + 0.5f);
        hal.Canvas->setTextDatum(baseline_center);
        hal.Canvas->drawString(s_wifi_qr_ssid, 670, ssid_baseline_y);
        hal.Canvas->setTextSize(1.0f);
        ESP_LOGD(g_tag, "MAX SSID draw: '%s' width=%d scale=%.3f baseline_y=%d", s_wifi_qr_ssid, text_w, ssid_scale,
                 ssid_baseline_y);
    } else {
#if APP_ASSETS_USE_EMBEDDED
        const uint8_t* bg_data = _binary_PaperColor_png_start;
        size_t bg_len          = (size_t)(_binary_PaperColor_png_end - _binary_PaperColor_png_start);
        if (get_image_size_from_memory(bg_data, bg_len, &img_w, &img_h, ".png")) {
            float s    = std::min((float)scr_w / img_w, (float)scr_h / img_h);
            int draw_x = (scr_w - (int)(img_w * s)) / 2;
            int draw_y = (scr_h - (int)(img_h * s)) / 2;
            hal.Canvas->fillScreen(TFT_WHITE);
            YieldingPngData png_data(bg_data, bg_len);
            hal.Canvas->drawPng(&png_data, draw_x, draw_y, 0, 0, 0, 0, s, s);
        } else {
            hal.Canvas->fillScreen(TFT_WHITE);
        }
#else
        const char* bg_path = "/data/PaperColor.png";
        hal.Canvas->fillScreen(TFT_WHITE);
        if (hal_storage_app_lock() == ESP_OK) {
            if (get_image_size_from_file(bg_path, &img_w, &img_h)) {
                float s    = std::min((float)scr_w / img_w, (float)scr_h / img_h);
                int draw_x = (scr_w - (int)(img_w * s)) / 2;
                int draw_y = (scr_h - (int)(img_h * s)) / 2;
                png_yield::FileWrapper png(bg_path);
                if (png.ready()) {
                    hal.Canvas->drawPng(&png, draw_x, draw_y, 0, 0, 0, 0, s, s);
                }
            }
            hal_storage_app_unlock();
        } else {
            ESP_LOGW(TAG, "Failed to acquire storage for background");
        }
#endif

        // Clear the QR code area
        hal.Canvas->fillRect(142, 46, 108, 108, TFT_WHITE);
    }

    // Generate WiFi QR code
    char wifi_url[128];
    snprintf(wifi_url, sizeof(wifi_url), "WIFI:S:%s;T:nopass;;", ap_ssid);

    esp_qrcode_config_t cfg = ESP_QRCODE_CONFIG_DEFAULT();
    cfg.display_func        = wifi_qrcode_display_cb;
    cfg.max_qrcode_version  = 10;
    cfg.qrcode_ecc_level    = ESP_QRCODE_ECC_LOW;

    esp_err_t ret = esp_qrcode_generate(&cfg, wifi_url);
    if (ret != ESP_OK) {
        ESP_LOGE(g_tag, "WiFi QRCode failed: %d", ret);
    }
    M5.Display.setEpdMode(epd_mode_t::epd_quality);
    hal.Canvas->setRotation(prev_rotation);
}

bool display_boot_guide_image()
{
#if APP_ASSETS_USE_EMBEDDED
    if (papercolor_is_max()) {
        const uint8_t prev_rotation = hal.Canvas->getRotation();
        hal.Canvas->setRotation(1);
        const int scr_w = hal.Canvas->width();
        const int scr_h = hal.Canvas->height();
        int img_w = 0, img_h = 0;
        const uint8_t* data = _binary_PowerOn_firmware_png_start;
        size_t len          = (size_t)(_binary_PowerOn_firmware_png_end - _binary_PowerOn_firmware_png_start);
        hal.Canvas->fillScreen(TFT_WHITE);
        bool decoded = false;
        if (get_image_size_from_memory(data, len, &img_w, &img_h, ".png")) {
            float s = 1.0f;
            if (img_w != scr_w || img_h != scr_h) {
                s = std::min((float)scr_w / img_w, (float)scr_h / img_h);
            }
            const int draw_x = (scr_w - (int)(img_w * s)) / 2;
            const int draw_y = (scr_h - (int)(img_h * s)) / 2;
            ESP_LOGD(g_tag, "MAX boot guide image: img=%dx%d canvas=%dx%d scale=%.3f at=%d,%d", img_w, img_h, scr_w,
                     scr_h, s, draw_x, draw_y);
            YieldingPngData png_data(data, (uint32_t)len);
            decoded = hal.Canvas->drawPng(&png_data, draw_x, draw_y, 0, 0, 0, 0, s, s);
        } else {
            ESP_LOGW(g_tag, "MAX boot guide decode header failed, len=%u", (unsigned)len);
        }
        if (!decoded) {
            hal.Canvas->setRotation(prev_rotation);
            hal.statusEventSend(OPERATION_EVENT_ERROR_IMAGE_READ);
            return false;
        }
        hal.statusEventSend(OPERATION_EVENT_REFRESH_START);
        bool ok = hal.pushCanvas();
        hal.statusEventSend(ok ? OPERATION_EVENT_REFRESH_COMPLETE : OPERATION_EVENT_FAILED);
        hal.Canvas->setRotation(prev_rotation);
        ESP_LOGD(g_tag, "MAX boot guide present: ok=%d", (int)ok);
        return ok;
    }
#endif
    int img_w = 0;
    int img_h = 0;
    int scr_w = hal.Canvas->width();
    int scr_h = hal.Canvas->height();

#if APP_ASSETS_USE_EMBEDDED
    const uint8_t* data = _binary_arrowClickToPowerOn_png_start;
    size_t len          = (size_t)(_binary_arrowClickToPowerOn_png_end - _binary_arrowClickToPowerOn_png_start);
    if (get_image_size_from_memory(data, len, &img_w, &img_h, ".png")) {
        float s    = std::min((float)scr_w / img_w, (float)scr_h / img_h);
        int draw_x = (scr_w - (int)(img_w * s)) / 2;
        int draw_y = (scr_h - (int)(img_h * s)) / 2;
        ESP_LOGD(g_tag, "Boot guide image: embedded len=%u img=%dx%d canvas=%dx%d rot=%d scale=%.3f at=%d,%d",
                 (unsigned)len, img_w, img_h, scr_w, scr_h, (int)hal.Canvas->getRotation(), s, draw_x, draw_y);
        hal.Canvas->fillScreen(TFT_WHITE);
        YieldingPngData png_data(data, len);
        if (!hal.Canvas->drawPng(&png_data, draw_x, draw_y, 0, 0, 0, 0, s, s)) {
            hal.statusEventSend(OPERATION_EVENT_ERROR_IMAGE_READ);
            return false;
        }
    } else {
        ESP_LOGW(g_tag, "Boot guide image decode header failed, len=%u", (unsigned)len);
        hal.statusEventSend(OPERATION_EVENT_ERROR_IMAGE_READ);
        return false;
    }
#else
    ESP_LOGI(g_tag, "Boot guide image: embedded disabled, white canvas %dx%d", scr_w, scr_h);
    hal.Canvas->fillScreen(TFT_WHITE);
#endif

    hal.Canvas->setTextColor(RED);
    hal.Canvas->setFont(&fonts::efontJA_24_b);
    if (papercolor_is_max()) {
        hal.Canvas->setTextDatum(middle_center);
        hal.Canvas->drawString("Press to ON", scr_w / 2, scr_h - 80);
    } else {
        hal.Canvas->setTextDatum(middle_left);
        hal.Canvas->drawString("Press to ON", 100, 540);
    }

    hal.statusEventSend(OPERATION_EVENT_REFRESH_START);
    bool ok = hal.pushCanvas();
    hal.statusEventSend(ok ? OPERATION_EVENT_REFRESH_COMPLETE : OPERATION_EVENT_FAILED);
    ESP_LOGD(g_tag, "Boot guide present: ok=%d", (int)ok);
    return ok;
}

void app_manager_factory_reset_machine()
{
    ESP_LOGI(g_tag, "Factory reset: restoring defaults");

    stop_current_mode();

    hal.settingsLock();
    memset(&hal.settings, 0, sizeof(hal.settings));
    hal.settings.rotation         = 1;
    hal.settings.auto_slideshow   = false;
    hal.settings.interval_minutes = 60;
    hal.settings.boot_sound       = true;
    hal.settings.prompt_sound     = true;
    hal.settings.low_power_mode   = false;
    cstring_copy(hal.settings.device_name, papercolor_default_device_name(), sizeof(hal.settings.device_name));
    hal.settingsUnlock();

    hal.settingsSave(SETTING_WIFI_SSID);
    hal.settingsSave(SETTING_WIFI_PASSWORD);
    hal.settingsSave(SETTING_ROTATION);
    hal.settingsSave(SETTING_AUTO_SLIDESHOW);
    hal.settingsSave(SETTING_INTERVAL);
    hal.settingsSave(SETTING_CURRENT_MODE);
    hal.settingsSave(SETTING_BOOT_SOUND);
    hal.settingsSave(SETTING_PROMPT_SOUND);
    hal.settingsSave(SETTING_DEVICE_NAME);
    hal.settingsSave(SETTING_LOW_POWER_MODE);

    g_current_mode = APP_MODE_NONE;
    app_server_sync_mode("");
    hal.Canvas->setRotation(1);
    display_boot_guide_image();

    vTaskDelay(pdMS_TO_TICKS(500));
    hal.powerOff();
    wait_for_power_loss_or_restart("factory_reset");
}

// ---- MAX A/B non-blocking gesture task ----
enum MaxActionType : uint8_t {
    MAX_ACTION_PREV = 0,
    MAX_ACTION_NEXT,
    MAX_ACTION_ROTATE_CCW,
    MAX_ACTION_ROTATE_CW,
    MAX_ACTION_LONG_PRESS,
};

struct MaxActionItem {
    uint8_t type;
    uint32_t timestamp_ms;
};

static QueueHandle_t s_max_action_queue = nullptr;
static max_gesture::StateMachine s_max_gesture;
static char s_max_ap_name[32] = {};

static void max_gesture_prev(uint32_t ts)
{
    if (g_current_mode == APP_MODE_EZDATA) {
        ezdata_photo_push.prev(ts);
    } else if (g_current_mode == APP_MODE_LOCAL) {
        photo_slideshow.prev(ts);
    }
}

static void max_gesture_next(uint32_t ts)
{
    if (g_current_mode == APP_MODE_EZDATA) {
        ezdata_photo_push.next(ts);
    } else if (g_current_mode == APP_MODE_LOCAL) {
        photo_slideshow.next(ts);
    }
}

static void max_gesture_rotate(int delta, uint32_t ts)
{
    if (g_current_mode == APP_MODE_EZDATA) {
        ezdata_photo_push.rotateBy(delta, ts);
    } else if (g_current_mode == APP_MODE_LOCAL) {
        photo_slideshow.rotateBy(delta, ts);
    }
}

static void max_gesture_long_press_action()
{
    app_manager_mark_activity();
    // Wait in app_mgr so max_btn can keep sampling while the long tone plays.
    if (M5.Speaker.isPlaying()) {
        const uint32_t start_ms = millis_();
        while (M5.Speaker.isPlaying() && millis_() - start_ms < 750u) {
            vTaskDelay(1);
        }
        // isPlaying() clears before the last I2S buffers drain (8 x 256 frames at 48 kHz).
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (!s_max_ap_name[0]) get_ap_name(s_max_ap_name, sizeof(s_max_ap_name));
    esp_err_t err = ensure_apsta_started();
    if (err != ESP_OK) {
        ESP_LOGW(g_tag, "Failed to ensure AP on long press: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(g_tag, "AP + WiFi config QR opened by 5s long press");
    show_wifi_config_qrcode(s_max_ap_name);
}

static void max_button_task(void* param)
{
    (void)param;
    while (1) {
        if (hal.powerOffBusy()) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        const uint32_t now         = millis_();
        const bool a               = (gpio_get_level(GPIO_NUM_9) == 0);
        const bool b               = (gpio_get_level(GPIO_NUM_3) == 0);
        max_gesture::Events events = s_max_gesture.update(now, a, b);
        for (uint8_t i = 0; i < events.count; ++i) {
            const max_gesture::Event& ev = events.items[i];
            switch (ev.type) {
                case max_gesture::EventType::ShortTone:
                    hal.playPromptSound(audio::PromptSound::ButtonShort);
                    app_manager_mark_activity();
                    break;
                case max_gesture::EventType::LongTone:
                    hal.playPromptSound(audio::PromptSound::LongHigh);
                    app_manager_mark_activity();
                    break;
                case max_gesture::EventType::Prev:
                case max_gesture::EventType::Next:
                case max_gesture::EventType::RotateCcw:
                case max_gesture::EventType::RotateCw:
                case max_gesture::EventType::LongPressA:
                case max_gesture::EventType::LongPressB: {
                    uint8_t action = MAX_ACTION_LONG_PRESS;
                    if (ev.type == max_gesture::EventType::Prev)
                        action = MAX_ACTION_PREV;
                    else if (ev.type == max_gesture::EventType::Next)
                        action = MAX_ACTION_NEXT;
                    else if (ev.type == max_gesture::EventType::RotateCcw)
                        action = MAX_ACTION_ROTATE_CCW;
                    else if (ev.type == max_gesture::EventType::RotateCw)
                        action = MAX_ACTION_ROTATE_CW;
                    const MaxActionItem item{action, ev.timestamp_ms};
                    if (s_max_action_queue) {
                        xQueueSend(s_max_action_queue, &item, 0);
                    }
                    app_manager_mark_activity();
                    break;
                }
            }
        }
        const TickType_t poll_delay = pdMS_TO_TICKS(5);
        vTaskDelay(poll_delay > 0 ? poll_delay : 1);
    }
}

static void process_max_actions()
{
    if (!s_max_action_queue) return;
    MaxActionItem item;
    while (xQueueReceive(s_max_action_queue, &item, 0) == pdTRUE) {
        switch (item.type) {
            case MAX_ACTION_PREV:
                max_gesture_prev(item.timestamp_ms);
                break;
            case MAX_ACTION_NEXT:
                max_gesture_next(item.timestamp_ms);
                break;
            case MAX_ACTION_ROTATE_CCW:
                max_gesture_rotate(-1, item.timestamp_ms);
                break;
            case MAX_ACTION_ROTATE_CW:
                max_gesture_rotate(1, item.timestamp_ms);
                break;
            case MAX_ACTION_LONG_PRESS:
                max_gesture_long_press_action();
                break;
        }
    }
}

// ---- Main event loop ----
static void app_task(void* param)
{
    static uint32_t s_led_blink_timer    = 0;
    static bool s_led_state              = false;
    static uint32_t s_auto_off_cancel_ms = 0;
    static bool s_auto_off_cancel_ok     = false;

    // Generate AP name once (based on MAC)
    char ap_name[32];
    get_ap_name(ap_name, sizeof(ap_name));

    while (1) {
        hal.update();

        // Clear stale RTC alarm and PM1 RTC wake whenever low-power scheduled wake is not active
        // (including low-power off with Auto on). Retry failures with backoff; keep the power key.
        if (!low_power_auto_schedule_enabled()) {
            const uint32_t now = millis_();
            if (!s_auto_off_cancel_ok &&
                (s_auto_off_cancel_ms == 0 || now - s_auto_off_cancel_ms >= papercolor::kLowPowerBackoffBaseMs)) {
                s_auto_off_cancel_ms = now;
                s_auto_off_cancel_ok = hal.cancelRtcWake();
                if (s_auto_off_cancel_ok) {
                    ESP_LOGI(g_tag,
                             "RTC wake inactive (low_power=%d auto=%d): old RTC alarm and PM1 RTC wake cleared, "
                             "power key kept (uptime=%u ms)",
                             hal.settings.low_power_mode ? 1 : 0, hal.settings.auto_slideshow ? 1 : 0, (unsigned)now);
                } else {
                    ESP_LOGW(g_tag, "RTC wake inactive: clearing RTC wake failed, retry in %u ms (uptime=%u ms)",
                             (unsigned)papercolor::kLowPowerBackoffBaseMs, (unsigned)now);
                }
            }
        } else {
            s_auto_off_cancel_ok = false;
            s_auto_off_cancel_ms = 0;
        }

        const bool idle_due   = should_idle_power_off_in_low_power_mode();
        const uint32_t now_ms = millis_();
        const bool retry_waiting =
            g_low_power_retry_after_ms != 0 && (int32_t)(now_ms - g_low_power_retry_after_ms) < 0;
        if (!idle_due) {
            if (g_low_power_failure_count != 0 || g_low_power_retry_after_ms != 0) {
                ESP_LOGI(g_tag, "Low-power shutdown timer reset by activity/refresh/client (uptime=%u ms)",
                         (unsigned)now_ms);
            }
            g_low_power_failure_count  = 0;
            g_low_power_retry_after_ms = 0;
        } else if (!retry_waiting) {
            ESP_LOGI(g_tag, "Low-power idle timeout reached: auto=%d interval=%d uptime=%u ms",
                     hal.settings.auto_slideshow ? 1 : 0, hal.settings.interval_minutes, (unsigned)now_ms);
            if (hal.powerOffIssued()) {
                wait_for_power_loss_or_restart("idle_timeout_already_issued");
            }
            const bool issued = shutdown_after_low_power_cycle("idle_timeout");
            if (issued || hal.powerOffIssued()) {
                wait_for_power_loss_or_restart("idle_timeout_committed");
            }
            // Only failures before power-off commit reach here and are eligible for backoff retry.
            ++g_low_power_failure_count;
            const uint32_t backoff     = papercolor::low_power_retry_backoff_ms(g_low_power_failure_count);
            g_low_power_retry_after_ms = millis_() + backoff;
            ESP_LOGW(g_tag, "Low-power shutdown failed before commit (failures=%d, retry in %u ms, uptime=%u ms)",
                     g_low_power_failure_count, (unsigned)backoff, (unsigned)millis_());
        }

        // ==================== Button handling ====================
        if (papercolor_is_max()) {
            process_max_actions();
        } else {
            bool btn_a = M5.BtnC.isPressed();  // PaperColor classic: G1 = BtnC = rotate / 5s long press
            if (btn_a && g_btn_press_start == 0) {
                g_btn_press_start  = millis_();
                g_btn_long_pressed = false;
                s_led_blink_timer  = millis_();
                s_led_state        = false;
            }

            if (!btn_a) {
                if (g_btn_press_start != 0 && !g_btn_long_pressed) {
                    M5.Led.setAllColor(0, 0, 0);
                    M5.Led.display();
                }
                g_btn_press_start  = 0;
                g_btn_long_pressed = false;
            }

            if (btn_a && !g_btn_long_pressed) {
                // White LED blink every 200 ms
                if (millis_() - s_led_blink_timer >= 200) {
                    s_led_blink_timer = millis_();
                    s_led_state       = !s_led_state;
                    if (s_led_state) {
                        M5.Led.setBrightness(100);
                        M5.Led.setAllColor(255, 255, 255);
                    } else {
                        M5.Led.setAllColor(0, 0, 0);
                    }
                    M5.Led.display();
                }

                // Long press for 5s: enable WiFi AP
                if (millis_() - g_btn_press_start >= 5000) {
                    g_btn_long_pressed = true;

                    // Green light confirmation
                    M5.Led.setAllColor(0, 255, 0);
                    M5.Led.display();

                    // Prompt tone
                    audio::play_tone_from_midi(100, 0.08);
                    vTaskDelay(pdMS_TO_TICKS(80));
                    audio::play_tone_from_midi(119, 0.08);

                    vTaskDelay(pdMS_TO_TICKS(500));
                    M5.Led.setAllColor(0, 0, 0);
                    M5.Led.display();

                    // Enable AP
                    esp_err_t err = ensure_apsta_started();
                    if (err != ESP_OK) {
                        ESP_LOGW(g_tag, "Failed to re-enable AP by long press: %s", esp_err_to_name(err));
                    } else {
                        ESP_LOGI(g_tag, "AP re-enabled by long press");
                        show_wifi_config_qrcode(ap_name);
                    }
                }
            }
        }

        // ==================== WiFi AP auto-off ====================
#if WIFI_AP_AUTO_OFF_ENABLE
        {
            WiFiMode current_wifi_mode = WiFi.getMode();
            bool ap_active             = (current_wifi_mode == WiFiMode::APSTA || current_wifi_mode == WiFiMode::AP);
            bool sta_connected         = WiFi.isConnected();
            bool has_ap_clients        = WiFi.softAPgetStationNum() > 0;

            if (ap_active && !has_ap_clients && sta_connected) {
                if (!g_ap_auto_off_timer_running) {
                    g_ap_auto_off_timer         = millis_();
                    g_ap_auto_off_timer_running = true;
                    ESP_LOGI(g_tag, "AP auto-off timer started (%d min)", WIFI_AP_AUTO_OFF_TIMEOUT_MIN);
                }

                uint32_t elapsed_ms = millis_() - g_ap_auto_off_timer;
                uint32_t timeout_ms = (uint32_t)WIFI_AP_AUTO_OFF_TIMEOUT_MIN * 60000UL;
                if (elapsed_ms >= timeout_ms) {
                    WiFi.softAPdisconnect();
                    g_ap_auto_off_timer_running = false;
                    ESP_LOGI(g_tag, "AP auto-off: closed after %d min", WIFI_AP_AUTO_OFF_TIMEOUT_MIN);
                }
            } else {
                g_ap_auto_off_timer_running = false;
            }
        }
#endif

        // ==================== WiFi status LED refresh + auto-reconnect ====================
        {
            static uint32_t s_last_wifi_check = 0;
            if (millis_() - s_last_wifi_check >= 3000) {
                s_last_wifi_check = millis_();
                if (mode_requires_sta(g_current_mode) && hal.settings.wifi_ssid[0] && !WiFi.isConnected()) {
                    hal.statusEventSend(OPERATION_EVENT_WAITING_WIFI);
                }
            }

            if (mode_requires_sta(g_current_mode) && hal.settings.wifi_ssid[0] && !WiFi.isConnected() &&
                !g_wifi_reconnect_paused) {
                uint32_t now = millis_();
                if (g_wifi_reconnect_last_try_ms == 0 ||
                    now - g_wifi_reconnect_last_try_ms >= WIFI_RECONNECT_INTERVAL_MS) {
                    g_wifi_reconnect_last_try_ms = now;
                    ESP_LOGI(g_tag, "WiFi disconnected, retrying STA connect to %s", hal.settings.wifi_ssid);
                    WiFi.connect(hal.settings.wifi_ssid, hal.settings.wifi_password, 0);
                }
            } else {
                g_wifi_reconnect_last_try_ms = 0;
            }
        }

        // ==================== Dual-mode update ====================
        AppMode active = g_current_mode;
        if (active != APP_MODE_NONE) {
            photo_slideshow.update();
        }

        if (active == APP_MODE_EZDATA && g_current_mode == APP_MODE_EZDATA) {
            ezdata_photo_push.update();
        }

        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

// ---- Startup ----
esp_err_t app_manager_start()
{
    ESP_LOGI(g_tag, "Product: %s", get_product_name());
    ESP_LOGI(g_tag, "Software version: V%s", APP_SW_VERSION);

    // ── First boot guide image ──
    nvs_handle_t h;
    uint8_t first_boot_done = 0;
    if (nvs_open("papercolor", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "first_boot_done", &first_boot_done);
        nvs_close(h);
    }

    ESP_LOGI(g_tag, "first_boot_done=%u current_mode='%s' rotation=%d", (unsigned)first_boot_done,
             hal.settings.current_mode, (int)hal.settings.rotation);
    if (!first_boot_done) {
        ESP_LOGI(g_tag, "Show the factory boot guide image at first boot.");
        bool guide_ok = display_boot_guide_image();
        ESP_LOGI(g_tag, "First boot guide display result: %d", (int)guide_ok);

        struct tm factory_tm = {};
        factory_tm.tm_year   = 2026 - 1900;
        factory_tm.tm_mon    = 0;
        factory_tm.tm_mday   = 1;
        factory_tm.tm_hour   = 0;
        factory_tm.tm_min    = 0;
        factory_tm.tm_sec    = 0;
        mktime(&factory_tm);
        M5.Rtc.setDateTime(&factory_tm);

        if (guide_ok) {
            if (nvs_open("papercolor", NVS_READWRITE, &h) == ESP_OK) {
                nvs_set_u8(h, "first_boot_done", 1);
                nvs_commit(h);
                nvs_close(h);
            }
        } else {
            ESP_LOGW(g_tag, "Boot guide not committed, retry on next boot");
        }

        hal.powerOff();
        wait_for_power_loss_or_restart("first_boot_guide");
    }

    g_current_mode = app_mode_from_mode_id(hal.settings.current_mode);

    if (run_rtc_wake_one_shot_cycle()) {
        return ESP_OK;
    }

    if (papercolor_is_max() && !s_max_action_queue) {
        s_max_action_queue = xQueueCreate(32, sizeof(MaxActionItem));
        s_max_gesture.reset();
        get_ap_name(s_max_ap_name, sizeof(s_max_ap_name));
        if (s_max_action_queue) {
            xTaskCreate(max_button_task, "max_btn", 4096, nullptr, 6, nullptr);
        }
    }

    if (g_current_mode == APP_MODE_LOCAL) {
        photo_slideshow.init("/data", papercolor::slideshow_interval_minutes(hal.settings.auto_slideshow,
                                                                             hal.settings.interval_minutes));
    }

    ESP_ERROR_CHECK(WiFi.begin());
    ESP_ERROR_CHECK(ensure_apsta_started());
    if (mode_requires_sta(g_current_mode) && hal.settings.wifi_ssid[0]) {
        esp_err_t connect_err                        = ensure_sta_connected_if_needed(true);
        const papercolor::BootWifiPrompt boot_prompt = papercolor::boot_wifi_prompt(
            mode_requires_sta(g_current_mode), hal.settings.wifi_ssid[0] != 0, connect_err == ESP_OK);
        if (boot_prompt == papercolor::BootWifiPrompt::Success) {
            hal.playPromptSound(audio::PromptSound::WifiSuccess);
        } else if (boot_prompt == papercolor::BootWifiPrompt::Fail) {
            hal.playPromptSound(audio::PromptSound::WifiFail);
        }
        if (connect_err != ESP_OK) {
            ESP_LOGW(g_tag, "Initial STA connect failed: %s", esp_err_to_name(connect_err));
            hal.statusEventSend(OPERATION_EVENT_WAITING_WIFI);
        }
    }

    // Determine whether to show the AP connection QR code
    bool need_qrcode = false;
    if (g_current_mode == APP_MODE_LOCAL) {
        need_qrcode = false;
    } else if (g_current_mode == APP_MODE_NONE) {
        // Factory default: no mode selected, show the QR code to guide setup
        need_qrcode = true;
    } else if (!hal.settings.wifi_ssid[0]) {
        // Mode selected but WiFi is not configured
        need_qrcode = true;
    } else if (mode_requires_sta(g_current_mode) && !WiFi.isConnected()) {
        // WiFi is configured but connection failed
        hal.statusEventSend(OPERATION_EVENT_WAITING_WIFI);
        need_qrcode = true;
    }

    if (need_qrcode) {
        ESP_LOGI(g_tag, "Need WiFi QR (non-first-boot empty/unconfigured branch): mode=%s ssid_set=%d sta=%d",
                 mode_id_from_app_mode(g_current_mode), (int)(hal.settings.wifi_ssid[0] != 0), (int)WiFi.isConnected());
        char ap_name[32];
        get_ap_name(ap_name, sizeof(ap_name));
        show_wifi_config_qrcode(ap_name);
    }

    start_current_mode();

    ESP_LOGI(g_tag, "Default mode: %s", mode_id_from_app_mode(g_current_mode));

    xTaskCreate(app_task, "app_mgr", 10240, NULL, 5, NULL);
    return ESP_OK;
}
