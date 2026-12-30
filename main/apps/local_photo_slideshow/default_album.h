/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace default_album {

struct Hash32 {
    uint8_t bytes[32];
};

struct AssetSpec {
    const char* file_name;
    const char* temp_name;
    const char* backup_name;
    uint64_t old_size;
    Hash32 old_sha256;
    uint64_t new_size;
    Hash32 new_sha256;
};

struct Asset {
    const AssetSpec* spec;
    const uint8_t* data;
    size_t data_size;
};

struct Report {
    bool ran              = false;
    int updated           = 0;
    int recovered         = 0;
    int already_current   = 0;
    int skipped_missing   = 0;
    int skipped_modified  = 0;
    int skipped_low_space = 0;
    int failed            = 0;
};

using FreeSpaceFn = bool (*)(const char* dir, uint64_t* free_bytes, uint64_t* total_bytes);

/**
 * @brief Applies model-specific default album files to a mounted local FAT directory.
 *
 * The operation is a no-op unless running on PaperColor Max and the local internal
 * FAT filesystem is mounted. Each asset is replaced independently and only when the
 * existing file exactly matches the shipped factory default (size and SHA-256).
 * Missing files are never recreated and user-modified files are never overwritten.
 *
 * @param is_max True when the board model is confirmed as PaperColor Max.
 * @param is_local_internal_fat True when the local internal FAT volume is mounted.
 * @param dir Mounted directory, e.g. "/data".
 * @param assets Asset list with new content pointers and metadata.
 * @param asset_count Number of assets.
 * @param free_space_fn Queries free bytes for the target directory.
 * @param reserve_bytes Extra headroom required before writing a temp file.
 */
Report apply_for_model(bool is_max, bool is_local_internal_fat, const char* dir, const Asset* assets,
                       size_t asset_count, FreeSpaceFn free_space_fn, uint64_t reserve_bytes = 16384);

}  // namespace default_album
