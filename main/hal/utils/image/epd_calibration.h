/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <cstddef>
#include <cstdint>

constexpr size_t kPaperColorCalibrationBytes = 331776;

// Returns the embedded MAX calibration table, or nullptr if it is unavailable or malformed.
const uint8_t* papercolor_calibration_data();

namespace epd_calibration {

constexpr int kPaletteSize        = 6;
constexpr size_t kThresholdStride = 5;
constexpr size_t kNoiseOffset     = 327680;
constexpr int kNoiseSize          = 64;

// MAX palette order: K, W, R, G, B, Y (swap565 byte order expected by M5GFX pushImage).
extern const uint16_t kPaletteSwap565[kPaletteSize];

// Converts a Canvas swap565 word to the standard RGB565 value used to index the calibration table.
uint16_t swap565_to_rgb565(uint16_t pixel);

// Calibrates one logical pixel using the blue-noise table.
uint16_t calibrate_pixel_swap565(uint16_t src_swap565, int logical_x, int logical_y, const uint8_t* table);

// Mirrors M5GFX Panel_Sprite drawPixelPreclipped rotation mapping.
void logical_to_raw(int lx, int ly, int logical_w, int logical_h, uint8_t rotation, int* raw_x, int* raw_y);

// Calibrates logical rows [ly_start, ly_end) from a swap565 raw Canvas buffer into a small raw strip buffer.
bool calibrate_band_swap565(const uint16_t* src_raw, int raw_w, int raw_h, int logical_w, int logical_h,
                            uint8_t rotation, int ly_start, int ly_end, const uint8_t* table, uint16_t* strip_buf,
                            size_t strip_capacity_pixels, int* out_raw_x, int* out_raw_y, int* out_w, int* out_h);

}  // namespace epd_calibration
