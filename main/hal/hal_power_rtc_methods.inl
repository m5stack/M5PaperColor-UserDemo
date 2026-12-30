/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 *
 * Private HAL power and RTC member definitions. Included once by hal.cpp
 * after millis_() is available; keeps UNITY-build symbols unchanged.
 */
bool Hal::lowPowerModeEnabled() const
{
    return settings.low_power_mode;
}

bool Hal::isRtcWakeBoot() const
{
    return _is_rtc_wake_boot;
}

void Hal::detectWakeSource()
{
    _is_rtc_wake_boot = false;

    uint8_t wake_source = 0;
    if (pm1.getWakeSource(&wake_source, M5PM1_CLEAN_NONE) != M5PM1_OK) {
        return;
    }

    _is_rtc_wake_boot = (wake_source & M5PM1_WAKE_SRC_EXT_WAKE) != 0;
}

bool Hal::captureWakeAnchor()
{
    HalSensorLockGuard sensor_lock(this);

    m5::rtc_date_t date;
    m5::rtc_time_t time;
    if (!M5.Rtc.getDateTime(&date, &time)) {
        _has_wake_anchor = false;
        ESP_LOGW(TAG, "Low-power wake anchor: RTC read failed");
        return false;
    }
    papercolor::WakeDateTime now = {(int)date.year,  (int)date.month,   (int)date.date,
                                    (int)time.hours, (int)time.minutes, (int)time.seconds};
    if (!papercolor::wake_datetime_valid(now)) {
        _has_wake_anchor = false;
        ESP_LOGW(TAG, "Low-power wake anchor: invalid RTC %04d-%02d-%02d %02d:%02d:%02d (millis=%u)", now.year,
                 now.month, now.day, now.hour, now.minute, now.second, (unsigned)millis_());
        return false;
    }
    now.second       = 0;  // RX8130 alarm is minute-granular.
    _wake_anchor     = now;
    _has_wake_anchor = true;
    ESP_LOGI(TAG, "Low-power wake anchor captured: RTC=%04d-%02d-%02d %02d:%02d (millis=%u)", now.year, now.month,
             now.day, now.hour, now.minute, (unsigned)millis_());
    return true;
}

bool Hal::configureRtcWakePin()
{
    if (papercolor_is_max()) {
        if (pm1.clearWakeSource(M5PM1_WAKE_SRC_EXT_WAKE) != M5PM1_OK) return false;
        if (pm1.gpioSetMode(RTC_WAKE_GPIO, M5PM1_GPIO_MODE_INPUT) != M5PM1_OK) return false;
        if (pm1.gpioSetPull(RTC_WAKE_GPIO, M5PM1_GPIO_PULL_UP) != M5PM1_OK) return false;
        if (pm1.gpioSetFunc(RTC_WAKE_GPIO, M5PM1_GPIO_FUNC_WAKE) != M5PM1_OK) return false;
        if (pm1.gpioSetWakeEdge(RTC_WAKE_GPIO, M5PM1_GPIO_WAKE_FALLING) != M5PM1_OK) return false;
        if (pm1.gpioSetWakeEnable(RTC_WAKE_GPIO, true) != M5PM1_OK) return false;
        return true;
    }

    if (pm1.gpioSetFunc(RTC_WAKE_GPIO, M5PM1_GPIO_FUNC_WAKE) != M5PM1_OK) return false;
    if (pm1.gpioSetPull(RTC_WAKE_GPIO, M5PM1_GPIO_PULL_UP) != M5PM1_OK) return false;
    if (pm1.gpioSetWakeEdge(RTC_WAKE_GPIO, M5PM1_GPIO_WAKE_FALLING) != M5PM1_OK) return false;
    if (pm1.gpioSetWakeEnable(RTC_WAKE_GPIO, true) != M5PM1_OK) return false;
    return true;
}

bool Hal::scheduleNextWakeMinutes(int interval_minutes)
{
    if (!papercolor::interval_minutes_valid(interval_minutes)) {
        ESP_LOGE(TAG, "RTC wake schedule: invalid interval %d", interval_minutes);
        return false;
    }
    HalSensorLockGuard sensor_lock(this);

    m5::rtc_date_t date;
    m5::rtc_time_t time;
    if (!M5.Rtc.getDateTime(&date, &time)) {
        uint8_t raw[7] = {};
        if (!M5.In_I2C.readRegister(0x32, 0x10, raw, sizeof(raw), 400000)) {
            ESP_LOGE(TAG, "RTC wake schedule: RX8130 I2C read failed (clock left untouched)");
            return false;
        }
        ESP_LOGW(TAG,
                 "RTC wake schedule: invalid RX8130 clock registers %02X %02X %02X %02X %02X %02X %02X; "
                 "initializing clock",
                 raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6]);
        struct tm fallback = {};
        fallback.tm_year   = 2026 - 1900;
        fallback.tm_mon    = 0;
        fallback.tm_mday   = 1;
        fallback.tm_hour   = 0;
        fallback.tm_min    = 0;
        fallback.tm_sec    = 0;
        mktime(&fallback);
        if (!M5.Rtc.setDateTime(&fallback) || !M5.Rtc.getDateTime(&date, &time)) {
            ESP_LOGE(TAG, "RTC wake schedule: RX8130 clock initialization failed");
            return false;
        }
    }

    const papercolor::WakeDateTime now = {(int)date.year,  (int)date.month,   (int)date.date,
                                          (int)time.hours, (int)time.minutes, (int)time.seconds};
    if (!papercolor::wake_datetime_valid(now)) {
        ESP_LOGE(TAG, "RTC wake schedule: invalid RTC date/time %04d-%02d-%02d %02d:%02d:%02d (millis=%u)", now.year,
                 now.month, now.day, now.hour, now.minute, now.second, (unsigned)millis_());
        return false;
    }

    papercolor::WakeDateTime anchor = now;
    anchor.second                   = 0;
    const char* anchor_source       = "current-minute";
    if (_has_wake_anchor && papercolor::wake_datetime_valid(_wake_anchor)) {
        anchor        = _wake_anchor;
        anchor_source = "captured-wake";
    }

    papercolor::WakeDateTime next = {};
    int skipped                   = 0;
    if (!papercolor::next_wake_after_anchor(anchor, interval_minutes, now, papercolor::kShutdownSafetyMarginSeconds,
                                            &next, &skipped)) {
        ESP_LOGE(TAG,
                 "RTC wake schedule: invalid plan anchor=%04d-%02d-%02d %02d:%02d now=%04d-%02d-%02d "
                 "%02d:%02d:%02d interval=%d",
                 anchor.year, anchor.month, anchor.day, anchor.hour, anchor.minute, now.year, now.month, now.day,
                 now.hour, now.minute, now.second, interval_minutes);
        return false;
    }

    struct tm tm_now = {};
    tm_now.tm_year   = next.year - 1900;
    tm_now.tm_mon    = next.month - 1;
    tm_now.tm_mday   = next.day;
    tm_now.tm_hour   = next.hour;
    tm_now.tm_min    = next.minute;
    tm_now.tm_sec    = next.second;

    if (M5.Rtc.setAlarmIRQ(&tm_now) <= 0) {
        ESP_LOGE(TAG,
                 "RTC wake schedule: RX8130 setAlarmIRQ failed for %04d-%02d-%02d %02d:%02d "
                 "(now=%04d-%02d-%02d %02d:%02d:%02d interval=%d)",
                 next.year, next.month, next.day, next.hour, next.minute, now.year, now.month, now.day, now.hour,
                 now.minute, now.second, interval_minutes);
        return false;
    }
    ESP_LOGI(TAG,
             "RTC wake scheduled: now=%04d-%02d-%02d %02d:%02d:%02d anchor=%04d-%02d-%02d %02d:%02d(%s) "
             "interval=%d margin=%ds skipped=%d next=%04d-%02d-%02d %02d:%02d (millis=%u)",
             now.year, now.month, now.day, now.hour, now.minute, now.second, anchor.year, anchor.month, anchor.day,
             anchor.hour, anchor.minute, anchor_source, interval_minutes, papercolor::kShutdownSafetyMarginSeconds,
             skipped, next.year, next.month, next.day, next.hour, next.minute, (unsigned)millis_());
    return true;
}

bool Hal::cancelRtcWake()
{
    HalSensorLockGuard sensor_lock(this);
    bool ok = true;
    if (!M5.Rtc.disableIRQ()) {
        ESP_LOGW(TAG, "RTC wake cancel: RX8130 disableIRQ failed");
        ok = false;
    }
    if (!M5.Rtc.clearIRQ()) {
        ESP_LOGW(TAG, "RTC wake cancel: RX8130 clearIRQ failed");
        ok = false;
    }
    if (pm1.gpioSetWakeEnable(RTC_WAKE_GPIO, false) != M5PM1_OK) {
        ESP_LOGW(TAG, "RTC wake cancel: PM1 RTC wake disable failed");
        ok = false;
    }
    if (pm1.clearWakeSource(M5PM1_WAKE_SRC_EXT_WAKE) != M5PM1_OK) {
        ESP_LOGW(TAG, "RTC wake cancel: PM1 EXT_WAKE clear failed");
        ok = false;
    }
    _has_wake_anchor = false;
    ESP_LOGI(TAG, "RTC wake canceled: alarm=off pm1_rtc_wake=off power_key=kept ok=%d (millis=%u)", (int)ok,
             (unsigned)millis_());
    return ok;
}

void Hal::clearWakeFlags()
{
    HalSensorLockGuard sensor_lock(this);
    uint8_t src = 0;
    pm1.getWakeSource(&src, M5PM1_CLEAN_ALL);
    M5.Rtc.clearIRQ();
    pm1.timerClear();
    if (papercolor_is_max()) {
        uint8_t status = 0;
        (void)pm1.irqGetGpioStatus(&status, M5PM1_CLEAN_ALL);
        (void)pm1.irqGetBtnStatus(&status, M5PM1_CLEAN_ALL);
        (void)pm1.irqGetSysStatus(&status, M5PM1_CLEAN_ALL);
    }
}

bool Hal::powerOffIssued() const
{
    return _power_off_issued;
}

bool Hal::powerOffBusy() const
{
    return _power_off_attempting || _power_off_issued;
}

bool Hal::powerOffGpiosReleased() const
{
    return _max_poweroff_issued;
}

bool Hal::powerOff()
{
    if (_power_off_issued) {
        ESP_LOGW(TAG, "powerOff skipped: shutdown already issued (gpios_released=%d millis=%u)",
                 (int)_max_poweroff_issued, (unsigned)millis_());
        return false;
    }

    _power_off_attempting = true;
    if (papercolor_is_max()) {
        if (_max_poweroff_issued) {
            _power_off_issued     = true;
            _power_off_attempting = false;
            ESP_LOGW(TAG, "MAX powerOff skipped: GPIOs already released (millis=%u)", (unsigned)millis_());
            return false;
        }
        uint8_t status = 0;
        (void)pm1.getWakeSource(&status, M5PM1_CLEAN_ALL);
        (void)pm1.irqGetGpioStatus(&status, M5PM1_CLEAN_ALL);
        (void)pm1.irqGetBtnStatus(&status, M5PM1_CLEAN_ALL);
        (void)pm1.irqGetSysStatus(&status, M5PM1_CLEAN_ALL);
        if (!max_wait_rtc_line_idle(pm1, 3000)) {
            _power_off_attempting = false;
            ESP_LOGW(TAG, "MAX powerOff canceled before commit: RTC wake line not idle (millis=%u)",
                     (unsigned)millis_());
            return false;
        }
        const bool ok = max_pm1_power_off_hw(pm1);
        if (ok) {
            _max_poweroff_issued  = true;
            _power_off_issued     = true;
            _power_off_attempting = false;
            ESP_LOGI(TAG, "MAX powerOff issued; GPIOs released (millis=%u)", (unsigned)millis_());
        } else {
            _power_off_attempting = false;
            ESP_LOGW(TAG, "MAX powerOff failed before commit; retry allowed (millis=%u)", (unsigned)millis_());
        }
        return ok;
    }

    const m5pm1_err_t err = pm1.sysCmd(M5PM1_SYS_CMD_OFF);
    if (err != M5PM1_OK) {
        _power_off_attempting = false;
        ESP_LOGE(TAG, "PowerOff command failed before commit: %d (millis=%u)", (int)err, (unsigned)millis_());
        return false;
    }
    _power_off_issued     = true;
    _power_off_attempting = false;
    ESP_LOGI(TAG, "PowerOff command issued (millis=%u)", (unsigned)millis_());
    return true;
}

/**
 * @brief  Write one byte to RX8130CE RAM
 * @param  index  Address index 0~3 (corresponding to registers 0x20~0x23)
 * @param  value  Value to write, 0~255
 * @return true on success
 */
bool Hal::rx8130RamWrite(uint8_t index, uint8_t value)
{
    if (index >= RX8130_RAM_SIZE) return false;
    HalSensorLockGuard sensor_lock(this);

    uint8_t buf[2];
    buf[0] = RX8130_RAM_BASE + index;  // Register address
    buf[1] = value;                    // Data

    if (!M5.In_I2C.start(RX8130_ADDR, false, 400000)) return false;
    M5.In_I2C.write(buf, 2);
    M5.In_I2C.stop();
    return true;
}

/**
 * @brief  Read one byte from RX8130CE RAM
 * @param  index  Address index 0~3 (corresponding to registers 0x20~0x23)
 * @param  value  Pointer to store the read value
 * @return true on success
 */
bool Hal::rx8130RamRead(uint8_t index, uint8_t* value)
{
    if (index >= RX8130_RAM_SIZE || value == nullptr) return false;
    HalSensorLockGuard sensor_lock(this);

    uint8_t reg = RX8130_RAM_BASE + index;

    // Write the register address first
    if (!M5.In_I2C.start(RX8130_ADDR, false, 400000)) return false;
    M5.In_I2C.write(&reg, 1);
    M5.In_I2C.stop();

    // Then read the data
    if (!M5.In_I2C.start(RX8130_ADDR, true, 400000)) return false;
    M5.In_I2C.read(value, 1);
    M5.In_I2C.stop();
    return true;
}
