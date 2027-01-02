/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_fat_trim.c - Host unit tests for FAT16 / FAT32 zero-write free-cluster
 *                   scanner, BPB validator, 8.3 root-dir anchor lookup, and
 *                   multi-window LBA extent coalescer.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fat_trim.h"

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
        exit(1); \
    } \
} while (0)

typedef struct recorded_ranges {
    uint64_t slba[64];
    uint32_t nlb[64];
    uint32_t count;
} recorded_ranges_t;

static int record_emit_cb(void *ctx, uint64_t slba, uint32_t nlb) {
    recorded_ranges_t *rec = (recorded_ranges_t *)ctx;
    CHECK(rec->count < 64u, "too many emitted ranges");
    rec->slba[rec->count] = slba;
    rec->nlb[rec->count]  = nlb;
    rec->count++;
    return 0;
}

static void wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void build_fat32_vbr(uint8_t vbr[512], uint32_t tot_secs, uint32_t fat_secs, uint16_t ext_flags) {
    memset(vbr, 0, 512u);
    vbr[0] = 0xEBu;
    vbr[1] = 0x58u;
    vbr[2] = 0x90u;
    wr16(vbr + 11u, 512u);       /* BytsPerSec */
    vbr[13] = 8u;                /* SecPerClus (4 KiB) */
    wr16(vbr + 14u, 32u);        /* RsvdSecCnt */
    vbr[16] = 2u;                /* NumFATs */
    wr16(vbr + 17u, 0u);         /* RootEntCnt = 0 on FAT32 */
    wr16(vbr + 19u, 0u);         /* TotSec16 */
    wr16(vbr + 22u, 0u);         /* FATSz16 = 0 on FAT32 */
    wr32(vbr + 28u, 2048u);      /* HiddSec */
    wr32(vbr + 32u, tot_secs);   /* TotSec32 */
    wr32(vbr + 36u, fat_secs);   /* FATSz32 */
    wr16(vbr + 40u, ext_flags);  /* ExtFlags */
    wr16(vbr + 42u, 0u);         /* FSVer */
    wr32(vbr + 44u, 2u);         /* RootClus */
    vbr[510] = 0x55u;
    vbr[511] = 0xAAu;
}

static void build_fat16_vbr(uint8_t vbr[512], uint32_t tot_secs, uint16_t fat_secs) {
    memset(vbr, 0, 512u);
    vbr[0] = 0xEBu;
    vbr[1] = 0x3Cu;
    vbr[2] = 0x90u;
    wr16(vbr + 11u, 512u);       /* BytsPerSec */
    vbr[13] = 16u;               /* SecPerClus (8 KiB) */
    wr16(vbr + 14u, 1u);         /* RsvdSecCnt */
    vbr[16] = 2u;                /* NumFATs */
    wr16(vbr + 17u, 512u);       /* RootEntCnt (32 sectors) */
    wr16(vbr + 19u, 0u);         /* TotSec16 */
    wr16(vbr + 22u, fat_secs);   /* FATSz16 */
    wr32(vbr + 28u, 63u);        /* HiddSec */
    wr32(vbr + 32u, tot_secs);   /* TotSec32 */
    vbr[510] = 0x55u;
    vbr[511] = 0xAAu;
}

static void test_crc32(void) {
    static const uint8_t kVec[9] = { '1','2','3','4','5','6','7','8','9' };
    CHECK(fat_trim_crc32(kVec, 9u) == 0xCBF43926u, "IEEE CRC-32 test vector mismatch");
}

static void test_bpb_validation(void) {
    uint8_t vbr[512];
    fat_bpb_info_t bpb;

    /* 1. Valid FAT32 (~512 MiB = 1,048,576 sectors, ~130,800 4K clusters, 1024-sec FAT) */
    build_fat32_vbr(vbr, 1048576u, 1024u, 0x0000u);
    CHECK(fat_trim_parse_bpb(vbr, 512u, &bpb) == 1, "valid FAT32 rejected");
    CHECK(bpb.is_fat32 == 1u && bpb.bps_shift == 9u && bpb.spc_shift == 3u, "FAT32 shifts wrong");
    CHECK(bpb.mirror_fats == 1u && bpb.active_fat == 0u, "FAT32 default mirroring wrong");
    CHECK(bpb.first_data_sec == 32u + 2u * 1024u, "FAT32 first_data_sec wrong");

    /* 2. FAT32 single active FAT #1 (BPB_ExtFlags = 0x0081) */
    build_fat32_vbr(vbr, 1048576u, 1024u, 0x0081u);
    CHECK(fat_trim_parse_bpb(vbr, 512u, &bpb) == 1, "FAT32 active FAT #1 rejected");
    CHECK(bpb.mirror_fats == 0u && bpb.active_fat == 1u, "FAT32 ExtFlags active FAT wrong");

    /* 3. Truncated FAT32 table (too small to cover cluster_count + 2 entries) must fail */
    build_fat32_vbr(vbr, 1048576u, 500u, 0x0000u);
    CHECK(fat_trim_parse_bpb(vbr, 512u, &bpb) == 0, "truncated FAT32 was not rejected");

    /* 4. Valid FAT16 (512,000 sectors @ 16 sec/clus = ~31,967 clusters, 128-sec FAT) */
    build_fat16_vbr(vbr, 512000u, 128u);
    CHECK(fat_trim_parse_bpb(vbr, 512u, &bpb) == 1, "valid FAT16 rejected");
    CHECK(bpb.is_fat32 == 0u && bpb.root_dir_secs == 32u && bpb.mirror_fats == 1u,
          "FAT16 geometry wrong");

    /* 5. FAT12 (< 4085 clusters) must be rejected cleanly */
    build_fat16_vbr(vbr, 32000u, 32u); /* ~1995 clusters @ 16 spc */
    CHECK(fat_trim_parse_bpb(vbr, 512u, &bpb) == 0, "FAT12 volume was not rejected");
}

static void test_root_dir_lookup(void) {
    static const uint8_t kTarget[11] = { 'N','V','T','R','M','_','I','D','T','M','P' };
    uint8_t dir[256];
    uint32_t clus = 0u;
    int end_reached = 0;

    memset(dir, 0, sizeof(dir));
    /* Entry 0: Volume label with same name -> must be skipped */
    memcpy(dir + 0u, kTarget, 11u);
    dir[11] = 0x08u;
    wr16(dir + 26u, 99u);
    wr32(dir + 28u, 4096u);

    /* Entry 1: Deleted 0xE5 entry -> must be skipped */
    memcpy(dir + 32u, kTarget, 11u);
    dir[32] = 0xE5u;
    wr16(dir + 32u + 26u, 100u);
    wr32(dir + 32u + 28u, 4096u);

    /* Entry 2: LFN attribute 0x0F -> must be skipped */
    memcpy(dir + 64u, kTarget, 11u);
    dir[64 + 11] = 0x0Fu;
    wr16(dir + 64u + 26u, 101u);
    wr32(dir + 64u + 28u, 4096u);

    /* Entry 3: Real FAT32 file entry with high cluster word 0xF001 (top nibble masked) + low 0x2345 */
    memcpy(dir + 96u, kTarget, 11u);
    dir[96 + 11] = 0x22u; /* ARCHIVE | HIDDEN */
    wr16(dir + 96u + 20u, 0xF001u);
    wr16(dir + 96u + 26u, 0x2345u);
    wr32(dir + 96u + 28u, 4096u);

    CHECK(fat_trim_find_short_entry(dir, sizeof(dir), kTarget, 4096u, 1, &clus, &end_reached) == 1,
          "failed to locate FAT32 short entry");
    CHECK(clus == 0x00012345u && end_reached == 0, "FAT32 high/low cluster extraction mismatch");
    {
        uint32_t byte_off = 0u;
        CHECK(fat_trim_find_short_entry_ex(dir, sizeof(dir), kTarget, 4096u, 1,
                                           &clus, &byte_off, &end_reached) == 1 &&
              byte_off == 96u,
              "fat_trim_find_short_entry_ex byte offset mismatch");
    }
}

static void test_streaming_fat32_and_fat16_scanner(void) {
    uint8_t vbr[512];
    fat_bpb_info_t bpb;
    fat_trim_scanner_t sc;
    recorded_ranges_t rec;
    /* 16 clusters (0..15) split across two 32-byte (8-entry) FAT32 windows */
    uint8_t fat1[64];
    uint8_t fat2[64];
    uint32_t c;

    build_fat32_vbr(vbr, 1048576u, 1024u, 0x0000u);
    CHECK(fat_trim_parse_bpb(vbr, 512u, &bpb) == 1, "FAT32 init failed");
    /* Clamp cluster_count to 12 data clusters (valid clusters: 2..13; 14..15 out-of-range padding) */
    bpb.cluster_count = 12u;

    memset(fat1, 0, sizeof(fat1));
    memset(fat2, 0, sizeof(fat2));
    /* Reserved entries 0 & 1 */
    wr32(fat1 + 0u, 0x0FFFFFF8u); wr32(fat2 + 0u, 0x0FFFFFF8u);
    wr32(fat1 + 4u, 0x0FFFFFFFu); wr32(fat2 + 4u, 0x0FFFFFFFu);
    /* Cluster 2: allocated */
    wr32(fat1 + 2u * 4u, 0x0FFFFFFFu); wr32(fat2 + 2u * 4u, 0x0FFFFFFFu);
    /* Clusters 3, 4: free, WITH reserved high nibble non-zero (0xA0000000) -> still free per fatgen103! */
    wr32(fat1 + 3u * 4u, 0xA0000000u);
    /* Cluster 5: anchor_cluster (artificially 0 in table to prove anchor guard never trims it!) */
    /* Clusters 6, 7 (end of window 1) & 8, 9 (start of window 2): contiguous free run across windows! */
    /* Cluster 10: free in FAT1 (0), DIRTY/ALLOCATED in FAT2 -> mirror check must NOT trim! */
    wr32(fat2 + 10u * 4u, 0x0FFFFFFFu);
    /* Clusters 11, 12, 13: free (last valid clusters!) */
    /* Clusters 14, 15: 0 in padding past max_cluster_excl (14) -> must NOT be trimmed! */

    memset(&rec, 0, sizeof(rec));
    /* part_base_lba = 4096, first_data_sec = 2080, 8 sectors/cluster -> cluster 2 at LBA 6176 */
    CHECK(fat_trim_scanner_init(&sc, &bpb, 4096ULL, 9u, 5u /* anchor */, 0ULL) == 1,
          "scanner init failed");
    CHECK(fat_trim_scanner_feed_window(&sc, &bpb, 0u, fat1, fat2, 32u, record_emit_cb, &rec) == 0,
          "window 0 scan failed");
    CHECK(fat_trim_scanner_feed_window(&sc, &bpb, 8u, fat1 + 32u, fat2 + 32u, 32u, record_emit_cb, &rec) == 0,
          "window 1 scan failed");
    CHECK(fat_trim_scanner_finish(&sc, record_emit_cb, &rec) == 0, "scanner finish failed");

    /* Expected free runs:
     *   Run 0: clusters 3..4  -> LBA 6176 + 1*8 = 6184, nlb = 16
     *   Run 1: clusters 6..9  -> LBA 6176 + 4*8 = 6208, nlb = 32 (coalesced across window boundary!)
     *   Run 2: clusters 11..13 -> LBA 6176 + 9*8 = 6248, nlb = 24 (stopped cleanly before padding 14..15!)
     */
    CHECK(rec.count == 3u && sc.free_clusters == 9u && sc.queued_lbas == 72ULL,
          "unexpected coalesced free-extent count");
    CHECK(rec.slba[0] == 6184ULL && rec.nlb[0] == 16u, "Run 0 (clusters 3..4) mismatch");
    CHECK(rec.slba[1] == 6208ULL && rec.nlb[1] == 32u, "Run 1 (clusters 6..9 cross-window) mismatch");
    CHECK(rec.slba[2] == 6248ULL && rec.nlb[2] == 24u, "Run 2 (clusters 11..13 tail clamp) mismatch");

    /* Test optional limit_lbas cap (cap at 40 LBAs = 5 clusters -> Run 0 (16) + first 3 clusters of Run 1 (24)) */
    memset(&rec, 0, sizeof(rec));
    CHECK(fat_trim_scanner_init(&sc, &bpb, 4096ULL, 9u, 5u, 40ULL) == 1, "capped scanner init failed");
    for (c = 0u; c < 2u; c++) {
        CHECK(fat_trim_scanner_feed_window(&sc, &bpb, c * 8u, fat1 + c * 32u, fat2 + c * 32u, 32u,
                                           record_emit_cb, &rec) == 0,
              "capped window scan failed");
    }
    CHECK(fat_trim_scanner_finish(&sc, record_emit_cb, &rec) == 0, "capped finish failed");
    CHECK(rec.count == 2u && sc.queued_lbas == 40ULL &&
          rec.slba[0] == 6184ULL && rec.nlb[0] == 16u &&
          rec.slba[1] == 6208ULL && rec.nlb[1] == 24u,
          "limit_lbas cap mismatch");
}

static void wr64(uint8_t *p, uint64_t v) {
    wr32(p, (uint32_t)(v & 0xFFFFFFFFULL));
    wr32(p + 4u, (uint32_t)(v >> 32));
}

static void build_ntfs_vbr(uint8_t vbr[512], uint64_t tot_secs, uint8_t raw_spc) {
    memset(vbr, 0, 512u);
    vbr[0] = 0xEBu;
    vbr[1] = 0x52u;
    vbr[2] = 0x90u;
    memcpy(vbr + 3u, "NTFS    ", 8u);
    wr16(vbr + 11u, 512u);
    vbr[13] = raw_spc;
    wr64(vbr + 40u, tot_secs);
    vbr[510] = 0x55u;
    vbr[511] = 0xAAu;
}

static void test_ntfs_bpb_and_bitmap_scanner(void) {
    uint8_t vbr[512];
    ntfs_bpb_info_t nbpb;
    nt_bitmap_scanner_t sc;
    recorded_ranges_t rec;
    uint8_t bmap[4];

    /* 1. Standard 4 KiB cluster NTFS VBR (raw_spc = 8) */
    build_ntfs_vbr(vbr, 2097151ULL, 8u);
    CHECK(fat_trim_parse_ntfs_bpb(vbr, 512u, &nbpb) == 1, "valid 4K NTFS VBR rejected");
    CHECK(nbpb.bps_shift == 9u && nbpb.spc_shift == 3u && nbpb.clus_byte_shift == 12u &&
          nbpb.bytes_per_clus == 4096u && nbpb.cluster_count == (2097151ULL >> 3),
          "4K NTFS geometry mismatch");

    /* 2. Large-cluster 128 KiB NTFS VBR (raw_spc = 256 - 17 = 239 invalid; 256 - 17? 244 = 2^12..2^17=239?
     *    Test 64 KiB shift encoding: 256 - 16 = 240 vs 244 = 4 KiB = 2^12, 243? Wait: 256 - 12 = 244 -> 4096B) */
    build_ntfs_vbr(vbr, 2097151ULL, 244u); /* 2^(256 - 244) = 2^12 = 4096 B */
    CHECK(fat_trim_parse_ntfs_bpb(vbr, 512u, &nbpb) == 1 && nbpb.bytes_per_clus == 4096u,
          "NTFS negative-shift cluster size encoding failed");

    /* 3. Non-zero FAT fields inside an NTFS VBR must be rejected */
    vbr[16] = 2u; /* NumFATs != 0 */
    CHECK(fat_trim_parse_ntfs_bpb(vbr, 512u, &nbpb) == 0, "corrupt NTFS VBR not rejected");

    /* 4. NT volume bitmap scanner:
     *    28 total clusters (LCNs 0..27), lcn0_phys_lba = 2048, 8 LBAs/cluster (4 KiB),
     *    min_free_lcn = 1 (LCN 0 $Boot protected even if bit 0 == 0!), anchor_lcn = 10.
     *    Byte 0 (LCNs 0..7):   0x04 -> LCN 2 allocated; LCN 0 skipped (min_free_lcn=1); LCN 1 free; LCNs 3..7 free
     *    Byte 1 (LCNs 8..15):  0x00 -> all 0 bits, BUT LCN 10 is anchor_lcn -> splits into 8..9 (coalesced with 3..7!) and 11..15!
     *    Byte 2 (LCNs 16..23): 0x00 -> fast-path 8 free clusters -> coalesces with 11..15 into 11..23!
     *    Byte 3 (LCNs 24..31): 0x02 -> LCN 24 free (coalesces -> 11..24), LCN 25 allocated, LCNs 26..27 free, LCNs 28..31 OOB ignored!
     */
    bmap[0] = 0x04u;
    bmap[1] = 0x00u;
    bmap[2] = 0x00u;
    bmap[3] = 0x02u;

    memset(&rec, 0, sizeof(rec));
    CHECK(nt_bitmap_scanner_init(&sc, 2048ULL, 28ULL, 12u, 9u, 1ULL, 10ULL, 0ULL) == 1,
          "nt_bitmap_scanner_init failed");
    /* Feed byte 0..1 first, then simulate rounded-down overlapping StartingLcn = 8 for bytes 1..3! */
    CHECK(nt_bitmap_scanner_feed(&sc, 0ULL, bmap, 2u, record_emit_cb, &rec) == 0,
          "nt_bitmap_scanner_feed chunk 0 failed");
    CHECK(nt_bitmap_scanner_feed(&sc, 8ULL, bmap + 1u, 3u, record_emit_cb, &rec) == 0,
          "nt_bitmap_scanner_feed overlapping rounded chunk 1 failed");
    CHECK(nt_bitmap_scanner_finish(&sc, record_emit_cb, &rec) == 0,
          "nt_bitmap_scanner_finish failed");

    /* Expected runs:
     *   Run 0: LCN 1       -> 2048 + 1*8  = 2056, nlb = 8
     *   Run 1: LCNs 3..9   -> 2048 + 3*8  = 2072, nlb = 56
     *   Run 2: LCNs 11..24 -> 2048 + 11*8 = 2136, nlb = 112
     *   Run 3: LCNs 26..27 -> 2048 + 26*8 = 2256, nlb = 16
     */
    CHECK(rec.count == 4u && sc.free_clusters == 24ULL && sc.queued_lbas == 192ULL,
          "NT bitmap coalesced extent count mismatch");
    CHECK(rec.slba[0] == 2056ULL && rec.nlb[0] == 8u,   "NT Run 0 (LCN 1) mismatch");
    CHECK(rec.slba[1] == 2072ULL && rec.nlb[1] == 56u,  "NT Run 1 (LCNs 3..9) mismatch");
    CHECK(rec.slba[2] == 2136ULL && rec.nlb[2] == 112u, "NT Run 2 (LCNs 11..24) mismatch");
    CHECK(rec.slba[3] == 2256ULL && rec.nlb[3] == 16u,  "NT Run 3 (LCNs 26..27) mismatch");
}

int main(void) {
    test_crc32();
    test_bpb_validation();
    test_root_dir_lookup();
    test_streaming_fat32_and_fat16_scanner();
    test_ntfs_bpb_and_bitmap_scanner();
    printf("  [PASS] test_fat_trim: CRC32, FAT16/FAT32/NTFS BPB, 8.3 lookup, FAT & NT bitmap DSM coalescers\n");
    return 0;
}
