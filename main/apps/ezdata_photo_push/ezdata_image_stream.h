/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 *
 * Bounded streaming image helper used by the MAX EzData photo path.
 *
 * The helper is deliberately free of ESP-IDF / M5GFX dependencies so the
 * integrity checks, prefix cache, seek/skip rules and size limits can be
 * unit-tested on a host while the firmware uses the exact same code.
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "ezdata_image_limits.h"

namespace ezdata_image_stream {

constexpr size_t kMaxImageBytes = ezdata_image_limits::kMaxModelMaxBytes;
constexpr size_t kPrefixBytes   = 64u * 1024u;

enum Format {
    kFormatUnknown = 0,
    kFormatPng     = 1,
    kFormatJpeg    = 2,
    kFormatBmp     = 3,
};

enum ErrorCode {
    kErrOk             = 0,
    kErrInvalid        = 1,
    kErrTruncated      = 2,
    kErrTooLarge       = 3,
    kErrIo             = 4,
    kErrHeaderTooLarge = 5,
    kErrSeek           = 6,
    kErrIntegrity      = 7,
};

// Returns 0 on success (with *out_read == 0 meaning clean EOF) and non-zero on a
// transport/limit error. Implementations must never report more than max bytes
// in total when the StreamCore limit is reached.
typedef int (*ReadRawFn)(void *ctx, uint8_t *dst, size_t len, size_t *out_read);

struct CrcTable {
    uint32_t t[256];
    CrcTable()
    {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            t[i] = c;
        }
    }
};

inline const uint32_t *crcTable()
{
    static CrcTable table;
    return table.t;
}

inline uint32_t readBe32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

inline uint32_t readLe32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

inline uint16_t readLe16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

inline bool isJpegSofMarker(uint8_t marker)
{
    return marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC;
}

class Integrity {
public:
    Integrity()
    {
        reset();
    }

    void begin(Format fmt, size_t max_bytes = 0)
    {
        reset();
        _format    = fmt;
        _max_bytes = max_bytes;
        _ok        = (fmt != kFormatUnknown);
        if (_format == kFormatPng) {
            _png_crc = 0xFFFFFFFFu;
        }
    }

    Format format() const
    {
        return _format;
    }
    bool ok() const
    {
        return _ok;
    }
    int error() const
    {
        return _error;
    }
    bool requiresOrderedStream() const
    {
        return _format == kFormatPng || _format == kFormatJpeg;
    }

    bool consume(const uint8_t *data, size_t len)
    {
        if (!_ok || !data) return _ok;
        if (_format == kFormatPng) return consumePng(data, len);
        if (_format == kFormatJpeg) return consumeJpeg(data, len);
        return true;
    }

    bool finalize() const
    {
        if (!_ok) return false;
        if (_format == kFormatPng) return _png_saw_iend && _png_state == kPngDone;
        if (_format == kFormatJpeg) return _jpg_saw_soi && _jpg_saw_sof && _jpg_saw_eoi && _jpg_state == kJpgDone;
        if (_format == kFormatBmp) return true;
        return false;
    }

private:
    enum PngState : uint8_t { kPngSig, kPngHdr, kPngData, kPngCrc, kPngDone };
    enum JpgState : uint8_t {
        kJpgSoi0,
        kJpgSoi1,
        kJpgMarkerFf,
        kJpgMarkerCode,
        kJpgLenHi,
        kJpgLenLo,
        kJpgSegData,
        kJpgEntropy,
        kJpgDone,
    };

    void reset()
    {
        _format            = kFormatUnknown;
        _ok                = false;
        _error             = kErrOk;
        _max_bytes         = 0;
        _png_state         = kPngSig;
        _png_sig_len       = 0;
        _png_hdr_len       = 0;
        _png_crc_len       = 0;
        _png_remaining     = 0;
        _png_chunk_len     = 0;
        _png_chunk_type[0] = 0;
        _png_chunk_type[1] = 0;
        _png_chunk_type[2] = 0;
        _png_chunk_type[3] = 0;
        _png_crc           = 0xFFFFFFFFu;
        _png_saw_first     = false;
        _png_saw_iend      = false;
        _jpg_state         = kJpgSoi0;
        _jpg_marker        = 0;
        _jpg_len_hi        = 0;
        _jpg_seg_remaining = 0;
        _jpg_follow_sos    = false;
        _jpg_entropy_ff    = false;
        _jpg_saw_soi       = false;
        _jpg_saw_sof       = false;
        _jpg_saw_eoi       = false;
        memset(_png_sig, 0, sizeof(_png_sig));
        memset(_png_hdr, 0, sizeof(_png_hdr));
        memset(_png_crc_bytes, 0, sizeof(_png_crc_bytes));
    }

    bool fail(int code = kErrIntegrity)
    {
        _ok = false;
        if (_error == kErrOk) _error = code;
        return false;
    }

    void pngCrcUpdate(const uint8_t *data, size_t len)
    {
        const uint32_t *table = crcTable();
        uint32_t crc          = _png_crc;
        for (size_t i = 0; i < len; ++i) {
            crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
        }
        _png_crc = crc;
    }

    bool consumePng(const uint8_t *data, size_t len)
    {
        while (len > 0 && _ok) {
            switch (_png_state) {
                case kPngSig: {
                    size_t take = 8 - _png_sig_len;
                    if (take > len) take = len;
                    memcpy(_png_sig + _png_sig_len, data, take);
                    _png_sig_len += (uint8_t)take;
                    data += take;
                    len -= take;
                    if (_png_sig_len == 8) {
                        static const uint8_t kPngSig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
                        if (memcmp(_png_sig, kPngSig, 8) != 0) return fail();
                        _png_state   = kPngHdr;
                        _png_hdr_len = 0;
                    }
                    break;
                }
                case kPngHdr: {
                    size_t take = 8 - _png_hdr_len;
                    if (take > len) take = len;
                    memcpy(_png_hdr + _png_hdr_len, data, take);
                    _png_hdr_len += (uint8_t)take;
                    data += take;
                    len -= take;
                    if (_png_hdr_len == 8) {
                        _png_chunk_len = readBe32(_png_hdr);
                        memcpy(_png_chunk_type, _png_hdr + 4, 4);
                        if (_png_chunk_len > _max_bytes) return fail(kErrTooLarge);
                        if (!_png_saw_first) {
                            if (memcmp(_png_chunk_type, "IHDR", 4) != 0 || _png_chunk_len != 13) return fail();
                            _png_saw_first = true;
                        }
                        if (memcmp(_png_chunk_type, "IEND", 4) == 0 && _png_chunk_len != 0) return fail();
                        _png_crc = 0xFFFFFFFFu;
                        pngCrcUpdate(_png_chunk_type, 4);
                        if (_png_chunk_len == 0) {
                            _png_state   = kPngCrc;
                            _png_crc_len = 0;
                        } else {
                            _png_state     = kPngData;
                            _png_remaining = _png_chunk_len;
                        }
                    }
                    break;
                }
                case kPngData: {
                    size_t take = len < _png_remaining ? len : (size_t)_png_remaining;
                    pngCrcUpdate(data, take);
                    data += take;
                    len -= take;
                    _png_remaining -= (uint32_t)take;
                    if (_png_remaining == 0) {
                        _png_state   = kPngCrc;
                        _png_crc_len = 0;
                    }
                    break;
                }
                case kPngCrc: {
                    size_t take = 4 - _png_crc_len;
                    if (take > len) take = len;
                    memcpy(_png_crc_bytes + _png_crc_len, data, take);
                    _png_crc_len += (uint8_t)take;
                    data += take;
                    len -= take;
                    if (_png_crc_len == 4) {
                        const uint32_t calc = _png_crc ^ 0xFFFFFFFFu;
                        const uint32_t got  = readBe32(_png_crc_bytes);
                        if (calc != got) return fail();
                        if (memcmp(_png_chunk_type, "IEND", 4) == 0) {
                            if (_png_saw_iend) return fail();
                            _png_saw_iend = true;
                            _png_state    = kPngDone;
                        } else {
                            _png_state   = kPngHdr;
                            _png_hdr_len = 0;
                        }
                    }
                    break;
                }
                case kPngDone:
                    // Trailing bytes after IEND are drained but ignored.
                    return true;
            }
        }
        return _ok;
    }

    bool consumeJpeg(const uint8_t *data, size_t len)
    {
        for (size_t i = 0; i < len && _ok; ++i) {
            const uint8_t b = data[i];
            switch (_jpg_state) {
                case kJpgSoi0:
                    if (b != 0xFF) return fail();
                    _jpg_state = kJpgSoi1;
                    break;
                case kJpgSoi1:
                    if (b != 0xD8) return fail();
                    _jpg_saw_soi = true;
                    _jpg_state   = kJpgMarkerFf;
                    break;
                case kJpgMarkerFf:
                    if (b != 0xFF) return fail();
                    _jpg_state = kJpgMarkerCode;
                    break;
                case kJpgMarkerCode:
                    if (b == 0xFF) break;  // fill byte, wait for code
                    if (b == 0x00 || b == 0xD8) return fail();
                    if (b == 0xD9) {
                        if (!_jpg_saw_sof) return fail();
                        _jpg_saw_eoi = true;
                        _jpg_state   = kJpgDone;
                        break;
                    }
                    if ((b >= 0xD0 && b <= 0xD7) || b == 0x01) {
                        _jpg_state = kJpgMarkerFf;
                        break;
                    }
                    _jpg_marker = b;
                    if (isJpegSofMarker(b)) _jpg_saw_sof = true;
                    _jpg_state = kJpgLenHi;
                    break;
                case kJpgLenHi:
                    _jpg_len_hi = b;
                    _jpg_state  = kJpgLenLo;
                    break;
                case kJpgLenLo: {
                    const uint32_t seg_len = ((uint32_t)_jpg_len_hi << 8) | b;
                    if (seg_len < 2) return fail();
                    if (_jpg_marker == 0xDA && !_jpg_saw_sof) return fail();
                    _jpg_follow_sos    = (_jpg_marker == 0xDA);
                    _jpg_seg_remaining = seg_len - 2;
                    if (_jpg_seg_remaining == 0) {
                        _jpg_state      = _jpg_follow_sos ? kJpgEntropy : kJpgMarkerFf;
                        _jpg_entropy_ff = false;
                    } else {
                        _jpg_state = kJpgSegData;
                    }
                    break;
                }
                case kJpgSegData:
                    --_jpg_seg_remaining;
                    if (_jpg_seg_remaining == 0) {
                        _jpg_state      = _jpg_follow_sos ? kJpgEntropy : kJpgMarkerFf;
                        _jpg_entropy_ff = false;
                    }
                    break;
                case kJpgEntropy:
                    if (!_jpg_entropy_ff) {
                        if (b == 0xFF) _jpg_entropy_ff = true;
                        break;
                    }
                    if (b == 0x00) {  // byte-stuffed 0xFF data
                        _jpg_entropy_ff = false;
                        break;
                    }
                    if (b == 0xFF) break;  // fill byte before marker
                    _jpg_entropy_ff = false;
                    if (b >= 0xD0 && b <= 0xD7) break;  // restart marker stays in entropy
                    if (b == 0xD9) {
                        if (!_jpg_saw_sof) return fail();
                        _jpg_saw_eoi = true;
                        _jpg_state   = kJpgDone;
                        break;
                    }
                    if (b == 0xD8 || b == 0x00) return fail();
                    _jpg_marker = b;
                    if (isJpegSofMarker(b)) _jpg_saw_sof = true;
                    _jpg_state = kJpgLenHi;
                    break;
                case kJpgDone:
                    i = len;  // ignore trailing bytes after EOI
                    break;
            }
        }
        return _ok;
    }

    Format _format    = kFormatUnknown;
    bool _ok          = false;
    int _error        = kErrOk;
    size_t _max_bytes = 0;

    PngState _png_state        = kPngSig;
    uint8_t _png_sig[8]        = {};
    uint8_t _png_sig_len       = 0;
    uint8_t _png_hdr[8]        = {};
    uint8_t _png_hdr_len       = 0;
    uint8_t _png_chunk_type[4] = {};
    uint8_t _png_crc_bytes[4]  = {};
    uint8_t _png_crc_len       = 0;
    uint32_t _png_remaining    = 0;
    uint32_t _png_chunk_len    = 0;
    uint32_t _png_crc          = 0xFFFFFFFFu;
    bool _png_saw_first        = false;
    bool _png_saw_iend         = false;

    JpgState _jpg_state         = kJpgSoi0;
    uint8_t _jpg_marker         = 0;
    uint8_t _jpg_len_hi         = 0;
    uint32_t _jpg_seg_remaining = 0;
    bool _jpg_follow_sos        = false;
    bool _jpg_entropy_ff        = false;
    bool _jpg_saw_soi           = false;
    bool _jpg_saw_sof           = false;
    bool _jpg_saw_eoi           = false;
};

class StreamCore {
public:
    StreamCore() = default;

    bool init(ReadRawFn read_fn, void *read_ctx, uint8_t *prefix_buf, size_t prefix_cap, size_t max_size)
    {
        _read_fn       = read_fn;
        _read_ctx      = read_ctx;
        _prefix        = prefix_buf;
        _prefix_cap    = prefix_cap;
        _max_size      = max_size;
        _prefix_len    = 0;
        _source_total  = 0;
        _pos           = 0;
        _source_eof    = false;
        _failed        = false;
        _error         = kErrOk;
        _format        = kFormatUnknown;
        _bmp_row_bytes = 0;
        _validator.begin(kFormatUnknown, _max_size);
        if (!_read_fn || !_prefix || _prefix_cap < 26 || _max_size == 0) {
            fail(kErrInvalid);
            return false;
        }
        return true;
    }

    bool probe(int *width, int *height, Format *out_format, int *out_err)
    {
        if (out_err) *out_err = kErrOk;
        if (_failed) {
            if (out_err) *out_err = _error;
            return false;
        }
        if (!width || !height) {
            fail(kErrInvalid);
            if (out_err) *out_err = _error;
            return false;
        }
        if (!fillPrefixTo(8)) {
            if (out_err) *out_err = _error;
            return false;
        }

        Format fmt                        = kFormatUnknown;
        static const uint8_t kPngMagic[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
        if (memcmp(_prefix, kPngMagic, 8) == 0) {
            fmt = kFormatPng;
        } else if (_prefix[0] == 0xFF && _prefix[1] == 0xD8) {
            fmt = kFormatJpeg;
        } else if (_prefix[0] == 'B' && _prefix[1] == 'M') {
            fmt = kFormatBmp;
        } else {
            fail(kErrInvalid);
            if (out_err) *out_err = _error;
            return false;
        }

        int w = 0, h = 0;
        if (fmt == kFormatPng) {
            if (!fillPrefixTo(24) || memcmp(_prefix + 12, "IHDR", 4) != 0) {
                if (!_failed) fail(kErrInvalid);
                if (out_err) *out_err = _error;
                return false;
            }
            const uint32_t uw = readBe32(_prefix + 16);
            const uint32_t uh = readBe32(_prefix + 20);
            if (uw == 0 || uh == 0 || uw > 0x7FFFFFFFu || uh > 0x7FFFFFFFu) {
                fail(kErrInvalid);
                if (out_err) *out_err = _error;
                return false;
            }
            w = (int)uw;
            h = (int)uh;
        } else if (fmt == kFormatBmp) {
            if (!fillPrefixTo(30)) {
                if (out_err) *out_err = _error;
                return false;
            }
            const int32_t sw = (int32_t)readLe32(_prefix + 18);
            const int32_t sh = (int32_t)readLe32(_prefix + 22);
            if (sw <= 0 || sh == 0) {
                fail(kErrInvalid);
                if (out_err) *out_err = _error;
                return false;
            }
            const int64_t ah = sh < 0 ? -(int64_t)sh : (int64_t)sh;
            if (ah <= 0 || ah > 0x7FFFFFFF) {
                fail(kErrInvalid);
                if (out_err) *out_err = _error;
                return false;
            }
            w                  = (int)sw;
            h                  = (int)ah;
            const uint16_t bpp = (uint16_t)readLe16(_prefix + 28);
            const uint64_t row = (((uint64_t)w * (uint64_t)bpp + 31u) >> 5) << 2;
            if (row > 0xFFFFFFFFu) {
                fail(kErrInvalid);
                if (out_err) *out_err = _error;
                return false;
            }
            _bmp_row_bytes = (size_t)row;
        } else {
            if (!probeJpeg(&w, &h)) {
                if (out_err) *out_err = _error;
                return false;
            }
        }

        _format = fmt;
        _validator.begin(fmt, _max_size);
        _pos    = 0;
        *width  = w;
        *height = h;
        if (out_format) *out_format = fmt;
        return true;
    }

    size_t read(uint8_t *dst, size_t len)
    {
        if (_failed || !dst || len == 0) return 0;
        size_t produced = 0;
        while (produced < len) {
            const size_t n = pullSome(dst + produced, len - produced);
            if (n == 0) break;
            produced += n;
        }
        if (_format == kFormatBmp && produced < len && !_failed) {
            fail(kErrTruncated);
        }
        return produced;
    }

    void skip(int32_t offset)
    {
        if (_failed || offset == 0) return;
        if (offset < 0) {
            if (_validator.requiresOrderedStream()) {
                fail(kErrSeek);
                return;
            }
            const int64_t target = (int64_t)_pos + (int64_t)offset;
            if (target < 0 || _source_total != _prefix_len || (uint64_t)target > _prefix_len) {
                fail(kErrSeek);
                return;
            }
            _pos = (uint64_t)target;
            return;
        }
        const size_t want = (size_t)offset;
        size_t done       = 0;
        while (done < want) {
            const size_t n = pullSome(nullptr, want - done);
            if (n == 0) {
                if (!_failed) fail(kErrTruncated);
                return;
            }
            done += n;
        }
    }

    bool seek(uint32_t offset)
    {
        if (_failed) return false;
        if (offset == (uint32_t)_pos) return true;
        if (offset > (uint32_t)_pos) {
            uint32_t delta = offset - (uint32_t)_pos;
            while (delta > 0) {
                const size_t n = pullSome(nullptr, delta);
                if (n == 0) {
                    if (!_failed) fail(kErrTruncated);
                    return false;
                }
                delta -= (uint32_t)n;
            }
            return !_failed;
        }
        if (_validator.requiresOrderedStream() || _source_total != _prefix_len || offset > _prefix_len) {
            fail(kErrSeek);
            return false;
        }
        _pos = offset;
        return true;
    }

    bool finish()
    {
        if (_failed) return false;
        if (_format == kFormatUnknown || !_validator.ok()) {
            fail(kErrIntegrity);
            return false;
        }
        if (_pos < _prefix_len) {
            const size_t len = _prefix_len - (size_t)_pos;
            if (!_validator.consume(_prefix + (size_t)_pos, len)) {
                fail(_validator.error() == kErrTooLarge ? kErrTooLarge : kErrIntegrity);
                return false;
            }
            _pos += len;
        }
        while (!_source_eof && !_failed) {
            uint8_t tmp[512];
            size_t got = 0;
            if (!rawRead(tmp, sizeof(tmp), &got)) break;
            if (got == 0) break;
            if (!_validator.consume(tmp, got)) {
                fail(_validator.error() == kErrTooLarge ? kErrTooLarge : kErrIntegrity);
                return false;
            }
            _pos += got;
        }
        if (_failed) return false;
        if (!_validator.finalize()) {
            fail(kErrIntegrity);
            return false;
        }
        if (!_source_eof) {
            fail(kErrTruncated);
            return false;
        }
        return true;
    }

    void cancel()
    {
        _failed = true;
    }

    bool failed() const
    {
        return _failed;
    }
    int error() const
    {
        return _error;
    }
    Format format() const
    {
        return _format;
    }
    int32_t tell() const
    {
        return (int32_t)_pos;
    }
    size_t prefixLength() const
    {
        return _prefix_len;
    }
    size_t sourceBytesRead() const
    {
        return _source_total;
    }
    size_t bmpRowBytes() const
    {
        return _bmp_row_bytes;
    }
    bool validatorFinalized() const
    {
        return _validator.finalize();
    }

private:
    bool fail(int code)
    {
        _failed = true;
        if (_error == kErrOk) _error = code;
        return false;
    }

    bool rawRead(uint8_t *dst, size_t want, size_t *got)
    {
        *got = 0;
        if (_failed) return false;
        if (_source_eof) return true;
        if (_source_total >= _max_size) {
            uint8_t probe = 0;
            size_t n      = 0;
            const int rc  = _read_fn(_read_ctx, &probe, 1, &n);
            if (rc != 0) {
                fail(rc == kErrTooLarge ? kErrTooLarge : kErrIo);
                return false;
            }
            if (n > 0) {
                fail(kErrTooLarge);
                return false;
            }
            _source_eof = true;
            return true;
        }
        const size_t remaining = _max_size - _source_total;
        if (want > remaining) want = remaining;
        if (want > 4096) want = 4096;
        if (want == 0) return true;
        size_t n     = 0;
        const int rc = _read_fn(_read_ctx, dst, want, &n);
        if (rc != 0) {
            fail(rc == kErrTooLarge ? kErrTooLarge : kErrIo);
            return false;
        }
        if (n > want) {
            fail(kErrIo);
            return false;
        }
        if (n == 0) {
            _source_eof = true;
            return true;
        }
        _source_total += n;
        *got = n;
        return true;
    }

    bool fillPrefixTo(size_t need)
    {
        if (need > _prefix_cap) {
            fail(kErrHeaderTooLarge);
            return false;
        }
        while (_prefix_len < need) {
            size_t got = 0;
            if (!rawRead(_prefix + _prefix_len, need - _prefix_len, &got)) return false;
            if (got == 0) {
                fail(kErrTruncated);
                return false;
            }
            _prefix_len += got;
        }
        return true;
    }

    bool probeJpeg(int *width, int *height)
    {
        size_t pos = 2;
        for (int guard = 0; guard < 4096; ++guard) {
            if (pos >= _prefix_cap) {
                fail(kErrHeaderTooLarge);
                return false;
            }
            if (!fillPrefixTo(pos + 1)) return false;
            if (_prefix[pos] != 0xFF) {
                fail(kErrInvalid);
                return false;
            }
            while (true) {
                if (pos >= _prefix_cap) {
                    fail(kErrHeaderTooLarge);
                    return false;
                }
                if (!fillPrefixTo(pos + 1)) return false;
                if (_prefix[pos] != 0xFF) break;
                ++pos;
            }
            const uint8_t marker = _prefix[pos++];
            if (marker == 0x00 || marker == 0xD8 || marker == 0xD9) {
                fail(kErrInvalid);
                return false;
            }
            if ((marker >= 0xD0 && marker <= 0xD7) || marker == 0x01) continue;
            if (pos + 2 > _prefix_cap) {
                fail(kErrHeaderTooLarge);
                return false;
            }
            if (!fillPrefixTo(pos + 2)) return false;
            const uint16_t seg_len = (uint16_t)(((uint16_t)_prefix[pos] << 8) | _prefix[pos + 1]);
            if (seg_len < 2) {
                fail(kErrInvalid);
                return false;
            }
            if (isJpegSofMarker(marker)) {
                if (seg_len < 7) {
                    fail(kErrInvalid);
                    return false;
                }
                if (pos + 7 > _prefix_cap) {
                    fail(kErrHeaderTooLarge);
                    return false;
                }
                if (!fillPrefixTo(pos + 7)) return false;
                const uint16_t h = (uint16_t)(((uint16_t)_prefix[pos + 3] << 8) | _prefix[pos + 4]);
                const uint16_t w = (uint16_t)(((uint16_t)_prefix[pos + 5] << 8) | _prefix[pos + 6]);
                if (w == 0 || h == 0) {
                    fail(kErrInvalid);
                    return false;
                }
                *width  = w;
                *height = h;
                return true;
            }
            if (marker == 0xDA) {
                fail(kErrInvalid);
                return false;
            }
            const size_t next = pos + seg_len;
            if (next > _prefix_cap) {
                fail(kErrHeaderTooLarge);
                return false;
            }
            if (!fillPrefixTo(next)) return false;
            pos = next;
        }
        fail(kErrHeaderTooLarge);
        return false;
    }

    size_t pullSome(uint8_t *dst, size_t len)
    {
        if (_failed || len == 0) return 0;
        if (_pos < _prefix_len) {
            const size_t avail = _prefix_len - (size_t)_pos;
            size_t take        = len < avail ? len : avail;
            const uint8_t *src = _prefix + (size_t)_pos;
            if (dst) memcpy(dst, src, take);
            if (!_validator.consume(src, take)) {
                fail(_validator.error() == kErrTooLarge ? kErrTooLarge : kErrIntegrity);
                return 0;
            }
            _pos += take;
            return take;
        }
        if (_source_total != _pos) {
            fail(kErrSeek);
            return 0;
        }
        uint8_t tmp[256];
        size_t want = len;
        if (!dst && want > sizeof(tmp)) want = sizeof(tmp);
        uint8_t *target = dst ? dst : tmp;
        size_t got      = 0;
        if (!rawRead(target, want, &got)) return 0;
        if (got == 0) return 0;
        if (!_validator.consume(target, got)) {
            fail(_validator.error() == kErrTooLarge ? kErrTooLarge : kErrIntegrity);
            return 0;
        }
        _pos += got;
        return got;
    }

    ReadRawFn _read_fn    = nullptr;
    void *_read_ctx       = nullptr;
    uint8_t *_prefix      = nullptr;
    size_t _prefix_cap    = 0;
    size_t _prefix_len    = 0;
    size_t _max_size      = 0;
    size_t _source_total  = 0;
    uint64_t _pos         = 0;
    bool _source_eof      = false;
    bool _failed          = false;
    int _error            = kErrOk;
    Format _format        = kFormatUnknown;
    size_t _bmp_row_bytes = 0;
    Integrity _validator;
};

}  // namespace ezdata_image_stream
