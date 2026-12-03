#include "muse_segment.h"
#include <stdbool.h>
#include <stdint.h>

size_t muse_segment_bytes(const char *text, unsigned max_chars)
{
    if (!text || !max_chars) return 0;
    const unsigned char *s = (const unsigned char *)text;
    size_t at = 0, sentence = 0;
    for (unsigned count = 0; s[at] && count < max_chars; count++) {
        unsigned n;
        uint32_t cp;
        unsigned char c = s[at];
        if (c < 0x80) { n = 1; cp = c; }
        else if (c >= 0xc2 && c <= 0xdf) { n = 2; cp = c & 31; }
        else if (c >= 0xe0 && c <= 0xef) { n = 3; cp = c & 15; }
        else if (c >= 0xf0 && c <= 0xf4) { n = 4; cp = c & 7; }
        else return 0;
        for (unsigned k = 1; k < n; k++) {
            if ((s[at + k] & 0xc0) != 0x80) return 0;
            cp = (cp << 6) | (s[at + k] & 63);
        }
        if ((n == 2 && cp < 0x80) || (n == 3 && cp < 0x800) ||
            (n == 4 && cp < 0x10000) || cp > 0x10ffff ||
            (cp >= 0xd800 && cp <= 0xdfff)) return 0;
        at += n;
        bool end = cp == '.' || cp == '!' || cp == '?' || cp == '\n' ||
                   cp == ';' || cp == 0x3002 || cp == 0xff01 || cp == 0xff1f || cp == 0xff1b;
        if (end) sentence = at;
    }
    if (!s[at]) return at;
    return sentence ? sentence : at;
}
