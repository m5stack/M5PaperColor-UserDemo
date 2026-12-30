/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "apps/app_manager/classic_buttons.h"

#include "ezdata_image_limits.h"

namespace ezdata_stream_policy {

enum class DisplayFailure : uint8_t {
    kNone      = 0,
    kTransient = 1,
    kTooLarge  = 2,
};

// Short in-round retries stay capped (STREAM_RETRY_MAX attempts at 2s/4s/8s). After a
// terminal failure of a record-driven refresh, the same record version may only be
// re-armed after a capped cooldown so permanent errors cannot hot-loop on 5s polls.
static constexpr uint32_t kRecordFailCooldownBaseMs = 30000;
static constexpr uint32_t kRecordFailCooldownMaxMs  = 300000;

inline std::string makeRecordKey(const char* url, const char* update_time)
{
    std::string key = url ? url : "";
    key.push_back('|');
    if (update_time) key += update_time;
    return key;
}

inline bool sameRecordVersion(const std::string& url, const std::string& update_time, const char* other_url,
                              const char* other_update_time)
{
    return url == (other_url ? other_url : "") && update_time == (other_update_time ? other_update_time : "");
}

struct RecordFailureGate {
    std::string key;
    uint32_t due_ms = 0;
    uint8_t rounds  = 0;
    bool active     = false;
    bool permanent  = false;

    void reset()
    {
        key.clear();
        due_ms    = 0;
        rounds    = 0;
        active    = false;
        permanent = false;
    }

    bool sameVersion(const std::string& target_key) const
    {
        return active && key == target_key;
    }

    bool coolingDown(const std::string& target_key, uint32_t now_ms) const
    {
        return active && key == target_key && (permanent || (int32_t)(now_ms - due_ms) < 0);
    }

    bool permanentlyBlocked(const std::string& target_key) const
    {
        return active && permanent && key == target_key;
    }

    void clearIfVersionDiffers(const std::string& target_key)
    {
        if (active && key != target_key) reset();
    }

    // A verified size-limit failure cannot recover by retrying the exact same version.
    // Only a new version, reconnect-safe state retention, or an explicit manual refresh
    // can clear this block; failures keep the previous displayed image and fingerprint.
    void blockPermanent(const std::string& target_key)
    {
        active    = true;
        key       = target_key;
        due_ms    = 0;
        rounds    = 0;
        permanent = true;
    }

    uint32_t armFailure(const std::string& target_key, uint32_t now_ms)
    {
        if (!active || key != target_key) {
            active = true;
            key    = target_key;
            rounds = 0;
        }
        permanent = false;
        if (rounds < 5) ++rounds;
        uint32_t cooldown = (rounds >= 5) ? kRecordFailCooldownMaxMs : (kRecordFailCooldownBaseMs << (rounds - 1));
        if (cooldown > kRecordFailCooldownMaxMs) cooldown = kRecordFailCooldownMaxMs;
        due_ms = now_ms + cooldown;
        return cooldown;
    }
};

inline bool resolveFailureRecordKey(bool pending_record, const std::string& pending_url,
                                    const std::string& pending_time, const char* record_url, const char* record_time,
                                    const char* photo_url, std::string* out_key)
{
    if (!out_key) return false;
    if (pending_record && !pending_url.empty()) {
        *out_key = makeRecordKey(pending_url.c_str(), pending_time.c_str());
        return true;
    }
    if (record_url && record_url[0] && photo_url && photo_url[0] && std::string(record_url) == photo_url) {
        *out_key = makeRecordKey(record_url, record_time ? record_time : "");
        return true;
    }
    return false;
}

inline bool retainRecordRefreshOnRotate(bool pending, const std::string& pending_url, const char* target_url)
{
    return pending && !pending_url.empty() && target_url && pending_url == target_url;
}

inline bool canCommitRecordRefresh(bool pending, bool has_record, const char* shown_url, const std::string& target_url,
                                   const std::string& target_time, const char* record_url, const char* record_time)
{
    if (!pending || !has_record || !shown_url || !shown_url[0] || !record_url || !record_url[0]) return false;
    if (target_url.empty() || target_url != shown_url || target_url != record_url) return false;
    if (!target_time.empty() && (!record_time || target_time != record_time)) return false;
    return true;
}

}  // namespace ezdata_stream_policy

/**
 * @brief Ezdata photo push mode controller.
 */
class EzdataPhotoPush {
public:
    /**
     * @brief Initializes the Ezdata photo push mode.
     *
     * @param interval_min Auto-refresh interval in minutes. A value of 0 disables auto-refresh.
     *
     * @return True on success, otherwise false.
     */
    bool init(uint16_t interval_min = 0);

    /**
     * @brief Releases Ezdata mode resources.
     */
    void deinit();

    /**
     * @brief Starts Ezdata mode processing.
     */
    void start();

    /**
     * @brief Stops Ezdata mode processing.
     */
    void stop();

    /**
     * @brief Runs the periodic Ezdata update.
     */
    void update();

    /**
     * @brief Advances to the next image.
     */
    void next(uint32_t action_ms = 0);

    /**
     * @brief Moves to the previous image.
     */
    void prev(uint32_t action_ms = 0);

    /**
     * @brief Selects an image by index.
     *
     * @param index Zero-based image index.
     */
    void goTo(uint16_t index);

    /**
     * @brief Toggles the display rotation used for image rendering.
     */
    void rotateBy(int delta, uint32_t action_ms = 0);
    void toggleRotation();

    /**
     * @brief Updates the auto-refresh interval.
     *
     * @param min Auto-refresh interval in minutes. A value of 0 disables auto-refresh.
     */
    void setInterval(uint16_t min);

    /**
     * @brief Updates the settle delay before applying a pending refresh.
     *
     * @param ms Settle time in milliseconds.
     */
    void setSettleTime(uint32_t ms);

    /**
     * @brief Forces a single refresh pass.
     *
     * @return True if a refresh was performed, otherwise false.
     */
    bool runOneShotRefresh();

    /**
     * @brief Returns the number of tracked images.
     *
     * @return Total image count.
     */
    uint16_t getTotal() const;

    /**
     * @brief Returns the index of the image currently shown on screen.
     *
     * @return Current image index.
     */
    uint16_t getCurrentIndex() const;

    /**
     * @brief Returns the index selected for the next refresh.
     *
     * @return Pending image index.
     */
    uint16_t getPendingIndex() const;

    /**
     * @brief Indicates whether Ezdata mode processing is active.
     *
     * @return True if running, otherwise false.
     */
    bool isRunning() const;

    /**
     * @brief Indicates whether the mode is waiting for settle time.
     *
     * @return True if waiting, otherwise false.
     */
    bool isWaitingSettle() const;

    /**
     * @brief Redraws the EzData binding/remote QR code on demand.
     */
    void showRemoteCodeQrcode();

private:
    static constexpr uint16_t MAX_PHOTOS                         = 200;
    static constexpr uint32_t DEFAULT_SETTLE_MS                  = 1000;
    static constexpr size_t MAX_IMAGE_SIZE                       = ezdata_image_limits::kC151MaxBytes;
    static constexpr size_t MAX_STREAM_IMAGE_SIZE                = ezdata_image_limits::kMaxModelMaxBytes;
    static constexpr uint8_t STREAM_RETRY_MAX                    = 3;
    static constexpr uint32_t STREAM_RETRY_BASE_MS               = 2000;
    static constexpr uint8_t ONESHOT_MAX_ATTEMPTS                = 3;
    static constexpr uint8_t RX8130_RAM_INDEX_EZDATA_CURRENT     = 2;
    static constexpr uint8_t RX8130_RAM_INDEX_EZDATA_FINGERPRINT = 3;

    int _scr_w = 0;
    int _scr_h = 0;

    uint16_t _current_index = 0;
    uint16_t _pending_index = 0;
    uint16_t _interval_min  = 0;
    uint32_t _settle_ms     = DEFAULT_SETTLE_MS;

    volatile bool _running               = false;
    bool _needs_refresh                  = false;
    bool _force_refresh_for_image_update = false;
    bool _force_rotation_refresh         = false;
    bool _binding_qrcode_scheduled       = false;
    bool _binding_qrcode_shown_once      = false;
    bool _startup_state_initialized      = false;
    bool _pending_record_refresh         = false;
    std::string _pending_record_url;
    std::string _pending_record_update_time;
    ezdata_stream_policy::RecordFailureGate _record_failure_gate;
    ezdata_stream_policy::DisplayFailure _last_display_failure = ezdata_stream_policy::DisplayFailure::kNone;
    bool _was_offline                                          = false;
    uint8_t _stream_retry_count                                = 0;
    uint32_t _stream_retry_due_ms                              = 0;
    uint32_t _last_offline_log_ms                              = 0;
    std::string _stream_retry_key;
    std::string _displayed_image_url;
    std::string _displayed_image_update_time;

    uint32_t _last_refresh_ms = 0;
    uint32_t _last_button_ms  = 0;
    papercolor::ClassicButtonState _classic_buttons;

    void syncSettings();
    int findPhotoIndexByUrl(const char* url) const;
    void syncTrackedIndicesWithList();
    void clampIndices();
    bool displayPhoto(uint16_t index);
    bool displayPhotoStreaming(uint16_t index);
    bool resolveFailureRecordKey(uint16_t index, std::string* out_key) const;
    std::string buildStreamRetryKey(uint16_t index) const;
    void resetStreamRetry();
    bool isDisplayedImageRecord(const char* url, const char* update_time) const;
    void rememberDisplayedImageRecord(const char* url, const char* update_time);
    void handleButtons();
    void requestRefresh(uint16_t new_index, uint32_t action_ms = 0);
};
