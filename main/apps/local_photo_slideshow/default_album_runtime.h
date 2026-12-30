/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

/**
 * @brief Applies the PaperColor Max default album images to the mounted local FAT.
 *
 * Call only while the local internal FAT is mounted for app access and the storage
 * lock is held. No-op for PaperColor (C151), SD media, or when the model is unknown.
 *
 * @param is_max True when the detected board model is PaperColor Max (C164).
 * @param is_local_internal_fat True when the active media is the internal SPI flash FAT.
 * @param dir Mounted directory path, e.g. "/data".
 */
void default_album_apply_for_model(bool is_max, bool is_local_internal_fat, const char* dir);
