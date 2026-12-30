#pragma once

#include <stddef.h>
#include <stdbool.h>

#include "../ezdata_photo_push/ezdata_image_limits.h"

/* Target PNG file size limits (actual file bytes, multipart framing excluded). */
#define UPLOAD_MAX_SIZE_C151 (ezdata_image_limits::kC151MaxBytes)
#define UPLOAD_MAX_SIZE_MAX  (ezdata_image_limits::kMaxModelMaxBytes)

/* Allowance for multipart boundaries/part headers on top of the file limit. */
#define UPLOAD_MULTIPART_OVERHEAD_MAX (16u * 1024u)
#define UPLOAD_CHUNK_SIZE             (4096u)

/* Whole Content-Length may exceed the file limit only by the framing allowance. */
static inline bool upload_content_length_allowed(size_t content_len, size_t max_size)
{
    if (content_len == 0) {
        return false;
    }
    if (content_len <= max_size) {
        return true;
    }
    return (content_len - max_size) <= (size_t)UPLOAD_MULTIPART_OVERHEAD_MAX;
}

/* Streaming accumulator check: exactly max_size is allowed, +1 byte is rejected. */
static inline bool upload_file_append_allowed(size_t flen, size_t add, size_t max_size)
{
    if (flen > max_size) {
        return false;
    }
    return add <= (max_size - flen);
}
