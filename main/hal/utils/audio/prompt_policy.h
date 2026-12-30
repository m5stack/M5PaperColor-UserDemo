/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <cstdint>
#include "audio.h"

namespace papercolor {

enum class BootWifiPrompt : uint8_t {
    None = 0,
    Success,
    Fail,
};

/** @brief Returns whether a prompt sound is a direct button feedback tone (exempt from auto/RTC suppression). */
inline bool prompt_is_manual_button(audio::PromptSound sound)
{
    return sound == audio::PromptSound::ButtonShort || sound == audio::PromptSound::LongHigh;
}

/** @brief Central prompt-sound policy shared by firmware playback and host regression tests. */
inline bool prompt_allowed(bool is_max, bool prompt_sound, audio::PromptSound sound, bool suppressed, bool rtc_wake)
{
    if (!is_max || !prompt_sound) return false;
    if (!prompt_is_manual_button(sound) && (suppressed || rtc_wake)) return false;
    return true;
}

/** @brief Decides the single boot-time STA connection prompt for configured EzData boots. */
inline BootWifiPrompt boot_wifi_prompt(bool mode_requires_sta, bool wifi_configured, bool connected)
{
    if (!mode_requires_sta || !wifi_configured) return BootWifiPrompt::None;
    return connected ? BootWifiPrompt::Success : BootWifiPrompt::Fail;
}

}  // namespace papercolor
