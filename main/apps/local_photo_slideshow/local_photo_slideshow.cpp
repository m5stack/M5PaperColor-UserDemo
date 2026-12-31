/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "local_photo_slideshow.h"
#include <cstring>
#include <cctype>
#include <algorithm>
#include <dirent.h>
#include <strings.h>
#include "esp_log.h"
#include "esp_log_level.h"
#include "esp_timer.h"
#include <M5Unified.h>
#include "hal/storage/hal_storage.h"
#include "hal/hal.h"
#include "hal/utils/audio/audio.h"
#include "hal/utils/image/image_utils.h"
#include "hal/utils/image/png_yield.h"
#include "freertos/task.h"
#include "apps/app_manager/app_manager.h"
#include "hal/papercolor_model.h"
#include "hal/papercolor_rotation.h"
#include "hal/papercolor_interval.h"
#include "default_album_runtime.h"

static const char *TAG = "Slideshow";

static constexpr uint8_t RX8130_RAM_INDEX_CURRENT_STORAGE = 0;

// Define an invalid index to represent "no photo is currently displayed"
#define NO_PHOTO 0xFFFF

namespace {

void resetPhotoIndexState(uint16_t &pending_index)
{
    pending_index = NO_PHOTO;
    hal.rx8130RamWrite(RX8130_RAM_INDEX_CURRENT_STORAGE, 0);
    hal.rx8130RamWrite(RX8130_RAM_INDEX_CURRENT_STORAGE + 1, 0);
}

esp_err_t selectStorageMedia(bool sd_inserted, bool &sd_fallback_locked)
{
    sd_fallback_locked = false;

    if (sd_inserted) {
        esp_err_t ret = hal_storage_init(APP_STORAGE_MEDIA_SDMMC);
        if (ret == ESP_OK) {
            return ESP_OK;
        }
        sd_fallback_locked = true;
        ESP_LOGW(TAG, "SD init failed, fallback to SPI flash: %s", esp_err_to_name(ret));
    }

    return hal_storage_init(APP_STORAGE_MEDIA_SPIFLASH);
}

void ensureStorageMedia(bool sd_inserted, bool &last_sd_inserted, bool &sd_fallback_locked, uint16_t &pending_index)
{
    if (!sd_inserted) {
        last_sd_inserted   = false;
        sd_fallback_locked = false;
    } else if (!last_sd_inserted) {
        last_sd_inserted   = true;
        sd_fallback_locked = false;
    }

    hal_storage_media_t target_media =
        (sd_inserted && !sd_fallback_locked) ? APP_STORAGE_MEDIA_SDMMC : APP_STORAGE_MEDIA_SPIFLASH;
    if (hal_storage_get_media() == target_media) {
        return;
    }

    esp_err_t ret = hal_storage_switch(target_media);
    if (ret == ESP_OK) {
        resetPhotoIndexState(pending_index);
        return;
    }

    if (!sd_inserted) {
        ESP_LOGW(TAG, "SPI flash switch failed: %s", esp_err_to_name(ret));
        return;
    }

    sd_fallback_locked = true;
    ESP_LOGW(TAG, "SD switch failed, fallback to SPI flash: %s", esp_err_to_name(ret));
    if (hal_storage_get_media() != APP_STORAGE_MEDIA_SPIFLASH) {
        esp_err_t fallback_ret = hal_storage_switch(APP_STORAGE_MEDIA_SPIFLASH);
        if (fallback_ret != ESP_OK) {
            ESP_LOGE(TAG, "SPI flash fallback switch failed: %s", esp_err_to_name(fallback_ret));
            return;
        }
    }
    resetPhotoIndexState(pending_index);
}

}  // namespace

/* ---------- millis() ---------- */
static inline uint32_t millis_()
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

/* ====================== Lifecycle ====================== */
void PhotoSlideshow::applyModelDefaultAlbum()
{
    if (!papercolor_is_max() || hal_storage_get_media() != APP_STORAGE_MEDIA_SPIFLASH) return;

    if (hal_storage_app_lock() != ESP_OK) {
        ESP_LOGW(TAG, "Failed to acquire storage for default album");
        return;
    }
    const bool local_fat_ready = (hal_storage_get_media() == APP_STORAGE_MEDIA_SPIFLASH);
    default_album_apply_for_model(papercolor_is_max(), local_fat_ready, _dir_path);
    hal_storage_app_unlock();
}

bool PhotoSlideshow::init(const char *dir_path, uint16_t interval_min)
{
    std::lock_guard<std::recursive_mutex> lock(_album_mutex);
    strncpy(_dir_path, dir_path, DIR_PATH_MAX - 1);
    _dir_path[DIR_PATH_MAX - 1] = '\0';
    _interval_min               = interval_min;
    _current_index              = NO_PHOTO;
    _pending_index              = NO_PHOTO;
    _running                    = false;
    _needs_refresh              = false;
    _force_rotation_refresh     = false;
    _settle_ms                  = papercolor::refresh_settle_ms(papercolor_is_max());
    _classic_buttons            = {};
    _last_sd_inserted           = hal.isSDCardInserted();
    _sd_fallback_locked         = false;
    _photo_list.clear();
    _scr_w = hal.Canvas->width();
    _scr_h = hal.Canvas->height();

    M5.Speaker.setVolume(papercolor_is_max() ? audio::kMaxPromptVolume : 120);

    esp_err_t storage_ret  = selectStorageMedia(_last_sd_inserted, _sd_fallback_locked);
    _default_album_checked = (storage_ret == ESP_OK && hal_storage_get_media() == APP_STORAGE_MEDIA_SPIFLASH);
    if (_default_album_checked) {
        applyModelDefaultAlbum();
    }

    scanPhotos();
    hal.statusEventSend(OPERATION_EVENT_STARTUP_SUCCESS);

    ESP_LOGI(TAG, "Init: Found %d photos, mode: %s%s", (int)_photo_list.size(), interval_min == 0 ? "manual" : "auto",
             interval_min > 0 ? (", interval: " + std::to_string(interval_min) + " min").c_str() : "");
    return true;
}

void PhotoSlideshow::deinit()
{
    std::lock_guard<std::recursive_mutex> lock(_album_mutex);
    stop();
    _photo_list.clear();
    _current_index = NO_PHOTO;
    _pending_index = NO_PHOTO;
}

/* ====================== Playback control ====================== */
void PhotoSlideshow::start()
{
    std::lock_guard<std::recursive_mutex> lock(_album_mutex);
    scanPhotos();  // Refresh the list first
    _auto_failed_index = NO_PHOTO;
    _running           = true;
    _current_index     = NO_PHOTO;
    _pending_index     = NO_PHOTO;
    _needs_refresh     = false;
    _last_refresh_ms   = millis_();

    if (!_photo_list.empty()) {
        uint8_t b0 = 0xff, b1 = 0xff;
        hal.rx8130RamRead(RX8130_RAM_INDEX_CURRENT, &b0);
        hal.rx8130RamRead(RX8130_RAM_INDEX_CURRENT + 1, &b1);
        _pending_index = (uint16_t)(b1 << 8 | b0);
    } else {
        // Starting without photos is fine; nothing will be displayed
        ESP_LOGW(TAG, "Start → No photos found, running in background...");
    }
}

void PhotoSlideshow::stop()
{
    std::lock_guard<std::recursive_mutex> lock(_album_mutex);
    _running       = false;
    _needs_refresh = false;
}

/* ====================== Manual navigation ====================== */
void PhotoSlideshow::next(uint32_t action_ms)
{
    std::lock_guard<std::recursive_mutex> lock(_album_mutex);
    // Rescan first; return immediately if there are no photos to avoid division by zero
    if (!rescanAndClamp()) {
        hal.statusEventSend(OPERATION_EVENT_FAILED);
        hal.playPromptSound(audio::PromptSound::RefreshFail);
        return;
    }
    hal.statusEventSend(OPERATION_EVENT_SUCCESS);
    uint16_t new_index = 0;
    if (_pending_index == NO_PHOTO) {
        new_index = 0;  // The screen was blank before, so show the first photo directly
    } else {
        new_index = (_pending_index + 1) % (uint16_t)_photo_list.size();
    }
    requestRefresh(new_index, action_ms);
}

void PhotoSlideshow::prev(uint32_t action_ms)
{
    std::lock_guard<std::recursive_mutex> lock(_album_mutex);
    if (!rescanAndClamp()) {
        hal.statusEventSend(OPERATION_EVENT_FAILED);
        hal.playPromptSound(audio::PromptSound::RefreshFail);
        return;
    }
    hal.statusEventSend(OPERATION_EVENT_SUCCESS);

    uint16_t photo_count = (uint16_t)_photo_list.size();
    uint16_t new_index   = 0;
    if (_pending_index == NO_PHOTO) {
        new_index = 0;
    } else {
        new_index = (_pending_index == 0) ? (photo_count - 1) : (_pending_index - 1);
    }
    requestRefresh(new_index, action_ms);
}

void PhotoSlideshow::goTo(uint16_t index)
{
    std::lock_guard<std::recursive_mutex> lock(_album_mutex);
    if (!rescanAndClamp()) return;
    index = index % (uint16_t)_photo_list.size();
    requestRefresh(index);
}

void PhotoSlideshow::setInterval(uint16_t min)
{
    std::lock_guard<std::recursive_mutex> lock(_album_mutex);
    _interval_min = min;
}
void PhotoSlideshow::setSettleTime(uint32_t ms)
{
    std::lock_guard<std::recursive_mutex> lock(_album_mutex);
    _settle_ms = ms;
}

bool PhotoSlideshow::runOneShotRefresh()
{
    std::lock_guard<std::recursive_mutex> lock(_album_mutex);
    if (!rescanAndClamp()) {
        ESP_LOGW(TAG, "One-shot local refresh skipped because no photos were found");
        return false;
    }

    uint8_t b0 = 0xff;
    uint8_t b1 = 0xff;
    hal.rx8130RamRead(RX8130_RAM_INDEX_CURRENT, &b0);
    hal.rx8130RamRead(RX8130_RAM_INDEX_CURRENT + 1, &b1);
    uint16_t stored_index = (uint16_t)(b1 << 8 | b0);
    _pending_index        = stored_index;
    clampIndices();

    uint16_t next_index = (_pending_index == NO_PHOTO) ? 0 : ((_pending_index + 1) % (uint16_t)_photo_list.size());
    ESP_LOGI(TAG, "One-shot → [%d/%d]: %s", next_index + 1, (int)_photo_list.size(), _photo_list[next_index].c_str());
    hal.setPromptSuppressed(true);
    const bool displayed = displayPhoto(next_index);
    hal.setPromptSuppressed(false);
    return displayed;
}

void PhotoSlideshow::toggleRotation()
{
    std::lock_guard<std::recursive_mutex> lock(_album_mutex);
    if (!rescanAndClamp() && !papercolor_is_max()) {
        hal.statusEventSend(OPERATION_EVENT_FAILED);
        return;
    }
    hal.statusEventSend(OPERATION_EVENT_SUCCESS);

    // Toggle between Rotation(0) landscape and Rotation(1) portrait
    uint8_t current = hal.Canvas->getRotation();
    uint8_t next    = (current == 0) ? 1 : 0;

    hal.settingsLock();
    hal.settings.rotation = next;
    hal.settingsUnlock();

    hal.Canvas->setRotation(next);

    // Update screen size
    _scr_w = hal.Canvas->width();
    _scr_h = hal.Canvas->height();

    ESP_LOGI(TAG, "Toggle rotation to %d", next);
    ESP_LOGI(TAG, "Toggle screen size to %d, %d", _scr_w, _scr_h);

    // Redisplay the current photo
    displayPhoto(_pending_index);
}

void PhotoSlideshow::rotateBy(int delta, uint32_t action_ms)
{
    std::lock_guard<std::recursive_mutex> lock(_album_mutex);
    rescanAndClamp();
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
    if (_pending_index == NO_PHOTO && _current_index != NO_PHOTO) _pending_index = _current_index;
    if (_pending_index != NO_PHOTO && !_photo_list.empty()) {
        if (_pending_index >= _photo_list.size()) _pending_index = _pending_index % (uint16_t)_photo_list.size();
        _needs_refresh  = true;
        _last_button_ms = action_ms ? action_ms : millis_();
    }
    ESP_LOGI(TAG, "Rotate by %d to %d, screen %d x %d", delta, (int)next, _scr_w, _scr_h);
}

void PhotoSlideshow::syncSettings()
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

/* ====================== Main loop ====================== */
void PhotoSlideshow::update()
{
    std::lock_guard<std::recursive_mutex> lock(_album_mutex);
    if (!_running) return;

    syncSettings();

    ensureStorageMedia(hal.isSDCardInserted(), _last_sd_inserted, _sd_fallback_locked, _pending_index);

    if (hal_storage_get_media() == APP_STORAGE_MEDIA_SPIFLASH) {
        if (!_default_album_checked) {
            _default_album_checked = true;
            applyModelDefaultAlbum();
        }
    } else {
        _default_album_checked = false;
    }

    // Check buttons
    handleButtons();

    // Check whether the settle delay has elapsed
    if (_needs_refresh) {
        if (millis_() - _last_button_ms >= _settle_ms) {
            if (!rescanAndClamp() || _pending_index == NO_PHOTO) {
                _needs_refresh          = false;
                _force_rotation_refresh = false;
                ESP_LOGW(TAG, "No photos after rescan, cancel refresh");
                return;
            }
            // Skip refresh only when something is already displayed (!= NO_PHOTO) and the index is unchanged
            if (papercolor::refresh_returns_to_current(_pending_index, _current_index, _current_index != NO_PHOTO,
                                                       _force_rotation_refresh)) {
                _needs_refresh = false;
                ESP_LOGI(TAG, "After rescan, pending == current, skip refresh");
                return;
            }
            _force_rotation_refresh = false;
            ESP_LOGI(TAG, "Settle OK → refreshing [%d/%d]: %s", _pending_index + 1, (int)_photo_list.size(),
                     _photo_list[_pending_index].c_str());
            _needs_refresh = false;
            displayPhoto(_pending_index);
        }
        return;
    }

    // ③ Auto slideshow (_interval_min > 0 and no refresh is pending)
    if (_interval_min > 0) {
        uint32_t interval_ms = papercolor::interval_minutes_to_ms(_interval_min);
        if (millis_() - _last_refresh_ms >= interval_ms) {
            // Always reset the time first to avoid scanning the SD card every frame when the directory is empty
            _last_refresh_ms = millis_();

            if (!rescanAndClamp()) {
                ESP_LOGD(TAG, "Auto: no photos, skip this interval");
                return;
            }

            // Skip a failed auto-play candidate on the next interval without committing it as displayed.
            const uint16_t cursor     = _auto_failed_index != NO_PHOTO ? _auto_failed_index : _current_index;
            const uint16_t next_index = cursor == NO_PHOTO ? 0 : (cursor + 1) % _photo_list.size();

            ESP_LOGI(TAG, "Auto → [%d/%d]: %s", next_index + 1, (int)_photo_list.size(),
                     _photo_list[next_index].c_str());
            hal.setPromptSuppressed(true);
            if (!displayPhoto(next_index)) _auto_failed_index = next_index;
            hal.setPromptSuppressed(false);
        }
    }
}

/* ====================== Status queries ====================== */
uint16_t PhotoSlideshow::getTotal() const
{
    std::lock_guard<std::recursive_mutex> lock(_album_mutex);
    return (uint16_t)_photo_list.size();
}
uint16_t PhotoSlideshow::getCurrentIndex() const
{
    std::lock_guard<std::recursive_mutex> lock(_album_mutex);
    return (_current_index == NO_PHOTO) ? 0 : _current_index;
}
uint16_t PhotoSlideshow::getPendingIndex() const
{
    std::lock_guard<std::recursive_mutex> lock(_album_mutex);
    return (_pending_index == NO_PHOTO) ? 0 : _pending_index;
}
bool PhotoSlideshow::isRunning() const
{
    std::lock_guard<std::recursive_mutex> lock(_album_mutex);
    return _running;
}
bool PhotoSlideshow::isWaitingSettle() const
{
    std::lock_guard<std::recursive_mutex> lock(_album_mutex);
    return _needs_refresh;
}

/* ====================== Button handling ====================== */
void PhotoSlideshow::handleButtons()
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

/* ============== Rescan ============== */
bool PhotoSlideshow::rescanAndClamp()
{
    bool has_photos = scanPhotos();
    clampIndices();
    if (!has_photos) {
        ESP_LOGD(TAG, "Rescan: directory empty");
        return false;
    }
    return true;
}

void PhotoSlideshow::clampIndices()
{
    uint16_t photo_count = (uint16_t)_photo_list.size();
    if (photo_count == 0) return;  // Preserve the NO_PHOTO state when empty

    // Only wrap out-of-range indices when not in the NO_PHOTO state
    if (_current_index != NO_PHOTO && _current_index >= photo_count) {
        _current_index = _current_index % photo_count;
    }
    if (_pending_index != NO_PHOTO && _pending_index >= photo_count) {
        _pending_index = _pending_index % photo_count;
    }
}

/* ================ Settle ================ */
void PhotoSlideshow::requestRefresh(uint16_t new_index, uint32_t action_ms)
{
    _pending_index = new_index;
    if (papercolor::refresh_returns_to_current(_pending_index, _current_index, _current_index != NO_PHOTO,
                                               _force_rotation_refresh)) {
        _needs_refresh = false;
        ESP_LOGI(TAG, "Back to current [%d/%d], cancel refresh", _current_index + 1, (int)_photo_list.size());
        return;
    }
    _needs_refresh  = true;
    _last_button_ms = action_ms ? action_ms : millis_();
    ESP_LOGI(TAG, "Pending -> [%d/%d]: %s", _pending_index + 1, (int)_photo_list.size(),
             _photo_list[_pending_index].c_str());
}

/* ====================== Display photo ====================== */
bool PhotoSlideshow::displayPhoto(uint16_t index)
{
    int image_width = 0, image_height = 0;

    if (index >= _photo_list.size()) {
        hal.playPromptSound(audio::PromptSound::RefreshFail);
        return false;
    }
    const std::string filename = _photo_list[index];
    const char *path           = filename.c_str();

    if (hal_storage_app_lock() != ESP_OK) {
        ESP_LOGE(TAG, "Failed to acquire storage for image: %s", path);
        hal.statusEventSend(OPERATION_EVENT_ERROR_IMAGE_READ);
        hal.playPromptSound(audio::PromptSound::RefreshFail);
        return false;
    }
    if (!get_image_size_from_file(path, &image_width, &image_height)) {
        hal_storage_app_unlock();
        ESP_LOGE(TAG, "Failed to read image size: %s", path);
        hal.statusEventSend(OPERATION_EVENT_ERROR_IMAGE_READ);
        hal.playPromptSound(audio::PromptSound::RefreshFail);
        return false;
    }

    app_manager_canvas_lock();
    float scale = std::min((float)_scr_w / image_width, (float)_scr_h / image_height);
    int draw_x  = (_scr_w - (int)(image_width * scale)) / 2;
    int draw_y  = (_scr_h - (int)(image_height * scale)) / 2;

    hal.Canvas->fillScreen(TFT_WHITE);

    const char *fname = strrchr(path, '/');
    fname             = fname ? fname + 1 : path;
    bool use_fastest  = (strncmp(fname, "imageN", 6) == 0);
    if (use_fastest) {
        M5.Display.setEpdMode(epd_mode_t::epd_fastest);
    }

    bool decoded    = false;
    const char *dot = strrchr(path, '.');
    if (dot && (strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0)) {
        decoded = hal.Canvas->drawJpgFile(path, draw_x, draw_y, 0, 0, 0, 0, scale, scale);
    } else if (dot && strcasecmp(dot, ".bmp") == 0) {
        decoded = hal.Canvas->drawBmpFile(path, draw_x, draw_y, 0, 0, 0, 0, scale, scale);
    } else if (dot && strcasecmp(dot, ".png") == 0) {
        png_yield::FileWrapper png(path);
        decoded = png.ready() && hal.Canvas->drawPng(&png, draw_x, draw_y, 0, 0, 0, 0, scale, scale);
    }

    bool displayed = false;
    if (decoded) {
        hal.statusEventSend(OPERATION_EVENT_REFRESH_START);
        app_manager_set_refresh_in_progress(true);
        displayed = hal.pushCanvas();
        app_manager_set_refresh_in_progress(false);
        hal.statusEventSend(displayed ? OPERATION_EVENT_REFRESH_COMPLETE : OPERATION_EVENT_FAILED);
    } else {
        ESP_LOGW(TAG, "Image decode failed: %s", path);
        hal.statusEventSend(OPERATION_EVENT_ERROR_IMAGE_READ);
    }
    if (use_fastest) {
        M5.Display.setEpdMode(epd_mode_t::epd_quality);
    }
    app_manager_canvas_unlock();
    hal_storage_app_unlock();
    hal.playPromptSound(displayed ? audio::PromptSound::RefreshSuccess : audio::PromptSound::RefreshFail);
    if (!displayed) return false;

    _auto_failed_index      = NO_PHOTO;
    _current_index          = index;
    _pending_index          = index;
    _needs_refresh          = false;
    _force_rotation_refresh = false;
    _last_refresh_ms        = millis_();
    hal.rx8130RamWrite(RX8130_RAM_INDEX_CURRENT, (uint8_t)(index & 0xFF));
    hal.rx8130RamWrite(RX8130_RAM_INDEX_CURRENT + 1, (uint8_t)(index >> 8));
    return true;
}

/* ====================== Display photo by path ====================== */
bool PhotoSlideshow::displayPhotoByPath(const char *path)
{
    std::lock_guard<std::recursive_mutex> lock(_album_mutex);
    if (path && rescanAndClamp()) {
        for (uint16_t i = 0; i < _photo_list.size(); ++i) {
            if (_photo_list[i] == path) {
                hal.armPromptFeedback();
                return displayPhoto(i);
            }
        }
    }
    hal.statusEventSend(OPERATION_EVENT_FAILED);
    return false;
}

/* ====================== File scan ====================== */
bool PhotoSlideshow::scanPhotos()
{
    _photo_list.clear();
    if (hal_storage_app_lock() != ESP_OK) {
        ESP_LOGW(TAG, "Failed to acquire storage for scanning: %s", _dir_path);
        return false;
    }
    DIR *dir = opendir(_dir_path);
    if (!dir) {
        hal_storage_app_unlock();
        ESP_LOGW(TAG, "Cannot open dir: %s", _dir_path);
        return false;
    }
    struct dirent *entry;
    while ((entry = readdir(dir)) != nullptr) {
        if (_photo_list.size() >= MAX_PHOTOS) break;
        if (entry->d_type == DT_DIR) continue;
        if (isImageFile(entry->d_name)) {
            std::string full = std::string(_dir_path) + "/" + entry->d_name;
            _photo_list.push_back(full);
        }
    }
    closedir(dir);
    hal_storage_app_unlock();
    std::sort(_photo_list.begin(), _photo_list.end());
    ESP_LOGD(TAG, "Scanned %d photos in %s", (int)_photo_list.size(), _dir_path);
    return !_photo_list.empty();
}

bool PhotoSlideshow::isImageFile(const char *filename)
{
    const char *dot = strrchr(filename, '.');
    if (!dot) return false;
    return strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0 || strcasecmp(dot, ".bmp") == 0 ||
           strcasecmp(dot, ".png") == 0;
}
