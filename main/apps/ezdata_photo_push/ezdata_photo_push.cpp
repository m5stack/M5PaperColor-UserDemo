/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "ezdata_photo_push.h"
#include <cstring>
#include <cctype>
#include <algorithm>
#include "esp_log.h"
#include "esp_log_level.h"
#include <esp_timer.h>
#include <M5Unified.h>
#include "hal/storage/hal_storage.h"
#include "hal/hal.h"
#include "hal/utils/audio/audio.h"
#include "hal/ezdata/hal_ezdata.h"
#include "hal/utils/image/image_utils.h"
#include "hal/utils/image/png_yield.h"
#include "ezdata_image_stream.h"
#include "esp_heap_caps.h"
#include "freertos/task.h"
#include "qrcode.h"
#include "apps/app_manager/app_manager.h"
#include "hal/papercolor_model.h"
#include "hal/papercolor_rotation.h"
#include "hal/papercolor_interval.h"

static const char *TAG = "EzdataSlideshow";

#define NO_PHOTO 0xFFFF

static const char *s_current_photo_url = nullptr;
static const char *s_pending_photo_url = nullptr;

static void set_tracked_current_photo_url(const char *url)
{
    s_current_photo_url = url;
}

static void set_tracked_pending_photo_url(const char *url)
{
    s_pending_photo_url = url;
}

static int find_photo_index_by_url_in_list(const char *url)
{
    if (!url || !url[0]) return -1;
    for (size_t photo_index = 0; photo_index < ezdata_get_photo_count(); ++photo_index) {
        const char *item_url = ezdata_get_photo_url(photo_index);
        if (item_url && __builtin_strcmp(item_url, url) == 0) {
            return static_cast<int>(photo_index);
        }
    }
    return -1;
}

static inline uint32_t millis_()
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

namespace {
struct CanvasLockGuard {
    CanvasLockGuard()
    {
        app_manager_canvas_lock();
    }
    ~CanvasLockGuard()
    {
        app_manager_canvas_unlock();
    }
};
}  // namespace

// Reuse M5GFX's PNG decoder while yielding on a time gate between reads and rendered rows
// so long PSRAM PNG decodes do not starve IDLE/task_wdt.
using EzdataYieldPngWrapper = png_yield::PointerWrapper;

class EzdataStreamDataWrapper : public lgfx::DataWrapper {
public:
    static constexpr uint32_t kYieldIntervalMs = 80;
    static constexpr size_t kBmpMaxRowBytes    = 6144;
    static constexpr size_t kPrefixBytes       = ezdata_image_stream::kPrefixBytes;

    explicit EzdataStreamDataWrapper(ezdata_photo_stream_handle_t stream) : _stream(stream), _last_yield_ms(millis_())
    {
        _prefix = static_cast<uint8_t *>(heap_caps_malloc(kPrefixBytes, MALLOC_CAP_SPIRAM));
        if (_prefix) {
            _core_ready = _core.init(&EzdataStreamDataWrapper::read_raw, this, _prefix, kPrefixBytes,
                                     ezdata_image_limits::kMaxModelMaxBytes);
        }
    }

    ~EzdataStreamDataWrapper() override
    {
        abort();
        if (_prefix) {
            heap_caps_free(_prefix);
            _prefix = nullptr;
        }
    }

    bool ready() const
    {
        return _core_ready;
    }

    bool probe(int *width, int *height, ezdata_image_stream::Format *format, int *err)
    {
        if (!_core_ready) {
            if (err) *err = ezdata_image_stream::kErrInvalid;
            return false;
        }
        if (!_core.probe(width, height, format, err)) return false;
        if (format && *format == ezdata_image_stream::kFormatBmp && _core.bmpRowBytes() > kBmpMaxRowBytes) {
            _core.cancel();
            if (err) *err = ezdata_image_stream::kErrHeaderTooLarge;
            return false;
        }
        return true;
    }

    int read(uint8_t *buf, uint32_t len) override
    {
        yieldIfDue();
        int n = static_cast<int>(_core.read(buf, len));
        yieldIfDue();
        return n;
    }

    void skip(int32_t offset) override
    {
        yieldIfDue();
        _core.skip(offset);
    }

    bool seek(uint32_t offset) override
    {
        yieldIfDue();
        return _core.seek(offset);
    }

    void close(void) override
    {
    }

    int32_t tell(void) override
    {
        return _core.tell();
    }

    bool finish()
    {
        if (!_core_ready || !_core.finish()) {
            closeStream();
            return false;
        }
        if (_stream && !_stream_closed) {
            esp_err_t err = ezdata_photo_stream_finish(_stream);
            closeStream();
            if (err != ESP_OK) {
                if (err == ESP_ERR_INVALID_SIZE) _stream_too_large = true;
                return false;
            }
        }
        return true;
    }

    void abort()
    {
        if (!_core.failed()) _core.cancel();
        closeStream();
    }

    int error() const
    {
        return _stream_too_large ? ezdata_image_stream::kErrTooLarge : _core.error();
    }

    void enablePngYield()
    {
        _png_yield.attach(this);
    }

private:
    void closeStream()
    {
        if (_stream && !_stream_closed) {
            ezdata_photo_stream_close(_stream);
            _stream_closed = true;
        }
    }

    void yieldIfDue()
    {
        uint32_t now = millis_();
        if ((uint32_t)(now - _last_yield_ms) >= kYieldIntervalMs) {
            _last_yield_ms = now;
            vTaskDelay(1);
        }
    }

    static int read_raw(void *ctx, uint8_t *dst, size_t len, size_t *out_read)
    {
        auto *self = static_cast<EzdataStreamDataWrapper *>(ctx);
        if (!self || !self->_stream || self->_stream_closed) {
            if (out_read) *out_read = 0;
            return ezdata_image_stream::kErrIo;
        }
        size_t got    = 0;
        esp_err_t err = ezdata_photo_stream_read(self->_stream, dst, len, &got);
        self->yieldIfDue();
        if (err != ESP_OK) {
            if (out_read) *out_read = 0;
            if (err == ESP_ERR_INVALID_SIZE) {
                self->_stream_too_large = true;
                return ezdata_image_stream::kErrTooLarge;
            }
            return ezdata_image_stream::kErrIo;
        }
        if (out_read) *out_read = got;
        return 0;
    }

    ezdata_photo_stream_handle_t _stream = nullptr;
    uint8_t *_prefix                     = nullptr;
    bool _core_ready                     = false;
    bool _stream_closed                  = false;
    bool _stream_too_large               = false;
    uint32_t _last_yield_ms              = 0;
    png_yield::Gate _png_yield;
    ezdata_image_stream::StreamCore _core;
};

bool EzdataPhotoPush::isDisplayedImageRecord(const char *url, const char *update_time) const
{
    return url && url[0] && update_time && update_time[0] && _displayed_image_url == url &&
           _displayed_image_update_time == update_time;
}

void EzdataPhotoPush::rememberDisplayedImageRecord(const char *url, const char *update_time)
{
    if (!url || !url[0] || !update_time || !update_time[0]) return;
    _displayed_image_url         = url;
    _displayed_image_update_time = update_time;
}

bool EzdataPhotoPush::resolveFailureRecordKey(uint16_t index, std::string *out_key) const
{
    const char *record_url  = ezdata_has_image_record() ? ezdata_get_image_record_url() : nullptr;
    const char *record_time = ezdata_has_image_record() ? ezdata_get_image_record_update_time() : nullptr;
    const char *photo_url   = (index < ezdata_get_photo_count()) ? ezdata_get_photo_url(index) : nullptr;
    return ezdata_stream_policy::resolveFailureRecordKey(_pending_record_refresh, _pending_record_url,
                                                         _pending_record_update_time, record_url, record_time,
                                                         photo_url, out_key);
}

static void binding_qrcode_display_cb(esp_qrcode_handle_t qrcode)
{
    int size  = esp_qrcode_get_size(qrcode);
    int area  = std::min(hal.Canvas->width(), hal.Canvas->height()) * 0.75f;
    int scale = area / size;
    if (scale < 1) scale = 1;

    int qr_px    = scale * size;
    int offset_x = (hal.Canvas->width() - qr_px) / 2;
    int offset_y = (hal.Canvas->height() - qr_px) / 2;

    hal.Canvas->fillScreen(TFT_WHITE);

    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            if (esp_qrcode_get_module(qrcode, x, y)) {
                hal.Canvas->fillRect(offset_x + x * scale, offset_y + y * scale, scale, scale, TFT_BLACK);
            }
        }
    }

    hal.Canvas->setTextColor(TFT_BLACK, TFT_WHITE);

    // Title close to the top of the QR code
    hal.Canvas->setTextDatum(bottom_center);
    hal.Canvas->setFont(&fonts::Font4);
    hal.Canvas->drawString("Open Device EZData Link", hal.Canvas->width() / 2, offset_y - 8);

    // Hint text close to the bottom of the QR code
    hal.Canvas->setTextDatum(top_center);
    hal.Canvas->setFont(&fonts::Font2);
    int text_y = offset_y + qr_px + 8;
    hal.Canvas->drawString("Scan QR Code to Access", hal.Canvas->width() / 2, text_y);
    std::string token_label = "Token: " + hal.device_token;
    hal.Canvas->drawString(token_label.c_str(), hal.Canvas->width() / 2, text_y + 22);

    hal.statusEventSend(OPERATION_EVENT_REFRESH_START);
    hal.pushCanvas();
    hal.statusEventSend(OPERATION_EVENT_REFRESH_COMPLETE);
}

static constexpr size_t BINDING_QR_URL_BUF_SIZE  = 256;
static constexpr size_t BINDING_QR_MAX_URL_BYTES = 213;  // QR version 10, ECC-M byte capacity

static int buildBindingQrUrl(char *buf, size_t buf_size, const char *token, bool is_max)
{
    const char *format = is_max ? "https://ezdata-papercolor.m5stack.com/%s/login?deviceType=papercolor-max"
                                : "https://EzData-PaperColor.m5stack.com/%s/login";
    int len            = snprintf(buf, buf_size, format, token);
    if (len < 0 || static_cast<size_t>(len) >= buf_size) {
        return -1;
    }
    return len;
}

static void drawBindingQrcode()
{
    if (hal.device_token.empty()) {
        ESP_LOGW(TAG, "device_token not ready, skip qrcode");
        return;
    }

    CanvasLockGuard canvas_lock;

    char qr_url[BINDING_QR_URL_BUF_SIZE];
    bool is_max_model = papercolor_is_max();
    int qr_url_len    = buildBindingQrUrl(qr_url, sizeof(qr_url), hal.device_token.c_str(), is_max_model);

    esp_err_t ret = ESP_FAIL;
    if (qr_url_len < 0 || static_cast<size_t>(qr_url_len) > BINDING_QR_MAX_URL_BYTES) {
        ESP_LOGE(TAG, "binding URL length %d exceeds buffer/QR capacity", qr_url_len);
    } else {
        esp_qrcode_config_t cfg = ESP_QRCODE_CONFIG_DEFAULT();
        cfg.display_func        = binding_qrcode_display_cb;
        cfg.max_qrcode_version  = 10;
        cfg.qrcode_ecc_level    = ESP_QRCODE_ECC_MED;

        ret = esp_qrcode_generate(&cfg, qr_url);
        if (ret == ESP_OK) {
            ESP_LOGI(TAG, "binding QR generated: model=%s url_len=%u", is_max_model ? "max" : "legacy",
                     static_cast<unsigned>(qr_url_len));
        }
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "QRCode gen failed: %d", ret);
        hal.Canvas->fillScreen(TFT_WHITE);
        hal.Canvas->setTextColor(TFT_RED);
        hal.Canvas->setCursor(10, 10);
        hal.Canvas->printf("QRCode failed");
        hal.pushCanvas();
    }
}

bool EzdataPhotoPush::init(uint16_t interval_min)
{
    resetStreamRetry();
    _record_failure_gate.reset();
    _pending_record_url.clear();
    _pending_record_update_time.clear();
    _was_offline                    = false;
    _interval_min                   = interval_min;
    _current_index                  = NO_PHOTO;
    _pending_index                  = NO_PHOTO;
    _running                        = false;
    _needs_refresh                  = false;
    _settle_ms                      = papercolor::refresh_settle_ms(papercolor_is_max());
    _force_refresh_for_image_update = false;
    _pending_record_refresh         = false;
    _displayed_image_url.clear();
    _displayed_image_update_time.clear();
    _classic_buttons = {};
    _scr_w           = hal.Canvas->width();
    _scr_h           = hal.Canvas->height();

    M5.Speaker.setVolume(papercolor_is_max() ? audio::kMaxPromptVolume : 120);

    ezdata_init();

    hal.statusEventSend(OPERATION_EVENT_STARTUP_SUCCESS);

    ESP_LOGI(TAG, "Init: Ezdata mode, %s%s", interval_min == 0 ? "manual" : "auto",
             interval_min > 0 ? (", interval: " + std::to_string(interval_min) + " min").c_str() : "");
    return true;
}

void EzdataPhotoPush::deinit()
{
    resetStreamRetry();
    stop();
    _current_index = NO_PHOTO;
    _pending_index = NO_PHOTO;
    set_tracked_current_photo_url(nullptr);
    set_tracked_pending_photo_url(nullptr);
    _pending_record_refresh = false;
    _displayed_image_url.clear();
    _displayed_image_update_time.clear();
    ezdata_deinit();
}

void EzdataPhotoPush::start()
{
    resetStreamRetry();
    _record_failure_gate.reset();
    _pending_record_url.clear();
    _pending_record_update_time.clear();
    _was_offline                    = false;
    _running                        = true;
    _current_index                  = NO_PHOTO;
    _pending_index                  = NO_PHOTO;
    _needs_refresh                  = false;
    _force_refresh_for_image_update = false;
    _pending_record_refresh         = false;
    _displayed_image_url.clear();
    _displayed_image_update_time.clear();
    _last_refresh_ms           = millis_();
    _binding_qrcode_scheduled  = false;
    _binding_qrcode_shown_once = false;
    _startup_state_initialized = false;
    set_tracked_current_photo_url(nullptr);
    set_tracked_pending_photo_url(nullptr);

    ESP_LOGI(TAG, "Ezdata slideshow started without blocking startup");
}

void EzdataPhotoPush::stop()
{
    resetStreamRetry();
    _record_failure_gate.reset();
    _pending_record_url.clear();
    _pending_record_update_time.clear();
    _was_offline                    = false;
    _running                        = false;
    _needs_refresh                  = false;
    _force_refresh_for_image_update = false;
    _pending_record_refresh         = false;
    _displayed_image_url.clear();
    _displayed_image_update_time.clear();
    _binding_qrcode_scheduled = false;
}

void EzdataPhotoPush::next(uint32_t action_ms)
{
    if (ezdata_get_photo_count() == 0 || !ezdata_is_connected()) {
        hal.statusEventSend(OPERATION_EVENT_FAILED);
        hal.playPromptSound(audio::PromptSound::RefreshFail);
        return;
    }
    hal.statusEventSend(OPERATION_EVENT_SUCCESS);

    uint16_t photo_count = (uint16_t)ezdata_get_photo_count();
    uint16_t new_index   = 0;
    if (_pending_index == NO_PHOTO) {
        new_index = 0;
    } else {
        new_index = (_pending_index + 1) % photo_count;
    }
    requestRefresh(new_index, action_ms);
}

void EzdataPhotoPush::prev(uint32_t action_ms)
{
    if (ezdata_get_photo_count() == 0 || !ezdata_is_connected()) {
        hal.statusEventSend(OPERATION_EVENT_FAILED);
        hal.playPromptSound(audio::PromptSound::RefreshFail);
        return;
    }
    hal.statusEventSend(OPERATION_EVENT_SUCCESS);

    uint16_t photo_count = (uint16_t)ezdata_get_photo_count();
    uint16_t new_index   = 0;
    if (_pending_index == NO_PHOTO) {
        new_index = 0;
    } else {
        new_index = (_pending_index == 0) ? (photo_count - 1) : (_pending_index - 1);
    }
    requestRefresh(new_index, action_ms);
}

void EzdataPhotoPush::goTo(uint16_t index)
{
    if (ezdata_get_photo_count() == 0) return;
    uint16_t photo_count = (uint16_t)ezdata_get_photo_count();
    index                = index % photo_count;
    requestRefresh(index);
}

void EzdataPhotoPush::setInterval(uint16_t min)
{
    _interval_min = min;
}

void EzdataPhotoPush::setSettleTime(uint32_t ms)
{
    _settle_ms = ms;
}

bool EzdataPhotoPush::runOneShotRefresh()
{
    if (ezdata_get_photo_count() == 0) {
        ESP_LOGW(TAG, "One-shot ezdata refresh skipped because no photos were found");
        return false;
    }

    if (!ezdata_is_connected()) {
        ESP_LOGW(TAG, "One-shot ezdata refresh skipped because the device is offline");
        return false;
    }

    if (!ezdata_has_image_record()) {
        ESP_LOGW(TAG, "One-shot ezdata refresh skipped because image record is unavailable");
        return false;
    }

    if (!ezdata_take_image_update_flag()) {
        ESP_LOGI(TAG, "One-shot ezdata refresh skipped because image record is unchanged");
        return false;
    }

    const char *latest_url = ezdata_get_image_record_url();
    if (!latest_url || !latest_url[0]) {
        ESP_LOGW(TAG, "One-shot ezdata refresh skipped because image record URL is empty");
        return false;
    }
    const std::string target_url(latest_url);
    const char *latest_time       = ezdata_get_image_record_update_time();
    const std::string target_time = latest_time ? latest_time : "";
    const std::string target_key  = ezdata_stream_policy::makeRecordKey(target_url.c_str(), target_time.c_str());
    _record_failure_gate.clearIfVersionDiffers(target_key);
    if (_record_failure_gate.coolingDown(target_key, millis_())) {
        ESP_LOGI(TAG, "One-shot ezdata refresh skipped because image version is cooling down or blocked");
        return false;
    }

    int matched_index = findPhotoIndexByUrl(target_url.c_str());
    if (matched_index < 0) {
        ESP_LOGW(TAG, "One-shot image record URL was not found in list");
        return false;
    }

    _pending_index = static_cast<uint16_t>(matched_index);
    clampIndices();

    uint16_t photo_count = (uint16_t)ezdata_get_photo_count();
    uint16_t next_index  = (_pending_index == NO_PHOTO) ? 0 : _pending_index;
    ESP_LOGI(TAG, "One-shot → ezdata [%d/%d]", next_index + 1, (int)photo_count);
    const uint8_t max_attempts = papercolor_is_max() ? ONESHOT_MAX_ATTEMPTS : 1;
    bool one_shot_ok           = false;
    for (uint8_t attempt = 1; attempt <= max_attempts; ++attempt) {
        if (papercolor_is_max() && !ezdata_is_connected()) {
            ESP_LOGW(TAG, "One-shot refresh paused: device offline during retry");
            break;
        }
        hal.setPromptSuppressed(true);
        one_shot_ok = displayPhoto(next_index);
        hal.setPromptSuppressed(false);
        if (one_shot_ok) break;
        if (papercolor_is_max() && _last_display_failure == ezdata_stream_policy::DisplayFailure::kTooLarge) {
            _record_failure_gate.blockPermanent(target_key);
            ESP_LOGE(TAG, "One-shot image exceeds %u-byte limit; stopping retries for this version",
                     (unsigned)MAX_STREAM_IMAGE_SIZE);
            break;
        }
        if (!papercolor_is_max() || attempt >= max_attempts) break;
        const uint32_t backoff_ms = 1000u << (attempt - 1);
        ESP_LOGW(TAG, "One-shot attempt %u/%u failed; retrying in %u ms", (unsigned)attempt, (unsigned)max_attempts,
                 (unsigned)backoff_ms);
        vTaskDelay(pdMS_TO_TICKS(backoff_ms));
    }
    if (!one_shot_ok) {
        ESP_LOGW(TAG, "One-shot ezdata refresh failed; keeping last displayed image state for retry");
        return false;
    }
    const char *record_url  = ezdata_get_image_record_url();
    const char *record_time = ezdata_get_image_record_update_time();
    if (!ezdata_stream_policy::canCommitRecordRefresh(true, ezdata_has_image_record(), target_url.c_str(), target_url,
                                                      target_time, record_url, record_time)) {
        ESP_LOGW(TAG, "One-shot image record changed during refresh; deferring RTC commit");
        return true;
    }
    _current_index = next_index;
    _pending_index = next_index;
    set_tracked_current_photo_url(ezdata_get_photo_url(next_index));
    set_tracked_pending_photo_url(ezdata_get_photo_url(next_index));
    _needs_refresh   = false;
    _last_refresh_ms = millis_();
    hal.rx8130RamWrite(RX8130_RAM_INDEX_EZDATA_CURRENT, (uint8_t)_pending_index);
    uint8_t latest_fingerprint = ezdata_get_image_record_fingerprint();
    hal.rx8130RamWrite(RX8130_RAM_INDEX_EZDATA_FINGERPRINT, latest_fingerprint);
    ezdata_mark_image_record_persisted();
    rememberDisplayedImageRecord(record_url, record_time);
    _record_failure_gate.reset();
    _pending_record_url.clear();
    _pending_record_update_time.clear();
    return true;
}

void EzdataPhotoPush::toggleRotation()
{
    if (!papercolor_is_max() && (ezdata_get_photo_count() == 0 || !ezdata_is_connected())) {
        hal.statusEventSend(OPERATION_EVENT_FAILED);
        return;
    }
    hal.statusEventSend(OPERATION_EVENT_SUCCESS);

    uint8_t current = hal.Canvas->getRotation();
    uint8_t next    = (current == 0) ? 1 : 0;

    hal.settingsLock();
    hal.settings.rotation = next;
    hal.settingsUnlock();

    hal.Canvas->setRotation(next);

    _scr_w = hal.Canvas->width();
    _scr_h = hal.Canvas->height();

    ESP_LOGI(TAG, "Toggle rotation to %d", next);
    ESP_LOGI(TAG, "Toggle screen size to %d, %d", _scr_w, _scr_h);

    syncTrackedIndicesWithList();
    if (_pending_index != NO_PHOTO) {
        displayPhoto(_pending_index);
    }
}

void EzdataPhotoPush::rotateBy(int delta, uint32_t action_ms)
{
    if (!papercolor_is_max() && (ezdata_get_photo_count() == 0 || !ezdata_is_connected())) {
        hal.statusEventSend(OPERATION_EVENT_FAILED);
        hal.playPromptSound(audio::PromptSound::RefreshFail);
        return;
    }
    uint8_t current = papercolor::normalize_rotation(hal.Canvas->getRotation());
    uint8_t next    = papercolor::rotation_step(current, delta);
    hal.settingsLock();
    hal.settings.rotation = next;
    hal.settingsUnlock();
    hal.settingsSave(SETTING_ROTATION);
    hal.Canvas->setRotation(next);
    _scr_w                  = hal.Canvas->width();
    _scr_h                  = hal.Canvas->height();
    _force_rotation_refresh = true;
    syncTrackedIndicesWithList();
    if (_pending_index == NO_PHOTO && _current_index != NO_PHOTO) _pending_index = _current_index;
    if (_pending_index != NO_PHOTO && ezdata_get_photo_count() != 0) {
        const char *target_url = ezdata_get_photo_url(_pending_index);
        _pending_record_refresh =
            ezdata_stream_policy::retainRecordRefreshOnRotate(_pending_record_refresh, _pending_record_url, target_url);
        if (!_pending_record_refresh) {
            _pending_record_url.clear();
            _pending_record_update_time.clear();
        }
        resetStreamRetry();
        _needs_refresh  = true;
        _last_button_ms = action_ms ? action_ms : millis_();
    }
    ESP_LOGI(TAG, "Rotate by %d to %d, screen %d x %d", delta, (int)next, _scr_w, _scr_h);
}

void EzdataPhotoPush::syncSettings()
{
    hal.settingsLock();
    uint16_t target_interval =
        papercolor::slideshow_interval_minutes(hal.settings.auto_slideshow, hal.settings.interval_minutes);
    uint8_t target_rotation = papercolor::clamp_rotation_for_model(hal.settings.rotation, papercolor_is_max());
    hal.settingsUnlock();

    if (_interval_min != target_interval) {
        _interval_min = target_interval;
    }

    if (hal.Canvas->getRotation() != target_rotation) {
        hal.Canvas->setRotation(target_rotation);
        _scr_w = hal.Canvas->width();
        _scr_h = hal.Canvas->height();
    }
}

void EzdataPhotoPush::update()
{
    if (!_running) return;

    if (!ezdata_is_connected()) {
        _was_offline = true;
    } else if (_was_offline) {
        _was_offline = false;
        // Keep the version failure gate/backoff state across reconnect: a permanently
        // oversized version must not re-enter an automatic download loop just because
        // WiFi dropped, while transient network failures still resume with backoff.
        ESP_LOGI(TAG, "Ezdata reconnected; preserving retry and version limit state");
    }

    syncSettings();
    handleButtons();

    if (!_startup_state_initialized) {
        if (ezdata_is_connected()) {
            if (!hal.device_token.empty()) {
                _binding_qrcode_scheduled = true;
            }
            ESP_LOGI(TAG, "Ezdata connected after startup");
        }

        if (ezdata_get_photo_count() != 0) {
            uint8_t stored_index = 0;
            hal.rx8130RamRead(RX8130_RAM_INDEX_EZDATA_CURRENT, &stored_index);
            _pending_index = stored_index;
            clampIndices();
            uint16_t photo_count = (uint16_t)ezdata_get_photo_count();
            if (_pending_index != NO_PHOTO && _pending_index < photo_count) {
                set_tracked_pending_photo_url(ezdata_get_photo_url(_pending_index));
            }
            _startup_state_initialized = true;
        } else if (!ezdata_is_connected()) {
            if (!hal.device_token.empty()) {
                _binding_qrcode_scheduled = true;
            }
            ESP_LOGW(TAG, "Startup waiting for WiFi/Ezdata without blocking");
            _startup_state_initialized = true;
        }
    }

    // Startup scene: after the daemon starts it may take a few seconds to connect, and _startup_state_initialized is
    // already set. We need to set _binding_qrcode_scheduled so the QR code will still be drawn.
    if (_startup_state_initialized && !_binding_qrcode_shown_once && !_binding_qrcode_scheduled) {
        if (ezdata_is_connected() && !hal.device_token.empty()) {
            _binding_qrcode_scheduled = true;
        }
    }

    if (_binding_qrcode_scheduled && !_binding_qrcode_shown_once && hal.device_token.size() > 0) {
        drawBindingQrcode();
        _binding_qrcode_shown_once = true;
        _binding_qrcode_scheduled  = false;
        return;
    }

    if (ezdata_has_new_photo()) {
        const char *latest_url         = ezdata_get_new_photo_url();
        const char *latest_update_time = ezdata_get_new_photo_update_time();
        if (isDisplayedImageRecord(latest_url, latest_update_time)) {
            ESP_LOGI(TAG, "Duplicate USER_ADD_DATA notification ignored: image version already displayed");
        } else {
            ESP_LOGI(TAG, "New photo pushed from USER_ADD_DATA");
            if (latest_url && latest_url[0] && getImageFileLinkList()) {
                set_tracked_pending_photo_url(latest_url);
                int matched_index = findPhotoIndexByUrl(latest_url);
                if (matched_index >= 0) {
                    const std::string record_key = ezdata_stream_policy::makeRecordKey(latest_url, latest_update_time);
                    _record_failure_gate.clearIfVersionDiffers(record_key);
                    if (_record_failure_gate.coolingDown(record_key, millis_())) {
                        ESP_LOGD(TAG, "New photo version is cooling down or blocked; skip re-arm");
                    } else {
                        _pending_index                  = static_cast<uint16_t>(matched_index);
                        _needs_refresh                  = true;
                        _force_refresh_for_image_update = true;
                        _pending_record_refresh         = true;
                        _pending_record_url             = latest_url;
                        _pending_record_update_time     = latest_update_time ? latest_update_time : "";
                        _last_button_ms                 = 0;
                        resetStreamRetry();
                    }
                } else {
                    ESP_LOGW(TAG, "New photo URL was not found in list");
                }
            }
        }
        ezdata_clear_new_photo_flag();
    }

    if (ezdata_take_image_update_flag()) {
        const char *latest_url         = ezdata_get_image_record_url();
        const char *latest_update_time = ezdata_get_image_record_update_time();
        if (isDisplayedImageRecord(latest_url, latest_update_time)) {
            ESP_LOGI(TAG, "Image record already displayed; skipping refresh");
            ezdata_mark_image_record_persisted();
            _record_failure_gate.reset();
        } else {
            ESP_LOGI(TAG, "Image record updated from DEVICE_QUERY_DATA");
            if (latest_url && latest_url[0]) {
                set_tracked_pending_photo_url(latest_url);
                int matched_index = findPhotoIndexByUrl(latest_url);
                if (matched_index >= 0) {
                    const std::string target_key = ezdata_stream_policy::makeRecordKey(latest_url, latest_update_time);
                    const bool same_pending =
                        _pending_record_refresh && _needs_refresh &&
                        ezdata_stream_policy::sameRecordVersion(_pending_record_url, _pending_record_update_time,
                                                                latest_url, latest_update_time);
                    if (same_pending) {
                        // Keep active short retry/backoff state for the exact same pending version.
                    } else if (_record_failure_gate.permanentlyBlocked(target_key)) {
                        ESP_LOGD(TAG, "Image record version rejected by size limit; skip poll re-arm");
                    } else if (_record_failure_gate.coolingDown(target_key, millis_())) {
                        ESP_LOGD(TAG, "Image record version cooling down after failure; skip poll re-arm");
                    } else {
                        const bool retry_after_cooldown = _record_failure_gate.sameVersion(target_key);
                        _record_failure_gate.clearIfVersionDiffers(target_key);
                        _pending_index                  = static_cast<uint16_t>(matched_index);
                        _needs_refresh                  = true;
                        _force_refresh_for_image_update = true;
                        _pending_record_refresh         = true;
                        _pending_record_url             = latest_url;
                        _pending_record_update_time     = latest_update_time ? latest_update_time : "";
                        _last_button_ms                 = retry_after_cooldown ? millis_() : 0;
                        resetStreamRetry();
                        if (retry_after_cooldown) {
                            ESP_LOGI(TAG, "Retry pending image version after cooldown");
                        }
                    }
                } else {
                    ESP_LOGW(TAG, "Latest image record not found in list");
                }
            }
        }
    }

    if (_needs_refresh) {
        if (millis_() - _last_button_ms >= _settle_ms) {
            if (ezdata_get_photo_count() == 0) {
                _needs_refresh          = false;
                _force_rotation_refresh = false;
                ESP_LOGW(TAG, "No ezdata photos, cancel refresh");
                return;
            }
            clampIndices();

            if (!_force_refresh_for_image_update && !_force_rotation_refresh && _pending_index == _current_index &&
                _current_index != NO_PHOTO &&
                ((s_pending_photo_url && s_current_photo_url &&
                  __builtin_strcmp(s_pending_photo_url, s_current_photo_url) == 0) ||
                 (!s_pending_photo_url && !s_current_photo_url))) {
                _needs_refresh          = false;
                _force_rotation_refresh = false;
                ESP_LOGI(TAG, "After rescan, pending == current, skip refresh");
                return;
            }

            const bool is_max_model = papercolor_is_max();
            if (!ezdata_is_connected()) {
                if (is_max_model) {
                    const uint32_t now = millis_();
                    if ((uint32_t)(now - _last_offline_log_ms) >= 10000u) {
                        _last_offline_log_ms = now;
                        ESP_LOGW(TAG, "Ezdata offline, refresh paused until reconnect");
                    }
                    return;
                }
                ESP_LOGW(TAG, "Ezdata not connected, skip refresh");
                _needs_refresh          = false;
                _force_rotation_refresh = false;
                return;
            }

            if (is_max_model) {
                const std::string retry_key = buildStreamRetryKey(_pending_index);
                if (retry_key != _stream_retry_key) {
                    _stream_retry_key    = retry_key;
                    _stream_retry_count  = 0;
                    _stream_retry_due_ms = 0;
                }
                if (_stream_retry_due_ms != 0 && (int32_t)(millis_() - _stream_retry_due_ms) < 0) {
                    return;
                }
            }

            ESP_LOGI(TAG, "Settle OK → refreshing ezdata [%d/%d]", _pending_index + 1, (int)ezdata_get_photo_count());
            const bool auto_refresh = _force_refresh_for_image_update;
            if (auto_refresh) hal.setPromptSuppressed(true);
            bool display_ok = displayPhoto(_pending_index);
            if (auto_refresh) hal.setPromptSuppressed(false);
            if (!display_ok) {
                const bool too_large =
                    is_max_model && _last_display_failure == ezdata_stream_policy::DisplayFailure::kTooLarge;
                if (too_large) {
                    std::string fail_key;
                    const bool record_failure = resolveFailureRecordKey(_pending_index, &fail_key);
                    if (record_failure) _record_failure_gate.blockPermanent(fail_key);
                    resetStreamRetry();
                    ESP_LOGE(TAG,
                             "Ezdata image exceeds %u-byte limit; automatic retry stopped for this version; "
                             "keeping last displayed image",
                             (unsigned)MAX_STREAM_IMAGE_SIZE);
                    _needs_refresh                  = false;
                    _force_refresh_for_image_update = false;
                    _force_rotation_refresh         = false;
                    _pending_record_refresh         = false;
                    _pending_record_url.clear();
                    _pending_record_update_time.clear();
                    _pending_index = _current_index;
                    if (_current_index != NO_PHOTO && _current_index < ezdata_get_photo_count()) {
                        set_tracked_pending_photo_url(ezdata_get_photo_url(_current_index));
                    } else {
                        set_tracked_pending_photo_url(nullptr);
                    }
                    return;
                }
                if (is_max_model && _stream_retry_count < STREAM_RETRY_MAX && ezdata_is_connected()) {
                    _stream_retry_count++;
                    const uint32_t backoff_ms = STREAM_RETRY_BASE_MS << (_stream_retry_count - 1);
                    _stream_retry_due_ms      = millis_() + backoff_ms;
                    ESP_LOGW(TAG, "Ezdata refresh failed; retry %u/%u in %u ms", (unsigned)_stream_retry_count,
                             (unsigned)STREAM_RETRY_MAX, (unsigned)backoff_ms);
                    return;
                }
                const bool record_failure = _pending_record_refresh && !_pending_record_url.empty();
                uint32_t cooldown_ms      = 0;
                if (record_failure) {
                    const std::string fail_key = ezdata_stream_policy::makeRecordKey(
                        _pending_record_url.c_str(), _pending_record_update_time.c_str());
                    cooldown_ms = _record_failure_gate.armFailure(fail_key, millis_());
                }
                resetStreamRetry();
                ESP_LOGW(TAG, "Ezdata refresh failed; keeping last displayed image state");
                _needs_refresh                  = false;
                _force_refresh_for_image_update = false;
                _force_rotation_refresh         = false;
                _pending_record_refresh         = false;
                _pending_record_url.clear();
                _pending_record_update_time.clear();
                if (record_failure) {
                    ESP_LOGW(TAG, "Record refresh failed; next same-version retry in %u ms", (unsigned)cooldown_ms);
                }
                _pending_index = _current_index;
                if (_current_index != NO_PHOTO && _current_index < ezdata_get_photo_count()) {
                    set_tracked_pending_photo_url(ezdata_get_photo_url(_current_index));
                } else {
                    set_tracked_pending_photo_url(nullptr);
                }
                return;
            }
            resetStreamRetry();
            _force_rotation_refresh = false;
            _current_index          = _pending_index;
            if (_current_index != NO_PHOTO && _current_index < ezdata_get_photo_count()) {
                set_tracked_current_photo_url(ezdata_get_photo_url(_current_index));
                set_tracked_pending_photo_url(ezdata_get_photo_url(_current_index));
            }
            _needs_refresh                  = false;
            _force_refresh_for_image_update = false;
            _last_refresh_ms                = millis_();
            hal.rx8130RamWrite(RX8130_RAM_INDEX_EZDATA_CURRENT, (uint8_t)_current_index);
            if (_pending_record_refresh) {
                const bool has_record   = ezdata_has_image_record();
                const char *shown_url   = (_current_index != NO_PHOTO && _current_index < ezdata_get_photo_count())
                                              ? ezdata_get_photo_url(_current_index)
                                              : nullptr;
                const char *record_url  = ezdata_get_image_record_url();
                const char *record_time = ezdata_get_image_record_update_time();
                if (ezdata_stream_policy::canCommitRecordRefresh(_pending_record_refresh, has_record, shown_url,
                                                                 _pending_record_url, _pending_record_update_time,
                                                                 record_url, record_time)) {
                    uint8_t latest_fingerprint = ezdata_get_image_record_fingerprint();
                    hal.rx8130RamWrite(RX8130_RAM_INDEX_EZDATA_FINGERPRINT, latest_fingerprint);
                    ezdata_mark_image_record_persisted();
                    rememberDisplayedImageRecord(record_url, record_time);
                    _record_failure_gate.reset();
                } else {
                    ESP_LOGW(TAG, "Record version changed during refresh; deferring RTC commit");
                    const std::string current_key = ezdata_stream_policy::makeRecordKey(record_url, record_time);
                    _record_failure_gate.clearIfVersionDiffers(current_key);
                }
            }
            _pending_record_refresh = false;
            _pending_record_url.clear();
            _pending_record_update_time.clear();
        }
        return;
    }

    if (_interval_min > 0) {
        uint32_t interval_ms = papercolor::interval_minutes_to_ms(_interval_min);
        if (millis_() - _last_refresh_ms >= interval_ms) {
            _last_refresh_ms = millis_();

            if (!ezdata_is_connected()) {
                ESP_LOGW(TAG, "Ezdata not connected, skip auto refresh");
                return;
            }

            if (!getImageFileLinkList()) {
                ESP_LOGW(TAG, "Auto refresh skipped because photo list query failed");
                return;
            }

            if (!ezdata_has_image_record()) {
                ESP_LOGW(TAG, "Auto refresh skipped because image record is unavailable");
                return;
            }

            if (!ezdata_take_image_update_flag()) {
                ESP_LOGD(TAG, "Auto refresh skipped because image record is unchanged");
                return;
            }

            uint8_t latest_fingerprint     = ezdata_get_image_record_fingerprint();
            const char *latest_url         = ezdata_get_image_record_url();
            const char *latest_update_time = ezdata_get_image_record_update_time();
            if (!latest_url || !latest_url[0]) {
                ESP_LOGW(TAG, "Auto refresh skipped because image record URL is empty");
                return;
            }
            const std::string target_url(latest_url);
            const std::string target_time = latest_update_time ? latest_update_time : "";
            const std::string target_key = ezdata_stream_policy::makeRecordKey(target_url.c_str(), target_time.c_str());
            _record_failure_gate.clearIfVersionDiffers(target_key);
            if (_record_failure_gate.coolingDown(target_key, millis_())) {
                ESP_LOGD(TAG, "Auto refresh skipped: image version is cooling down or blocked by size limit");
                return;
            }

            int matched_index = findPhotoIndexByUrl(target_url.c_str());
            if (matched_index < 0) {
                ESP_LOGW(TAG, "Auto refresh skipped because image URL was not found in list");
                return;
            }

            _pending_index = static_cast<uint16_t>(matched_index);
            set_tracked_pending_photo_url(target_url.c_str());

            if (_pending_index == _current_index && _current_index != NO_PHOTO &&
                isDisplayedImageRecord(target_url.c_str(), target_time.c_str())) {
                hal.rx8130RamWrite(RX8130_RAM_INDEX_EZDATA_FINGERPRINT, latest_fingerprint);
                ezdata_mark_image_record_persisted();
                ESP_LOGI(TAG, "Auto refresh skipped: image version already displayed");
                return;
            }

            ESP_LOGI(TAG, "Auto refresh → ezdata [%d/%d]", _pending_index + 1, (int)ezdata_get_photo_count());
            hal.setPromptSuppressed(true);
            bool auto_ok = displayPhoto(_pending_index);
            hal.setPromptSuppressed(false);
            if (!auto_ok) {
                if (papercolor_is_max()) {
                    if (_last_display_failure == ezdata_stream_policy::DisplayFailure::kTooLarge) {
                        _record_failure_gate.blockPermanent(target_key);
                        _pending_record_refresh = false;
                        _pending_record_url.clear();
                        _pending_record_update_time.clear();
                        _force_refresh_for_image_update = false;
                        _force_rotation_refresh         = false;
                        _needs_refresh                  = false;
                        resetStreamRetry();
                        _pending_index = _current_index;
                        if (_current_index != NO_PHOTO && _current_index < ezdata_get_photo_count()) {
                            set_tracked_pending_photo_url(ezdata_get_photo_url(_current_index));
                        }
                        ESP_LOGE(TAG,
                                 "Auto refresh image exceeds %u-byte limit; automatic retry stopped for this "
                                 "version",
                                 (unsigned)MAX_STREAM_IMAGE_SIZE);
                        return;
                    }
                    _pending_record_refresh         = true;
                    _pending_record_url             = target_url;
                    _pending_record_update_time     = target_time;
                    _force_refresh_for_image_update = true;
                    _needs_refresh                  = true;
                    _last_button_ms                 = millis_();
                    _stream_retry_key               = buildStreamRetryKey(_pending_index);
                    _stream_retry_count             = 1;
                    _stream_retry_due_ms            = millis_() + STREAM_RETRY_BASE_MS;
                    ESP_LOGW(TAG, "Auto refresh failed; scheduled retry 1/%u in %u ms", (unsigned)STREAM_RETRY_MAX,
                             (unsigned)STREAM_RETRY_BASE_MS);
                    return;
                }
                ESP_LOGW(TAG, "Auto refresh display failed; keeping last displayed image state");
                _pending_index = _current_index;
                if (_current_index != NO_PHOTO && _current_index < ezdata_get_photo_count()) {
                    set_tracked_pending_photo_url(ezdata_get_photo_url(_current_index));
                }
                return;
            }
            _current_index = _pending_index;
            set_tracked_current_photo_url(target_url.c_str());
            set_tracked_pending_photo_url(target_url.c_str());
            hal.rx8130RamWrite(RX8130_RAM_INDEX_EZDATA_CURRENT, (uint8_t)_current_index);
            const char *record_url  = ezdata_get_image_record_url();
            const char *record_time = ezdata_get_image_record_update_time();
            if (ezdata_stream_policy::canCommitRecordRefresh(true, ezdata_has_image_record(), target_url.c_str(),
                                                             target_url, target_time, record_url, record_time)) {
                hal.rx8130RamWrite(RX8130_RAM_INDEX_EZDATA_FINGERPRINT, ezdata_get_image_record_fingerprint());
                ezdata_mark_image_record_persisted();
                rememberDisplayedImageRecord(record_url, record_time);
                _record_failure_gate.reset();
            } else {
                ESP_LOGW(TAG, "Auto refresh list changed before commit; deferring RTC commit");
                const std::string current_key =
                    ezdata_stream_policy::makeRecordKey(record_url ? record_url : "", record_time ? record_time : "");
                _record_failure_gate.clearIfVersionDiffers(current_key);
            }
            resetStreamRetry();
        }
    }
}

uint16_t EzdataPhotoPush::getTotal() const
{
    return (uint16_t)ezdata_get_photo_count();
}

uint16_t EzdataPhotoPush::getCurrentIndex() const
{
    return (_current_index == NO_PHOTO) ? 0 : _current_index;
}

uint16_t EzdataPhotoPush::getPendingIndex() const
{
    return (_pending_index == NO_PHOTO) ? 0 : _pending_index;
}

bool EzdataPhotoPush::isRunning() const
{
    return _running;
}

bool EzdataPhotoPush::isWaitingSettle() const
{
    return _needs_refresh;
}

int EzdataPhotoPush::findPhotoIndexByUrl(const char *url) const
{
    return find_photo_index_by_url_in_list(url);
}

void EzdataPhotoPush::syncTrackedIndicesWithList()
{
    uint16_t photo_count = (uint16_t)ezdata_get_photo_count();
    if (photo_count == 0) {
        _current_index = NO_PHOTO;
        _pending_index = NO_PHOTO;
        set_tracked_current_photo_url(nullptr);
        set_tracked_pending_photo_url(nullptr);
        return;
    }

    if (s_current_photo_url && s_current_photo_url[0]) {
        int photo_index = findPhotoIndexByUrl(s_current_photo_url);
        if (photo_index >= 0) {
            _current_index = (uint16_t)photo_index;
        }
    }

    if (s_pending_photo_url && s_pending_photo_url[0]) {
        int photo_index = findPhotoIndexByUrl(s_pending_photo_url);
        if (photo_index >= 0) {
            _pending_index = (uint16_t)photo_index;
        }
    }
}

void EzdataPhotoPush::clampIndices()
{
    uint16_t photo_count = (uint16_t)ezdata_get_photo_count();
    if (photo_count == 0) return;

    syncTrackedIndicesWithList();

    if (_current_index != NO_PHOTO && _current_index >= photo_count) {
        _current_index = _current_index % photo_count;
    }
    if (_pending_index != NO_PHOTO && _pending_index >= photo_count) {
        _pending_index = _pending_index % photo_count;
    }

    if (_current_index != NO_PHOTO && _current_index < photo_count) {
        set_tracked_current_photo_url(ezdata_get_photo_url(_current_index));
    }
    if (_pending_index != NO_PHOTO && _pending_index < photo_count) {
        set_tracked_pending_photo_url(ezdata_get_photo_url(_pending_index));
    }
}

void EzdataPhotoPush::requestRefresh(uint16_t new_index, uint32_t action_ms)
{
    resetStreamRetry();
    _record_failure_gate.reset();
    _pending_index          = new_index;
    _pending_record_refresh = false;
    _pending_record_url.clear();
    _pending_record_update_time.clear();
    if (_pending_index < ezdata_get_photo_count()) {
        set_tracked_pending_photo_url(ezdata_get_photo_url(_pending_index));
    }
    if (papercolor::refresh_returns_to_current(_pending_index, _current_index, _current_index != NO_PHOTO,
                                               _force_rotation_refresh)) {
        _needs_refresh = false;
        ESP_LOGI(TAG, "Back to current ezdata [%d/%d], cancel refresh", _current_index + 1,
                 (int)ezdata_get_photo_count());
        return;
    }
    _needs_refresh                  = true;
    _force_refresh_for_image_update = false;
    _last_button_ms                 = action_ms ? action_ms : millis_();
    ESP_LOGI(TAG, "Pending -> ezdata [%d/%d]", _pending_index + 1, (int)ezdata_get_photo_count());
}

void EzdataPhotoPush::showRemoteCodeQrcode()
{
    drawBindingQrcode();
}

void EzdataPhotoPush::handleButtons()
{
    if (papercolor_is_max()) {
        // MAX A/B gesture arbitration is handled centrally in app_manager.
        return;
    }
    const auto events = _classic_buttons.poll();
    if (events.rotate_clicked) toggleRotation();
    if (events.prev_pressed) prev();
    if (events.next_pressed) next();
}

bool EzdataPhotoPush::displayPhoto(uint16_t index)
{
    _last_display_failure = ezdata_stream_policy::DisplayFailure::kNone;
    if (papercolor_is_max()) {
        return displayPhotoStreaming(index);
    }

    int image_width = 0, image_height = 0;
    uint8_t *img_data = nullptr;
    size_t img_len    = 0;

    uint16_t photo_count = (uint16_t)ezdata_get_photo_count();
    if (photo_count == 0 || index >= photo_count) {
        ESP_LOGE(TAG, "Invalid index or empty photo list");
        hal.statusEventSend(OPERATION_EVENT_ERROR_IMAGE_READ);
        hal.playPromptSound(audio::PromptSound::RefreshFail);
        return false;
    }

    esp_err_t err = ezdata_fetch_photo(index, &img_data, &img_len, MAX_IMAGE_SIZE);
    if (err != ESP_OK || !img_data || img_len == 0) {
        ESP_LOGE(TAG, "Failed to fetch ezdata photo: %s", esp_err_to_name(err));
        hal.statusEventSend(OPERATION_EVENT_ERROR_IMAGE_READ);
        hal.playPromptSound(audio::PromptSound::RefreshFail);
        return false;
    }

    const char *url = ezdata_get_photo_url(index);
    if (!url) {
        ESP_LOGE(TAG, "Photo URL not found for index %d", index);
        hal.statusEventSend(OPERATION_EVENT_ERROR_IMAGE_READ);
        hal.playPromptSound(audio::PromptSound::RefreshFail);
        if (img_data) heap_caps_free(img_data);
        return false;
    }
    const char *dot = strrchr(url, '.');
    if (!dot || !get_image_size_from_memory(img_data, img_len, &image_width, &image_height, dot)) {
        ESP_LOGE(TAG, "Failed to read image size from memory");
        hal.statusEventSend(OPERATION_EVENT_ERROR_IMAGE_READ);
        hal.playPromptSound(audio::PromptSound::RefreshFail);
        if (img_data) heap_caps_free(img_data);
        return false;
    }

    float scale = std::min((float)_scr_w / image_width, (float)_scr_h / image_height);
    int draw_x  = (_scr_w - (int)(image_width * scale)) / 2;
    int draw_y  = (_scr_h - (int)(image_height * scale)) / 2;

    ESP_LOGD(TAG, "Image: %dx%d, scale: %.2f, draw: (%d,%d)", image_width, image_height, scale, draw_x, draw_y);

    CanvasLockGuard canvas_lock;
    hal.Canvas->fillScreen(TFT_WHITE);
    bool decoded = false;
    if (strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0) {
        decoded = hal.Canvas->drawJpg(img_data, img_len, draw_x, draw_y, 0, 0, 0, 0, scale, scale);
    } else if (strcasecmp(dot, ".bmp") == 0) {
        decoded = hal.Canvas->drawBmp(img_data, img_len, draw_x, draw_y, 0, 0, 0, 0, scale, scale);
    } else if (strcasecmp(dot, ".png") == 0) {
        EzdataYieldPngWrapper png_wrapper(img_data, img_len);
        decoded = hal.Canvas->drawPng(&png_wrapper, draw_x, draw_y, 0, 0, 0, 0, scale, scale);
    }
    heap_caps_free(img_data);
    if (!decoded) {
        hal.statusEventSend(OPERATION_EVENT_ERROR_IMAGE_READ);
        hal.playPromptSound(audio::PromptSound::RefreshFail);
        return false;
    }

    hal.statusEventSend(OPERATION_EVENT_REFRESH_START);
    app_manager_set_refresh_in_progress(true);
    const bool displayed = hal.pushCanvas();
    app_manager_set_refresh_in_progress(false);
    hal.statusEventSend(displayed ? OPERATION_EVENT_REFRESH_COMPLETE : OPERATION_EVENT_FAILED);
    hal.playPromptSound(displayed ? audio::PromptSound::RefreshSuccess : audio::PromptSound::RefreshFail);
    return displayed;
}

bool EzdataPhotoPush::displayPhotoStreaming(uint16_t index)
{
    using DisplayFailure  = ezdata_stream_policy::DisplayFailure;
    _last_display_failure = DisplayFailure::kTransient;

    uint16_t photo_count = (uint16_t)ezdata_get_photo_count();
    if (photo_count == 0 || index >= photo_count) {
        ESP_LOGE(TAG, "Invalid index or empty photo list");
        hal.statusEventSend(OPERATION_EVENT_ERROR_IMAGE_READ);
        hal.playPromptSound(audio::PromptSound::RefreshFail);
        return false;
    }

    const char *url = ezdata_get_photo_url(index);
    if (!url || !url[0]) {
        ESP_LOGE(TAG, "Photo URL not found for index %d", index);
        hal.statusEventSend(OPERATION_EVENT_ERROR_IMAGE_READ);
        hal.playPromptSound(audio::PromptSound::RefreshFail);
        return false;
    }

    ezdata_photo_stream_handle_t stream = nullptr;
    esp_err_t open_err                  = ezdata_photo_stream_open(index, MAX_STREAM_IMAGE_SIZE, &stream);
    if (open_err != ESP_OK || !stream) {
        if (open_err == ESP_ERR_INVALID_SIZE) _last_display_failure = DisplayFailure::kTooLarge;
        ESP_LOGE(TAG, "Failed to open photo stream: %s", esp_err_to_name(open_err));
        hal.statusEventSend(OPERATION_EVENT_ERROR_IMAGE_READ);
        hal.playPromptSound(audio::PromptSound::RefreshFail);
        return false;
    }

    EzdataStreamDataWrapper wrapper(stream);
    if (!wrapper.ready()) {
        wrapper.abort();
        ESP_LOGE(TAG, "Failed to allocate stream prefix buffer");
        hal.statusEventSend(OPERATION_EVENT_ERROR_IMAGE_READ);
        hal.playPromptSound(audio::PromptSound::RefreshFail);
        return false;
    }

    int image_width = 0, image_height = 0;
    ezdata_image_stream::Format format = ezdata_image_stream::kFormatUnknown;
    int probe_err                      = 0;
    if (!wrapper.probe(&image_width, &image_height, &format, &probe_err)) {
        wrapper.abort();
        if (probe_err == ezdata_image_stream::kErrTooLarge) _last_display_failure = DisplayFailure::kTooLarge;
        ESP_LOGE(TAG, "Failed to probe streamed image header: err=%d", probe_err);
        hal.statusEventSend(OPERATION_EVENT_ERROR_IMAGE_READ);
        hal.playPromptSound(audio::PromptSound::RefreshFail);
        return false;
    }

    float scale = std::min((float)_scr_w / image_width, (float)_scr_h / image_height);
    int draw_x  = (_scr_w - (int)(image_width * scale)) / 2;
    int draw_y  = (_scr_h - (int)(image_height * scale)) / 2;
    ESP_LOGD(TAG, "Stream image: %dx%d, fmt=%d, scale=%.2f, draw=(%d,%d)", image_width, image_height, (int)format,
             scale, draw_x, draw_y);

    bool displayed      = false;
    bool push_attempted = false;
    {
        CanvasLockGuard canvas_lock;
        hal.Canvas->fillScreen(TFT_WHITE);
        bool draw_ok = false;
        if (format == ezdata_image_stream::kFormatPng) {
            wrapper.enablePngYield();
            draw_ok = hal.Canvas->drawPng(&wrapper, draw_x, draw_y, 0, 0, 0, 0, scale, scale);
        } else if (format == ezdata_image_stream::kFormatJpeg) {
            draw_ok = hal.Canvas->drawJpg(&wrapper, draw_x, draw_y, 0, 0, 0, 0, scale, scale);
        } else if (format == ezdata_image_stream::kFormatBmp) {
            draw_ok = hal.Canvas->drawBmp(&wrapper, draw_x, draw_y, 0, 0, 0, 0, scale, scale);
        }

        bool finish_ok = draw_ok && wrapper.finish();
        if (finish_ok) {
            _last_display_failure = DisplayFailure::kNone;
            push_attempted        = true;
            hal.statusEventSend(OPERATION_EVENT_REFRESH_START);
            app_manager_set_refresh_in_progress(true);
            bool ok = hal.pushCanvas();
            app_manager_set_refresh_in_progress(false);
            if (!ok) _last_display_failure = DisplayFailure::kTransient;
            hal.statusEventSend(ok ? OPERATION_EVENT_REFRESH_COMPLETE : OPERATION_EVENT_FAILED);
            hal.playPromptSound(ok ? audio::PromptSound::RefreshSuccess : audio::PromptSound::RefreshFail);
            displayed = ok;
        } else {
            const int stream_err = wrapper.error();
            wrapper.abort();
            _last_display_failure = (stream_err == ezdata_image_stream::kErrTooLarge) ? DisplayFailure::kTooLarge
                                                                                      : DisplayFailure::kTransient;
        }
    }

    if (!displayed && !push_attempted) {
        ESP_LOGE(TAG, "Stream image decode or verification failed");
        hal.statusEventSend(OPERATION_EVENT_ERROR_IMAGE_READ);
        hal.playPromptSound(audio::PromptSound::RefreshFail);
    }
    return displayed;
}

std::string EzdataPhotoPush::buildStreamRetryKey(uint16_t index) const
{
    std::string key = std::to_string((unsigned)index);
    key.push_back('|');
    const char *url = ezdata_get_photo_url(index);
    if (url) key += url;
    if (_pending_record_refresh) {
        key.push_back('|');
        const char *record_url = ezdata_get_image_record_url();
        if (record_url) key += record_url;
        key.push_back('|');
        const char *update_time = ezdata_get_image_record_update_time();
        if (update_time) key += update_time;
        key.push_back('|');
        key += std::to_string((unsigned)ezdata_get_image_record_fingerprint());
    }
    return key;
}

void EzdataPhotoPush::resetStreamRetry()
{
    _stream_retry_count  = 0;
    _stream_retry_due_ms = 0;
    _last_offline_log_ms = 0;
    _stream_retry_key.clear();
}
