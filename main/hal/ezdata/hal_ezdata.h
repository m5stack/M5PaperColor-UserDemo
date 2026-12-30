/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initializes the Ezdata service.
 */
void ezdata_init();

/**
 * @brief Deinitializes the Ezdata service.
 */
void ezdata_deinit();

/**
 * @brief Returns whether Ezdata is currently connected.
 */
bool ezdata_is_connected();

/**
 * @brief Returns whether the startup initial query round completed successfully.
 */
bool ezdata_initial_query_completed();

/**
 * @brief Fetches a photo by index.
 *
 * @param index Zero-based photo index.
 * @param out_data Output buffer pointer.
 * @param out_len Output data length.
 * @param max_size Maximum allowed payload size.
 *
 * @return
 *      - ESP_OK on success
 *      - An ESP error code on failure
 */
esp_err_t ezdata_fetch_photo(int index, uint8_t** out_data, size_t* out_len, size_t max_size);

/**
 * @brief Fetches a photo by URL.
 *
 * @param url Remote photo URL.
 * @param out_data Output buffer pointer.
 * @param out_len Output data length.
 * @param max_size Maximum allowed payload size.
 *
 * @return
 *      - ESP_OK on success
 *      - An ESP error code on failure
 */
esp_err_t ezdata_fetch_photo_by_url(const char* url, uint8_t** out_data, size_t* out_len, size_t max_size);

/**
 * @brief Refreshes the remote image link list.
 */
bool getImageFileLinkList();

/**
 * @brief Returns whether a new photo is available.
 */
bool ezdata_has_new_photo();

/**
 * @brief Returns the URL of the newest photo.
 */
const char* ezdata_get_new_photo_url();

/**
 * @brief Returns the updateTime of the newest photo notification, or nullptr if unavailable.
 */
const char* ezdata_get_new_photo_update_time();

/**
 * @brief Clears the new-photo flag.
 */
void ezdata_clear_new_photo_flag();

/**
 * @brief Returns whether an image record is available.
 */
bool ezdata_has_image_record();

/**
 * @brief Returns the persisted image record URL.
 */
const char* ezdata_get_image_record_url();

/**
 * @brief Returns the updateTime of the current image record, or nullptr if unavailable.
 */
const char* ezdata_get_image_record_update_time();

/**
 * @brief Returns the persisted image record fingerprint.
 */
uint8_t ezdata_get_image_record_fingerprint();

/**
 * @brief Marks the current image record as persisted.
 */
void ezdata_mark_image_record_persisted();

/**
 * @brief Takes and clears the image-update flag.
 */
bool ezdata_take_image_update_flag();

/**
 * @brief Returns the number of available photos.
 */
size_t ezdata_get_photo_count();

/**
 * @brief Returns the photo URL at the given index.
 *
 * @param index Zero-based photo index.
 */
const char* ezdata_get_photo_url(size_t index);

/**
 * @brief Opaque bounded HTTP image stream handle.
 */
typedef struct ezdata_photo_stream* ezdata_photo_stream_handle_t;

/**
 * @brief Opens a bounded HTTP stream for a photo at the given list index.
 *
 * The response body is never buffered as a whole. Content-Length and chunked
 * responses are both limited to max_size bytes.
 *
 * @param index Zero-based photo index (wrapped like ezdata_fetch_photo).
 * @param max_size Maximum accepted payload bytes.
 * @param out_stream Receives the stream handle on success.
 *
 * @return ESP_OK on success, an ESP error code on failure.
 */
esp_err_t ezdata_photo_stream_open(int index, size_t max_size, ezdata_photo_stream_handle_t* out_stream);

/**
 * @brief Opens a bounded HTTP stream for an explicit URL.
 *
 * @param url Remote image URL.
 * @param max_size Maximum accepted payload bytes.
 * @param out_stream Receives the stream handle on success.
 *
 * @return ESP_OK on success, an ESP error code on failure.
 */
esp_err_t ezdata_photo_stream_open_url(const char* url, size_t max_size, ezdata_photo_stream_handle_t* out_stream);

/**
 * @brief Reads a bounded amount of streamed payload bytes.
 *
 * @param stream Stream handle.
 * @param buf Destination buffer.
 * @param len Maximum bytes to read.
 * @param out_read Receives bytes read; 0 indicates clean end of stream.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_SIZE if max_size is exceeded,
 *         or another ESP error code on transport failure.
 */
esp_err_t ezdata_photo_stream_read(ezdata_photo_stream_handle_t stream, uint8_t* buf, size_t len, size_t* out_read);

/**
 * @brief Drains and validates stream completeness, then leaves closing to close().
 *
 * @param stream Stream handle.
 * @return ESP_OK when the HTTP transfer completed consistently.
 */
esp_err_t ezdata_photo_stream_finish(ezdata_photo_stream_handle_t stream);

/**
 * @brief Closes and releases a stream handle.
 */
void ezdata_photo_stream_close(ezdata_photo_stream_handle_t stream);

/**
 * @brief Returns payload bytes received so far.
 */
size_t ezdata_photo_stream_received(ezdata_photo_stream_handle_t stream);

/**
 * @brief Returns fixed Content-Length, or -1 when unknown/chunked.
 */
int64_t ezdata_photo_stream_content_length(ezdata_photo_stream_handle_t stream);

/**
 * @brief Returns whether the response uses chunked transfer encoding.
 */
bool ezdata_photo_stream_is_chunked(ezdata_photo_stream_handle_t stream);

#ifdef __cplusplus
}
#endif
