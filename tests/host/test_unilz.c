/*
 * test_unilz.c - ASan/UBSan host unit test for installer/unilz.h & pack_universal.py
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "unilz.h"
#include "universal_payload.h"

static void fail(const char *msg) {
    fprintf(stderr, "FAIL: test_unilz: %s\n", msg);
    exit(1);
}

static void test_crc32_vectors(void) {
    static const uint8_t kVec[] = "123456789";
    if (unilz_crc32(NULL, 0u) != 0x00000000u) {
        fail("empty CRC-32 mismatch");
    }
    if (unilz_crc32(kVec, 9u) != 0xCBF43926u) {
        fail("IEEE 802.3 '123456789' CRC-32 mismatch");
    }
}

static void test_malformed_streams(void) {
    uint8_t out[64];

    /* Truncated extended literal length */
    {
        const uint8_t bad[] = { 0xF0u };
        if (unilz_decompress(bad, sizeof(bad), out, sizeof(out)) == 0) {
            fail("accepted truncated extended literal length");
        }
    }
    /* Literal overrun beyond dst_len */
    {
        const uint8_t bad[] = { 0x50u, 1u, 2u, 3u, 4u, 5u };
        if (unilz_decompress(bad, sizeof(bad), out, 4u) == 0) {
            fail("accepted literal overrun beyond dst_len");
        }
    }
    /* Zero back-reference offset */
    {
        const uint8_t bad[] = { 0x10u, 'A', 0x00u, 0x00u };
        if (unilz_decompress(bad, sizeof(bad), out, 5u) == 0) {
            fail("accepted zero offset");
        }
    }
    /* Back-reference offset > dp */
    {
        const uint8_t bad[] = { 0x10u, 'A', 0x04u, 0x00u }; /* offset = 2 > dp=1 */
        if (unilz_decompress(bad, sizeof(bad), out, 5u) == 0) {
            fail("accepted offset > dp");
        }
    }
    /* Truncated 32-bit long-range offset */
    {
        const uint8_t bad[] = { 0x10u, 'A', 0x03u, 0x00u, 0x01u };
        if (unilz_decompress(bad, sizeof(bad), out, 5u) == 0) {
            fail("accepted truncated 32-bit offset");
        }
    }
    /* Output size mismatch (short output) */
    {
        const uint8_t bad[] = { 0x20u, 'A', 'B' };
        if (unilz_decompress(bad, sizeof(bad), out, 3u) == 0) {
            fail("accepted short decompressed output");
        }
    }
}

static void test_long_range_and_rle(void) {
    /* Manual stream:
     *   Block 1: 1 literal 'X', short offset=1, match_len = 19 + 255 + 5 = 279 -> 280 'X's
     *   Block 2: 0 literals, 31-bit offset=260 ((260<<1)|1 = 0x00000209), match_len = 8 -> 288 'X's
     */
    const uint8_t stream[] = {
        0x1Fu, 'X', 0x02u, 0x00u, 255u, 5u,
        0x04u, 0x09u, 0x02u, 0x00u, 0x00u
    };
    uint8_t out[288];
    size_t i;

    memset(out, 0, sizeof(out));
    if (unilz_decompress(stream, sizeof(stream), out, sizeof(out)) != 0) {
        fail("valid RLE + 31-bit long-range stream failed");
    }
    for (i = 0u; i < sizeof(out); i++) {
        if (out[i] != 'X') fail("RLE + long-range byte mismatch");
    }
}

static void test_real_universal_payload(void) {
    uint8_t *buf = (uint8_t *)malloc(UNI_RAW_TOTAL_BYTES);
    unsigned int s;

    if (!buf) fail("malloc UNI_RAW_TOTAL_BYTES failed");
    if (unilz_decompress(g_UniCompData, UNI_COMP_TOTAL_BYTES, buf, UNI_RAW_TOTAL_BYTES) != 0) {
        free(buf);
        fail("real universal_payload decompression failed");
    }

    for (s = 0u; s < OS_SLOT_COUNT; s++) {
        const UNI_SLOT_META *m = &g_UniSlots[s];
        const uint8_t *pe;
        uint32_t crc, pe_off;

        if ((uint64_t)m->offset + (uint64_t)m->size > (uint64_t)UNI_RAW_TOTAL_BYTES || m->size < 0x100u) {
            free(buf);
            fail("slot bounds invalid");
        }
        pe = buf + m->offset;
        crc = unilz_crc32(pe, m->size);
        if (crc != m->crc32) {
            free(buf);
            fail("slot CRC-32 mismatch");
        }
        if (pe[0] != 'M' || pe[1] != 'Z') {
            free(buf);
            fail("slot missing MZ signature");
        }
        memcpy(&pe_off, pe + 0x3Cu, sizeof(pe_off));
        if (pe_off + 4u > m->size || memcmp(pe + pe_off, "PE\0\0", 4u) != 0) {
            free(buf);
            fail("slot missing PE\\0\\0 signature");
        }
    }

    free(buf);
}

int main(void) {
    test_crc32_vectors();
    test_malformed_streams();
    test_long_range_and_rle();
    test_real_universal_payload();
    printf("  [PASS] test_unilz: CRC-32, bounds/fuzz guards, RLE+31b offsets & all %u embedded OS payloads (%u -> %u B)\n",
           (unsigned)OS_SLOT_COUNT, (unsigned)UNI_RAW_TOTAL_BYTES, (unsigned)UNI_COMP_TOTAL_BYTES);
    return 0;
}
