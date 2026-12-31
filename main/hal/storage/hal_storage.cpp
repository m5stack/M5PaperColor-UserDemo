#include "hal_storage.h"
#include <errno.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_partition.h"
#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "driver/sdspi_host.h"
#include "../hal.h"
#include "../papercolor_model.h"
#include "sdmmc_cmd.h"
#include "diskio_impl.h"
#include "diskio_sdmmc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "hal_storage";

#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_msc.h"
#include "tusb.h"
#include "device/usbd_pvt.h"

typedef struct {
    bool driver_installed;
    bool storage_created;
    hal_storage_media_t media;
    tinyusb_msc_storage_handle_t storage_hdl;
    /* Low-level resources */
    wl_handle_t wl_handle;
    sdmmc_card_t *sd_card;
    sdmmc_host_t sd_host;
    bool sd_host_init;
    sdspi_dev_handle_t sd_spi_handle;  // Added: records the sdspi device handle
    bool sd_spi_attached;              // Added: whether it is already attached to the bus
} hal_storage_ctx_t;

bool s_spi_bus_inited = false;

static hal_storage_ctx_t s_ctx = {
    /* .driver_installed = */ false,
    /* .storage_created  = */ false,
    /* .media            = */ APP_STORAGE_MEDIA_SPIFLASH,
    /* .storage_hdl      = */ NULL,
    /* .wl_handle        = */ WL_INVALID_HANDLE,
    /* .sd_card          = */ NULL,
    /* .sd_host          = */ {},
    /* .sd_host_init     = */ false,
    /* .sd_spi_handle    = */ 0,
    /* .sd_spi_attached  = */ false,
};

static SemaphoreHandle_t s_storage_lock          = NULL;
static SemaphoreHandle_t s_write10_done          = NULL;
static portMUX_TYPE s_state_mux                  = portMUX_INITIALIZER_UNLOCKED;
static int s_lock_depth                          = 0;
static int s_app_lock_depth                      = 0;
static tinyusb_msc_mount_point_t s_desired_mount = TINYUSB_MSC_STORAGE_MOUNT_APP;
static bool s_mount_request_pending              = false;
static volatile bool s_usb_host_write_allowed    = false;
static volatile bool s_usb_attached              = false;
static volatile bool s_usb_suspended             = false;
static volatile bool s_host_ejected              = false;
static volatile bool s_usb_self_disconnected     = false;
static volatile bool s_usb_write10_active        = false;
static volatile int s_mount_event_result         = 0;
static TaskHandle_t s_usb_task_handle            = NULL;

#define BASE_PATH "/data"

typedef struct {
    tinyusb_msc_mount_point_t target;
    bool disconnect_usb;
    bool connect_usb;
    esp_err_t result;
    SemaphoreHandle_t done;
    int refs;
    bool cancel_requested;
} storage_switch_job_t;

static void ensure_storage_lock(void)
{
    if (!s_storage_lock) {
        s_storage_lock = xSemaphoreCreateRecursiveMutex();
    }
    if (!s_write10_done) {
        s_write10_done = xSemaphoreCreateBinary();
    }
}

static void storage_job_release(storage_switch_job_t *job)
{
    bool free_now = false;
    portENTER_CRITICAL(&s_state_mux);
    job->refs--;
    free_now = (job->refs == 0);
    portEXIT_CRITICAL(&s_state_mux);
    if (free_now) {
        if (job->done) vSemaphoreDelete(job->done);
        free(job);
    }
}

static storage_switch_job_t *storage_job_create(void)
{
    storage_switch_job_t *job = (storage_switch_job_t *)calloc(1, sizeof(*job));
    if (!job) {
        return NULL;
    }
    job->done = xSemaphoreCreateBinary();
    if (!job->done) {
        free(job);
        return NULL;
    }
    job->result = ESP_OK;
    job->refs   = 1;
    return job;
}

static void storage_job_enqueue(osal_task_func_t cb, storage_switch_job_t *job)
{
    portENTER_CRITICAL(&s_state_mux);
    job->refs++;
    portEXIT_CRITICAL(&s_state_mux);
    usbd_defer_func(cb, job, false);
}

static esp_err_t storage_job_wait(storage_switch_job_t *job, const char *what)
{
    if (xSemaphoreTake(job->done, pdMS_TO_TICKS(5000)) != pdTRUE) {
        portENTER_CRITICAL(&s_state_mux);
        job->cancel_requested = true;
        portEXIT_CRITICAL(&s_state_mux);
        ESP_LOGE(TAG, "Storage handoff timeout (%s)", what);
        return ESP_ERR_TIMEOUT;
    }
    return job->result;
}

static void storage_lock_raw(void)
{
    ensure_storage_lock();
    if (s_storage_lock) xSemaphoreTakeRecursive(s_storage_lock, portMAX_DELAY);
}

static void storage_unlock_raw(void)
{
    if (s_storage_lock) xSemaphoreGiveRecursive(s_storage_lock);
}

static const char *storage_mount_point_name(tinyusb_msc_mount_point_t point)
{
    return point == TINYUSB_MSC_STORAGE_MOUNT_APP ? "APP" : "USB";
}

static void storage_set_usb_write_gate(bool allow)
{
    portENTER_CRITICAL(&s_state_mux);
    s_usb_host_write_allowed = allow;
    portEXIT_CRITICAL(&s_state_mux);
}

static bool storage_host_active(void)
{
    return s_usb_attached && !s_usb_suspended && !s_host_ejected;
}

static void storage_set_pending(tinyusb_msc_mount_point_t target)
{
    portENTER_CRITICAL(&s_state_mux);
    s_desired_mount         = target;
    s_mount_request_pending = true;
    portEXIT_CRITICAL(&s_state_mux);
}

static bool storage_peek_pending(tinyusb_msc_mount_point_t *target)
{
    bool pending;
    portENTER_CRITICAL(&s_state_mux);
    pending = s_mount_request_pending;
    if (pending) {
        *target = s_desired_mount;
    }
    portEXIT_CRITICAL(&s_state_mux);
    return pending;
}

static void storage_complete_pending(tinyusb_msc_mount_point_t applied)
{
    portENTER_CRITICAL(&s_state_mux);
    if (s_mount_request_pending && s_desired_mount == applied) {
        s_mount_request_pending = false;
    }
    portEXIT_CRITICAL(&s_state_mux);
}

static bool storage_verify_vfs_absent(void)
{
    struct stat st;
    return stat(BASE_PATH, &st) != 0;
}

static bool storage_verify_app_mount(void)
{
    if (!s_ctx.storage_created || !s_ctx.storage_hdl) {
        return false;
    }
    tinyusb_msc_mount_point_t current = TINYUSB_MSC_STORAGE_MOUNT_USB;
    if (tinyusb_msc_get_storage_mount_point(s_ctx.storage_hdl, &current) != ESP_OK ||
        current != TINYUSB_MSC_STORAGE_MOUNT_APP) {
        return false;
    }
    struct stat st;
    if (stat(BASE_PATH, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return false;
    }
    uint64_t total      = 0;
    uint64_t free_bytes = 0;
    if (esp_vfs_fat_info(BASE_PATH, &total, &free_bytes) != ESP_OK) {
        return false;
    }
    /* Mount accessibility is verified read-only: ENOSPC or short writes must
     * never block reads/deletes. Writes are validated by the actual file
     * operations that perform them. */
    DIR *dir = opendir(BASE_PATH);
    if (!dir) {
        return false;
    }
    closedir(dir);
    return true;
}

static esp_err_t storage_switch_to_app_hw(void)
{
    storage_set_usb_write_gate(false);
    if (!s_ctx.storage_created || !s_ctx.storage_hdl) {
        return ESP_ERR_INVALID_STATE;
    }
    if (storage_verify_app_mount()) {
        return ESP_OK;
    }
    for (int attempt = 0; attempt < 2; attempt++) {
        tinyusb_msc_mount_point_t current = TINYUSB_MSC_STORAGE_MOUNT_USB;
        if (tinyusb_msc_get_storage_mount_point(s_ctx.storage_hdl, &current) == ESP_OK &&
            current == TINYUSB_MSC_STORAGE_MOUNT_APP) {
            tinyusb_msc_set_storage_mount_point(s_ctx.storage_hdl, TINYUSB_MSC_STORAGE_MOUNT_USB);
        }
        s_mount_event_result = 0;
        tinyusb_msc_set_storage_mount_point(s_ctx.storage_hdl, TINYUSB_MSC_STORAGE_MOUNT_APP);
        if (s_mount_event_result == 1 && storage_verify_app_mount()) {
            return ESP_OK;
        }
    }
    ESP_LOGE(TAG, "Storage switch to APP failed verification");
    storage_set_usb_write_gate(false);
    return ESP_FAIL;
}

static esp_err_t storage_switch_to_usb_hw(bool connect_usb)
{
    storage_set_usb_write_gate(false);
    if (!s_ctx.storage_created || !s_ctx.storage_hdl) {
        return ESP_ERR_INVALID_STATE;
    }
    tinyusb_msc_mount_point_t current = TINYUSB_MSC_STORAGE_MOUNT_APP;
    bool ok                           = (tinyusb_msc_get_storage_mount_point(s_ctx.storage_hdl, &current) == ESP_OK &&
               current == TINYUSB_MSC_STORAGE_MOUNT_USB && storage_verify_vfs_absent());
    if (!ok) {
        if (current == TINYUSB_MSC_STORAGE_MOUNT_USB && !storage_verify_vfs_absent()) {
            tinyusb_msc_set_storage_mount_point(s_ctx.storage_hdl, TINYUSB_MSC_STORAGE_MOUNT_APP);
        }
        tinyusb_msc_set_storage_mount_point(s_ctx.storage_hdl, TINYUSB_MSC_STORAGE_MOUNT_USB);
        current = TINYUSB_MSC_STORAGE_MOUNT_APP;
        ok      = (tinyusb_msc_get_storage_mount_point(s_ctx.storage_hdl, &current) == ESP_OK &&
              current == TINYUSB_MSC_STORAGE_MOUNT_USB && storage_verify_vfs_absent());
    }
    if (!ok) {
        ESP_LOGE(TAG, "Storage switch to USB failed verification");
        storage_set_usb_write_gate(false);
        return ESP_FAIL;
    }
    storage_set_usb_write_gate(true);
    if (connect_usb && s_usb_self_disconnected && s_ctx.driver_installed) {
        tud_connect();
        s_usb_self_disconnected = false;
        ESP_LOGI(TAG, "USB re-connected after local storage access");
    }
    return ESP_OK;
}

extern "C" bool tud_msc_is_writable_cb(uint8_t lun)
{
    (void)lun;
    bool allowed = false;
    portENTER_CRITICAL(&s_state_mux);
    if (s_usb_host_write_allowed && s_ctx.storage_created && s_ctx.storage_hdl) {
        s_usb_write10_active = true;
        allowed              = true;
    }
    portEXIT_CRITICAL(&s_state_mux);
    if (!allowed) {
        return false;
    }
    tinyusb_msc_mount_point_t current = TINYUSB_MSC_STORAGE_MOUNT_APP;
    if (tinyusb_msc_get_storage_mount_point(s_ctx.storage_hdl, &current) != ESP_OK ||
        current != TINYUSB_MSC_STORAGE_MOUNT_USB) {
        portENTER_CRITICAL(&s_state_mux);
        s_usb_write10_active = false;
        portEXIT_CRITICAL(&s_state_mux);
        return false;
    }
    return true;
}

static void storage_request_mount_point(tinyusb_msc_mount_point_t target);
static void storage_schedule_deferred_apply(void);
static esp_err_t storage_drain_usb_write10(void);

static bool storage_complete_write10(void)
{
    bool retry_app = false;
    portENTER_CRITICAL(&s_state_mux);
    s_usb_write10_active = false;
    retry_app            = s_mount_request_pending && s_desired_mount == TINYUSB_MSC_STORAGE_MOUNT_APP;
    portEXIT_CRITICAL(&s_state_mux);
    if (s_write10_done) xSemaphoreGive(s_write10_done);
    return retry_app;
}

extern "C" void tud_msc_write10_complete_cb(uint8_t lun)
{
    (void)lun;
    s_usb_task_handle = xTaskGetCurrentTaskHandle();
    if (storage_complete_write10()) {
        storage_schedule_deferred_apply();
    }
}

extern "C" void tud_msc_scsi_complete_cb(uint8_t lun, uint8_t const scsi_cmd[16])
{
    (void)lun;
    s_usb_task_handle = xTaskGetCurrentTaskHandle();
    if (scsi_cmd[0] == 0x1A) {  // MODE_SENSE(6), also queries tud_msc_is_writable_cb
        if (storage_complete_write10()) {
            storage_schedule_deferred_apply();
        }
        return;
    }
    if (scsi_cmd[0] == 0x1B) {  // START STOP UNIT
        const bool start = (scsi_cmd[4] & 0x01) != 0;
        const bool loej  = (scsi_cmd[4] & 0x02) != 0;
        if (loej && !start) {
            ESP_LOGI(TAG, "USB host ejected storage");
            s_host_ejected = true;
            storage_set_usb_write_gate(false);
            storage_request_mount_point(TINYUSB_MSC_STORAGE_MOUNT_APP);
        } else if (loej && start) {
            ESP_LOGI(TAG, "USB host loaded storage");
            s_host_ejected = false;
            storage_request_mount_point((s_usb_attached && !s_usb_suspended) ? TINYUSB_MSC_STORAGE_MOUNT_USB
                                                                             : TINYUSB_MSC_STORAGE_MOUNT_APP);
        }
    }
}

static bool storage_job_cancelled(storage_switch_job_t *job)
{
    bool cancelled;
    portENTER_CRITICAL(&s_state_mux);
    cancelled = job->cancel_requested;
    portEXIT_CRITICAL(&s_state_mux);
    return cancelled;
}

static void usb_barrier_job_cb(void *arg)
{
    storage_switch_job_t *job = (storage_switch_job_t *)arg;
    s_usb_task_handle         = xTaskGetCurrentTaskHandle();
    if (storage_job_cancelled(job)) {
        job->result = ESP_ERR_TIMEOUT;
        xSemaphoreGive(job->done);
        storage_job_release(job);
        return;
    }
    if (job->disconnect_usb && s_ctx.driver_installed && !s_usb_self_disconnected) {
        storage_set_usb_write_gate(false);
        if (s_usb_attached) {
            tud_disconnect();
            s_usb_self_disconnected = true;
            ESP_LOGI(TAG, "USB detached for local storage access");
        }
    }
    if (job->connect_usb && s_ctx.driver_installed && s_usb_self_disconnected) {
        tud_connect();
        s_usb_self_disconnected = false;
        ESP_LOGI(TAG, "USB re-connected");
    }
    job->result = ESP_OK;
    xSemaphoreGive(job->done);
    storage_job_release(job);
}

static void usb_switch_job_cb(void *arg)
{
    storage_switch_job_t *job = (storage_switch_job_t *)arg;
    s_usb_task_handle         = xTaskGetCurrentTaskHandle();
    if (storage_job_cancelled(job)) {
        job->result = ESP_ERR_TIMEOUT;
        xSemaphoreGive(job->done);
        storage_job_release(job);
        return;
    }
    if (job->target == TINYUSB_MSC_STORAGE_MOUNT_APP) {
        job->result = storage_switch_to_app_hw();
    } else {
        job->result = storage_switch_to_usb_hw(job->connect_usb);
    }
    xSemaphoreGive(job->done);
    storage_job_release(job);
}

static void usb_deferred_apply_cb(void *arg)
{
    (void)arg;
    s_usb_task_handle = xTaskGetCurrentTaskHandle();
    if (!s_storage_lock) {
        return;
    }
    if (xSemaphoreTakeRecursive(s_storage_lock, 0) != pdTRUE) {
        return;
    }
    if (s_lock_depth == 0) {
        tinyusb_msc_mount_point_t target;
        if (storage_peek_pending(&target)) {
            if (target == TINYUSB_MSC_STORAGE_MOUNT_APP && s_usb_write10_active) {
                /* Leave pending: the write completion callback reschedules us. */
            } else {
                esp_err_t ret = (target == TINYUSB_MSC_STORAGE_MOUNT_APP)
                                    ? storage_switch_to_app_hw()
                                    : storage_switch_to_usb_hw(s_usb_self_disconnected);
                if (ret == ESP_OK) {
                    storage_complete_pending(target);
                } else {
                    ESP_LOGW(TAG, "Deferred storage switch to %s failed", storage_mount_point_name(target));
                }
            }
        }
    }
    xSemaphoreGiveRecursive(s_storage_lock);
}

static void storage_schedule_deferred_apply(void)
{
    if (s_ctx.driver_installed) {
        usbd_defer_func(usb_deferred_apply_cb, NULL, false);
    }
}

static bool storage_field_is_usb(void)
{
    if (!s_ctx.storage_created || !s_ctx.storage_hdl) {
        return false;
    }
    tinyusb_msc_mount_point_t current = TINYUSB_MSC_STORAGE_MOUNT_APP;
    return tinyusb_msc_get_storage_mount_point(s_ctx.storage_hdl, &current) == ESP_OK &&
           current == TINYUSB_MSC_STORAGE_MOUNT_USB;
}

static bool storage_should_disconnect_for_app(void)
{
    return s_ctx.driver_installed && s_usb_attached && !s_usb_suspended && !s_host_ejected &&
           !s_usb_self_disconnected && storage_field_is_usb();
}

static esp_err_t storage_drain_usb_write10(void)
{
    if (!s_usb_write10_active) {
        return ESP_OK;
    }
    if (!s_write10_done) {
        ESP_LOGE(TAG, "USB WRITE10 drain unavailable");
        return ESP_ERR_TIMEOUT;
    }
    xSemaphoreTake(s_write10_done, 0);
    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(2000);
    while (s_usb_write10_active) {
        TickType_t now    = xTaskGetTickCount();
        TickType_t remain = ((int32_t)(deadline - now) > 0) ? (deadline - now) : 0;
        if (remain == 0) {
            ESP_LOGE(TAG, "USB WRITE10 still active, refusing handoff");
            return ESP_ERR_TIMEOUT;
        }
        if (xSemaphoreTake(s_write10_done, remain) != pdTRUE) {
            if ((int32_t)(deadline - xTaskGetTickCount()) <= 0 && s_usb_write10_active) {
                ESP_LOGE(TAG, "USB WRITE10 drain timeout");
                return ESP_ERR_TIMEOUT;
            }
        }
    }
    return ESP_OK;
}

static esp_err_t storage_run_barrier_locked(bool disconnect_usb, bool connect_usb)
{
    storage_switch_job_t *job = storage_job_create();
    if (!job) {
        return ESP_ERR_NO_MEM;
    }
    job->disconnect_usb = disconnect_usb;
    job->connect_usb    = connect_usb;
    storage_job_enqueue(usb_barrier_job_cb, job);
    const char *what = disconnect_usb ? "disconnect" : (connect_usb ? "reconnect" : "drain");
    esp_err_t ret    = storage_job_wait(job, what);
    storage_job_release(job);
    return ret;
}

static esp_err_t storage_run_switch_locked(tinyusb_msc_mount_point_t target, bool disconnect_usb, bool connect_usb)
{
    if (!s_ctx.storage_created || !s_ctx.storage_hdl) {
        return ESP_ERR_INVALID_STATE;
    }
    if (target == TINYUSB_MSC_STORAGE_MOUNT_APP) {
        storage_set_usb_write_gate(false);
        if (s_ctx.driver_installed) {
            esp_err_t drain_ret = storage_drain_usb_write10();
            if (drain_ret != ESP_OK) {
                return drain_ret;
            }
        }
    }
    if (!s_ctx.driver_installed) {
        return (target == TINYUSB_MSC_STORAGE_MOUNT_APP) ? storage_switch_to_app_hw()
                                                         : storage_switch_to_usb_hw(connect_usb);
    }
    ensure_storage_lock();
    esp_err_t ret = storage_run_barrier_locked(disconnect_usb, false);
    if (ret != ESP_OK) {
        return ret;
    }
    if (disconnect_usb) {
        ret = storage_run_barrier_locked(false, false);
        if (ret != ESP_OK) {
            return ret;
        }
    }
    storage_switch_job_t *job = storage_job_create();
    if (!job) {
        return ESP_ERR_NO_MEM;
    }
    job->target      = target;
    job->connect_usb = connect_usb;
    job->result      = ESP_FAIL;
    storage_job_enqueue(usb_switch_job_cb, job);
    ret = storage_job_wait(job, "switch");
    storage_job_release(job);
    return ret;
}

static esp_err_t storage_apply_app_sync_locked(void)
{
    if (!s_ctx.storage_created || !s_ctx.storage_hdl) {
        return ESP_ERR_INVALID_STATE;
    }
    if (storage_verify_app_mount()) {
        storage_complete_pending(TINYUSB_MSC_STORAGE_MOUNT_APP);
        return ESP_OK;
    }
    const bool disconnect = storage_should_disconnect_for_app();
    storage_set_usb_write_gate(false);
    esp_err_t ret = storage_run_switch_locked(TINYUSB_MSC_STORAGE_MOUNT_APP, disconnect, false);
    if (ret == ESP_OK) {
        storage_set_usb_write_gate(false);
        storage_complete_pending(TINYUSB_MSC_STORAGE_MOUNT_APP);
        return ESP_OK;
    }
    ESP_LOGE(TAG, "Failed to mount storage to APP: %s", esp_err_to_name(ret));
    if (disconnect && s_usb_self_disconnected && storage_host_active()) {
        if (storage_run_switch_locked(TINYUSB_MSC_STORAGE_MOUNT_USB, false, true) == ESP_OK) {
            storage_complete_pending(TINYUSB_MSC_STORAGE_MOUNT_APP);
        }
    } else if (!s_usb_self_disconnected && storage_field_is_usb() && storage_host_active()) {
        /* Handoff was refused (e.g. WRITE10 drain timeout): restore the old
         * host-writable state; the next APP request will retry the handoff. */
        storage_set_usb_write_gate(true);
    }
    return ret;
}

static void storage_apply_pending_sync_locked(void)
{
    tinyusb_msc_mount_point_t target;
    if (!storage_peek_pending(&target)) {
        return;
    }
    if (target == TINYUSB_MSC_STORAGE_MOUNT_APP) {
        esp_err_t ret = storage_apply_app_sync_locked();
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Storage switch to APP failed: %s", esp_err_to_name(ret));
        }
        return;
    }
    esp_err_t ret = storage_run_switch_locked(TINYUSB_MSC_STORAGE_MOUNT_USB, false, s_usb_self_disconnected);
    if (ret == ESP_OK) {
        storage_complete_pending(target);
    } else {
        ESP_LOGW(TAG, "Storage switch to USB failed: %s", esp_err_to_name(ret));
    }
}

static void storage_request_mount_point(tinyusb_msc_mount_point_t target)
{
    if (target == TINYUSB_MSC_STORAGE_MOUNT_APP) {
        storage_set_usb_write_gate(false);
    }
    storage_set_pending(target);

    if (s_usb_task_handle != NULL && xTaskGetCurrentTaskHandle() == s_usb_task_handle) {
        storage_schedule_deferred_apply();
        return;
    }
    ensure_storage_lock();
    if (!s_storage_lock) {
        return;
    }
    if (xSemaphoreTakeRecursive(s_storage_lock, 0) == pdTRUE) {
        if (s_lock_depth == 0) {
            storage_apply_pending_sync_locked();
        }
        xSemaphoreGiveRecursive(s_storage_lock);
    }
}

static void storage_finalize_unlock_locked(void)
{
    if (s_app_lock_depth > 0) {
        return;
    }
    tinyusb_msc_mount_point_t pending;
    if (!storage_peek_pending(&pending) && storage_host_active()) {
        tinyusb_msc_mount_point_t current = TINYUSB_MSC_STORAGE_MOUNT_APP;
        const bool app_owned              = (s_ctx.storage_created && s_ctx.storage_hdl &&
                                tinyusb_msc_get_storage_mount_point(s_ctx.storage_hdl, &current) == ESP_OK &&
                                current == TINYUSB_MSC_STORAGE_MOUNT_APP);
        if (app_owned || s_usb_self_disconnected) {
            storage_set_pending(TINYUSB_MSC_STORAGE_MOUNT_USB);
        }
    }
    storage_apply_pending_sync_locked();
}

void hal_storage_lock(void)
{
    storage_lock_raw();
    s_lock_depth++;
    if (s_lock_depth == 1 && s_app_lock_depth == 0) {
        storage_apply_pending_sync_locked();
    }
}

void hal_storage_unlock(void)
{
    if (!s_storage_lock) {
        return;
    }
    if (s_lock_depth <= 0) {
        ESP_LOGW(TAG, "Unbalanced storage unlock");
        return;
    }
    s_lock_depth--;
    if (s_lock_depth == 0) {
        storage_finalize_unlock_locked();
    }
    xSemaphoreGiveRecursive(s_storage_lock);
}

esp_err_t hal_storage_app_lock(void)
{
    storage_lock_raw();
    s_lock_depth++;
    if (s_app_lock_depth == 0) {
        esp_err_t ret = storage_apply_app_sync_locked();
        if (ret != ESP_OK) {
            s_lock_depth--;
            storage_unlock_raw();
            return ret;
        }
    }
    s_app_lock_depth++;
    return ESP_OK;
}

void hal_storage_app_unlock(void)
{
    if (!s_storage_lock) {
        return;
    }
    if (s_app_lock_depth <= 0 || s_lock_depth <= 0) {
        ESP_LOGW(TAG, "Unbalanced APP storage unlock");
        return;
    }
    s_app_lock_depth--;
    s_lock_depth--;
    if (s_lock_depth == 0) {
        storage_finalize_unlock_locked();
    }
    xSemaphoreGiveRecursive(s_storage_lock);
}

#define SD_SPI_HOST SPI2_HOST
#define SD_PIN_MOSI GPIO_NUM_13
#define SD_PIN_MISO GPIO_NUM_14
#define SD_PIN_SCLK GPIO_NUM_15
#define SD_PIN_CS   GPIO_NUM_47

static esp_err_t bus_spi_init_once(void)
{
    if (s_spi_bus_inited) return ESP_OK;

    spi_bus_config_t bus_cfg = {
        .mosi_io_num     = SD_PIN_MOSI,
        .miso_io_num     = SD_PIN_MISO,
        .sclk_io_num     = SD_PIN_SCLK,
        .quadwp_io_num   = -1,
        .quadhd_io_num   = -1,
        .max_transfer_sz = 8192,
    };
    esp_err_t ret = spi_bus_initialize(SD_SPI_HOST, &bus_cfg, SDSPI_DEFAULT_DMA);
    if (ret == ESP_OK) {
        s_spi_bus_inited = true;
    } else if (ret == ESP_ERR_INVALID_STATE) {
        s_spi_bus_inited = true;
        ret              = ESP_OK;
    }
    return ret;
}

static esp_err_t storage_max_sd_power(bool enable)
{
    const m5pm1_err_t ret = hal.pm1.gpioSet(M5PM1_GPIO_NUM_0, M5PM1_GPIO_MODE_OUTPUT, enable ? 1 : 0,
                                            M5PM1_GPIO_PULL_NONE, M5PM1_GPIO_DRIVE_PUSHPULL);
    return ret == M5PM1_OK ? ESP_OK : ESP_FAIL;
}

#define TUSB_DESC_TOTAL_LEN (TUD_CONFIG_DESC_LEN + TUD_MSC_DESC_LEN)

static char const *string_desc_arr[] = {
    (const char[]){0x09, 0x04}, "M5Stack", "PaperColor", "", "M5Stack PaperColor",
};

enum {
    ITF_NUM_MSC = 0,
    ITF_NUM_TOTAL,
};
enum {
    EDPT_CTRL_OUT = 0x00,
    EDPT_CTRL_IN  = 0x80,
    EDPT_MSC_OUT  = 0x01,
    EDPT_MSC_IN   = 0x81,
};

static tusb_desc_device_t descriptor_config = {
    .bLength            = sizeof(descriptor_config),
    .bDescriptorType    = TUSB_DESC_DEVICE,
    .bcdUSB             = 0x0200,
    .bDeviceClass       = TUSB_CLASS_MISC,
    .bDeviceSubClass    = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol    = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0    = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor           = 0x303A,
    .idProduct          = 0x4002,
    .bcdDevice          = 0x100,
    .iManufacturer      = 0x01,
    .iProduct           = 0x02,
    .iSerialNumber      = 0x03,
    .bNumConfigurations = 0x01,
};

static uint8_t const msc_fs_configuration_desc[] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_NUM_TOTAL, 0, TUSB_DESC_TOTAL_LEN, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
    TUD_MSC_DESCRIPTOR(ITF_NUM_MSC, 0, EDPT_MSC_OUT, EDPT_MSC_IN, 64),
};

static void storage_mount_changed_cb(tinyusb_msc_storage_handle_t handle, tinyusb_msc_event_t *event, void *arg)
{
    switch (event->id) {
        case TINYUSB_MSC_EVENT_MOUNT_START:
            ESP_LOGI(TAG, "Mount start, target=%s",
                     (event->mount_point == TINYUSB_MSC_STORAGE_MOUNT_APP) ? "APP" : "USB");
            break;
        case TINYUSB_MSC_EVENT_MOUNT_COMPLETE:
            s_mount_event_result = 1;
            ESP_LOGI(TAG, "Mount complete, mounted to %s",
                     (event->mount_point == TINYUSB_MSC_STORAGE_MOUNT_APP) ? "APP" : "USB");
            break;
        case TINYUSB_MSC_EVENT_MOUNT_FAILED:
        case TINYUSB_MSC_EVENT_FORMAT_REQUIRED:
            s_mount_event_result = -1;
            ESP_LOGE(TAG, "Storage mount failed or format required");
            break;
        default:
            break;
    }
}

static void usb_event_cb(tinyusb_event_t *event, void *arg)
{
    (void)arg;
    s_usb_task_handle = xTaskGetCurrentTaskHandle();
    switch (event->id) {
        case TINYUSB_EVENT_ATTACHED:
            s_usb_self_disconnected = false;
            s_usb_attached          = true;
            s_usb_suspended         = false;
            s_host_ejected          = false;
            ESP_LOGI(TAG, "USB attached");
            storage_request_mount_point(TINYUSB_MSC_STORAGE_MOUNT_USB);
            break;

        case TINYUSB_EVENT_DETACHED:
            if (s_usb_self_disconnected) {
                ESP_LOGI(TAG, "USB detached for local re-enumeration");
                break;
            }
            s_usb_attached  = false;
            s_usb_suspended = false;
            s_host_ejected  = false;
            ESP_LOGI(TAG, "USB detached");
            storage_request_mount_point(TINYUSB_MSC_STORAGE_MOUNT_APP);
            break;

        case TINYUSB_EVENT_SUSPENDED:
            if (s_usb_self_disconnected) {
                break;
            }
            s_usb_suspended = true;
            ESP_LOGI(TAG, "USB suspended");
            storage_request_mount_point(TINYUSB_MSC_STORAGE_MOUNT_APP);
            break;

        case TINYUSB_EVENT_RESUMED:
            if (s_usb_self_disconnected) {
                break;
            }
            s_usb_suspended = false;
            ESP_LOGI(TAG, "USB resumed");
            storage_request_mount_point((s_usb_attached && !s_host_ejected) ? TINYUSB_MSC_STORAGE_MOUNT_USB
                                                                            : TINYUSB_MSC_STORAGE_MOUNT_APP);
            break;
    }
}

static esp_err_t ensure_msc_driver_installed(void)
{
    tinyusb_msc_driver_config_t msc_cfg = {};
    msc_cfg.user_flags.auto_mount_off   = 1;
    esp_err_t ret                       = tinyusb_msc_install_driver(&msc_cfg);
    if (ret == ESP_ERR_INVALID_STATE) {
        ret = ESP_OK;
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "tinyusb_msc_install_driver fail: %s", esp_err_to_name(ret));
    }
    return ret;
}

static esp_err_t install_tinyusb_device_driver(void)
{
    if (s_ctx.driver_installed) {
        return ESP_OK;
    }

    tinyusb_config_t tusb_cfg             = TINYUSB_DEFAULT_CONFIG();
    tusb_cfg.descriptor.device            = &descriptor_config;
    tusb_cfg.descriptor.full_speed_config = msc_fs_configuration_desc;
    tusb_cfg.descriptor.string            = string_desc_arr;
    tusb_cfg.descriptor.string_count      = sizeof(string_desc_arr) / sizeof(string_desc_arr[0]);
    tusb_cfg.event_cb                     = usb_event_cb;

    esp_err_t ret = tinyusb_driver_install(&tusb_cfg);
    if (ret != ESP_OK) {
        return ret;
    }

    s_ctx.driver_installed = true;
    return ESP_OK;
}

static esp_err_t uninstall_tinyusb_device_driver(void)
{
    if (!s_ctx.driver_installed) {
        return ESP_OK;
    }

    esp_err_t ret = tinyusb_driver_uninstall();
    if (ret == ESP_OK) {
        s_ctx.driver_installed = false;
    }
    return ret;
}

static esp_err_t _mount(void)
{
    storage_set_usb_write_gate(false);
    esp_err_t ret = storage_switch_to_app_hw();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount storage to APP: %s", esp_err_to_name(ret));
        return ret;
    }
    return ESP_OK;
}

static esp_err_t storage_init_spiflash(wl_handle_t *wl_handle)
{
    const esp_partition_t *data_partition =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_FAT, NULL);
    if (!data_partition) {
        ESP_LOGE(TAG, "Failed to find FATFS partition");
        return ESP_ERR_NOT_FOUND;
    }
    return wl_mount(data_partition, wl_handle);
}

static void storage_deinit_spiflash(void)
{
    if (s_ctx.wl_handle != WL_INVALID_HANDLE) {
        wl_unmount(s_ctx.wl_handle);
        s_ctx.wl_handle = WL_INVALID_HANDLE;
    }
}

static esp_err_t storage_init_sdmmc_max(sdmmc_card_t **card, sdmmc_host_t *host_out, bool *host_init_out)
{
    esp_err_t ret                   = ESP_OK;
    bool host_init                  = false;
    sdmmc_card_t *sd_card           = NULL;
    sdmmc_host_t host               = SDMMC_HOST_DEFAULT();
    host.max_freq_khz               = SDMMC_FREQ_HIGHSPEED;
    sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT();
    slot_config.width               = 1;
    slot_config.clk                 = GPIO_NUM_7;
    slot_config.cmd                 = GPIO_NUM_15;
    slot_config.d0                  = GPIO_NUM_16;
    slot_config.d1                  = GPIO_NUM_NC;
    slot_config.d2                  = GPIO_NUM_NC;
    slot_config.d3                  = GPIO_NUM_NC;
    slot_config.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    ESP_GOTO_ON_ERROR(storage_max_sd_power(true), clean, TAG, "MAX SD power on fail");
    vTaskDelay(pdMS_TO_TICKS(100));

    sd_card = (sdmmc_card_t *)malloc(sizeof(sdmmc_card_t));
    ESP_GOTO_ON_FALSE(sd_card, ESP_ERR_NO_MEM, clean, TAG, "alloc sdmmc_card_t fail");

    ret = sdmmc_host_init();
    ESP_GOTO_ON_ERROR(ret, clean, TAG, "sdmmc host init fail");
    host_init = true;
    ret       = sdmmc_host_init_slot(host.slot, &slot_config);
    ESP_GOTO_ON_ERROR(ret, clean, TAG, "sdmmc slot init fail");
    memset(sd_card, 0, sizeof(*sd_card));
    ret = sdmmc_card_init(&host, sd_card);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "SD init @ %d kHz failed, retrying at %d kHz", SDMMC_FREQ_HIGHSPEED, SDMMC_FREQ_DEFAULT);
        sdmmc_host_deinit();
        host_init         = false;
        host.max_freq_khz = SDMMC_FREQ_DEFAULT;
        ret               = sdmmc_host_init();
        ESP_GOTO_ON_ERROR(ret, clean, TAG, "sdmmc host re-init fail");
        host_init = true;
        ret       = sdmmc_host_init_slot(host.slot, &slot_config);
        ESP_GOTO_ON_ERROR(ret, clean, TAG, "sdmmc slot re-init fail");
        memset(sd_card, 0, sizeof(*sd_card));
        ret = sdmmc_card_init(&host, sd_card);
        ESP_GOTO_ON_ERROR(ret, clean, TAG, "SD card init fail");
    }

    sdmmc_card_print_info(stdout, sd_card);

    *card          = sd_card;
    *host_out      = host;
    *host_init_out = true;
    return ESP_OK;

clean:
    if (host_init) {
        sdmmc_host_deinit();
    }
    (void)storage_max_sd_power(false);
    if (sd_card) {
        free(sd_card);
    }
    return ret;
}

static esp_err_t storage_init_sdmmc(sdmmc_card_t **card, sdmmc_host_t *host_out, bool *host_init_out,
                                    sdspi_dev_handle_t *spi_handle_out, bool *spi_attached_out)
{
    if (papercolor_is_max()) {
        *spi_handle_out   = -1;
        *spi_attached_out = false;
        *host_init_out    = false;
        return storage_init_sdmmc_max(card, host_out, host_init_out);
    }

    esp_err_t ret                 = ESP_OK;
    bool host_init                = false;
    bool spi_attached             = false;
    sdmmc_card_t *sd_card         = NULL;
    sdspi_dev_handle_t spi_handle = -1;
    int retry                     = 3;

    int supported_freqs[] = {20000, 10000, 4000};
    bool init_ok          = false;

    sdmmc_host_t host                 = SDSPI_HOST_DEFAULT();
    sdspi_device_config_t slot_config = SDSPI_DEVICE_CONFIG_DEFAULT();

    host.slot         = SD_SPI_HOST;
    host.max_freq_khz = SDMMC_FREQ_DEFAULT;

    slot_config.host_id = SD_SPI_HOST;
    slot_config.gpio_cs = SD_PIN_CS;

    ESP_GOTO_ON_ERROR(bus_spi_init_once(), clean, TAG, "spi bus init fail");

    sd_card = (sdmmc_card_t *)malloc(sizeof(sdmmc_card_t));
    ESP_GOTO_ON_FALSE(sd_card, ESP_ERR_NO_MEM, clean, TAG, "alloc sdmmc_card_t fail");

    ESP_GOTO_ON_ERROR(sdspi_host_init(), clean, TAG, "sdspi host init fail");
    host_init = true;

    ESP_GOTO_ON_ERROR(sdspi_host_init_device(&slot_config, &spi_handle), clean, TAG, "sdspi attach fail");
    spi_attached = true;
    host.slot    = spi_handle;

    for (int frequency_index = 0; frequency_index < 3 && !init_ok; frequency_index++) {
        host.max_freq_khz = supported_freqs[frequency_index];
        for (int retry_index = 0; retry_index < 2; retry_index++) {
            if (sdmmc_card_init(&host, sd_card) == ESP_OK) {
                ESP_LOGI(TAG, "SD card init OK @ %d KHz", supported_freqs[frequency_index]);
                init_ok = true;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(500));
        }
    }
    ESP_GOTO_ON_FALSE(init_ok, ESP_FAIL, clean, TAG, "SD card init failed at all freqs");

    sdmmc_card_print_info(stdout, sd_card);

    *card             = sd_card;
    *host_out         = host;
    *host_init_out    = true;
    *spi_handle_out   = spi_handle;
    *spi_attached_out = true;
    return ESP_OK;

clean:
    if (spi_attached) {
        sdspi_host_remove_device(spi_handle);
    }
    if (host_init) {
        sdspi_host_deinit();
    }
    if (sd_card) {
        free(sd_card);
    }
    return ret;
}

static void storage_deinit_sdmmc(void)
{
    if (papercolor_is_max()) {
        if (s_ctx.sd_host_init) {
            sdmmc_host_deinit();
            s_ctx.sd_host_init = false;
        }
        if (s_ctx.sd_card) {
            free(s_ctx.sd_card);
            s_ctx.sd_card = NULL;
        }
        s_ctx.sd_spi_attached = false;
        (void)hal.pm1.gpioSet(M5PM1_GPIO_NUM_0, M5PM1_GPIO_MODE_OUTPUT, 0, M5PM1_GPIO_PULL_NONE,
                              M5PM1_GPIO_DRIVE_PUSHPULL);
        return;
    }

    if (s_ctx.sd_spi_attached) {
        sdspi_host_remove_device(s_ctx.sd_spi_handle);
        s_ctx.sd_spi_attached = false;
    }

    if (s_ctx.sd_host_init) {
        sdspi_host_deinit();
        s_ctx.sd_host_init = false;
    }

    if (s_ctx.sd_card) {
        free(s_ctx.sd_card);
        s_ctx.sd_card = NULL;
    }
}

static esp_err_t _bringup(hal_storage_media_t media)
{
    esp_err_t ret = ESP_OK;

    s_usb_host_write_allowed = false;
    s_usb_attached           = false;
    s_usb_suspended          = false;
    s_host_ejected           = false;
    s_usb_self_disconnected  = false;
    s_usb_write10_active     = false;
    portENTER_CRITICAL(&s_state_mux);
    s_mount_request_pending = false;
    s_desired_mount         = TINYUSB_MSC_STORAGE_MOUNT_APP;
    portEXIT_CRITICAL(&s_state_mux);

    ret = ensure_msc_driver_installed();
    ESP_RETURN_ON_ERROR(ret, TAG, "msc driver init fail");

    tinyusb_msc_storage_config_t storage_cfg = {};
    storage_cfg.mount_point                  = TINYUSB_MSC_STORAGE_MOUNT_USB;
    storage_cfg.fat_fs.base_path             = (const char *)BASE_PATH;
    storage_cfg.fat_fs.config.max_files      = 5;
    storage_cfg.fat_fs.format_flags          = 0;
    storage_cfg.fat_fs.do_not_format         = true;

    if (media == APP_STORAGE_MEDIA_SPIFLASH) {
        ret = storage_init_spiflash(&s_ctx.wl_handle);
        ESP_RETURN_ON_ERROR(ret, TAG, "spiflash init fail");
        storage_cfg.medium.wl_handle = s_ctx.wl_handle;

        ret = tinyusb_msc_new_storage_spiflash(&storage_cfg, &s_ctx.storage_hdl);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "new_storage_spiflash fail: %s", esp_err_to_name(ret));
            storage_deinit_spiflash();
            return ret;
        }
    } else {
        ret = storage_init_sdmmc(&s_ctx.sd_card, &s_ctx.sd_host, &s_ctx.sd_host_init, &s_ctx.sd_spi_handle,
                                 &s_ctx.sd_spi_attached);
        ESP_RETURN_ON_ERROR(ret, TAG, "sdmmc init fail");

        storage_cfg.medium.card = s_ctx.sd_card;
        ret                     = tinyusb_msc_new_storage_sdmmc(&storage_cfg, &s_ctx.storage_hdl);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "new_storage_sdmmc fail: %s", esp_err_to_name(ret));
            storage_deinit_sdmmc();
            return ret;
        }
    }

    s_ctx.media           = media;
    s_ctx.storage_created = true;

    ret = tinyusb_msc_set_storage_callback(storage_mount_changed_cb, NULL);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "set_storage_callback fail: %s", esp_err_to_name(ret));
        goto err_after_storage;
    }
    ret = _mount();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Storage mount to APP failed: %s", esp_err_to_name(ret));
        goto err_after_storage;
    }

    ret = install_tinyusb_device_driver();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "tinyusb_driver_install fail: %s", esp_err_to_name(ret));
        goto err_after_storage;
    }

    return ESP_OK;

err_after_storage:
    uninstall_tinyusb_device_driver();
    if (s_ctx.storage_hdl) {
        tinyusb_msc_mount_point_t cur;
        if (tinyusb_msc_get_storage_mount_point(s_ctx.storage_hdl, &cur) == ESP_OK &&
            cur == TINYUSB_MSC_STORAGE_MOUNT_APP) {
            esp_err_t unmount_ret =
                tinyusb_msc_set_storage_mount_point(s_ctx.storage_hdl, TINYUSB_MSC_STORAGE_MOUNT_USB);
            if (unmount_ret != ESP_OK) {
                ESP_LOGW(TAG, "Failed to switch storage mount point to USB during cleanup: %s",
                         esp_err_to_name(unmount_ret));
            }
        }
        esp_err_t delete_ret = tinyusb_msc_delete_storage(s_ctx.storage_hdl);
        if (delete_ret != ESP_OK) {
            ESP_LOGW(TAG, "delete_storage during cleanup failed: %s", esp_err_to_name(delete_ret));
        }
        s_ctx.storage_hdl = NULL;
    }
    s_ctx.storage_created = false;
    if (media == APP_STORAGE_MEDIA_SPIFLASH) {
        storage_deinit_spiflash();
    } else {
        storage_deinit_sdmmc();
    }
    return ret;
}

esp_err_t hal_storage_init(hal_storage_media_t media)
{
    storage_lock_raw();
    s_lock_depth++;
    esp_err_t ret;
    if (s_ctx.storage_created) {
        if (s_ctx.media == media) {
            /* Mode switches may re-enter local init while the requested media
             * is already mounted. Treat this as success instead of forcing the
             * caller to fall back to another media. */
            s_lock_depth--;
            storage_unlock_raw();
            return ESP_OK;
        }
        s_lock_depth--;
        storage_unlock_raw();
        return hal_storage_switch(media);
    }
    if (s_ctx.driver_installed) {
        ESP_LOGW(TAG, "Storage already initialized");
        ret = ESP_ERR_INVALID_STATE;
    } else {
        ret = _bringup(media);
    }
    s_lock_depth--;
    storage_unlock_raw();
    return ret;
}

static void storage_restore_host_after_failed_handoff(bool prev_gate)
{
    if (s_usb_self_disconnected && s_ctx.driver_installed) {
        storage_run_barrier_locked(false, true);
    }
    storage_set_usb_write_gate(prev_gate && storage_host_active() && storage_field_is_usb());
}

static esp_err_t storage_rollback_after_driver_uninstall(bool prev_gate)
{
    esp_err_t ret = install_tinyusb_device_driver();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "tinyusb_driver_reinstall rollback fail: %s", esp_err_to_name(ret));
        return ret;
    }
    storage_restore_host_after_failed_handoff(prev_gate);
    return ESP_OK;
}

esp_err_t hal_storage_switch(hal_storage_media_t media)
{
    storage_lock_raw();
    s_lock_depth++;

    if ((s_ctx.storage_created || s_ctx.driver_installed) && s_ctx.media == media) {
        ESP_LOGW(TAG, "Same media, no need to switch");
        s_lock_depth--;
        storage_unlock_raw();
        return ESP_OK;
    }

    esp_err_t ret = ensure_msc_driver_installed();
    if (ret != ESP_OK) {
        s_lock_depth--;
        storage_unlock_raw();
        return ret;
    }

    const bool prev_gate = s_usb_host_write_allowed;
    storage_set_usb_write_gate(false);
    ret = storage_drain_usb_write10();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Storage switch aborted before teardown: %s", esp_err_to_name(ret));
        storage_set_usb_write_gate(prev_gate);
        s_lock_depth--;
        storage_unlock_raw();
        return ret;
    }

    if (s_ctx.driver_installed) {
        ret = storage_run_barrier_locked(true, false);
        if (ret == ESP_OK && s_usb_self_disconnected) {
            ret = storage_run_barrier_locked(false, false);
        }
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Storage switch aborted: USB handoff failed: %s", esp_err_to_name(ret));
            storage_restore_host_after_failed_handoff(prev_gate);
            s_lock_depth--;
            storage_unlock_raw();
            return ret;
        }
        ret = uninstall_tinyusb_device_driver();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "tinyusb_driver_uninstall fail: %s", esp_err_to_name(ret));
            storage_restore_host_after_failed_handoff(prev_gate);
            s_lock_depth--;
            storage_unlock_raw();
            return ret;
        }
    }

    /* Teardown is now safe: all USB host IO is drained and the driver is gone. */
    if (s_ctx.storage_created && s_ctx.storage_hdl) {
        tinyusb_msc_mount_point_t cur;
        if (tinyusb_msc_get_storage_mount_point(s_ctx.storage_hdl, &cur) == ESP_OK &&
            cur == TINYUSB_MSC_STORAGE_MOUNT_APP) {
            ret = tinyusb_msc_set_storage_mount_point(s_ctx.storage_hdl, TINYUSB_MSC_STORAGE_MOUNT_USB);
            if (ret != ESP_OK) {
                ESP_LOGE(TAG, "switch mount point to USB fail: %s", esp_err_to_name(ret));
                if (s_ctx.driver_installed == false) {
                    storage_rollback_after_driver_uninstall(prev_gate);
                }
                s_lock_depth--;
                storage_unlock_raw();
                return ret;
            }
            vTaskDelay(pdMS_TO_TICKS(100));
        }

        ret = tinyusb_msc_delete_storage(s_ctx.storage_hdl);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "delete_storage fail: %s", esp_err_to_name(ret));
            if (s_ctx.driver_installed == false) {
                storage_rollback_after_driver_uninstall(prev_gate);
            }
            s_lock_depth--;
            storage_unlock_raw();
            return ret;
        }
        s_ctx.storage_hdl     = NULL;
        s_ctx.storage_created = false;
    }

    if (s_ctx.media == APP_STORAGE_MEDIA_SPIFLASH) {
        storage_deinit_spiflash();
    } else {
        storage_deinit_sdmmc();
    }

    s_usb_host_write_allowed = false;
    s_usb_attached           = false;
    s_usb_suspended          = false;
    s_host_ejected           = false;
    s_usb_self_disconnected  = false;
    s_usb_write10_active     = false;
    portENTER_CRITICAL(&s_state_mux);
    s_mount_request_pending = false;
    s_desired_mount         = TINYUSB_MSC_STORAGE_MOUNT_APP;
    portEXIT_CRITICAL(&s_state_mux);

    tinyusb_msc_storage_config_t storage_cfg = {};
    storage_cfg.mount_point                  = TINYUSB_MSC_STORAGE_MOUNT_USB;
    storage_cfg.fat_fs.base_path             = BASE_PATH;
    storage_cfg.fat_fs.config.max_files      = 5;
    storage_cfg.fat_fs.format_flags          = 0;
    storage_cfg.fat_fs.do_not_format         = true;

    if (media == APP_STORAGE_MEDIA_SPIFLASH) {
        ret = storage_init_spiflash(&s_ctx.wl_handle);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "spiflash init fail: %s", esp_err_to_name(ret));
            s_lock_depth--;
            storage_unlock_raw();
            return ret;
        }

        storage_cfg.medium.wl_handle = s_ctx.wl_handle;
        ret                          = tinyusb_msc_new_storage_spiflash(&storage_cfg, &s_ctx.storage_hdl);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "new_storage_spiflash fail: %s", esp_err_to_name(ret));
            storage_deinit_spiflash();
            s_lock_depth--;
            storage_unlock_raw();
            return ret;
        }
    } else {
        ret = storage_init_sdmmc(&s_ctx.sd_card, &s_ctx.sd_host, &s_ctx.sd_host_init, &s_ctx.sd_spi_handle,
                                 &s_ctx.sd_spi_attached);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "sdmmc init fail: %s", esp_err_to_name(ret));
            s_lock_depth--;
            storage_unlock_raw();
            return ret;
        }

        storage_cfg.medium.card = s_ctx.sd_card;
        ret                     = tinyusb_msc_new_storage_sdmmc(&storage_cfg, &s_ctx.storage_hdl);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "new_storage_sdmmc fail: %s", esp_err_to_name(ret));
            storage_deinit_sdmmc();
            s_lock_depth--;
            storage_unlock_raw();
            return ret;
        }
    }

    s_ctx.media           = media;
    s_ctx.storage_created = true;

    ret = tinyusb_msc_set_storage_callback(storage_mount_changed_cb, NULL);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "set_storage_callback fail: %s", esp_err_to_name(ret));
    }

    ret = _mount();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Storage mount to APP failed after switch: %s", esp_err_to_name(ret));
        if (s_ctx.storage_hdl) {
            esp_err_t delete_ret = tinyusb_msc_delete_storage(s_ctx.storage_hdl);
            if (delete_ret != ESP_OK) {
                ESP_LOGW(TAG, "delete_storage after mount failure failed: %s", esp_err_to_name(delete_ret));
            }
            s_ctx.storage_hdl = NULL;
        }
        s_ctx.storage_created = false;
        if (media == APP_STORAGE_MEDIA_SPIFLASH) {
            storage_deinit_spiflash();
        } else {
            storage_deinit_sdmmc();
        }
        s_lock_depth--;
        storage_unlock_raw();
        return ret;
    }

    ret = install_tinyusb_device_driver();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "tinyusb_driver_install fail after switch: %s", esp_err_to_name(ret));
        if (s_ctx.storage_hdl) {
            tinyusb_msc_mount_point_t cur;
            if (tinyusb_msc_get_storage_mount_point(s_ctx.storage_hdl, &cur) == ESP_OK &&
                cur == TINYUSB_MSC_STORAGE_MOUNT_APP) {
                esp_err_t unmount_ret =
                    tinyusb_msc_set_storage_mount_point(s_ctx.storage_hdl, TINYUSB_MSC_STORAGE_MOUNT_USB);
                if (unmount_ret != ESP_OK) {
                    ESP_LOGW(TAG, "Failed to switch storage mount point to USB during install cleanup: %s",
                             esp_err_to_name(unmount_ret));
                }
            }
            esp_err_t delete_ret = tinyusb_msc_delete_storage(s_ctx.storage_hdl);
            if (delete_ret != ESP_OK) {
                ESP_LOGW(TAG, "delete_storage after install failure failed: %s", esp_err_to_name(delete_ret));
            }
            s_ctx.storage_hdl = NULL;
        }
        s_ctx.storage_created = false;
        if (media == APP_STORAGE_MEDIA_SPIFLASH) {
            storage_deinit_spiflash();
        } else {
            storage_deinit_sdmmc();
        }
        s_lock_depth--;
        storage_unlock_raw();
        return ret;
    }
    s_lock_depth--;
    storage_unlock_raw();
    return ESP_OK;
}

hal_storage_media_t hal_storage_get_media(void)
{
    return s_ctx.media;
}

void storage_mount_to_app(void)
{
    storage_lock_raw();
    storage_set_usb_write_gate(false);
    const bool disconnect = storage_should_disconnect_for_app();
    esp_err_t ret         = storage_run_switch_locked(TINYUSB_MSC_STORAGE_MOUNT_APP, disconnect, false);
    if (ret == ESP_OK) {
        storage_complete_pending(TINYUSB_MSC_STORAGE_MOUNT_APP);
    } else {
        ESP_LOGE(TAG, "storage_mount_to_app failed: %s", esp_err_to_name(ret));
    }
    storage_unlock_raw();
}
