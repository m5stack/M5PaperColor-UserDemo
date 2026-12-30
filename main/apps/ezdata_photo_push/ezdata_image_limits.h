#pragma once

#include <stddef.h>

// Single source of truth for image byte limits shared by the local upload server and
// the EzData photo paths. Multipart framing is accounted for separately by the upload server.
namespace ezdata_image_limits {

constexpr size_t kC151MaxBytes     = 2u * 1024u * 1024u;
constexpr size_t kMaxModelMaxBytes = 8u * 1024u * 1024u;

}  // namespace ezdata_image_limits
