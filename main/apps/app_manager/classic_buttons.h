/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <cstdint>

namespace papercolor {

struct ClassicButtons {
    bool rotate_clicked = false;
    bool prev_pressed   = false;
    bool next_pressed   = false;
};

class ClassicButtonState {
public:
    ClassicButtons poll();

private:
    ClassicButtons _last;
    uint32_t _rotate_start_ms = 0;
    bool _tracking_rotate     = false;
};

}  // namespace papercolor
