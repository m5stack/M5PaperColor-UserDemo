/*
 * Pure gesture state machine for PaperColor MAX A/B keys (host-testable).
 */
#pragma once
#include <cstdint>

namespace max_gesture {

constexpr uint32_t kDoubleClickMs   = 300;
constexpr uint32_t kRefreshSettleMs = 800;
constexpr uint32_t kLongPressMs     = 5000;
constexpr uint32_t kDebounceMs      = 30;

enum class EventType : uint8_t {
    ShortTone = 0,
    LongTone,
    Prev,
    Next,
    RotateCcw,
    RotateCw,
    LongPressA,
    LongPressB,
};

struct Event {
    EventType type;
    uint32_t timestamp_ms;
};

struct Events {
    static constexpr uint8_t kMaxEvents = 8;
    Event items[kMaxEvents];
    uint8_t count = 0;
    void add(EventType t, uint32_t ts)
    {
        if (count < kMaxEvents) items[count++] = Event{t, ts};
    }
};

class StateMachine {
public:
    void reset()
    {
        _pressed         = Key::None;
        _press_start_ms  = 0;
        _long_fired      = false;
        _chord_active    = false;
        _pending_valid   = false;
        _pending_key     = Key::None;
        _pending_release = 0;
        _stable_a        = false;
        _stable_b        = false;
        _candidate_raw_a = false;
        _candidate_raw_b = false;
        _candidate_a_ms  = 0;
        _candidate_b_ms  = 0;
    }

    Events update(uint32_t now_ms, bool a_pressed, bool b_pressed)
    {
        Events out;
        a_pressed      = debounce_key(a_pressed, _stable_a, _candidate_raw_a, _candidate_a_ms, now_ms);
        b_pressed      = debounce_key(b_pressed, _stable_b, _candidate_raw_b, _candidate_b_ms, now_ms);
        const bool any = a_pressed || b_pressed;

        if (_chord_active) {
            if (!any) _chord_active = false;
            return out;
        }
        if (a_pressed && b_pressed) {
            _chord_active  = true;
            _pressed       = Key::None;
            _long_fired    = false;
            _pending_valid = false;
            return out;
        }

        // Strict >300ms expiry; a release exactly at +300ms may still form a double click.
        if (_pending_valid && (uint32_t)(now_ms - _pending_release) > kDoubleClickMs) {
            emit_pending(out);
        }

        if (_pressed != Key::None && !_long_fired) {
            // Stop counting at the first release sample, even during debounce.
            const bool raw_down       = _pressed == Key::A ? _candidate_raw_a : _candidate_raw_b;
            const uint32_t edge_ms    = _pressed == Key::A ? _candidate_a_ms : _candidate_b_ms;
            const uint32_t held_until = raw_down ? now_ms : edge_ms;
            if ((uint32_t)(held_until - _press_start_ms) >= kLongPressMs) {
                _long_fired       = true;
                const uint32_t ts = _press_start_ms + kLongPressMs;
                out.add(EventType::LongTone, ts);
                out.add(_pressed == Key::A ? EventType::LongPressA : EventType::LongPressB, ts);
            }
        }

        const bool key_down = (_pressed == Key::A) ? a_pressed : (_pressed == Key::B) ? b_pressed : false;
        if (_pressed == Key::None) {
            if (a_pressed && !b_pressed) {
                _pressed        = Key::A;
                _press_start_ms = _candidate_a_ms;
                _long_fired     = false;
            } else if (b_pressed && !a_pressed) {
                _pressed        = Key::B;
                _press_start_ms = _candidate_b_ms;
                _long_fired     = false;
            }
        } else if (!key_down) {
            const Key released = _pressed;
            _pressed           = Key::None;
            if (!_long_fired) {
                const uint32_t rel_ms = now_ms;
                out.add(EventType::ShortTone, rel_ms);
                if (_pending_valid && _pending_key == released &&
                    (uint32_t)(rel_ms - _pending_release) <= kDoubleClickMs) {
                    out.add(released == Key::A ? EventType::RotateCcw : EventType::RotateCw, rel_ms);
                    _pending_valid = false;
                } else {
                    if (_pending_valid) emit_pending(out);
                    _pending_valid   = true;
                    _pending_key     = released;
                    _pending_release = rel_ms;
                }
            }
            _long_fired = false;
        }
        return out;
    }

    bool pending_pending() const
    {
        return _pending_valid;
    }

private:
    enum class Key : uint8_t { None = 0, A, B };
    bool debounce_key(bool raw, bool& stable, bool& candidate_raw, uint32_t& candidate_ms, uint32_t now_ms)
    {
        if (raw == stable) {
            candidate_raw = raw;
            return stable;
        }
        if (candidate_raw != raw) {
            candidate_raw = raw;
            candidate_ms  = now_ms;
            return stable;
        }
        if ((uint32_t)(now_ms - candidate_ms) >= kDebounceMs) {
            stable        = raw;
            candidate_raw = raw;
        }
        return stable;
    }
    void emit_pending(Events& out)
    {
        if (!_pending_valid) return;
        out.add(_pending_key == Key::A ? EventType::Prev : EventType::Next, _pending_release);
        _pending_valid = false;
    }
    Key _pressed              = Key::None;
    uint32_t _press_start_ms  = 0;
    bool _long_fired          = false;
    bool _chord_active        = false;
    bool _pending_valid       = false;
    Key _pending_key          = Key::None;
    uint32_t _pending_release = 0;
    bool _stable_a            = false;
    bool _stable_b            = false;
    bool _candidate_raw_a     = false;
    bool _candidate_raw_b     = false;
    uint32_t _candidate_a_ms  = 0;
    uint32_t _candidate_b_ms  = 0;
};

}  // namespace max_gesture
