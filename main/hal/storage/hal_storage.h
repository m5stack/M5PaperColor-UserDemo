/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "sdkconfig.h"
#include "esp_err.h"
#include "sdmmc_cmd.h"
#include "tinyusb_msc.h"
#include "wear_levelling.h"

#ifndef PHOTO_OPS_FORCE_APP_MOUNT
#define PHOTO_OPS_FORCE_APP_MOUNT (1)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Storage media type.
 */
typedef enum {
    APP_STORAGE_MEDIA_SPIFLASH = 0, /*!< Internal SPI Flash */
    APP_STORAGE_MEDIA_SDMMC,        /*!< External SD/MMC card */
} hal_storage_media_t;

/**
 * @brief Initializes storage and installs the TinyUSB MSC driver.
 *
 * @param media Selected storage media.
 *
 * @return
 *      - ESP_OK on success
 *      - An ESP error code on failure
 */
esp_err_t hal_storage_init(hal_storage_media_t media);

/**
 * @brief Switches storage media by remounting from the current backend to the new one.
 *
 * @param media New storage media.
 *
 * @return
 *      - ESP_OK on success
 *      - An ESP error code on failure
 */
esp_err_t hal_storage_switch(hal_storage_media_t media);

/**
 * @brief Returns the current storage media.
 */
hal_storage_media_t hal_storage_get_media(void);

/**
 * @brief Mounts storage for app use.
 */
void storage_mount_to_app(void);

/**
 * @brief Acquires exclusive recursive APP filesystem access.
 *
 * Atomically requests, switches and verifies the APP mount. On success the
 * caller must release with hal_storage_app_unlock(). On failure the lock is
 * not held and the caller must not access the filesystem.
 */
esp_err_t hal_storage_app_lock(void);
/** @brief Releases one recursive APP filesystem access. */
void hal_storage_app_unlock(void);

/** @brief Locks storage management access (does not request APP ownership). */
void hal_storage_lock(void);
/** @brief Unlocks storage management access. */
void hal_storage_unlock(void);

extern bool s_spi_bus_inited;

#ifdef __cplusplus
}
#endif
