/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <cstdint>
#include <cstddef>
#include <M5Unified.hpp>
#include <M5GFX.h>
#include <M5PM1.h>
#include <driver/gpio.h>
#include "wifi/hal_wifi.h"
#include "utils/audio/audio.h"
#include "papercolor_interval.h"

/**
 * @brief Identifiers for persisted settings values.
 */
enum SettingKey : uint8_t {
    SETTING_WIFI_SSID,
    SETTING_WIFI_PASSWORD,
    SETTING_ROTATION,
    SETTING_AUTO_SLIDESHOW,
    SETTING_INTERVAL,
    SETTING_CURRENT_MODE,
    SETTING_BOOT_SOUND,
    SETTING_DEVICE_NAME,
    SETTING_LOW_POWER_MODE,
    SETTING_PROMPT_SOUND
};

/** @brief Local slideshow mode identifier. */
static constexpr const char* MODE_ID_LOCAL = "mode_1";
/** @brief Ezdata mode identifier. */
static constexpr const char* MODE_ID_EZDATA = "mode_2";

/**
 * @brief Application mode values used by the HAL.
 */
enum AppMode : uint8_t { APP_MODE_NONE = 0, APP_MODE_LOCAL, APP_MODE_EZDATA };

/** @brief Battery charger state. */
enum class ChargeStatus : uint8_t {
    Unknown = 0,
    NotCharging,
    Charging,
    Full,
};

/** @brief Normalizes a mode identifier. */
bool normalize_mode_id(const char* input, char* output, size_t output_size);
/** @brief Returns the model-specific default device name. */
const char* papercolor_default_device_name();
/** @brief Normalizes a device name. */
bool normalize_device_name(const char* input, char* output, size_t output_size);
/** @brief Checks whether a mode identifier is supported. */
bool is_supported_mode_id(const char* mode_id);
/** @brief Converts a mode identifier to AppMode. */
AppMode app_mode_from_mode_id(const char* mode_id);
/** @brief Converts AppMode to its mode identifier. */
const char* mode_id_from_app_mode(AppMode mode);
/** @brief Compares two C strings. */
int cstring_compare(const char* lhs, const char* rhs);
/** @brief Copies a C string into a fixed-size buffer. */
size_t cstring_copy(char* dst, const char* src, size_t dst_size);

/**
 * @brief Persisted device settings.
 */
struct Settings {
    char wifi_ssid[64];
    char wifi_password[64];
    uint8_t rotation;  // 0=landscape, 1=portrait
    bool auto_slideshow;
    int interval_minutes;
    char current_mode[16];  // "" (none, factory default) / "mode_1" (local) / "mode_2" (ezdata)
    bool boot_sound;
    bool prompt_sound;
    char device_name[64];
    bool low_power_mode;
};

#define OPERATION_EVENT_FAILED           BIT0
#define OPERATION_EVENT_ERROR_IMAGE_READ BIT1
#define OPERATION_EVENT_REFRESH_START    BIT2
#define OPERATION_EVENT_REFRESH_COMPLETE BIT3
#define OPERATION_EVENT_SUCCESS          BIT4
#define OPERATION_EVENT_WAITING_WIFI     BIT5
#define OPERATION_EVENT_STARTUP_SUCCESS  BIT6

/**
 * @brief Central hardware abstraction for the device.
 */
class Hal {
public:
    M5PM1 pm1;
    M5Canvas* Canvas = nullptr;
    std::string device_token;
    bool ezdata_connected = false;
    float temperature     = 0.0f;
    float humidity        = 0.0f;
    float pressure_hpa    = 0.0f;
    bool pressure_valid   = false;

    Settings settings;

    /** @brief Initializes hardware and runtime state. */
    void init();
    /** @brief Presents the canvas on the display and waits for refresh completion. */
    bool pushCanvas();
    /** @brief Loads settings from storage. */
    void settingsInit();
    /** @brief Saves one settings field identified by key. */
    void settingsSave(SettingKey key);
    /** @brief Locks settings access. */
    void settingsLock();
    /** @brief Unlocks settings access. */
    void settingsUnlock();
    /** @brief Locks shared sensor bus/state access (recursive). */
    void sensorLock();
    /** @brief Unlocks shared sensor bus/state access. */
    void sensorUnlock();
    /** @brief Runs the periodic hardware update loop. */
    void update();
    /** @brief Reads the device MAC address. */
    void getDeviceMac(uint8_t* mac);
    /** @brief Returns whether an SD card is inserted. */
    bool isSDCardInserted();
    /** @brief Reads battery voltage in mV. */
    bool readBatteryMillivolts(uint16_t* mv);
    /** @brief Reads the charger state. */
    ChargeStatus getChargeStatus();
    /** @brief Reads temperature and humidity from SHT40 (C151) or AHT20 (MAX). */
    bool sht40Read(float* temp, float* humi);
    /** @brief Reads barometric pressure in hPa from SPA06-003 (MAX only). */
    bool pressureRead(float* pressure_hpa);
    /** @brief Writes a byte to RX8130 RAM. */
    bool rx8130RamWrite(uint8_t index, uint8_t value);
    /** @brief Reads a byte from RX8130 RAM. */
    bool rx8130RamRead(uint8_t index, uint8_t* value);
    /** @brief Returns whether low power mode is enabled. */
    bool lowPowerModeEnabled() const;
    /** @brief Returns whether the current boot was triggered by RTC wake. */
    bool isRtcWakeBoot() const;
    /** @brief Detects the current wake source. */
    void detectWakeSource();
    /** @brief Captures the current RTC minute as the low-power wake period anchor. */
    bool captureWakeAnchor();
    /** @brief Configures the RTC wake pin. */
    bool configureRtcWakePin();
    /** @brief Schedules the next RTC wake by minutes from the wake period anchor. */
    bool scheduleNextWakeMinutes(int interval_minutes);
    /** @brief Disables the RX8130 alarm and PM1 RTC wake input while keeping power-key wake. */
    bool cancelRtcWake();
    /** @brief Clears wake-related flags. */
    void clearWakeFlags();
    /** @brief Powers the device off; returns false if the request was not issued. */
    bool powerOff();
    /** @brief Returns whether power-off was committed (issued or GPIOs released) for either model. */
    bool powerOffIssued() const;
    /** @brief Returns whether a power-off attempt is in progress or already committed. */
    bool powerOffBusy() const;
    /** @brief Returns whether MAX power-off already released board GPIOs. */
    bool powerOffGpiosReleased() const;
    /** @brief Sends a status event. */
    bool statusEventSend(EventBits_t event_bits);
    /** @brief Arms event-driven user feedback tones on MAX. */
    void armPromptFeedback();
    /** @brief Suppresses event-driven prompt tones during automatic refresh. */
    void setPromptSuppressed(bool suppressed);
    /** @brief Plays a unified MAX prompt sound when allowed by settings and state. */
    void playPromptSound(audio::PromptSound sound);

    volatile bool runtime_refreshing = false;
    char runtime_event[24]           = "idle";
    char runtime_error[80]           = "";

private:
    bool _prompt_armed        = false;
    bool _prompt_suppressed   = false;
    uint32_t _prompt_armed_ms = 0;
    void i2cBusRecovery();
    static void LedStatusIndicateTask(void* task_parameters);
    static constexpr m5pm1_gpio_num_t SD_DEC            = M5PM1_GPIO_NUM_1;
    static constexpr m5pm1_gpio_num_t EPD_EN            = M5PM1_GPIO_NUM_0;
    static constexpr m5pm1_gpio_num_t SD_DET_EN         = M5PM1_GPIO_NUM_4;
    static constexpr gpio_num_t SYS_SCL_PIN             = GPIO_NUM_2;
    static constexpr gpio_num_t SYS_SDA_PIN             = GPIO_NUM_3;
    TaskHandle_t _led_status_indicate_task_handle       = nullptr;
    EventGroupHandle_t _led_status_indicate_event_group = nullptr;
    SemaphoreHandle_t _settings_mutex                   = nullptr;
    SemaphoreHandle_t _sensor_mutex                     = nullptr;

    static constexpr uint8_t SHT4X_ADDR             = 0x44;
    static constexpr uint8_t SHT4X_CMD_HI_PRE       = 0xFD;
    static constexpr uint8_t RX8130_ADDR            = 0x32;
    static constexpr uint8_t RX8130_RAM_BASE        = 0x20;  // RAM start register address
    static constexpr uint8_t RX8130_RAM_SIZE        = 4;     // 4 bytes (0x20~0x23)
    static constexpr m5pm1_gpio_num_t RTC_WAKE_GPIO = M5PM1_GPIO_NUM_2;
    bool _is_rtc_wake_boot                          = false;
    bool _has_wake_anchor                           = false;
    papercolor::WakeDateTime _wake_anchor           = {};
    volatile bool _power_off_attempting             = false;
    volatile bool _power_off_issued                 = false;
    bool _max_poweroff_issued                       = false;

    typedef enum {
        LED_STATE_IDLE,
        LED_STATE_SUCCESS_FADE,
        LED_STATE_ERROR_FADE,
        LED_STATE_REFRESH_START_BLINK,
        LED_STATE_REFRESH_COMPLETE_BLINK,
        LED_STATE_WAITING_WIFI_BLINK,
        LED_STATE_SUCCESS_STEADY_BLINK,
        LED_STATE_REFRESH_START_STEADY_BLINK,
        LED_STATE_REFRESH_COMPLETE_STEADY_BLINK
    } LedState;
};

extern Hal hal;
