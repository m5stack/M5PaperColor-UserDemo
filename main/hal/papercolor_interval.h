/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <cstdint>

namespace papercolor {

static constexpr int kIntervalMinMinutes     = 1;
static constexpr int kIntervalMaxMinutes     = 1440;
static constexpr int kIntervalDefaultMinutes = 60;

static constexpr uint32_t kDefaultRefreshSettleMs = 1000;
static constexpr uint32_t kMaxRefreshSettleMs     = 800;

static constexpr int kShutdownSafetyMarginSeconds = 10;
static constexpr uint32_t kLowPowerBackoffBaseMs  = 5000;
static constexpr uint32_t kLowPowerBackoffMaxMs   = 60000;
static constexpr uint32_t kLowPowerIdleShutdownMs = 60000;
static constexpr uint32_t kPowerOffWaitTimeoutMs  = 5000;

/** @brief Returns the button refresh settle time for the active hardware model. */
inline uint32_t refresh_settle_ms(bool is_max)
{
    return is_max ? kMaxRefreshSettleMs : kDefaultRefreshSettleMs;
}

/** @brief Returns whether a pending navigation target resolves back to the currently displayed image. */
inline bool refresh_returns_to_current(uint16_t new_index, uint16_t current_index, bool has_current,
                                       bool force_rotation)
{
    return !force_rotation && has_current && new_index == current_index;
}

struct WakeDateTime {
    int year;    // full year
    int month;   // 1..12
    int day;     // 1..31
    int hour;    // 0..23
    int minute;  // 0..59
    int second;  // 0..59
};

/** @brief Returns whether a slideshow interval is within the supported range. */
inline bool interval_minutes_valid(int minutes)
{
    return minutes >= kIntervalMinMinutes && minutes <= kIntervalMaxMinutes;
}

/** @brief Returns whether low-power RTC wake scheduling is active. */
inline bool low_power_wake_schedule_active(bool low_power_enabled, bool auto_slideshow, int interval_minutes)
{
    return low_power_enabled && auto_slideshow && interval_minutes_valid(interval_minutes);
}

/** @brief Returns whether stale RTC alarm and PM1 RTC wake must be cleared. */
inline bool should_cancel_stale_rtc_wake(bool low_power_enabled, bool auto_slideshow, int interval_minutes)
{
    return !low_power_wake_schedule_active(low_power_enabled, auto_slideshow, interval_minutes);
}

/** @brief Returns the effective slideshow interval (0 disables auto mode). */
inline uint16_t slideshow_interval_minutes(bool auto_slideshow, int interval_minutes)
{
    return (auto_slideshow && interval_minutes_valid(interval_minutes)) ? (uint16_t)interval_minutes : 0;
}

/** @brief Converts an interval in minutes to milliseconds without 8-bit truncation. */
inline uint32_t interval_minutes_to_ms(uint16_t minutes)
{
    return (uint32_t)minutes * 60000UL;
}

inline bool is_leap_year(int year)
{
    return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

inline int days_in_month(int year, int month)
{
    static constexpr int kDaysInMonth[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) return 0;
    if (month == 2 && is_leap_year(year)) return 29;
    return kDaysInMonth[month - 1];
}

/**
 * @brief Adds an interval in minutes to a calendar date/time, rolling across day/month/year.
 *
 * Used by the low-power RTC wake scheduler. The interval must be in 1..1440 minutes.
 */
inline bool add_minutes_to_datetime(int year, int month, int day, int hour, int minute, int second,
                                    int interval_minutes, WakeDateTime* out)
{
    if (!out || !interval_minutes_valid(interval_minutes)) return false;
    if (year < 2000 || year > 2099) return false;
    if (month < 1 || month > 12) return false;
    if (day < 1 || day > days_in_month(year, month)) return false;
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59) return false;

    int total_minutes = hour * 60 + minute + interval_minutes;
    int extra_days    = total_minutes / 1440;
    int rem_minutes   = total_minutes % 1440;

    out->year   = year;
    out->month  = month;
    out->hour   = rem_minutes / 60;
    out->minute = rem_minutes % 60;
    out->second = second;

    int out_day = day + extra_days;
    while (out_day > days_in_month(out->year, out->month)) {
        out_day -= days_in_month(out->year, out->month);
        out->month++;
        if (out->month > 12) {
            out->month = 1;
            out->year++;
        }
    }
    out->day = out_day;
    return true;
}

/** @brief Validates calendar fields shared by RTC scheduling helpers. */
inline bool wake_datetime_valid(const WakeDateTime& dt)
{
    if (dt.year < 2000 || dt.year > 2099) return false;
    if (dt.month < 1 || dt.month > 12) return false;
    if (dt.day < 1 || dt.day > days_in_month(dt.year, dt.month)) return false;
    if (dt.hour < 0 || dt.hour > 23 || dt.minute < 0 || dt.minute > 59 || dt.second < 0 || dt.second > 59) {
        return false;
    }
    return true;
}

/** @brief Converts a calendar date/time to minutes since 2000-01-01 00:00. */
inline bool wake_datetime_to_minutes(const WakeDateTime& dt, int64_t* out_minutes)
{
    if (!out_minutes || !wake_datetime_valid(dt)) return false;
    int64_t days = 0;
    for (int y = 2000; y < dt.year; ++y) {
        days += is_leap_year(y) ? 366 : 365;
    }
    for (int m = 1; m < dt.month; ++m) {
        days += days_in_month(dt.year, m);
    }
    days += dt.day - 1;
    *out_minutes = days * 1440 + dt.hour * 60 + dt.minute;
    return true;
}

/** @brief Converts minutes since 2000-01-01 00:00 back to a calendar date/time. */
inline bool wake_minutes_to_datetime(int64_t minutes, WakeDateTime* out)
{
    if (!out || minutes < 0) return false;
    const int64_t max_minutes = (int64_t)100 * 366 * 1440;
    if (minutes >= max_minutes) return false;

    int64_t days  = minutes / 1440;
    const int rem = (int)(minutes % 1440);
    int year      = 2000;
    while (days >= (is_leap_year(year) ? 366 : 365)) {
        days -= is_leap_year(year) ? 366 : 365;
        ++year;
        if (year > 2099) return false;
    }
    int month = 1;
    while (days >= days_in_month(year, month)) {
        days -= days_in_month(year, month);
        ++month;
    }
    out->year   = year;
    out->month  = month;
    out->day    = (int)days + 1;
    out->hour   = rem / 60;
    out->minute = rem % 60;
    out->second = 0;
    return true;
}

/**
 * @brief Computes the next RTC wake slot on an anchor-based minute grid.
 *
 * The anchor is the minute of the RTC wake cycle (seconds are ignored because RX8130 alarms are
 * minute-granular). Slots are anchor + k * interval_minutes. All slots earlier than
 * now + safety_margin_seconds are skipped, which handles long refreshes and leaves shutdown margin.
 */
inline bool next_wake_after_anchor(const WakeDateTime& anchor, int interval_minutes, const WakeDateTime& now,
                                   int safety_margin_seconds, WakeDateTime* out, int* skipped_periods = nullptr)
{
    if (!out || !interval_minutes_valid(interval_minutes) || safety_margin_seconds < 0) return false;

    WakeDateTime anchor_minute = anchor;
    anchor_minute.second       = 0;
    int64_t anchor_abs         = 0;
    int64_t now_abs            = 0;
    if (!wake_datetime_to_minutes(anchor_minute, &anchor_abs)) return false;
    if (!wake_datetime_to_minutes(now, &now_abs)) return false;

    const int64_t anchor_seconds = anchor_abs * 60;
    const int64_t threshold_sec  = now_abs * 60 + now.second + safety_margin_seconds;
    const int64_t step_seconds   = (int64_t)interval_minutes * 60;
    int64_t skipped              = 0;
    if (anchor_seconds < threshold_sec) {
        const int64_t diff = threshold_sec - anchor_seconds;
        skipped            = (diff + step_seconds - 1) / step_seconds;
    }
    const int64_t target_minutes = anchor_abs + skipped * interval_minutes;
    if (!wake_minutes_to_datetime(target_minutes, out)) return false;
    if (skipped_periods) *skipped_periods = (int)skipped;
    return true;
}

/** @brief Returns whether the low-power idle shutdown condition is met. */
inline bool low_power_idle_shutdown_due(bool low_power_enabled, bool has_user_activity, bool has_ap_client,
                                        bool refresh_in_progress, uint32_t now_ms, uint32_t last_activity_ms,
                                        uint32_t idle_shutdown_ms = kLowPowerIdleShutdownMs)
{
    if (!low_power_enabled || has_user_activity || has_ap_client || refresh_in_progress) return false;
    if (last_activity_ms == 0) return false;
    return (uint32_t)(now_ms - last_activity_ms) >= idle_shutdown_ms;
}

/** @brief Exponential backoff for failed low-power scheduling/shutdown attempts, capped at 60 s. */
inline uint32_t low_power_retry_backoff_ms(int failure_count)
{
    if (failure_count <= 1) return kLowPowerBackoffBaseMs;
    uint32_t delay = kLowPowerBackoffBaseMs;
    for (int i = 1; i < failure_count && delay < kLowPowerBackoffMaxMs; ++i) {
        if (delay > kLowPowerBackoffMaxMs / 2) {
            delay = kLowPowerBackoffMaxMs;
            break;
        }
        delay *= 2;
    }
    return delay > kLowPowerBackoffMaxMs ? kLowPowerBackoffMaxMs : delay;
}

}  // namespace papercolor
