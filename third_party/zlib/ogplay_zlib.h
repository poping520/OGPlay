#pragma once

// Private, prefixed AOSP zlib 1.2.8; never include a system zlib header.
#include "zlib.h"

#ifdef __cplusplus
extern "C" {
#endif
int ogplay_z_inflate_header_active(const z_stream* stream);
int ogplay_z_deflate_header_active(const z_stream* stream);
#ifdef __cplusplus
}
#endif
