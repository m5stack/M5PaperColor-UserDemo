/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "hal.h"
#include "sdkconfig.h"
#include <cmath>
#include <string.h>
#include <time.h>
#include <esp_mac.h>
#include <esp_timer.h>
#include <M5Unified.hpp>
#include <M5GFX.h>
#include "storage/hal_storage.h"
#include "papercolor_model.h"
#include "papercolor_rotation.h"
#include "hal/papercolor_interval.h"
#include "hal/utils/image/epd_calibration.h"
#include "hal/utils/audio/audio.h"
#include "hal/utils/audio/prompt_policy.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_rom_gpio.h"
#include "esp_rom_sys.h"
#include "wifi/hal_wifi.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/semphr.h"

using namespace hal_wifi;

static const char* TAG = "Hal";

namespace {
constexpr uint8_t kAht20Addr      = 0x38;
constexpr uint8_t kSpaAddrPrimary = 0x76;
constexpr uint8_t kSpaAddrAlt     = 0x77;
constexpr uint8_t kSpaRegPrs      = 0x00;
constexpr uint8_t kSpaRegMeasCfg  = 0x08;
constexpr uint8_t kSpaRegReset    = 0x0C;
constexpr uint8_t kSpaRegId       = 0x0D;
constexpr uint8_t kSpaRegCoef     = 0x10;
constexpr uint8_t kSpaIdExpected  = 0x11;

struct HalSensorLockGuard {
    explicit HalSensorLockGuard(Hal* hal) : _hal(hal)
    {
        _hal->sensorLock();
    }
    ~HalSensorLockGuard()
    {
        _hal->sensorUnlock();
    }
    Hal* _hal;
};

#include "hal_power_private.inl"

bool max_i2c_write(uint8_t addr, const uint8_t* data, size_t length, uint32_t freq)
{
    if (!M5.In_I2C.start(addr, false, freq)) return false;
    const bool ok = M5.In_I2C.write(data, length);
    M5.In_I2C.stop();
    return ok;
}

bool max_aht20_read(float* temp, float* humi)
{
    if (temp == nullptr || humi == nullptr) return false;

    vTaskDelay(pdMS_TO_TICKS(50));
    uint8_t status = 0;
    if (!M5.In_I2C.readRegister(kAht20Addr, 0x71, &status, 1, 100000)) return false;
    if ((status & 0x08) == 0) {
        const uint8_t init_cmd[3] = {0xBE, 0x08, 0x00};
        if (!max_i2c_write(kAht20Addr, init_cmd, sizeof(init_cmd), 100000)) return false;
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    const uint8_t measure_cmd[3] = {0xAC, 0x33, 0x00};
    if (!max_i2c_write(kAht20Addr, measure_cmd, sizeof(measure_cmd), 100000)) return false;
    vTaskDelay(pdMS_TO_TICKS(80));

    uint8_t data[7] = {};
    if (!M5.In_I2C.start(kAht20Addr, true, 100000)) return false;
    const bool read_ok = M5.In_I2C.read(data, sizeof(data));
    M5.In_I2C.stop();
    if (!read_ok || (data[0] & 0x80) != 0) return false;

    const uint32_t raw_rh = ((uint32_t)data[1] << 12) | ((uint32_t)data[2] << 4) | ((uint32_t)data[3] >> 4);
    const uint32_t raw_t  = (((uint32_t)data[3] & 0x0F) << 16) | ((uint32_t)data[4] << 8) | (uint32_t)data[5];
    *humi                 = (float)raw_rh * 100.0f / 1048576.0f;
    *temp                 = (float)raw_t * 200.0f / 1048576.0f - 50.0f;
    return true;
}

struct MaxSpaCoef {
    int16_t c0;
    int16_t c1;
    int32_t c00;
    int32_t c10;
    int16_t c01;
    int16_t c11;
    int16_t c20;
    int16_t c21;
    int16_t c30;
    int16_t c31;
    int16_t c40;
};

MaxSpaCoef s_max_spa_coef  = {};
uint8_t s_max_spa_addr     = 0;
bool s_max_spa_ready       = false;
bool s_max_spa_fail_logged = false;

bool max_i2c_read_reg(uint8_t addr, uint8_t reg, uint8_t* data, size_t len, uint32_t freq)
{
    /* Match the FactoryTest write-then-read transaction instead of a STOP between
     * the register write and data read, which the SPA06-003 does not reliably accept. */
    return M5.In_I2C.readRegister(addr, reg, data, len, freq);
}

bool max_spa_write_reg(uint8_t addr, uint8_t reg, uint8_t value)
{
    const uint8_t buf[2] = {reg, value};
    return max_i2c_write(addr, buf, sizeof(buf), 100000);
}

bool max_spa_init()
{
    if (s_max_spa_ready) return true;

    const bool log_fail         = !s_max_spa_fail_logged;
    const uint8_t candidates[2] = {kSpaAddrPrimary, kSpaAddrAlt};
    for (uint8_t addr : candidates) {
        uint8_t id = 0;
        if (!max_i2c_read_reg(addr, kSpaRegId, &id, 1, 100000)) {
            if (log_fail) ESP_LOGW(TAG, "SPA06 probe 0x%02X: ID read failed", addr);
            continue;
        }
        if (id == 0x00 || id == 0xFF) {
            if (log_fail) ESP_LOGW(TAG, "SPA06 probe 0x%02X: no device (ID=0x%02X)", addr, id);
            continue;
        }
        if (id != kSpaIdExpected) {
            if (log_fail) {
                ESP_LOGW(TAG, "SPA06 probe 0x%02X: unexpected ID=0x%02X (expected 0x%02X)", addr, id, kSpaIdExpected);
            }
            continue;
        }

        if (!max_spa_write_reg(addr, kSpaRegReset, 0x09)) {
            if (log_fail) ESP_LOGW(TAG, "SPA06 0x%02X: reset write failed", addr);
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
        bool coef_ready = false;
        for (int i = 0; i < 20; ++i) {
            uint8_t m = 0;
            if (max_i2c_read_reg(addr, kSpaRegMeasCfg, &m, 1, 100000) && (m & 0x80)) {
                coef_ready = true;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        if (!coef_ready && log_fail) {
            ESP_LOGW(TAG, "SPA06 0x%02X: COEF_RDY timeout, reading coefficients anyway", addr);
        }

        uint8_t b[21] = {};
        if (!max_i2c_read_reg(addr, kSpaRegCoef, b, sizeof(b), 100000)) {
            if (log_fail) ESP_LOGW(TAG, "SPA06 0x%02X: coefficient read failed", addr);
            continue;
        }

        auto sext12  = [](int32_t v) { return (int16_t)((v & 0x800) ? (v | ~0xFFF) : v); };
        auto sext20  = [](int32_t v) { return (int32_t)((v & 0x80000) ? (v | ~0xFFFFF) : v); };
        MaxSpaCoef c = {};
        c.c0         = sext12((b[0] << 4) | (b[1] >> 4));
        c.c1         = sext12(((b[1] & 0x0F) << 8) | b[2]);
        c.c00        = sext20((int32_t)(((uint32_t)b[3] << 12) | ((uint32_t)b[4] << 4) | (b[5] >> 4)));
        c.c10        = sext20((int32_t)(((uint32_t)(b[5] & 0x0F) << 16) | ((uint32_t)b[6] << 8) | b[7]));
        c.c01        = (int16_t)(((uint16_t)b[8] << 8) | b[9]);
        c.c11        = (int16_t)(((uint16_t)b[10] << 8) | b[11]);
        c.c20        = (int16_t)(((uint16_t)b[12] << 8) | b[13]);
        c.c21        = (int16_t)(((uint16_t)b[14] << 8) | b[15]);
        c.c30        = (int16_t)(((uint16_t)b[16] << 8) | b[17]);
        c.c31        = sext12(((b[18] & 0x0F) << 8) | b[19]);
        c.c40        = sext12(((b[19] & 0x0F) << 8) | b[20]);
        const bool blank =
            (c.c0 == 0 && c.c1 == 0 && c.c00 == 0 && c.c10 == 0) || (b[0] == 0xFF && b[1] == 0xFF && b[2] == 0xFF);
        if (blank) {
            if (log_fail)
                ESP_LOGW(TAG, "SPA06 0x%02X: coefficients blank (c0=%d c1=%d c00=%ld)", addr, c.c0, c.c1, (long)c.c00);
            continue;
        }

        /* Defaults matching FactoryTest: 32x pressure / 8x temperature, command mode. */
        if (!max_spa_write_reg(addr, 0x06, 0x05)) {
            if (log_fail) ESP_LOGW(TAG, "SPA06 0x%02X: PRS_CFG write failed", addr);
            continue;
        }
        if (!max_spa_write_reg(addr, 0x07, 0x03)) {
            if (log_fail) ESP_LOGW(TAG, "SPA06 0x%02X: TMP_CFG write failed", addr);
            continue;
        }
        if (!max_spa_write_reg(addr, 0x09, 0x04)) {
            if (log_fail) ESP_LOGW(TAG, "SPA06 0x%02X: CFG_REG write failed", addr);
            continue;
        }
        if (!max_spa_write_reg(addr, kSpaRegMeasCfg, 0x00)) {
            if (log_fail) ESP_LOGW(TAG, "SPA06 0x%02X: MEAS_CFG write failed", addr);
            continue;
        }

        s_max_spa_coef        = c;
        s_max_spa_addr        = addr;
        s_max_spa_ready       = true;
        s_max_spa_fail_logged = false;
        ESP_LOGI(TAG, "SPA06-003 ready at 0x%02X (id=0x%02X, c0=%d c1=%d c00=%ld)", addr, id, c.c0, c.c1, (long)c.c00);
        return true;
    }
    s_max_spa_fail_logged = true;
    return false;
}

bool max_spa_measure(uint8_t ctrl, uint8_t ready_bit, uint32_t wait_ms)
{
    if (!max_spa_write_reg(s_max_spa_addr, kSpaRegMeasCfg, ctrl)) return false;
    for (uint32_t waited = 0;; waited += 5) {
        uint8_t m = 0;
        if (max_i2c_read_reg(s_max_spa_addr, kSpaRegMeasCfg, &m, 1, 100000) && (m & ready_bit)) {
            return true;
        }
        if (waited >= wait_ms) break;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    /* This SPA06-003 sample never raises TMP_RDY/PRS_RDY; mirror FactoryTest and
     * wait out the datasheet measurement time before reading the result registers. */
    vTaskDelay(pdMS_TO_TICKS(wait_ms));
    return true;
}

bool max_spa06_read(float* pressure_hpa)
{
    if (pressure_hpa == nullptr) return false;
    if (!max_spa_init()) return false;

    uint8_t stale[6] = {};
    (void)max_i2c_read_reg(s_max_spa_addr, kSpaRegPrs, stale, sizeof(stale), 100000);
    if (!max_spa_measure(0x02, 0x20, 115)) {
        ESP_LOGW(TAG, "SPA06 temperature command failed");
        return false;
    }
    if (!max_spa_measure(0x01, 0x10, 154)) {
        ESP_LOGW(TAG, "SPA06 pressure command failed");
        return false;
    }
    (void)max_spa_write_reg(s_max_spa_addr, kSpaRegMeasCfg, 0x00);

    uint8_t d[6] = {};
    if (!max_i2c_read_reg(s_max_spa_addr, kSpaRegPrs, d, sizeof(d), 100000)) {
        ESP_LOGW(TAG, "SPA06 data read failed");
        return false;
    }

    auto sext24         = [](uint32_t v) { return (v & 0x800000) ? (int32_t)(v | 0xFF000000) : (int32_t)v; };
    const int32_t raw_p = sext24(((uint32_t)d[0] << 16) | ((uint32_t)d[1] << 8) | d[2]);
    const int32_t raw_t = sext24(((uint32_t)d[3] << 16) | ((uint32_t)d[4] << 8) | d[5]);

    const double kp     = 516096.0;  /* 32x pressure oversampling */
    const double kt     = 7864320.0; /* 8x temperature oversampling */
    const double t_sc   = (double)raw_t / kt;
    const double p_sc   = (double)raw_p / kp;
    const MaxSpaCoef& c = s_max_spa_coef;
    const double t_comp = 0.5 * (double)c.c0 + (double)c.c1 * t_sc;
    double p_comp =
        (double)c.c00 + p_sc * ((double)c.c10 + p_sc * ((double)c.c20 + p_sc * ((double)c.c30 + p_sc * (double)c.c40)));
    p_comp += t_sc * ((double)c.c01 + p_sc * ((double)c.c11 + p_sc * ((double)c.c21 + p_sc * (double)c.c31)));
    if (!isfinite(p_comp) || !isfinite(t_comp)) {
        ESP_LOGW(TAG, "SPA06 compensation non-finite (p=%.2f t=%.2f)", p_comp, t_comp);
        return false;
    }

    const float hpa = (float)(p_comp / 100.0);
    if (!isfinite(hpa) || hpa < 300.0f || hpa > 1200.0f) {
        ESP_LOGW(TAG, "SPA06 pressure out of range (raw_p=%ld raw_t=%ld hpa=%.2f)", (long)raw_p, (long)raw_t,
                 (double)hpa);
        return false;
    }
    *pressure_hpa = hpa;
    return true;
}
}  // namespace

/* ---------- millis() ---------- */
static inline uint32_t millis_()
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

int cstring_compare(const char* lhs, const char* rhs)
{
    if (lhs == nullptr && rhs == nullptr) return 0;
    if (lhs == nullptr) return -1;
    if (rhs == nullptr) return 1;

    while (*lhs && (*lhs == *rhs)) {
        ++lhs;
        ++rhs;
    }

    return static_cast<unsigned char>(*lhs) - static_cast<unsigned char>(*rhs);
}

size_t cstring_copy(char* dst, const char* src, size_t dst_size)
{
    size_t src_len = 0;
    if (src != nullptr) {
        while (src[src_len] != '\0') {
            ++src_len;
        }
    }

    if (dst_size == 0 || dst == nullptr) {
        return src_len;
    }

    size_t copy_len = src_len;
    if (copy_len >= dst_size) {
        copy_len = dst_size - 1;
    }

    for (size_t i = 0; i < copy_len; ++i) {
        dst[i] = src[i];
    }
    dst[copy_len] = '\0';

    return src_len;
}

bool normalize_mode_id(const char* input, char* output, size_t output_size)
{
    const char* normalized = "";
    bool changed           = false;

    if (input && cstring_compare(input, MODE_ID_LOCAL) == 0) {
        normalized = MODE_ID_LOCAL;
    } else if (input && cstring_compare(input, MODE_ID_EZDATA) == 0) {
        normalized = MODE_ID_EZDATA;
    } else if (input && input[0]) {
        changed = true;
    }

    cstring_copy(output, normalized, output_size);
    return changed;
}

const char* papercolor_default_device_name()
{
    return papercolor_is_max() ? "papercolor-max" : "papercolor";
}

bool normalize_device_name(const char* input, char* output, size_t output_size)
{
    if (output == nullptr || output_size == 0) {
        return true;
    }

    size_t write_index = 0;
    bool changed       = false;

    if (input != nullptr) {
        while (*input != '\0' && write_index + 1 < output_size) {
            char ch = *input++;
            if (ch >= 'A' && ch <= 'Z') {
                ch      = (char)(ch - 'A' + 'a');
                changed = true;
            }

            bool is_alpha = ch >= 'a' && ch <= 'z';
            bool is_digit = ch >= '0' && ch <= '9';
            bool is_dash  = ch == '-';
            if (!(is_alpha || is_digit || is_dash)) {
                changed = true;
                continue;
            }

            if (ch == '-' && write_index == 0) {
                changed = true;
                continue;
            }

            output[write_index++] = ch;
        }

        while (write_index > 0 && output[write_index - 1] == '-') {
            --write_index;
            changed = true;
        }
    } else {
        changed = true;
    }

    output[write_index] = '\0';

    if (write_index == 0) {
        cstring_copy(output, papercolor_default_device_name(), output_size);
        return true;
    }

    if (input == nullptr) {
        return true;
    }

    return changed || cstring_compare(output, input) != 0;
}

bool is_supported_mode_id(const char* mode_id)
{
    return mode_id && (cstring_compare(mode_id, MODE_ID_LOCAL) == 0 || cstring_compare(mode_id, MODE_ID_EZDATA) == 0);
}

AppMode app_mode_from_mode_id(const char* mode_id)
{
    if (!mode_id || !mode_id[0]) return APP_MODE_NONE;
    return (cstring_compare(mode_id, MODE_ID_EZDATA) == 0) ? APP_MODE_EZDATA : APP_MODE_LOCAL;
}

const char* mode_id_from_app_mode(AppMode mode)
{
    if (mode == APP_MODE_NONE) return "";
    return mode == APP_MODE_EZDATA ? MODE_ID_EZDATA : MODE_ID_LOCAL;
}

void Hal::init()
{
    esp_reset_reason_t reason = esp_reset_reason();
    if (reason != ESP_RST_POWERON) {
        // Non-normal power-on, perform I2C bus recovery
        i2cBusRecovery();
    }
    auto cfg          = M5.config();
    cfg.clear_display = false;
    M5.begin(cfg);

    const auto display_board = M5.Display.getBoard();
    const auto m5_board      = M5.getBoard();
    const bool display_supported =
        display_board == m5::board_t::board_M5PaperColor || display_board == m5::board_t::board_M5PaperColorMax;
    const bool m5_supported =
        m5_board == m5::board_t::board_M5PaperColor || m5_board == m5::board_t::board_M5PaperColorMax;
    if (!display_supported || !m5_supported || display_board != m5_board) {
        ESP_LOGE(TAG, "Unsupported board detected: display=%d m5=%d", (int)display_board, (int)m5_board);
        papercolor_model_set(PaperColorModel::Unknown);
        while (true) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }

    const bool is_max = display_board == m5::board_t::board_M5PaperColorMax;
    papercolor_model_set(is_max ? PaperColorModel::PaperColorMaxC164 : PaperColorModel::PaperColorC151);

    M5.Display.setEpdMode(epd_mode_t::epd_quality);
    M5.Display.setRotation(3);
    Canvas           = new M5Canvas(&M5.Display);
    void* canvas_buf = Canvas->createSprite(M5.Display.width(), M5.Display.height());
    s_spi_bus_inited = true;
    ESP_LOGI(TAG, "Display: board=%d rot=%d logical=%dx%d", (int)display_board, (int)M5.Display.getRotation(),
             M5.Display.width(), M5.Display.height());
    ESP_LOGI(TAG, "Canvas: buf=%p len=%u size=%dx%d rot=%d depth=%d psram_free=%u", canvas_buf,
             (unsigned)Canvas->bufferLength(), Canvas->width(), Canvas->height(), (int)Canvas->getRotation(),
             (int)Canvas->getColorDepth(), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    if (!canvas_buf) {
        ESP_LOGE(TAG, "Canvas PSRAM allocation failed");
    }

    if (is_max) {
        bool pm1_ready = false;
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (pm1.begin(&M5.In_I2C, M5PM1_DEFAULT_ADDR, M5PM1_I2C_FREQ_100K) == M5PM1_OK) {
                pm1_ready = true;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        if (!pm1_ready) {
            ESP_LOGE(TAG, "PM1 init failed on PaperColor Max");
        }

        (void)pm1.setI2cConfig(0);
        (void)pm1.ldoSetPowerHold(false);

        (void)pm1.gpioSetWakeEnable(RTC_WAKE_GPIO, false);
        (void)pm1.gpioSetFunc(RTC_WAKE_GPIO, M5PM1_GPIO_FUNC_GPIO);
        (void)pm1.gpioSet(RTC_WAKE_GPIO, M5PM1_GPIO_MODE_INPUT, 0, M5PM1_GPIO_PULL_UP, M5PM1_GPIO_DRIVE_PUSHPULL);

        (void)pm1.gpioSet(M5PM1_GPIO_NUM_0, M5PM1_GPIO_MODE_OUTPUT, HIGH, M5PM1_GPIO_PULL_NONE,
                          M5PM1_GPIO_DRIVE_PUSHPULL);
        (void)pm1.gpioSet(M5PM1_GPIO_NUM_1, M5PM1_GPIO_MODE_OUTPUT, HIGH, M5PM1_GPIO_PULL_NONE,
                          M5PM1_GPIO_DRIVE_PUSHPULL);
        (void)pm1.gpioSet(M5PM1_GPIO_NUM_3, M5PM1_GPIO_MODE_OUTPUT, HIGH, M5PM1_GPIO_PULL_NONE,
                          M5PM1_GPIO_DRIVE_PUSHPULL);
        (void)pm1.gpioSet(M5PM1_GPIO_NUM_4, M5PM1_GPIO_MODE_OUTPUT, LOW, M5PM1_GPIO_PULL_NONE,
                          M5PM1_GPIO_DRIVE_PUSHPULL);

        (void)pm1.setChargeEnable(true);
        (void)pm1.setBoostEnable(true);

        max_configure_gpio_input_pullup(GPIO_NUM_3);
        max_configure_gpio_input_pullup(GPIO_NUM_9);
        max_configure_gpio_input_pullup(GPIO_NUM_18);
        max_sd_det_ensure();

        M5.Speaker.begin();
        M5.Speaker.setVolume(audio::kMaxPromptVolume);

        uint16_t battery_mv = 0;
        if (pm1.readVbat(&battery_mv) == M5PM1_OK && battery_mv < 3100) {
            ESP_LOGW(TAG, "Battery low (%u mV), shutting down", (unsigned)battery_mv);
            max_pm1_power_off_hw(pm1);
            while (true) {
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
        }
    } else {
        M5.Speaker.begin();
        pm1.begin(&M5.In_I2C, M5PM1_DEFAULT_ADDR, M5PM1_I2C_FREQ_100K);
        pm1.setI2cConfig(0);
        pm1.pinMode(SD_DET_EN, OUTPUT);
        pm1.digitalWrite(SD_DET_EN, HIGH);
        pm1.pinMode(SD_DEC, INPUT_PULLUP);
        pm1.pinMode(EPD_EN, OUTPUT);
        pm1.digitalWrite(EPD_EN, HIGH);
        pm1.setChargeEnable(true);
        pm1.setBoostEnable(true);

        uint16_t battery_mv = 0;
        if (pm1.readVbat(&battery_mv) == M5PM1_OK && battery_mv < 3100) {
            pm1.shutdown();
            while (true) {
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
        }
    }

    _led_status_indicate_event_group = xEventGroupCreate();
    xTaskCreate(LedStatusIndicateTask, "LedStatusIndicateTask", 4096, this, 5, &_led_status_indicate_task_handle);
    _settings_mutex = xSemaphoreCreateMutex();
    _sensor_mutex   = xSemaphoreCreateRecursiveMutex();
}

#include "hal_power_rtc_methods.inl"

bool Hal::pushCanvas()
{
    if (!Canvas) {
        ESP_LOGE(TAG, "pushCanvas: canvas missing");
        return false;
    }

    if (!papercolor_is_max()) {
        Canvas->pushSprite(0, 0);
        M5.Display.waitDisplay();
        return true;
    }

    const uint32_t start_ms = millis_();
    const int rot           = Canvas->getRotation();
    const int logical_w     = Canvas->width();
    const int logical_h     = Canvas->height();
    const int raw_w         = (rot & 1) ? logical_h : logical_w;
    const int raw_h         = (rot & 1) ? logical_w : logical_h;
    const uint8_t* src      = static_cast<const uint8_t*>(Canvas->getBuffer());
    if (!src || raw_w <= 0 || raw_h <= 0) {
        ESP_LOGE(TAG, "pushCanvas: invalid canvas buf=%p raw=%dx%d rot=%d", src, raw_w, raw_h, rot);
        return false;
    }

    constexpr int kStripRows = 32;
    const int strips         = (raw_h + kStripRows - 1) / kStripRows;
    const bool bypass_dither = (M5.Display.getEpdMode() == epd_mode_t::epd_fastest);
    ESP_LOGD(TAG,
             "MAX canvas push start: canvas=%dx%d rot=%d raw=%dx%d strips=%d depth=%d psram_free=%u epd=%d bypass=%d",
             logical_w, logical_h, rot, raw_w, raw_h, strips, (int)Canvas->getColorDepth(),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), (int)M5.Display.getEpdMode(), (int)bypass_dither);

    auto push_raw_strips = [&]() {
        for (int y = 0; y < raw_h; y += kStripRows) {
            int rows = raw_h - y;
            if (rows > kStripRows) rows = kStripRows;
            lgfx::pixelcopy_t pc(src + (size_t)y * raw_w * 2, M5.Display.getColorDepth(), Canvas->getColorDepth(),
                                 false, nullptr, lgfx::pixelcopy_t::NON_TRANSP);
            M5.Display.pushImage(0, y, raw_w, rows, &pc);
            vTaskDelay(1);
        }
    };

    push_raw_strips();
    const uint32_t pushed_ms = millis_();
    ESP_LOGD(TAG, "MAX canvas pushed in %u ms, panel display/refresh start", (unsigned)(pushed_ms - start_ms));
    M5.Display.display(0, 0, raw_w, raw_h);
    M5.Display.waitDisplay();
    ESP_LOGD(TAG, "MAX panel refresh complete in %u ms, busy=%d", (unsigned)(millis_() - pushed_ms),
             (int)M5.Display.displayBusy());
    return true;
}

void Hal::settingsInit()
{
    ESP_LOGI(TAG, "settingsInit start");
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    // Defaults (first boot / garbage NVS)
    memset(&settings, 0, sizeof(settings));
    settings.rotation         = 1;  // default portrait for both C151 and MAX
    settings.auto_slideshow   = false;
    settings.interval_minutes = 60;
    settings.boot_sound       = true;
    settings.prompt_sound     = true;
    settings.low_power_mode   = false;
    cstring_copy(settings.current_mode, "", sizeof(settings.current_mode));
    cstring_copy(settings.device_name, papercolor_default_device_name(), sizeof(settings.device_name));

    bool mode_changed        = false;
    bool device_name_changed = false;
    bool has_nvs             = false;
    nvs_handle_t nvs_handle;
    if (nvs_open("papercolor", NVS_READONLY, &nvs_handle) == ESP_OK) {
        has_nvs = true;
        size_t value_size;

        value_size = sizeof(settings.wifi_ssid);
        nvs_get_str(nvs_handle, "wifi_ssid", settings.wifi_ssid, &value_size);

        value_size = sizeof(settings.wifi_password);
        nvs_get_str(nvs_handle, "wifi_pass", settings.wifi_password, &value_size);

        uint8_t value_u8;
        if (nvs_get_u8(nvs_handle, "rotation", &value_u8) == ESP_OK && value_u8 <= 3)
            settings.rotation = papercolor::clamp_rotation_for_model(value_u8, papercolor_is_max());

        if (nvs_get_u8(nvs_handle, "auto_slide", &value_u8) == ESP_OK) settings.auto_slideshow = (value_u8 != 0);

        if (nvs_get_u8(nvs_handle, "boot_sound", &value_u8) == ESP_OK) settings.boot_sound = (value_u8 != 0);
        if (nvs_get_u8(nvs_handle, "prompt_sound", &value_u8) == ESP_OK) settings.prompt_sound = (value_u8 != 0);
        if (nvs_get_u8(nvs_handle, "low_power", &value_u8) == ESP_OK) settings.low_power_mode = (value_u8 != 0);

        uint16_t value_u16;
        esp_err_t interval_err = nvs_get_u16(nvs_handle, "interval", &value_u16);
        if (interval_err == ESP_OK) {
            if (papercolor::interval_minutes_valid((int)value_u16)) {
                settings.interval_minutes = (int)value_u16;
            } else {
                ESP_LOGW(TAG, "Ignoring out-of-range NVS interval=%u, keeping default %d", (unsigned)value_u16,
                         settings.interval_minutes);
            }
        } else if (interval_err == ESP_ERR_NVS_TYPE_MISMATCH) {
            // Legacy firmware could have stored the interval as u8; accept it when valid.
            uint8_t value_u8;
            if (nvs_get_u8(nvs_handle, "interval", &value_u8) == ESP_OK &&
                papercolor::interval_minutes_valid((int)value_u8)) {
                settings.interval_minutes = (int)value_u8;
            }
        }

        value_size         = sizeof(settings.current_mode);
        esp_err_t mode_err = nvs_get_str(nvs_handle, "cur_mode", settings.current_mode, &value_size);
        if (mode_err == ESP_OK) {
            char normalized_mode[sizeof(settings.current_mode)];
            mode_changed = normalize_mode_id(settings.current_mode, normalized_mode, sizeof(normalized_mode));
            cstring_copy(settings.current_mode, normalized_mode, sizeof(settings.current_mode));
        }

        value_size = sizeof(settings.device_name);
        if (nvs_get_str(nvs_handle, "device_name", settings.device_name, &value_size) == ESP_OK) {
            char normalized_device_name[sizeof(settings.device_name)];
            device_name_changed =
                normalize_device_name(settings.device_name, normalized_device_name, sizeof(normalized_device_name));
            cstring_copy(settings.device_name, normalized_device_name, sizeof(settings.device_name));
        }

        nvs_close(nvs_handle);
    }

    if (!has_nvs) {
        char normalized_mode[sizeof(settings.current_mode)];
        mode_changed = normalize_mode_id(settings.current_mode, normalized_mode, sizeof(normalized_mode));
        cstring_copy(settings.current_mode, normalized_mode, sizeof(settings.current_mode));
    }

    {
        char normalized_device_name[sizeof(settings.device_name)];
        device_name_changed =
            normalize_device_name(settings.device_name, normalized_device_name, sizeof(normalized_device_name));
        cstring_copy(settings.device_name, normalized_device_name, sizeof(settings.device_name));
    }

    if (mode_changed) {
        settingsSave(SETTING_CURRENT_MODE);
    }

    if (device_name_changed) {
        settingsSave(SETTING_DEVICE_NAME);
    }

    Canvas->setRotation(settings.rotation);

    ESP_LOGI(TAG, "Settings loaded: rot=%d, slide=%d, interval=%d, mode=%s, boot_sound=%d", settings.rotation,
             settings.auto_slideshow, settings.interval_minutes, settings.current_mode, settings.boot_sound ? 1 : 0);
}

void Hal::settingsSave(SettingKey key)
{
    nvs_handle_t h;
    if (nvs_open("papercolor", NVS_READWRITE, &h) != ESP_OK) return;

    bool changed = false;

    switch (key) {
        case SETTING_WIFI_SSID: {
            char prev[64] = {};
            size_t sz     = sizeof(prev);
            if (nvs_get_str(h, "wifi_ssid", prev, &sz) != ESP_OK || cstring_compare(prev, settings.wifi_ssid) != 0) {
                nvs_set_str(h, "wifi_ssid", settings.wifi_ssid);
                changed = true;
            }
            break;
        }
        case SETTING_WIFI_PASSWORD: {
            char prev[64] = {};
            size_t sz     = sizeof(prev);
            if (nvs_get_str(h, "wifi_pass", prev, &sz) != ESP_OK ||
                cstring_compare(prev, settings.wifi_password) != 0) {
                nvs_set_str(h, "wifi_pass", settings.wifi_password);
                changed = true;
            }
            break;
        }
        case SETTING_ROTATION: {
            uint8_t v;
            if (nvs_get_u8(h, "rotation", &v) != ESP_OK || v != settings.rotation) {
                nvs_set_u8(h, "rotation", settings.rotation);
                changed = true;
            }
            break;
        }
        case SETTING_AUTO_SLIDESHOW: {
            uint8_t v;
            if (nvs_get_u8(h, "auto_slide", &v) != ESP_OK || (v != 0) != settings.auto_slideshow) {
                nvs_set_u8(h, "auto_slide", settings.auto_slideshow ? 1 : 0);
                changed = true;
            }
            break;
        }
        case SETTING_INTERVAL: {
            if (!papercolor::interval_minutes_valid(settings.interval_minutes)) {
                ESP_LOGW(TAG, "Refusing to save out-of-range interval=%d", settings.interval_minutes);
                break;
            }
            const uint16_t target = (uint16_t)settings.interval_minutes;
            uint16_t v;
            if (nvs_get_u16(h, "interval", &v) != ESP_OK || v != target) {
                esp_err_t set_err = nvs_set_u16(h, "interval", target);
                if (set_err == ESP_ERR_NVS_TYPE_MISMATCH) {
                    nvs_erase_key(h, "interval");
                    set_err = nvs_set_u16(h, "interval", target);
                }
                if (set_err == ESP_OK) {
                    changed = true;
                } else {
                    ESP_LOGW(TAG, "Failed to save interval=%u: %s", (unsigned)target, esp_err_to_name(set_err));
                }
            }
            break;
        }
        case SETTING_CURRENT_MODE: {
            char normalized_mode[sizeof(settings.current_mode)];
            normalize_mode_id(settings.current_mode, normalized_mode, sizeof(normalized_mode));
            cstring_copy(settings.current_mode, normalized_mode, sizeof(settings.current_mode));

            char prev[16] = {};
            size_t sz     = sizeof(prev);
            if (nvs_get_str(h, "cur_mode", prev, &sz) != ESP_OK || cstring_compare(prev, settings.current_mode) != 0) {
                nvs_set_str(h, "cur_mode", settings.current_mode);
                changed = true;
            }
            break;
        }
        case SETTING_BOOT_SOUND: {
            uint8_t v;
            if (nvs_get_u8(h, "boot_sound", &v) != ESP_OK || (v != 0) != settings.boot_sound) {
                nvs_set_u8(h, "boot_sound", settings.boot_sound ? 1 : 0);
                changed = true;
            }
            break;
        }
        case SETTING_PROMPT_SOUND: {
            uint8_t v;
            if (nvs_get_u8(h, "prompt_sound", &v) != ESP_OK || (v != 0) != settings.prompt_sound) {
                nvs_set_u8(h, "prompt_sound", settings.prompt_sound ? 1 : 0);
                changed = true;
            }
            break;
        }
        case SETTING_LOW_POWER_MODE: {
            uint8_t v;
            if (nvs_get_u8(h, "low_power", &v) != ESP_OK || (v != 0) != settings.low_power_mode) {
                nvs_set_u8(h, "low_power", settings.low_power_mode ? 1 : 0);
                changed = true;
            }
            break;
        }
        case SETTING_DEVICE_NAME: {
            char normalized_device_name[sizeof(settings.device_name)];
            normalize_device_name(settings.device_name, normalized_device_name, sizeof(normalized_device_name));
            cstring_copy(settings.device_name, normalized_device_name, sizeof(settings.device_name));

            char prev[64] = {};
            size_t sz     = sizeof(prev);
            if (nvs_get_str(h, "device_name", prev, &sz) != ESP_OK ||
                cstring_compare(prev, settings.device_name) != 0) {
                nvs_set_str(h, "device_name", settings.device_name);
                changed = true;
            }
            break;
        }
    }

    if (changed) {
        nvs_commit(h);
        ESP_LOGI(TAG, "Settings: key %d saved", (int)key);
    }
    nvs_close(h);
}

void Hal::settingsLock()
{
    if (_settings_mutex) xSemaphoreTake(_settings_mutex, portMAX_DELAY);
}

void Hal::settingsUnlock()
{
    if (_settings_mutex) xSemaphoreGive(_settings_mutex);
}

void Hal::update()
{
    M5.update();
}

void Hal::getDeviceMac(uint8_t* mac)
{
    esp_read_mac(mac, ESP_MAC_EFUSE_FACTORY);
}

bool Hal::readBatteryMillivolts(uint16_t* mv)
{
    if (mv == nullptr) return false;
    return pm1.readVbat(mv) == M5PM1_OK;
}

ChargeStatus Hal::getChargeStatus()
{
    if (!papercolor_is_max()) return ChargeStatus::Unknown;
    if (gpio_get_level(kMaxChgSta) == 0) return ChargeStatus::Charging;
    uint16_t vin = 0;
    if (pm1.readVin(&vin) != M5PM1_OK) return ChargeStatus::NotCharging;
    return vin >= 4300 ? ChargeStatus::Full : ChargeStatus::NotCharging;
}

bool Hal::isSDCardInserted()
{
    if (!papercolor_is_max()) {
        return pm1.digitalRead(SD_DEC) == LOW ? true : false;
    }

    max_sd_det_ensure();
    int previous = -1;
    int stable   = -1;
    for (int i = 0; i < 5; ++i) {
        const int sample = gpio_get_level(kMaxSdDet);
        if (sample == previous) {
            stable = sample;
            break;
        }
        previous = sample;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (stable < 0) stable = previous;
    return stable == 0;
}

void Hal::sensorLock()
{
    if (_sensor_mutex) xSemaphoreTakeRecursive(_sensor_mutex, portMAX_DELAY);
}

void Hal::sensorUnlock()
{
    if (_sensor_mutex) xSemaphoreGiveRecursive(_sensor_mutex);
}

bool Hal::sht40Read(float* temp, float* humi)
{
    HalSensorLockGuard sensor_lock(this);
    if (papercolor_is_max()) {
        return max_aht20_read(temp, humi);
    }

    uint8_t cmd = SHT4X_CMD_HI_PRE;
    uint8_t buf[6];

    if (!M5.In_I2C.start(SHT4X_ADDR, false, 400000)) return false;
    M5.In_I2C.write(&cmd, 1);
    M5.In_I2C.stop();

    vTaskDelay(pdMS_TO_TICKS(10));  // High precision mode requires ~8.3ms

    if (!M5.In_I2C.start(SHT4X_ADDR, true, 400000)) return false;
    M5.In_I2C.read(buf, 6);
    M5.In_I2C.stop();

    uint16_t raw_t = (buf[0] << 8) | buf[1];
    uint16_t raw_h = (buf[3] << 8) | buf[4];

    *temp = -45.0f + 175.0f * raw_t / 65535.0f;
    *humi = -6.0f + 125.0f * raw_h / 65535.0f;
    if (*humi > 100.0f) *humi = 100.0f;
    if (*humi < 0.0f) *humi = 0.0f;

    return true;
}

bool Hal::pressureRead(float* pressure_hpa)
{
    if (pressure_hpa == nullptr) return false;
    HalSensorLockGuard sensor_lock(this);
    if (!papercolor_is_max()) return false;
    return max_spa06_read(pressure_hpa);
}

void Hal::i2cBusRecovery()
{
    ESP_LOGW(TAG, "Performing I2C bus recovery");

    recover_i2c_pins(SYS_SCL_PIN, SYS_SDA_PIN);
    recover_i2c_pins(kMaxI2cScl, kMaxI2cSda);
}

void Hal::armPromptFeedback()
{
    _prompt_armed    = true;
    _prompt_armed_ms = millis_();
}

void Hal::setPromptSuppressed(bool suppressed)
{
    _prompt_suppressed = suppressed;
    if (suppressed) _prompt_armed = false;
}

void Hal::playPromptSound(audio::PromptSound sound)
{
    if (!papercolor::prompt_allowed(papercolor_is_max(), settings.prompt_sound, sound, _prompt_suppressed,
                                    isRtcWakeBoot())) {
        return;
    }
    audio::play_prompt(sound);
}

bool Hal::statusEventSend(EventBits_t event_bits)
{
    if (_led_status_indicate_event_group == nullptr) return false;
    const uint32_t now = millis_();
    if (_prompt_armed && (uint32_t)(now - _prompt_armed_ms) > 70000u) _prompt_armed = false;

    if (event_bits & OPERATION_EVENT_FAILED) {
        runtime_refreshing = false;
        strlcpy(runtime_event, "failed", sizeof(runtime_event));
        strlcpy(runtime_error, "operation failed", sizeof(runtime_error));
    }
    if (event_bits & OPERATION_EVENT_ERROR_IMAGE_READ) {
        runtime_refreshing = false;
        strlcpy(runtime_event, "image_error", sizeof(runtime_event));
        strlcpy(runtime_error, "image read failed", sizeof(runtime_error));
    }
    if (event_bits & OPERATION_EVENT_REFRESH_START) {
        runtime_refreshing = true;
        strlcpy(runtime_event, "refresh_start", sizeof(runtime_event));
        runtime_error[0] = '\0';
    }
    if (event_bits & OPERATION_EVENT_REFRESH_COMPLETE) {
        runtime_refreshing = false;
        strlcpy(runtime_event, "refresh_complete", sizeof(runtime_event));
        runtime_error[0] = '\0';
    }
    if (event_bits & OPERATION_EVENT_SUCCESS) {
        strlcpy(runtime_event, "success", sizeof(runtime_event));
        runtime_error[0] = '\0';
    }
    if (event_bits & OPERATION_EVENT_WAITING_WIFI) {
        strlcpy(runtime_event, "waiting_wifi", sizeof(runtime_event));
    }
    if (event_bits & OPERATION_EVENT_STARTUP_SUCCESS) {
        runtime_refreshing = false;
        strlcpy(runtime_event, "startup_success", sizeof(runtime_event));
    }

    xEventGroupSetBits(_led_status_indicate_event_group, event_bits);

    return true;
}

void Hal::LedStatusIndicateTask(void* task_parameters)
{
    Hal* instance = static_cast<Hal*>(task_parameters);
    EventBits_t event_bits;
    const EventBits_t all_event_bits = OPERATION_EVENT_FAILED | OPERATION_EVENT_ERROR_IMAGE_READ |
                                       OPERATION_EVENT_REFRESH_START | OPERATION_EVENT_REFRESH_COMPLETE |
                                       OPERATION_EVENT_SUCCESS | OPERATION_EVENT_WAITING_WIFI |
                                       OPERATION_EVENT_STARTUP_SUCCESS;

    LedState current_state    = LED_STATE_IDLE;
    LedState previous_state   = LED_STATE_IDLE;
    uint32_t state_start_time = 0;
    uint32_t blink_phase      = 0;

    while (1) {
        if (instance->powerOffBusy()) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        static bool startup_animation_played = false;
        if (!startup_animation_played) {
            const uint32_t rainbow_colors[] = {0xFF0066, 0xFFCC00, 0x006633, 0x336699, 0x990099};
            const int color_count           = sizeof(rainbow_colors) / sizeof(rainbow_colors[0]);

            for (int color_index = 0; color_index < color_count; color_index++) {
                uint8_t red   = (rainbow_colors[color_index] >> 16) & 0xFF;
                uint8_t green = (rainbow_colors[color_index] >> 8) & 0xFF;
                uint8_t blue  = rainbow_colors[color_index] & 0xFF;

                for (int brightness = 0; brightness <= 95; brightness += 3) {
                    M5.Led.setBrightness(brightness);
                    M5.Led.setAllColor(red, green, blue);
                    M5.Led.display();
                    vTaskDelay(pdMS_TO_TICKS(12));
                }
                vTaskDelay(pdMS_TO_TICKS(30));
                for (int brightness = 95; brightness >= 0; brightness -= 3) {
                    M5.Led.setBrightness(brightness);
                    M5.Led.setAllColor(red, green, blue);
                    M5.Led.display();
                    vTaskDelay(pdMS_TO_TICKS(12));
                }
                vTaskDelay(pdMS_TO_TICKS(30));
            }

            for (int flash_index = 0; flash_index < 2; flash_index++) {
                M5.Led.setBrightness(100);
                M5.Led.setAllColor(0, 255, 0);
                M5.Led.display();
                vTaskDelay(pdMS_TO_TICKS(200));
                M5.Led.setBrightness(0);
                M5.Led.display();
                vTaskDelay(pdMS_TO_TICKS(200));
            }

            startup_animation_played = true;
        }

        event_bits = xEventGroupWaitBits(instance->_led_status_indicate_event_group, all_event_bits, pdTRUE, pdFALSE,
                                         pdMS_TO_TICKS(10));

        uint32_t now = millis_();

        if (event_bits & OPERATION_EVENT_FAILED) {
            ESP_LOGW(TAG, "Event: Directory open error");
            if (current_state != LED_STATE_ERROR_FADE) {
                previous_state = current_state;
            }
            current_state    = LED_STATE_ERROR_FADE;
            state_start_time = now;
        }
        if (event_bits & OPERATION_EVENT_ERROR_IMAGE_READ) {
            ESP_LOGE(TAG, "Event: Image read error");
            if (current_state != LED_STATE_ERROR_FADE) {
                previous_state = current_state;
            }
            current_state    = LED_STATE_ERROR_FADE;
            state_start_time = now;
        }
        if (event_bits & OPERATION_EVENT_REFRESH_START) {
            ESP_LOGI(TAG, "Event: Refresh start");
            if (current_state != LED_STATE_ERROR_FADE) {
                previous_state = current_state;
            }
            current_state    = LED_STATE_REFRESH_START_BLINK;
            state_start_time = now;
            blink_phase      = 0;
        }
        if (event_bits & OPERATION_EVENT_REFRESH_COMPLETE) {
            ESP_LOGI(TAG, "Event: Refresh complete");
            if (current_state != LED_STATE_ERROR_FADE) {
                previous_state = current_state;
            }
            current_state    = LED_STATE_REFRESH_COMPLETE_BLINK;
            state_start_time = now;
            blink_phase      = 0;
        }
        if (event_bits & OPERATION_EVENT_SUCCESS) {
            ESP_LOGI(TAG, "Event: Operation success");
            if (current_state != LED_STATE_ERROR_FADE) {
                previous_state = current_state;
            }
            current_state    = LED_STATE_SUCCESS_FADE;
            state_start_time = now;
        }
        if (event_bits & OPERATION_EVENT_WAITING_WIFI) {
            ESP_LOGI(TAG, "Event: Waiting for WiFi connection");
            if (current_state != LED_STATE_ERROR_FADE) {
                previous_state = current_state;
            }
            current_state    = LED_STATE_WAITING_WIFI_BLINK;
            state_start_time = now;
            blink_phase      = 0;
        }
        if (event_bits & OPERATION_EVENT_STARTUP_SUCCESS) {
            ESP_LOGI(TAG, "Event: Startup success");
            if (current_state != LED_STATE_ERROR_FADE) {
                previous_state = current_state;
            }
            current_state    = LED_STATE_SUCCESS_STEADY_BLINK;
            state_start_time = now;
        }

        uint32_t elapsed = now - state_start_time;
        int brightness   = 0;

        switch (current_state) {
            case LED_STATE_SUCCESS_FADE:
                if (elapsed < 1050) {
                    brightness = 100 - (elapsed / 50) * 5;
                    brightness = (brightness < 0) ? 0 : brightness;
                    M5.Led.setBrightness(brightness);
                    M5.Led.setAllColor(0, 255, 0);
                    M5.Led.display();
                } else {
                    current_state    = LED_STATE_SUCCESS_STEADY_BLINK;
                    state_start_time = now;
                }
                break;

            case LED_STATE_ERROR_FADE:
                if (elapsed < 1050) {
                    brightness = 100 - (elapsed / 50) * 5;
                    brightness = (brightness < 0) ? 0 : brightness;
                    M5.Led.setBrightness(brightness);
                    M5.Led.setAllColor(255, 0, 0);
                    M5.Led.display();
                } else {
                    if (previous_state != LED_STATE_IDLE) {
                        current_state = previous_state;
                    } else {
                        current_state = LED_STATE_IDLE;
                    }
                    state_start_time = now;
                }
                break;

            case LED_STATE_REFRESH_START_BLINK:
                blink_phase = elapsed / 100;
                if (blink_phase < 4) {
                    brightness = (blink_phase % 2 == 0) ? 100 : 0;
                    M5.Led.setBrightness(brightness);
                    M5.Led.setAllColor(0, 255, 255);
                    M5.Led.display();
                } else if (elapsed < 2400) {
                    M5.Led.setBrightness(0);
                    M5.Led.display();
                } else {
                    current_state    = LED_STATE_REFRESH_START_STEADY_BLINK;
                    state_start_time = now;
                }
                break;

            case LED_STATE_REFRESH_COMPLETE_BLINK:
                blink_phase = elapsed / 100;
                if (blink_phase < 4) {
                    brightness = (blink_phase % 2 == 0) ? 100 : 0;
                    M5.Led.setBrightness(brightness);
                    M5.Led.setAllColor(0, 255, 0);
                    M5.Led.display();
                } else {
                    current_state    = LED_STATE_SUCCESS_STEADY_BLINK;
                    state_start_time = now;
                }
                break;

            case LED_STATE_WAITING_WIFI_BLINK:
                if (elapsed % 1000 < 100) {
                    M5.Led.setBrightness(100);
                    M5.Led.setAllColor(255, 0, 0);
                } else {
                    M5.Led.setBrightness(0);
                }
                M5.Led.display();
                break;

            case LED_STATE_SUCCESS_STEADY_BLINK:
                if (elapsed >= 2000 && (elapsed - 2000) % 2000 < 50) {
                    M5.Led.setBrightness(50);
                    M5.Led.setAllColor(0, 255, 0);
                } else {
                    M5.Led.setBrightness(0);
                }
                M5.Led.display();
                break;

            case LED_STATE_REFRESH_START_STEADY_BLINK:
                if (elapsed >= 2000 && (elapsed - 2000) % 2000 < 50) {
                    M5.Led.setBrightness(50);
                    M5.Led.setAllColor(0, 255, 255);
                } else {
                    M5.Led.setBrightness(0);
                }
                M5.Led.display();
                break;

            case LED_STATE_REFRESH_COMPLETE_STEADY_BLINK:
                if (elapsed % 2000 < 100) {
                    M5.Led.setBrightness(100);
                    M5.Led.setAllColor(0, 255, 0);
                } else {
                    M5.Led.setBrightness(0);
                }
                M5.Led.display();
                break;

            case LED_STATE_IDLE:
            default:
                break;
        }
    }

    M5.Led.setBrightness(0);
    M5.Led.display();
    instance->_led_status_indicate_task_handle = nullptr;
    vTaskDelete(nullptr);
}