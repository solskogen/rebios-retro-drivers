/*
 * unilz.h - Freestanding Long-Range LZ4-style Decompressor & CRC-32
 *
 * Shared by:
 *   - installer/inst_universal.c (Win98 / WinMe / NT 4.0 / Win2k / XP / XP x64)
 *   - tests/host/test_unilz.c    (ASan + UBSan host fuzz/roundtrip unit test)
 *
 * Stream format (matches installer/pack_universal.py):
 *   Sequence of blocks until sp == src_len:
 *     - token (1 byte): (lit_len_nib << 4) | match_len_nib
 *     - if lit_len_nib == 15: additional 0..255 bytes while byte == 255
 *     - literal bytes [lit_len]
 *     - if sp == src_len: end of stream
 *     - offset:
 *         * if (byte0 & 1) == 0: 16-bit LE ((u16 >> 1), range 1..32767)
 *         * if (byte0 & 1) == 1: 32-bit LE ((u32 >> 1), range 1..2147483647)
 *       Long-range 31-bit offsets deduplicate shared OpenGL ICDs, utilities,
 *       and driver cores across all 4 embedded OS sub-installers.
 *     - match_len = match_len_nib + 4; if match_len_nib == 15: additional
 *       0..255 bytes while byte == 255.
 */
#ifndef INSTALLER_UNILZ_H
#define INSTALLER_UNILZ_H

#include <stddef.h>
#include <stdint.h>

static inline uint32_t unilz_crc32(const uint8_t *buf, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    size_t i;
    unsigned int b;
    for (i = 0u; i < len; i++) {
        crc ^= (uint32_t)buf[i];
        for (b = 0u; b < 8u; b++) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

static inline int unilz_decompress(
    const uint8_t *src,
    size_t src_len,
    uint8_t *dst,
    size_t dst_len)
{
    size_t sp = 0u;
    size_t dp = 0u;

    if ((!src && src_len > 0u) || (!dst && dst_len > 0u)) {
        return -1;
    }

    while (sp < src_len) {
        unsigned int token = src[sp++];
        size_t lit_len = (size_t)(token >> 4);
        size_t match_len;
        size_t offset;

        if (lit_len == 15u) {
            unsigned int ext;
            do {
                if (sp >= src_len) return -1;
                ext = src[sp++];
                if (lit_len > dst_len - dp || (size_t)ext > (dst_len - dp) - lit_len) {
                    return -1;
                }
                lit_len += (size_t)ext;
            } while (ext == 255u);
        }

        if (lit_len > src_len - sp || lit_len > dst_len - dp) {
            return -1;
        }
        while (lit_len > 0u) {
            dst[dp++] = src[sp++];
            lit_len--;
        }
        if (sp == src_len) {
            break;
        }

        if (src_len - sp < 2u) {
            return -1;
        }
        if ((src[sp] & 1u) == 0u) {
            offset = ((size_t)src[sp] | ((size_t)src[sp + 1u] << 8)) >> 1;
            sp += 2u;
        } else {
            if (src_len - sp < 4u) {
                return -1;
            }
            offset = ((size_t)src[sp] |
                      ((size_t)src[sp + 1u] << 8) |
                      ((size_t)src[sp + 2u] << 16) |
                      ((size_t)src[sp + 3u] << 24)) >> 1;
            sp += 4u;
        }
        if (offset == 0u || offset > dp) {
            return -1;
        }

        match_len = (size_t)(token & 0x0Fu) + 4u;
        if ((token & 0x0Fu) == 15u) {
            unsigned int ext;
            do {
                if (sp >= src_len) return -1;
                ext = src[sp++];
                if (match_len > dst_len - dp || (size_t)ext > (dst_len - dp) - match_len) {
                    return -1;
                }
                match_len += (size_t)ext;
            } while (ext == 255u);
        }

        if (match_len > dst_len - dp) {
            return -1;
        }
        while (match_len > 0u) {
            dst[dp] = dst[dp - offset];
            dp++;
            match_len--;
        }
    }

    return (dp == dst_len) ? 0 : -1;
}

#endif /* INSTALLER_UNILZ_H */
