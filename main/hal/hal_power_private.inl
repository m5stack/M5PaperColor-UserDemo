/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 *
 * Private HAL power/RTC implementation. Included by hal.cpp so the helpers
 * keep internal linkage and stay out of the component source list; this is
 * not a standalone translation unit.
 */
constexpr gpio_num_t kMaxI2cSda  = GPIO_NUM_1;
constexpr gpio_num_t kMaxI2cScl  = GPIO_NUM_2;
constexpr gpio_num_t kMaxRtcIrq  = GPIO_NUM_4;
constexpr gpio_num_t kMaxSdDet   = GPIO_NUM_17;
constexpr gpio_num_t kMaxChgSta  = GPIO_NUM_18;
constexpr gpio_num_t kMaxSpkShdn = GPIO_NUM_45;
constexpr uint8_t kRx8130Addr    = 0x32;
constexpr uint8_t kRx8130RegFlag = 0x1D;
constexpr uint8_t kRx8130FlagTf  = 0x10;

bool s_max_sd_det_ready = false;

void recover_i2c_pins(gpio_num_t scl, gpio_num_t sda)
{
    gpio_config_t cfg = {};
    cfg.pin_bit_mask  = (1ULL << scl) | (1ULL << sda);
    cfg.mode          = GPIO_MODE_INPUT_OUTPUT_OD;
    cfg.pull_up_en    = GPIO_PULLUP_ENABLE;
    cfg.pull_down_en  = GPIO_PULLDOWN_DISABLE;
    cfg.intr_type     = GPIO_INTR_DISABLE;
    gpio_config(&cfg);

    gpio_set_level(sda, 1);
    gpio_set_level(scl, 1);
    esp_rom_delay_us(10);

    for (int i = 0; i < 9; i++) {
        gpio_set_level(scl, 0);
        esp_rom_delay_us(5);
        gpio_set_level(scl, 1);
        esp_rom_delay_us(5);
        if (gpio_get_level(sda) == 1) {
            break;
        }
    }

    gpio_set_level(sda, 0);
    esp_rom_delay_us(5);
    gpio_set_level(scl, 1);
    esp_rom_delay_us(5);
    gpio_set_level(sda, 1);
    esp_rom_delay_us(5);

    gpio_reset_pin(scl);
    gpio_reset_pin(sda);
}

void max_configure_gpio_input_pullup(gpio_num_t pin)
{
    gpio_config_t cfg = {};
    cfg.pin_bit_mask  = 1ULL << pin;
    cfg.mode          = GPIO_MODE_INPUT;
    cfg.pull_up_en    = GPIO_PULLUP_ENABLE;
    cfg.pull_down_en  = GPIO_PULLDOWN_DISABLE;
    cfg.intr_type     = GPIO_INTR_DISABLE;
    (void)gpio_config(&cfg);
}

void max_sd_det_ensure(void)
{
    if (s_max_sd_det_ready) return;

    gpio_reset_pin(kMaxSdDet);
    (void)gpio_hold_dis(kMaxSdDet);
    max_configure_gpio_input_pullup(kMaxSdDet);
    vTaskDelay(pdMS_TO_TICKS(50));
    s_max_sd_det_ready = true;
}

void max_release_unused_gpios(uint64_t keep_mask)
{
    static const gpio_num_t board_pins[] = {
        GPIO_NUM_0,  GPIO_NUM_1,  GPIO_NUM_2,  GPIO_NUM_3,  GPIO_NUM_9,  GPIO_NUM_4,  GPIO_NUM_5,  GPIO_NUM_17,
        GPIO_NUM_18, GPIO_NUM_19, GPIO_NUM_20, GPIO_NUM_7,  GPIO_NUM_15, GPIO_NUM_16, GPIO_NUM_10, GPIO_NUM_11,
        GPIO_NUM_13, GPIO_NUM_12, GPIO_NUM_6,  GPIO_NUM_14, GPIO_NUM_21, GPIO_NUM_47, GPIO_NUM_48, GPIO_NUM_46,
        GPIO_NUM_42, GPIO_NUM_41, GPIO_NUM_40, GPIO_NUM_38, GPIO_NUM_39, GPIO_NUM_45, GPIO_NUM_8,
    };

    uint64_t release_mask = 0;
    if ((keep_mask & (1ULL << GPIO_NUM_48)) == 0) {
        (void)gpio_set_direction(GPIO_NUM_48, GPIO_MODE_OUTPUT);
        (void)gpio_set_level(GPIO_NUM_48, 0);
    }
    for (gpio_num_t pin : board_pins) {
        if ((keep_mask & (1ULL << pin)) == 0) {
            release_mask |= 1ULL << pin;
            (void)gpio_hold_dis(pin);
            (void)rtc_gpio_deinit(pin);
        }
    }
    if (release_mask == 0) return;

    gpio_config_t released = {};
    released.pin_bit_mask  = release_mask;
    released.mode          = GPIO_MODE_DISABLE;
    released.pull_up_en    = GPIO_PULLUP_DISABLE;
    released.pull_down_en  = GPIO_PULLDOWN_DISABLE;
    released.intr_type     = GPIO_INTR_DISABLE;
    (void)gpio_config(&released);
}

bool max_wait_rtc_line_idle(M5PM1& pm1, int timeout_ms)
{
    const int loops = timeout_ms / 50;
    for (int i = 0; i < loops; ++i) {
        bool idle = false;
        {
            HalSensorLockGuard sensor_lock(&hal);
            uint8_t g2       = 0;
            uint8_t irq_gpio = 0;
            uint8_t flag     = 0;
            if (pm1.gpioGetInput(M5PM1_GPIO_NUM_2, &g2) != M5PM1_OK ||
                pm1.irqGetGpioStatus(&irq_gpio, M5PM1_CLEAN_NONE) != M5PM1_OK ||
                !M5.In_I2C.readRegister(kRx8130Addr, kRx8130RegFlag, &flag, 1, 400000)) {
                ESP_LOGE(TAG, "read PM1/RTC wake line failed");
                return false;
            }
            const int g4          = gpio_get_level(kMaxRtcIrq);
            const bool timer_flag = (flag & kRx8130FlagTf) != 0;
            idle                  = (g2 != 0 && g4 != 0 && !timer_flag && irq_gpio == 0);
        }
        if (idle) return true;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    ESP_LOGE(TAG, "RTC wake line still active; shutdown canceled");
    return false;
}

bool max_pm1_power_off_hw(M5PM1& pm1)
{
    (void)pm1.setLedEnLevel(false);
    (void)pm1.gpioSet(M5PM1_GPIO_NUM_0, M5PM1_GPIO_MODE_OUTPUT, 0, M5PM1_GPIO_PULL_NONE, M5PM1_GPIO_DRIVE_PUSHPULL);
    (void)pm1.gpioSet(M5PM1_GPIO_NUM_4, M5PM1_GPIO_MODE_OUTPUT, 0, M5PM1_GPIO_PULL_NONE, M5PM1_GPIO_DRIVE_PUSHPULL);
    (void)pm1.gpioSet(M5PM1_GPIO_NUM_1, M5PM1_GPIO_MODE_OUTPUT, 0, M5PM1_GPIO_PULL_NONE, M5PM1_GPIO_DRIVE_PUSHPULL);
    (void)pm1.gpioSet(M5PM1_GPIO_NUM_3, M5PM1_GPIO_MODE_OUTPUT, 0, M5PM1_GPIO_PULL_NONE, M5PM1_GPIO_DRIVE_PUSHPULL);
    (void)pm1.wdtSet(0);
    (void)pm1.setI2cSleepTime(5);
    (void)pm1.ldoSetPowerHold(false);

    gpio_config_t pa = {};
    pa.pin_bit_mask  = 1ULL << kMaxSpkShdn;
    pa.mode          = GPIO_MODE_OUTPUT;
    pa.pull_up_en    = GPIO_PULLUP_DISABLE;
    pa.pull_down_en  = GPIO_PULLDOWN_ENABLE;
    pa.intr_type     = GPIO_INTR_DISABLE;
    (void)gpio_config(&pa);
    (void)gpio_set_level(kMaxSpkShdn, 0);

    const uint64_t keep = (1ULL << kMaxI2cSda) | (1ULL << kMaxI2cScl) | (1ULL << kMaxSpkShdn);
    max_release_unused_gpios(keep);

    if (pm1.shutdown() == M5PM1_OK) {
        (void)pm1.gpioSetWakeEnable(M5PM1_GPIO_NUM_2, false);
        max_release_unused_gpios(0);
        return true;
    }
    ESP_LOGE(TAG, "MAX PM1 shutdown command failed");
    return false;
}
