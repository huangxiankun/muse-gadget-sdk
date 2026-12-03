#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Byte count of the next complete UTF-8 sentence chunk, 0 on malformed input. */
size_t muse_segment_bytes(const char *text, unsigned max_chars);

#ifdef __cplusplus
}
#endif
