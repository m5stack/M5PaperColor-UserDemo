/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "default_album.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

namespace default_album {
namespace {

// -----------------------------------------------------------------------------
// Minimal SHA-256 (self-contained so the exact same code runs on ESP-IDF and PC)
// -----------------------------------------------------------------------------
constexpr uint32_t kSha256K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

inline uint32_t rotr32(uint32_t value, uint32_t bits)
{
    return (value >> bits) | (value << (32 - bits));
}

struct Sha256Ctx {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t data[64];
    size_t datalen;
};

void sha256_transform(Sha256Ctx& ctx, const uint8_t block[64])
{
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = (uint32_t)block[i * 4] << 24 | (uint32_t)block[i * 4 + 1] << 16 | (uint32_t)block[i * 4 + 2] << 8 |
               (uint32_t)block[i * 4 + 3];
    }
    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i]              = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = ctx.state[0];
    uint32_t b = ctx.state[1];
    uint32_t c = ctx.state[2];
    uint32_t d = ctx.state[3];
    uint32_t e = ctx.state[4];
    uint32_t f = ctx.state[5];
    uint32_t g = ctx.state[6];
    uint32_t h = ctx.state[7];

    for (int i = 0; i < 64; ++i) {
        const uint32_t s1    = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        const uint32_t ch    = (e & f) ^ (~e & g);
        const uint32_t temp1 = h + s1 + ch + kSha256K[i] + w[i];
        const uint32_t s0    = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        const uint32_t maj   = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t temp2 = s0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    ctx.state[0] += a;
    ctx.state[1] += b;
    ctx.state[2] += c;
    ctx.state[3] += d;
    ctx.state[4] += e;
    ctx.state[5] += f;
    ctx.state[6] += g;
    ctx.state[7] += h;
}

void sha256_init(Sha256Ctx& ctx)
{
    ctx.datalen  = 0;
    ctx.bitlen   = 0;
    ctx.state[0] = 0x6a09e667;
    ctx.state[1] = 0xbb67ae85;
    ctx.state[2] = 0x3c6ef372;
    ctx.state[3] = 0xa54ff53a;
    ctx.state[4] = 0x510e527f;
    ctx.state[5] = 0x9b05688c;
    ctx.state[6] = 0x1f83d9ab;
    ctx.state[7] = 0x5be0cd19;
}

void sha256_update(Sha256Ctx& ctx, const uint8_t* data, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        ctx.data[ctx.datalen++] = data[i];
        if (ctx.datalen == 64) {
            sha256_transform(ctx, ctx.data);
            ctx.bitlen += 512;
            ctx.datalen = 0;
        }
    }
}

void sha256_final(Sha256Ctx& ctx, uint8_t hash[32])
{
    size_t i = ctx.datalen;
    if (ctx.datalen < 56) {
        ctx.data[i++] = 0x80;
        while (i < 56) ctx.data[i++] = 0x00;
    } else {
        ctx.data[i++] = 0x80;
        while (i < 64) ctx.data[i++] = 0x00;
        sha256_transform(ctx, ctx.data);
        memset(ctx.data, 0, 56);
    }

    ctx.bitlen += (uint64_t)ctx.datalen * 8;
    ctx.data[56] = (uint8_t)(ctx.bitlen >> 56);
    ctx.data[57] = (uint8_t)(ctx.bitlen >> 48);
    ctx.data[58] = (uint8_t)(ctx.bitlen >> 40);
    ctx.data[59] = (uint8_t)(ctx.bitlen >> 32);
    ctx.data[60] = (uint8_t)(ctx.bitlen >> 24);
    ctx.data[61] = (uint8_t)(ctx.bitlen >> 16);
    ctx.data[62] = (uint8_t)(ctx.bitlen >> 8);
    ctx.data[63] = (uint8_t)(ctx.bitlen);
    sha256_transform(ctx, ctx.data);

    for (i = 0; i < 4; ++i) {
        hash[i]      = (uint8_t)(ctx.state[0] >> (24 - i * 8));
        hash[i + 4]  = (uint8_t)(ctx.state[1] >> (24 - i * 8));
        hash[i + 8]  = (uint8_t)(ctx.state[2] >> (24 - i * 8));
        hash[i + 12] = (uint8_t)(ctx.state[3] >> (24 - i * 8));
        hash[i + 16] = (uint8_t)(ctx.state[4] >> (24 - i * 8));
        hash[i + 20] = (uint8_t)(ctx.state[5] >> (24 - i * 8));
        hash[i + 24] = (uint8_t)(ctx.state[6] >> (24 - i * 8));
        hash[i + 28] = (uint8_t)(ctx.state[7] >> (24 - i * 8));
    }
}

void sha256_buffer(const uint8_t* data, size_t len, Hash32& out)
{
    Sha256Ctx ctx;
    sha256_init(ctx);
    sha256_update(ctx, data, len);
    sha256_final(ctx, out.bytes);
}

// -----------------------------------------------------------------------------
// Filesystem helpers
// -----------------------------------------------------------------------------
enum class ProbeState { Missing, Ok, Error };

struct Probe {
    ProbeState state = ProbeState::Missing;
    uint64_t size    = 0;
    Hash32 hash      = {};
};

bool hash_equal(const Hash32& a, const Hash32& b)
{
    return memcmp(a.bytes, b.bytes, sizeof(a.bytes)) == 0;
}

std::string join_path(const char* dir, const char* name)
{
    std::string result(dir);
    if (!result.empty() && result.back() != '/' && result.back() != '\\') {
        result.push_back('/');
    }
    result += name;
    return result;
}

Probe probe_file(const std::string& path)
{
    Probe probe;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        probe.state = (errno == ENOENT) ? ProbeState::Missing : ProbeState::Error;
        return probe;
    }

    Sha256Ctx ctx;
    sha256_init(ctx);
    uint8_t buffer[2048];
    size_t read_bytes = 0;
    bool read_ok      = true;
    while ((read_bytes = fread(buffer, 1, sizeof(buffer), f)) > 0) {
        sha256_update(ctx, buffer, read_bytes);
        probe.size += read_bytes;
    }
    if (ferror(f)) read_ok = false;
    fclose(f);
    if (!read_ok) {
        probe.state = ProbeState::Error;
        return probe;
    }

    sha256_final(ctx, probe.hash.bytes);
    probe.state = ProbeState::Ok;
    return probe;
}

#if defined(_WIN32)
bool remove_path(const std::string& path)
{
    return _unlink(path.c_str()) == 0;
}

bool sync_file(FILE* f)
{
    return _commit(_fileno(f)) == 0;
}
#else
bool remove_path(const std::string& path)
{
    return unlink(path.c_str()) == 0;
}

bool sync_file(FILE* f)
{
    return fsync(fileno(f)) == 0;
}
#endif

bool is_old_file(const Probe& probe, const AssetSpec& spec)
{
    return probe.state == ProbeState::Ok && probe.size == spec.old_size && hash_equal(probe.hash, spec.old_sha256);
}

bool is_new_file(const Probe& probe, const AssetSpec& spec)
{
    return probe.state == ProbeState::Ok && probe.size == spec.new_size && hash_equal(probe.hash, spec.new_sha256);
}

enum class AssetResult { Updated, Recovered, AlreadyCurrent, SkippedMissing, SkippedModified, SkippedLowSpace, Failed };

AssetResult process_asset(const char* dir, const Asset& asset, FreeSpaceFn free_space_fn, uint64_t reserve_bytes)
{
    const AssetSpec& spec = *asset.spec;

    // Never write data that does not match the compiled-in new hash.
    if (!asset.data || asset.data_size != spec.new_size) return AssetResult::Failed;
    Hash32 embedded_hash;
    sha256_buffer(asset.data, asset.data_size, embedded_hash);
    if (!hash_equal(embedded_hash, spec.new_sha256)) return AssetResult::Failed;

    const std::string target = join_path(dir, spec.file_name);
    const std::string temp   = join_path(dir, spec.temp_name);
    const std::string backup = join_path(dir, spec.backup_name);

    const Probe target_probe = probe_file(target);
    const Probe temp_probe   = probe_file(temp);
    const Probe backup_probe = probe_file(backup);
    if (target_probe.state == ProbeState::Error || temp_probe.state == ProbeState::Error ||
        backup_probe.state == ProbeState::Error) {
        return AssetResult::Failed;
    }

    // --- Power-loss recovery / stale artifact cleanup -------------------------
    if (backup_probe.state == ProbeState::Ok) {
        if (!is_old_file(backup_probe, spec)) {
            // Not our factory backup: leave everything untouched.
            return AssetResult::Failed;
        }

        if (target_probe.state == ProbeState::Ok) {
            if (is_new_file(target_probe, spec)) {
                // Swap finished before power loss; drop leftover backup/temp.
                (void)remove_path(backup);
                if (temp_probe.state == ProbeState::Ok) (void)remove_path(temp);
                return AssetResult::Recovered;
            }
            if (!is_old_file(target_probe, spec)) {
                // User-modified target: keep it, clean up our artifacts only.
                (void)remove_path(backup);
                if (temp_probe.state == ProbeState::Ok) (void)remove_path(temp);
                return AssetResult::SkippedModified;
            }
            // Target is still old: backup is redundant. Drop it and continue normally.
            if (!remove_path(backup)) return AssetResult::Failed;
            if (temp_probe.state == ProbeState::Ok && !remove_path(temp)) return AssetResult::Failed;
        } else {
            // Target missing but our verified old backup exists: interrupted between
            // target->backup and temp->target. Complete or roll back; never leave
            // the factory photo missing.
            if (temp_probe.state == ProbeState::Ok && is_new_file(temp_probe, spec)) {
                if (rename(temp.c_str(), target.c_str()) != 0) return AssetResult::Failed;
                const Probe moved = probe_file(target);
                if (!is_new_file(moved, spec)) {
                    (void)remove_path(target);
                    (void)rename(backup.c_str(), target.c_str());
                    return AssetResult::Failed;
                }
                (void)remove_path(backup);
                return AssetResult::Recovered;
            }
            if (temp_probe.state == ProbeState::Ok) (void)remove_path(temp);
            (void)rename(backup.c_str(), target.c_str());
            return AssetResult::Failed;
        }
    } else {
        if (target_probe.state == ProbeState::Missing) {
            // User-deleted or never present: never recreate it. Clean a stale temp
            // only if it looks like our (possibly partial) new data.
            if (temp_probe.state == ProbeState::Ok &&
                (is_new_file(temp_probe, spec) || temp_probe.size < spec.new_size)) {
                (void)remove_path(temp);
            }
            return AssetResult::SkippedMissing;
        }
        if (is_new_file(target_probe, spec)) {
            if (temp_probe.state == ProbeState::Ok) (void)remove_path(temp);
            return AssetResult::AlreadyCurrent;
        }
        if (!is_old_file(target_probe, spec)) {
            // User file with the same name: do not touch target.
            if (temp_probe.state == ProbeState::Ok && is_new_file(temp_probe, spec)) (void)remove_path(temp);
            return AssetResult::SkippedModified;
        }
        // Target matches the factory default: discard any stale partial temp.
        if (temp_probe.state == ProbeState::Ok && !remove_path(temp)) return AssetResult::Failed;
    }

    // --- Replace only the exact factory-default file -------------------------
    if (!free_space_fn) return AssetResult::SkippedLowSpace;
    uint64_t free_bytes  = 0;
    uint64_t total_bytes = 0;
    if (!free_space_fn(dir, &free_bytes, &total_bytes)) return AssetResult::SkippedLowSpace;
    if (free_bytes < spec.new_size + reserve_bytes) return AssetResult::SkippedLowSpace;

    FILE* f = fopen(temp.c_str(), "wb");
    if (!f) return AssetResult::Failed;
    bool write_ok = fwrite(asset.data, 1, asset.data_size, f) == asset.data_size;
    if (write_ok) write_ok = fflush(f) == 0;
    if (write_ok) write_ok = sync_file(f);
    if (fclose(f) != 0) write_ok = false;
    if (!write_ok) {
        (void)remove_path(temp);
        return AssetResult::Failed;
    }

    const Probe written = probe_file(temp);
    if (!is_new_file(written, spec)) {
        (void)remove_path(temp);
        return AssetResult::Failed;
    }

    // FATFS rename does not overwrite an existing destination, so move the old
    // factory file aside first, then atomically publish the verified temp file.
    if (rename(target.c_str(), backup.c_str()) != 0) {
        (void)remove_path(temp);
        return AssetResult::Failed;
    }
    if (rename(temp.c_str(), target.c_str()) != 0) {
        (void)rename(backup.c_str(), target.c_str());
        (void)remove_path(temp);
        return AssetResult::Failed;
    }

    const Probe published = probe_file(target);
    if (!is_new_file(published, spec)) {
        (void)remove_path(target);
        (void)rename(backup.c_str(), target.c_str());
        return AssetResult::Failed;
    }

    // Best effort: if this fails, next run sees new target + old backup and cleans up.
    (void)remove_path(backup);
    return AssetResult::Updated;
}

}  // namespace

Report apply_for_model(bool is_max, bool is_local_internal_fat, const char* dir, const Asset* assets,
                       size_t asset_count, FreeSpaceFn free_space_fn, uint64_t reserve_bytes)
{
    Report report;
    if (!is_max || !is_local_internal_fat || !dir || dir[0] == '\0' || !assets || asset_count == 0) {
        return report;
    }
    report.ran = true;

    for (size_t i = 0; i < asset_count; ++i) {
        if (!assets[i].spec) {
            ++report.failed;
            continue;
        }
        switch (process_asset(dir, assets[i], free_space_fn, reserve_bytes)) {
            case AssetResult::Updated:
                ++report.updated;
                break;
            case AssetResult::Recovered:
                ++report.recovered;
                break;
            case AssetResult::AlreadyCurrent:
                ++report.already_current;
                break;
            case AssetResult::SkippedMissing:
                ++report.skipped_missing;
                break;
            case AssetResult::SkippedModified:
                ++report.skipped_modified;
                break;
            case AssetResult::SkippedLowSpace:
                ++report.skipped_low_space;
                break;
            case AssetResult::Failed:
                ++report.failed;
                break;
        }
    }
    return report;
}

}  // namespace default_album
