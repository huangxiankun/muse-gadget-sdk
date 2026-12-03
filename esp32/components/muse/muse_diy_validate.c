/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * SPDX-License-Identifier: Apache-2.0
 */
#include "muse_diy_validate.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    muse_diy_validate_alloc_fn alloc;
    muse_diy_validate_free_fn dealloc;
    muse_diy_validate_yield_fn yield;
    void *context;
} validate_memory_t;

static bool validate_yield(validate_memory_t *memory)
{
    return memory->yield && memory->yield(memory->context);
}

static void *validate_alloc(validate_memory_t *memory, size_t bytes)
{
    return memory->alloc ? memory->alloc(bytes, memory->context) : malloc(bytes);
}

static void validate_free(validate_memory_t *memory, void *ptr)
{
    if (!ptr) return;
    if (memory->dealloc) memory->dealloc(ptr, memory->context);
    else free(ptr);
}

static unsigned be32(const uint8_t *p)
{
    return (unsigned)p[0] << 24 | (unsigned)p[1] << 16 | (unsigned)p[2] << 8 | p[3];
}

static unsigned le16(const uint8_t *p)
{
    return (unsigned)p[0] | (unsigned)p[1] << 8;
}

static uint32_t crc32(const uint8_t *p, size_t n)
{
    uint32_t crc = UINT32_MAX;
    while (n--) {
        crc ^= *p++;
        for (unsigned b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

static bool dimensions(unsigned w, unsigned h)
{
    return w && h && w <= MUSE_DIY_MAX_DIMENSION && h <= MUSE_DIY_MAX_DIMENSION;
}

static unsigned paeth(unsigned a, unsigned b, unsigned c)
{
    int p = (int)a + (int)b - (int)c;
    int da = abs(p - (int)a), db = abs(p - (int)b), dc = abs(p - (int)c);
    return da <= db && da <= dc ? a : db <= dc ? b : c;
}

static muse_diy_validate_result_t png(const uint8_t *p, size_t n, muse_diy_image_t *out,
                                      muse_diy_inflate_fn inflate, validate_memory_t *memory)
{
    if (!inflate || n < 45 || memcmp(p, "\x89PNG\r\n\x1a\n", 8)) {
        return false;
    }
    unsigned w = 0, h = 0, bits = 0, color = 0, channels = 0, interlace = 0, palette = 0;
    bool ihdr = false, idat = false, end_idat = false, iend = false, trns = false;
    size_t compressed_bytes = 0;
    for (size_t pos = 8; pos < n;) {
        if (n - pos < 12) {
            return false;
        }
        size_t len = be32(p + pos);
        const uint8_t *type = p + pos + 4, *data = type + 4;
        if (len > n - pos - 12 || be32(data + len) != crc32(type, len + 4)) {
            return false;
        }
        for (unsigned i = 0; i < 4; i++) {
            if (!((type[i] >= 'A' && type[i] <= 'Z') || (type[i] >= 'a' && type[i] <= 'z'))) {
                return false;
            }
        }
        if ((type[2] & 32) || (!ihdr && memcmp(type, "IHDR", 4))) {
            return false;
        }
        if (!memcmp(type, "IHDR", 4)) {
            if (ihdr || pos != 8 || len != 13) {
                return false;
            }
            w = be32(data); h = be32(data + 4); bits = data[8]; color = data[9];
            interlace = data[12];
            if (!dimensions(w, h) || data[10] || data[11] || interlace > 1) {
                return false;
            }
            if (color == 0) {
                channels = 1;
                if (bits != 1 && bits != 2 && bits != 4 && bits != 8 && bits != 16) return false;
            } else if (color == 3) {
                channels = 1;
                if (bits != 1 && bits != 2 && bits != 4 && bits != 8) return false;
            } else if (color == 2 || color == 4 || color == 6) {
                channels = color == 2 ? 3 : color == 4 ? 2 : 4;
                if (bits != 8 && bits != 16) return false;
            } else {
                return false;
            }
            ihdr = true;
        } else if (!memcmp(type, "PLTE", 4)) {
            if (palette || idat || trns || !len || len % 3 || len > 768 || color == 0 || color == 4) {
                return false;
            }
            palette = (unsigned)len / 3;
            if (color == 3 && palette > (1u << bits)) return false;
        } else if (!memcmp(type, "tRNS", 4)) {
            if (trns || idat || (color == 0 ? len != 2 : color == 2 ? len != 6 :
                color == 3 ? (!palette || !len || len > palette) : true)) {
                return false;
            }
            if (color == 0 && ((unsigned)data[0] << 8 | data[1]) >= (1u << bits)) return false;
            if (color == 2 && bits == 8 && (data[0] || data[2] || data[4])) return false;
            trns = true;
        } else if (!memcmp(type, "IDAT", 4)) {
            if (end_idat || (color == 3 && !palette)) return false;
            idat = true;
            compressed_bytes += len;
        } else if (!memcmp(type, "IEND", 4)) {
            if (len || !idat || !compressed_bytes || pos + 12 != n) return false;
            iend = true;
        } else {
            /* Static PNG only; do not silently accept APNG's unchecked frames. */
            if (!(type[0] & 32) || !memcmp(type, "acTL", 4) || !memcmp(type, "fcTL", 4) ||
                !memcmp(type, "fdAT", 4)) return false;
        }
        if (idat && memcmp(type, "IDAT", 4)) end_idat = true;
        pos += len + 12;
    }
    if (!iend) return false;

    /* Adam7's seven reduced images each have their own filtered scanlines. */
    static const unsigned x0[] = {0, 4, 0, 2, 0, 1, 0};
    static const unsigned y0[] = {0, 0, 4, 0, 2, 0, 1};
    static const unsigned dx[] = {8, 8, 4, 4, 2, 2, 1};
    static const unsigned dy[] = {8, 8, 8, 4, 4, 2, 2};
    unsigned rows[7] = {0}, widths[7] = {0};
    size_t strides[7] = {0}, raw_bytes = 0;
    unsigned passes = interlace ? 7 : 1;
    for (unsigned i = 0; i < passes; i++) {
        unsigned pw = interlace ? (w > x0[i] ? (w - x0[i] + dx[i] - 1) / dx[i] : 0) : w;
        unsigned ph = interlace ? (h > y0[i] ? (h - y0[i] + dy[i] - 1) / dy[i] : 0) : h;
        if (pw && ph) {
            widths[i] = pw;
            rows[i] = ph;
            strides[i] = 1 + ((size_t)pw * channels * bits + 7) / 8;
            raw_bytes += strides[i] * ph;
        }
    }
    uint8_t *compressed = validate_alloc(memory, compressed_bytes);
    uint8_t *raw = validate_alloc(memory, raw_bytes);
    if (!compressed || !raw) {
        validate_free(memory, compressed); validate_free(memory, raw);
        return MUSE_DIY_VALIDATE_NO_MEM;
    }
    size_t copied = 0;
    for (size_t pos = 8; pos < n;) {
        size_t len = be32(p + pos);
        if (!memcmp(p + pos + 4, "IDAT", 4)) {
            memcpy(compressed + copied, p + pos + 8, len);
            copied += len;
            if (validate_yield(memory)) {
                validate_free(memory, compressed); validate_free(memory, raw);
                return MUSE_DIY_VALIDATE_INVALID;
            }
        }
        pos += len + 12;
    }
    bool valid = inflate(compressed, compressed_bytes, raw, raw_bytes);
    if (validate_yield(memory)) {
        validate_free(memory, compressed); validate_free(memory, raw);
        return MUSE_DIY_VALIDATE_INVALID;
    }
    size_t offset = 0;
    for (unsigned i = 0; valid && i < passes; i++) {
        for (unsigned row = 0; row < rows[i]; row++, offset += strides[i]) {
            if (!(row & 31u) && validate_yield(memory)) {
                validate_free(memory, compressed); validate_free(memory, raw);
                return MUSE_DIY_VALIDATE_INVALID;
            }
            unsigned filter = raw[offset];
            if (filter > 4) {
                valid = false;
                break;
            }
            if (color != 3) continue;
            uint8_t *scan = raw + offset + 1;
            const uint8_t *above = row ? scan - strides[i] : NULL;
            /* Indexed pixels use one byte per filter unit, even below 8 bpp. */
            for (size_t x = 0; x + 1 < strides[i]; x++) {
                unsigned a = x ? scan[x - 1] : 0;
                unsigned b = above ? above[x] : 0;
                unsigned c = above && x ? above[x - 1] : 0;
                unsigned predict = filter == 1 ? a : filter == 2 ? b :
                    filter == 3 ? (a + b) / 2 : filter == 4 ? paeth(a, b, c) : 0;
                scan[x] = (uint8_t)(scan[x] + predict);
            }
            for (unsigned x = 0; x < widths[i]; x++) {
                unsigned index = (scan[x * bits / 8] >> (8 - bits - x * bits % 8)) & ((1u << bits) - 1);
                if (index >= palette) { valid = false; break; }
            }
            if (!valid) break;
        }
    }
    validate_free(memory, compressed); validate_free(memory, raw);
    if (valid) *out = (muse_diy_image_t){MUSE_DIY_PNG, w, h, 1};
    return valid;
}

typedef struct {
    const uint8_t *p;
    size_t n, pos, block;
    uint32_t bits;
    unsigned count;
    bool ended;
} gif_bits_t;

static int gif_byte(gif_bits_t *s)
{
    if (s->ended || s->pos >= s->n) return -1;
    if (!s->block) {
        s->block = s->p[s->pos++];
        if (!s->block || s->block > s->n - s->pos) {
            s->ended = true;
            return -1;
        }
    }
    s->block--;
    return s->p[s->pos++];
}

static int gif_code(gif_bits_t *s, unsigned width)
{
    while (s->count < width) {
        int b = gif_byte(s);
        if (b < 0) return -1;
        s->bits |= (uint32_t)b << s->count;
        s->count += 8;
    }
    int code = s->bits & ((1u << width) - 1);
    s->bits >>= width;
    s->count -= width;
    return code;
}

static bool subblocks(const uint8_t *p, size_t n, size_t *pos)
{
    while (*pos < n) {
        unsigned len = p[(*pos)++];
        if (!len) return true;
        if (len > n - *pos) return false;
        *pos += len;
    }
    return false;
}

static bool gif_lzw(const uint8_t *p, size_t n, size_t *pos, unsigned palette,
                    unsigned pixels, uint16_t *length, uint8_t *first)
{
    if (*pos >= n) return false;
    unsigned min = p[(*pos)++];
    if (min < 2 || min > 8) return false;
    unsigned clear = 1u << min, end = clear + 1, next = end + 1, width = min + 1;
    for (unsigned i = 0; i < clear; i++) {
        length[i] = 1;
        first[i] = i;
    }
    gif_bits_t s = {.p = p, .n = n, .pos = *pos};
    if (gif_code(&s, width) != (int)clear) return false;
    int previous = -1;
    unsigned produced = 0;
    for (;;) {
        int code = gif_code(&s, width);
        if (code < 0) return false;
        if (code == (int)clear) {
            next = end + 1; width = min + 1; previous = -1;
            continue;
        }
        if (code == (int)end) {
            if (produced != pixels) return false;
            /* No payload after the end code (only its byte's padding bits). */
            if (s.block || s.pos >= n || p[s.pos++] != 0) return false;
            *pos = s.pos;
            return true;
        }
        if ((unsigned)code > next || ((unsigned)code == next && previous < 0) ||
            (previous < 0 && (unsigned)code >= clear)) return false;
        unsigned len = (unsigned)code == next ? length[previous] + 1u : length[code];
        unsigned lead = (unsigned)code == next ? first[previous] : first[code];
        if (lead >= palette || ((unsigned)code < clear && (unsigned)code >= palette) || len > pixels - produced) {
            return false;
        }
        produced += len;
        if (previous >= 0 && next < 4096) {
            length[next] = length[previous] + 1;
            first[next] = first[previous];
            next++;
            if (next == (1u << width) && width < 12) width++;
        }
        previous = code;
    }
}

static muse_diy_validate_result_t gif(const uint8_t *p, size_t n, muse_diy_image_t *out,
                                      validate_memory_t *memory)
{
    if (n < 14 || (memcmp(p, "GIF87a", 6) && memcmp(p, "GIF89a", 6))) return false;
    unsigned w = le16(p + 6), h = le16(p + 8), global = 0, frames = 0;
    if (!dimensions(w, h)) return false;
    size_t pos = 13;
    if (p[10] & 128) {
        global = 2u << (p[10] & 7);
        if (3u * global > n - pos || p[11] >= global) return false;
        pos += 3u * global;
    }
    uint16_t *length = validate_alloc(memory, 4096 * sizeof(*length));
    uint8_t *first = validate_alloc(memory, 4096);
    if (!length || !first) {
        validate_free(memory, length); validate_free(memory, first);
        return MUSE_DIY_VALIDATE_NO_MEM;
    }
    bool valid = false, control = false;
    int transparent = -1;
    while (pos < n) {
        if (!(pos & 4095u) && validate_yield(memory)) {
            validate_free(memory, length); validate_free(memory, first);
            return MUSE_DIY_VALIDATE_INVALID;
        }
        unsigned tag = p[pos++];
        if (tag == 0x3b) {
            valid = frames && pos == n && !control;
            break;
        }
        if (tag == 0x21) {
            if (pos >= n) break;
            unsigned ext = p[pos++];
            if (ext == 0xf9) {
                if (control || n - pos < 6 || p[pos] != 4 || p[pos + 5] ||
                    (p[pos + 1] & 0xe0) || ((p[pos + 1] >> 2) & 7) > 3) break;
                transparent = (p[pos + 1] & 1) ? p[pos + 4] : -1;
                control = true;
                pos += 6;
            } else if (ext == 0xff) {
                if (n - pos < 12 || p[pos] != 11) break;
                pos += 12;
                if (!subblocks(p, n, &pos)) break;
            } else if (ext == 0xfe) {
                if (!subblocks(p, n, &pos)) break;
            } else {
                break;   /* Text rendering/unknown extensions are not pet frames. */
            }
            continue;
        }
        if (tag != 0x2c || n - pos < 9 || ++frames > MUSE_DIY_MAX_FRAMES) break;
        unsigned x = le16(p + pos), y = le16(p + pos + 2);
        unsigned fw = le16(p + pos + 4), fh = le16(p + pos + 6), flags = p[pos + 8];
        pos += 9;
        if (!fw || !fh || x + fw > w || y + fh > h || (flags & 0x18)) break;
        unsigned palette = global;
        if (flags & 128) {
            palette = 2u << (flags & 7);
            if (3u * palette > n - pos) break;
            pos += 3u * palette;
        }
        if (!palette || transparent >= (int)palette || !gif_lzw(p, n, &pos, palette, fw * fh, length, first)) break;
        transparent = -1;
        control = false;
    }
    validate_free(memory, length); validate_free(memory, first);
    if (valid) *out = (muse_diy_image_t){MUSE_DIY_GIF, w, h, frames};
    return valid;
}

muse_diy_validate_result_t muse_diy_validate_ex(const void *data, size_t bytes,
                                                muse_diy_image_t *out,
                                                muse_diy_inflate_fn inflate,
                                                muse_diy_validate_alloc_fn alloc,
                                                muse_diy_validate_free_fn dealloc,
                                                muse_diy_validate_yield_fn yield,
                                                void *context)
{
    if (out) memset(out, 0, sizeof(*out));
    if (!data || !out || !bytes || bytes > MUSE_DIY_MAX_BYTES) return MUSE_DIY_VALIDATE_INVALID;
    validate_memory_t memory = {
        .alloc = alloc, .dealloc = dealloc, .yield = yield, .context = context,
    };
    const uint8_t *p = data;
    return p[0] == 137 ? png(p, bytes, out, inflate, &memory) : gif(p, bytes, out, &memory);
}

bool muse_diy_validate(const void *data, size_t bytes, muse_diy_image_t *out,
                      muse_diy_inflate_fn inflate)
{
    return muse_diy_validate_ex(data, bytes, out, inflate, NULL, NULL, NULL, NULL) ==
           MUSE_DIY_VALIDATE_OK;
}
