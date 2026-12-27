#ifndef FASTTEXT_UTF8_H
#define FASTTEXT_UTF8_H

#include <stdint.h>

/* Returns 1 if byte is a UTF-8 continuation byte (10xxxxxx). */
static inline int ftlid_is_utf8_cont(uint8_t byte) {
    return (byte & 0xC0) == 0x80;
}

/* Returns the byte length of the UTF-8 character starting at *p.
 * Returns 1 for ASCII, 2-4 for multi-byte, 1 for invalid. */
static inline int ftlid_utf8_char_len(uint8_t byte) {
    if (byte < 0x80) return 1;
    if ((byte & 0xE0) == 0xC0) return 2;
    if ((byte & 0xF0) == 0xE0) return 3;
    if ((byte & 0xF8) == 0xF0) return 4;
    return 1; /* invalid, treat as single byte */
}

#endif /* FASTTEXT_UTF8_H */
