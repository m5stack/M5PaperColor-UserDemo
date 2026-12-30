/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "default_album_runtime.h"

#include <cstddef>
#include <cstdint>

#include "default_album.h"
#include "default_album_manifest.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"

static const char* TAG = "DefaultAlbum";

extern const uint8_t _binary_MaxAlbum_imaged001_png_start[] asm("_binary_MaxAlbum_imaged001_png_start");
extern const uint8_t _binary_MaxAlbum_imaged001_png_end[] asm("_binary_MaxAlbum_imaged001_png_end");
extern const uint8_t _binary_MaxAlbum_imaged002_png_start[] asm("_binary_MaxAlbum_imaged002_png_start");
extern const uint8_t _binary_MaxAlbum_imaged002_png_end[] asm("_binary_MaxAlbum_imaged002_png_end");

static_assert(default_album::kMaxAlbumAssetCount == 2, "Max default album expects exactly two assets");

namespace {

bool query_local_fat_free_space(const char* dir, uint64_t* free_bytes, uint64_t* total_bytes)
{
    return esp_vfs_fat_info(dir, total_bytes, free_bytes) == ESP_OK;
}

}  // namespace

void default_album_apply_for_model(bool is_max, bool is_local_internal_fat, const char* dir)
{
    const default_album::Asset assets[default_album::kMaxAlbumAssetCount] = {
        {&default_album::kMaxAlbumAssets[0], _binary_MaxAlbum_imaged001_png_start,
         (size_t)(_binary_MaxAlbum_imaged001_png_end - _binary_MaxAlbum_imaged001_png_start)},
        {&default_album::kMaxAlbumAssets[1], _binary_MaxAlbum_imaged002_png_start,
         (size_t)(_binary_MaxAlbum_imaged002_png_end - _binary_MaxAlbum_imaged002_png_start)},
    };

    const default_album::Report report = default_album::apply_for_model(
        is_max, is_local_internal_fat, dir, assets, default_album::kMaxAlbumAssetCount, query_local_fat_free_space);
    if (!report.ran) return;

    ESP_LOGI(TAG,
             "Max album defaults: updated=%d recovered=%d current=%d missing=%d modified=%d low_space=%d failed=%d",
             report.updated, report.recovered, report.already_current, report.skipped_missing, report.skipped_modified,
             report.skipped_low_space, report.failed);
}
