/*
 * Rotation helpers shared by firmware and host tests.
 */
#pragma once
#include <cstdint>

namespace papercolor {

inline uint8_t normalize_rotation(int r)
{
    r %= 4;
    if (r < 0) r += 4;
    return (uint8_t)r;
}

inline uint8_t rotation_step(uint8_t current, int delta)
{
    return normalize_rotation((int)normalize_rotation(current) + delta);
}

inline uint8_t clamp_rotation_for_model(int r, bool is_max)
{
    if (!is_max) return (normalize_rotation(r) & 1) ? 1 : 0;
    return normalize_rotation(r);
}

inline bool rotation_is_portrait(uint8_t r)
{
    return (normalize_rotation(r) & 1) != 0;
}

inline const char* rotation_orientation_name(uint8_t r)
{
    return rotation_is_portrait(r) ? "portrait" : "landscape";
}

}  // namespace papercolor
