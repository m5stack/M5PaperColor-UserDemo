/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <cstdint>

/**
 * @brief Detected PaperColor hardware model.
 */
enum class PaperColorModel : uint8_t {
    Unknown = 0,
    PaperColorC151,
    PaperColorMaxC164,
};

/** @brief Sets the detected board model. */
void papercolor_model_set(PaperColorModel model);
/** @brief Returns the detected board model. */
PaperColorModel papercolor_model_get();
/** @brief Returns true when running on PaperColor Max (C164). */
bool papercolor_is_max();
