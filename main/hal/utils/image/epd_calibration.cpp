/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "epd_calibration.h"
#include <utility>

extern "C" {
extern const uint8_t _binary_epd_calibration_bin_start[] asm("_binary_epd_calibration_bin_start");
extern const uint8_t _binary_epd_calibration_bin_end[] asm("_binary_epd_calibration_bin_end");
}

const uint8_t* papercolor_calibration_data()
{
    const uintptr_t begin  = reinterpret_cast<uintptr_t>(_binary_epd_calibration_bin_start);
    const uintptr_t finish = reinterpret_cast<uintptr_t>(_binary_epd_calibration_bin_end);
    if (begin == 0 || finish <= begin || finish - begin != kPaperColorCalibrationBytes) {
        return nullptr;
    }
    return reinterpret_cast<const uint8_t*>(begin);
}

namespace epd_calibration {

const uint16_t kPaletteSwap565[kPaletteSize] = {
    0x0000,  // K
    0xFFFF,  // W
    0x00F8,  // R
    0xE007,  // G
    0x1F00,  // B
    0xE0FF,  // Y
};

uint16_t swap565_to_rgb565(uint16_t pixel)
{
    return (uint16_t)((pixel >> 8) | (pixel << 8));
}

uint16_t calibrate_pixel_swap565(uint16_t src_swap565, int logical_x, int logical_y, const uint8_t* table)
{
    const uint16_t rgb565     = swap565_to_rgb565(src_swap565);
    const uint8_t* thresholds = table + (size_t)rgb565 * kThresholdStride;
    const uint8_t noise       = table[kNoiseOffset + (size_t)(logical_y & (kNoiseSize - 1)) * kNoiseSize +
                                (size_t)(logical_x & (kNoiseSize - 1))];
    for (size_t k = 0; k < kThresholdStride; ++k) {
        if (noise < thresholds[k]) {
            return kPaletteSwap565[k];
        }
    }
    return kPaletteSwap565[kPaletteSize - 1];
}

void logical_to_raw(int lx, int ly, int logical_w, int logical_h, uint8_t rotation, int* raw_x, int* raw_y)
{
    const uint8_t r = rotation & 7;
    int x           = lx;
    int y           = ly;
    if (r) {
        if ((1u << r) & 0b10010110u) {
            y = logical_h - (y + 1);
        }
        if (r & 2) {
            x = logical_w - (x + 1);
        }
        if (r & 1) {
            std::swap(x, y);
        }
    }
    *raw_x = x;
    *raw_y = y;
}

bool calibrate_band_swap565(const uint16_t* src_raw, int raw_w, int raw_h, int logical_w, int logical_h,
                            uint8_t rotation, int ly_start, int ly_end, const uint8_t* table, uint16_t* strip_buf,
                            size_t strip_capacity_pixels, int* out_raw_x, int* out_raw_y, int* out_w, int* out_h)
{
    if (!src_raw || !table || !strip_buf || !out_raw_x || !out_raw_y || !out_w || !out_h) {
        return false;
    }
    if (logical_w <= 0 || logical_h <= 0 || raw_w <= 0 || raw_h <= 0 || ly_start < 0 || ly_end > logical_h ||
        ly_start >= ly_end) {
        return false;
    }
    const uint8_t r        = rotation & 7;
    const int expect_raw_w = (r & 1) ? logical_h : logical_w;
    const int expect_raw_h = (r & 1) ? logical_w : logical_h;
    if (raw_w != expect_raw_w || raw_h != expect_raw_h) return false;

    int rx[4], ry[4];
    logical_to_raw(0, ly_start, logical_w, logical_h, r, &rx[0], &ry[0]);
    logical_to_raw(logical_w - 1, ly_start, logical_w, logical_h, r, &rx[1], &ry[1]);
    logical_to_raw(0, ly_end - 1, logical_w, logical_h, r, &rx[2], &ry[2]);
    logical_to_raw(logical_w - 1, ly_end - 1, logical_w, logical_h, r, &rx[3], &ry[3]);

    int min_x = rx[0], max_x = rx[0], min_y = ry[0], max_y = ry[0];
    for (int i = 1; i < 4; ++i) {
        if (rx[i] < min_x) min_x = rx[i];
        if (rx[i] > max_x) max_x = rx[i];
        if (ry[i] < min_y) min_y = ry[i];
        if (ry[i] > max_y) max_y = ry[i];
    }
    const int bw      = max_x - min_x + 1;
    const int bh      = max_y - min_y + 1;
    const size_t area = (size_t)bw * (size_t)bh;
    if (bw <= 0 || bh <= 0 || min_x < 0 || min_y < 0 || max_x >= raw_w || max_y >= raw_h) return false;
    if (area != (size_t)logical_w * (size_t)(ly_end - ly_start) || area > strip_capacity_pixels) return false;

    for (int ly = ly_start; ly < ly_end; ++ly) {
        for (int lx = 0; lx < logical_w; ++lx) {
            int raw_x = 0, raw_y = 0;
            logical_to_raw(lx, ly, logical_w, logical_h, r, &raw_x, &raw_y);
            const uint16_t src = src_raw[(size_t)raw_y * (size_t)raw_w + (size_t)raw_x];
            strip_buf[(size_t)(raw_y - min_y) * (size_t)bw + (size_t)(raw_x - min_x)] =
                calibrate_pixel_swap565(src, lx, ly, table);
        }
    }
    *out_raw_x = min_x;
    *out_raw_y = min_y;
    *out_w     = bw;
    *out_h     = bh;
    return true;
}

}  // namespace epd_calibration
