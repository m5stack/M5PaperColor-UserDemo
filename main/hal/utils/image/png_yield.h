/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <lgfx/v1/misc/DataWrapper.hpp>
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace png_yield {

// Time-gated cooperative yield shared by PNG wrappers. The read callback yields
// between compressed reads, and the M5GFX postRead hook yields per rendered
// scanline/chunk so long high-compression decodes still let IDLE run.
class Gate {
public:
    static constexpr uint32_t kYieldIntervalMs = 100;

    Gate() = default;
    ~Gate()
    {
        detach();
    }
    Gate(const Gate&)            = delete;
    Gate& operator=(const Gate&) = delete;

    void attach(lgfx::DataWrapper* owner)
    {
        detach();
        _owner         = owner;
        _previous      = active();
        active()       = this;
        _last_yield_ms = now_ms();
        if (_owner) {
            _owner->fp_post_read = &Gate::postReadCallback;
        }
    }

    void detach()
    {
        if (_owner && _owner->fp_post_read == &Gate::postReadCallback) {
            _owner->fp_post_read = nullptr;
        }
        if (active() == this) {
            active() = _previous;
        }
        _owner    = nullptr;
        _previous = nullptr;
    }

    void yieldIfDue()
    {
        const uint32_t now = now_ms();
        if ((uint32_t)(now - _last_yield_ms) >= kYieldIntervalMs) {
            _last_yield_ms = now;
            vTaskDelay(1);
        }
    }

private:
    static uint32_t now_ms()
    {
        return (uint32_t)(esp_timer_get_time() / 1000ULL);
    }

    static Gate*& active()
    {
        static Gate* current = nullptr;
        return current;
    }

    static void postReadCallback(lgfx::LGFXBase*)
    {
        if (Gate* gate = active()) {
            gate->yieldIfDue();
        }
    }

    lgfx::DataWrapper* _owner = nullptr;
    Gate* _previous           = nullptr;
    uint32_t _last_yield_ms   = 0;
};

class PointerWrapper : public lgfx::PointerWrapper {
public:
    PointerWrapper(const uint8_t* data, size_t len) : lgfx::PointerWrapper(data, static_cast<uint32_t>(len))
    {
        _gate.attach(this);
    }

    ~PointerWrapper() override
    {
        _gate.detach();
    }

    int read(uint8_t* buf, uint32_t len) override
    {
        _gate.yieldIfDue();
        int count = lgfx::PointerWrapper::read(buf, len);
        _gate.yieldIfDue();
        return count;
    }

private:
    Gate _gate;
};

class FileWrapper : public lgfx::DataWrapper {
public:
    explicit FileWrapper(const char* path) : _fp(fopen(path, "rb"))
    {
        _gate.attach(this);
    }

    ~FileWrapper() override
    {
        _gate.detach();
        close();
    }

    FileWrapper(const FileWrapper&)            = delete;
    FileWrapper& operator=(const FileWrapper&) = delete;

    bool ready() const
    {
        return _fp != nullptr;
    }

    int read(uint8_t* buf, uint32_t len) override
    {
        _gate.yieldIfDue();
        int count = _fp ? static_cast<int>(fread(buf, 1, len, _fp)) : 0;
        _gate.yieldIfDue();
        return count;
    }

    void skip(int32_t offset) override
    {
        if (_fp) fseek(_fp, offset, SEEK_CUR);
    }

    bool seek(uint32_t offset) override
    {
        return _fp && fseek(_fp, static_cast<long>(offset), SEEK_SET) == 0;
    }

    void close() override
    {
        if (_fp) {
            fclose(_fp);
            _fp = nullptr;
        }
    }

    int32_t tell() override
    {
        return _fp ? static_cast<int32_t>(ftell(_fp)) : 0;
    }

private:
    FILE* _fp = nullptr;
    Gate _gate;
};

}  // namespace png_yield
