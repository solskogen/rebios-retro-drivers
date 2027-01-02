/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fat_trim.h - Portable FAT16 / FAT32 Free-Cluster Scanner & Win9x NVMe DSM Wire ABI
 *
 * Shared between:
 *   - drivers/storage_nvme/nvme98.c (Ring-0 VBR/anchor/write-gen firewall + batch DSM)
 *   - installer/inst98.c            (Win98/Me VWIN32 locked-volume zero-write FAT TRIM)
 *   - tests/host/test_fat_trim.c    (Host ASan/UBSan unit test suite)
 *
 * Rules: freestanding C, no OS headers, no floating point, no 64-bit division.
 */
#ifndef REBIOS_FAT_TRIM_H
#define REBIOS_FAT_TRIM_H

#include <stdint.h>
#include <stddef.h>

#ifndef NVME98_PROF_MAGIC
#define NVME98_PROF_MAGIC            0x3839564Eu /* "NV98" */
#endif

#define NVME98_DSM_INIT_MAGIC        0x494D5344u /* "DSMI" */
#define NVME98_DSM_BATCH_MAGIC       0x424D5344u /* "DSMB" */
#define NVME98_DSM_BATCH_MAX_RANGES  253u        /* 16B mbox + 32B hdr + 253*16B = 4096B exact */

/* Ring-0 TRIM batch / session status codes */
#define NVME98_TRIM_ST_NONE          0u
#define NVME98_TRIM_ST_OK            1u
#define NVME98_TRIM_ST_NO_EXTENT     2u
#define NVME98_TRIM_ST_BAD_SIG       3u
#define NVME98_TRIM_ST_IO_ERR        4u
#define NVME98_TRIM_ST_NO_DSM        5u
#define NVME98_TRIM_ST_BAD_PARAM     6u
#define NVME98_TRIM_ST_WRITE_RACE    7u
#define NVME98_TRIM_ST_BOUNDS_ERR    8u

#pragma pack(push, 1)
typedef struct nvme98_dsm_session_init {
    uint32_t magic;              /* NVME98_DSM_INIT_MAGIC */
    uint32_t anchor_nonce;       /* Hardware nonce written to <drv>:\NVTRM_ID.TMP */
    uint32_t vbr_crc32;          /* IEEE 802.3 CRC-32 of volume logical sector 0 (512 B) */
    uint32_t anchor_dir_vol_sec; /* Optional volume sector of NVTRM_ID.TMP root-dir cluster/sector (0 = none) */
    uint64_t part_base_lba;      /* Physical NVMe LBA of volume logical sector 0 */
    uint64_t data_start_lba;     /* Physical NVMe LBA of cluster 2 (FirstDataSector) */
    uint64_t part_end_lba;       /* Physical NVMe LBA end of volume (exclusive) */
} nvme98_dsm_session_init_t;

typedef struct nvme98_dsm_range_wire {
    uint32_t cattr;
    uint32_t nlb;
    uint64_t slba;
} nvme98_dsm_range_wire_t;

typedef struct nvme98_dsm_batch {
    uint32_t magic;              /* NVME98_DSM_BATCH_MAGIC */
    uint32_t session_nonce;      /* Issued by Ring-0 after VBR CRC-32 match */
    uint32_t expected_write_gen; /* Must equal live Ring-0 TrimWriteGen */
    uint32_t range_count;        /* 1 .. NVME98_DSM_BATCH_MAX_RANGES */
    uint64_t part_base_lba;
    uint64_t data_start_lba;
    nvme98_dsm_range_wire_t ranges[NVME98_DSM_BATCH_MAX_RANGES];
} nvme98_dsm_batch_t;
#pragma pack(pop)

typedef char nvme98_dsm_init_size_check[(sizeof(nvme98_dsm_session_init_t) == 40u) ? 1 : -1];
typedef char nvme98_dsm_batch_size_check[(sizeof(nvme98_dsm_batch_t) == 4080u) ? 1 : -1];

typedef struct fat_bpb_info {
    uint8_t  is_fat32;
    uint8_t  bps_shift;      /* log2(bytes_per_sec): 9..12 */
    uint8_t  spc_shift;      /* log2(sec_per_clus):  0..7 */
    uint8_t  num_fats;       /* 1..4 */
    uint8_t  active_fat;     /* 0..num_fats-1 */
    uint8_t  mirror_fats;    /* 1 if FAT1 and FAT2 are both active mirrors */
    uint16_t bytes_per_sec;
    uint16_t sec_per_clus;
    uint32_t rsvd_sec_cnt;
    uint32_t fat_sz_secs;
    uint32_t root_dir_secs;  /* 0 on FAT32 */
    uint32_t root_clus;      /* >= 2 on FAT32, 0 on FAT16 */
    uint32_t first_data_sec;
    uint32_t total_secs;
    uint32_t cluster_count;  /* Data clusters (valid indices: 2 .. cluster_count + 1) */
    uint32_t hidden_secs;
} fat_bpb_info_t;

typedef int (*fat_trim_emit_fn)(void *ctx, uint64_t slba, uint32_t nlb);

typedef struct fat_trim_scanner {
    uint64_t part_base_lba;
    uint32_t lbas_per_clus;
    uint32_t max_cluster_excl;
    uint32_t anchor_cluster;
    uint8_t  bps_shift;
    uint8_t  nvme_lba_shift;
    uint64_t limit_lbas;     /* 0 = trim 100% of unused clusters */
    uint64_t queued_lbas;
    uint64_t run_slba;
    uint32_t run_nlb;
    uint32_t free_clusters;
} fat_trim_scanner_t;

static __inline uint16_t fat_trim_rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static __inline uint32_t fat_trim_rd32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static __inline uint32_t fat_trim_crc32(const uint8_t *data, uint32_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    uint32_t i;
    unsigned bit;

    if (!data) return 0u;
    for (i = 0u; i < len; i++) {
        crc ^= (uint32_t)data[i];
        for (bit = 0u; bit < 8u; bit++) {
            uint32_t mask = (crc & 1u) ? 0xEDB88320u : 0u;
            crc = (crc >> 1) ^ mask;
        }
    }
    return ~crc;
}

static __inline int fat_trim_log2_u32(uint32_t v, uint8_t min_sh, uint8_t max_sh, uint8_t *out) {
    uint8_t sh;
    if (v == 0u || (v & (v - 1u)) != 0u) return 0;
    for (sh = min_sh; sh <= max_sh; sh++) {
        if ((1u << sh) == v) {
            *out = sh;
            return 1;
        }
    }
    return 0;
}

/*
 * Parse and validate a FAT16 or FAT32 Volume Boot Record (VBR / BPB) per
 * Microsoft fatgen103 specification. Rejects FAT12 (< 4085 clusters) and
 * malformed/truncated FAT tables. Returns 1 on valid FAT16/FAT32, 0 otherwise.
 */
static __inline int fat_trim_parse_bpb(const uint8_t *vbr, uint32_t vbr_len, fat_bpb_info_t *out) {
    uint16_t bps, rsvd, root_ent, tot16, fatsz16, ext_flags;
    uint8_t  spc, nfats, bps_sh = 0u, spc_sh = 0u, active_fat = 0u, mirror = 0u;
    uint32_t tot32, fatsz32, tot_sec, fat_sz, root_dir_secs;
    uint32_t fat_area_secs, first_data, data_secs, clus_cnt;
    uint64_t fat_bytes_avail, fat_bytes_need;
    uint32_t i;

    if (!vbr || vbr_len < 512u || !out) return 0;
    for (i = 0u; i < sizeof(*out); i++) ((uint8_t *)out)[i] = 0u;

    if (vbr[510] != 0x55u || vbr[511] != 0xAAu) return 0;
    if (vbr[0] != 0xEBu && vbr[0] != 0xE9u) return 0;

    bps = fat_trim_rd16(vbr + 11u);
    spc = vbr[13];
    rsvd = fat_trim_rd16(vbr + 14u);
    nfats = vbr[16];
    root_ent = fat_trim_rd16(vbr + 17u);
    tot16 = fat_trim_rd16(vbr + 19u);
    fatsz16 = fat_trim_rd16(vbr + 22u);
    tot32 = fat_trim_rd32(vbr + 32u);

    if (!fat_trim_log2_u32((uint32_t)bps, 9u, 12u, &bps_sh)) return 0;
    if (!fat_trim_log2_u32((uint32_t)spc, 0u, 7u, &spc_sh)) return 0;
    if (rsvd == 0u || nfats == 0u || nfats > 4u) return 0;

    tot_sec = (tot16 != 0u) ? (uint32_t)tot16 : tot32;
    if (tot16 != 0u && tot32 != 0u && (uint32_t)tot16 != tot32) return 0;
    if (tot_sec == 0u) return 0;

    if (fatsz16 != 0u) {
        fat_sz = (uint32_t)fatsz16;
    } else {
        fatsz32 = fat_trim_rd32(vbr + 36u);
        fat_sz = fatsz32;
    }
    if (fat_sz == 0u || fat_sz > (tot_sec / (uint32_t)nfats)) return 0;

    root_dir_secs = (((uint32_t)root_ent * 32u) + ((uint32_t)bps - 1u)) >> bps_sh;
    fat_area_secs = (uint32_t)nfats * fat_sz;
    if ((uint32_t)rsvd > tot_sec - fat_area_secs) return 0;
    first_data = (uint32_t)rsvd + fat_area_secs + root_dir_secs;
    if (first_data >= tot_sec) return 0;

    data_secs = tot_sec - first_data;
    clus_cnt = data_secs >> spc_sh;
    if (clus_cnt < 4085u) {
        /* Reject FAT12 (< 4085 clusters) */
        return 0;
    }

    if (clus_cnt < 65525u) {
        /* FAT16 requires non-zero FATSz16 and fixed RootEntCnt */
        if (fatsz16 == 0u || root_ent == 0u) return 0;
        out->is_fat32 = 0u;
        out->root_clus = 0u;
        active_fat = 0u;
        mirror = (nfats >= 2u) ? 1u : 0u;
        fat_bytes_need = (uint64_t)(clus_cnt + 2u) * 2ULL;
    } else {
        /* FAT32 requires FATSz16 == 0, RootEntCnt == 0, FSVer == 0 */
        uint16_t fs_ver = fat_trim_rd16(vbr + 42u);
        uint32_t root_clus = fat_trim_rd32(vbr + 44u) & 0x0FFFFFFFu;
        if (fatsz16 != 0u || root_ent != 0u || fs_ver != 0u) return 0;
        if (root_clus < 2u || root_clus >= clus_cnt + 2u) return 0;
        ext_flags = fat_trim_rd16(vbr + 40u);
        if ((ext_flags & 0x0080u) != 0u) {
            active_fat = (uint8_t)(ext_flags & 0x0Fu);
            if (active_fat >= nfats) return 0;
            mirror = 0u;
        } else {
            active_fat = 0u;
            mirror = (nfats >= 2u) ? 1u : 0u;
        }
        out->is_fat32 = 1u;
        out->root_clus = root_clus;
        fat_bytes_need = (uint64_t)(clus_cnt + 2u) * 4ULL;
    }

    fat_bytes_avail = (uint64_t)fat_sz << bps_sh;
    if (fat_bytes_avail < fat_bytes_need) return 0;

    out->bps_shift      = bps_sh;
    out->spc_shift      = spc_sh;
    out->num_fats       = nfats;
    out->active_fat     = active_fat;
    out->mirror_fats    = mirror;
    out->bytes_per_sec  = bps;
    out->sec_per_clus   = (uint16_t)spc;
    out->rsvd_sec_cnt   = (uint32_t)rsvd;
    out->fat_sz_secs    = fat_sz;
    out->root_dir_secs  = root_dir_secs;
    out->first_data_sec = first_data;
    out->total_secs     = tot_sec;
    out->cluster_count  = clus_cnt;
    out->hidden_secs    = fat_trim_rd32(vbr + 28u);
    return 1;
}

static __inline uint64_t fat_trim_cluster_to_vol_sec(const fat_bpb_info_t *bpb, uint32_t cluster) {
    return (uint64_t)bpb->first_data_sec + ((uint64_t)(cluster - 2u) << bpb->spc_shift);
}

static __inline uint64_t fat_trim_vol_sec_to_nvme_lba(
    uint64_t vol_sec,
    uint8_t bps_shift,
    uint8_t nvme_lba_shift)
{
    if (bps_shift >= nvme_lba_shift) {
        return vol_sec << (bps_shift - nvme_lba_shift);
    }
    return vol_sec >> (nvme_lba_shift - bps_shift);
}

static __inline int fat_trim_find_short_entry_ex(
    const uint8_t *dir_buf,
    uint32_t dir_bytes,
    const uint8_t name11[11],
    uint32_t expected_size,
    int is_fat32,
    uint32_t *out_cluster,
    uint32_t *out_byte_off,
    int *out_end_reached)
{
    uint32_t off;
    if (out_byte_off) *out_byte_off = 0u;
    if (out_end_reached) *out_end_reached = 0;
    if (!dir_buf || !name11 || !out_cluster) return 0;

    for (off = 0u; off + 32u <= dir_bytes; off += 32u) {
        const uint8_t *de = dir_buf + off;
        uint8_t attr = de[11];
        uint32_t k, fsz, clus;
        int match = 1;

        if (de[0] == 0x00u) {
            if (out_end_reached) *out_end_reached = 1;
            return 0;
        }
        if (de[0] == 0xE5u || attr == 0x0Fu || (attr & 0x18u) != 0u) {
            continue;
        }
        for (k = 0u; k < 11u; k++) {
            if (de[k] != name11[k]) {
                match = 0;
                break;
            }
        }
        if (!match) continue;
        fsz = fat_trim_rd32(de + 28u);
        if (fsz != expected_size) continue;
        if (is_fat32) {
            clus = (((uint32_t)fat_trim_rd16(de + 20u) << 16) |
                    (uint32_t)fat_trim_rd16(de + 26u)) & 0x0FFFFFFFu;
        } else {
            clus = (uint32_t)fat_trim_rd16(de + 26u);
        }
        if (clus >= 2u) {
            *out_cluster = clus;
            if (out_byte_off) *out_byte_off = off;
            return 1;
        }
    }
    return 0;
}

static __inline int fat_trim_find_short_entry(
    const uint8_t *dir_buf,
    uint32_t dir_bytes,
    const uint8_t name11[11],
    uint32_t expected_size,
    int is_fat32,
    uint32_t *out_cluster,
    int *out_end_reached)
{
    return fat_trim_find_short_entry_ex(dir_buf, dir_bytes, name11, expected_size,
                                        is_fat32, out_cluster, NULL, out_end_reached);
}

static __inline uint32_t fat_trim_entry_at(
    const fat_bpb_info_t *bpb,
    const uint8_t *buf,
    uint32_t idx_in_buf)
{
    if (bpb->is_fat32) {
        return fat_trim_rd32(buf + (idx_in_buf << 2)) & 0x0FFFFFFFu;
    }
    return (uint32_t)fat_trim_rd16(buf + (idx_in_buf << 1));
}

static __inline int fat_trim_is_eof_or_bad(const fat_bpb_info_t *bpb, uint32_t val) {
    if (bpb->is_fat32) {
        return (val >= 0x0FFFFFF7u) ? 1 : 0;
    }
    return (val >= 0xFFF7u) ? 1 : 0;
}

static __inline int fat_trim_scanner_init(
    fat_trim_scanner_t *sc,
    const fat_bpb_info_t *bpb,
    uint64_t part_base_lba,
    uint8_t nvme_lba_shift,
    uint32_t anchor_cluster,
    uint64_t limit_lbas)
{
    uint64_t lpc64;
    uint32_t i;
    if (!sc || !bpb || nvme_lba_shift < 9u || nvme_lba_shift > 12u) return 0;
    if ((bpb->bps_shift + bpb->spc_shift) < nvme_lba_shift) return 0;
    lpc64 = 1ULL << ((bpb->bps_shift + bpb->spc_shift) - nvme_lba_shift);
    if (lpc64 == 0ULL || lpc64 > 0x00100000ULL) return 0;

    for (i = 0u; i < sizeof(*sc); i++) ((uint8_t *)sc)[i] = 0u;
    sc->part_base_lba    = part_base_lba;
    sc->lbas_per_clus    = (uint32_t)lpc64;
    sc->max_cluster_excl = bpb->cluster_count + 2u;
    sc->anchor_cluster   = anchor_cluster;
    sc->bps_shift        = bpb->bps_shift;
    sc->nvme_lba_shift   = nvme_lba_shift;
    sc->limit_lbas       = limit_lbas;
    return 1;
}

static __inline int fat_trim_scanner_feed_window(
    fat_trim_scanner_t *sc,
    const fat_bpb_info_t *bpb,
    uint32_t window_first_cluster,
    const uint8_t *fat1_buf,
    const uint8_t *fat2_buf,
    uint32_t window_bytes,
    fat_trim_emit_fn emit_fn,
    void *emit_ctx)
{
    uint32_t entry_shift = bpb->is_fat32 ? 2u : 1u;
    uint32_t entries = window_bytes >> entry_shift;
    uint32_t idx;

    if (!sc || !bpb || !fat1_buf || !emit_fn) return -1;

    for (idx = 0u; idx < entries; idx++) {
        uint32_t clus = window_first_cluster + idx;
        uint32_t e1, e2;
        int is_free;

        if (clus < 2u) continue;
        if (clus >= sc->max_cluster_excl) break;
        if (sc->limit_lbas != 0ULL && sc->queued_lbas >= sc->limit_lbas) break;

        e1 = fat_trim_entry_at(bpb, fat1_buf, idx);
        e2 = fat2_buf ? fat_trim_entry_at(bpb, fat2_buf, idx) : 0u;
        is_free = (clus != sc->anchor_cluster && e1 == 0u && e2 == 0u) ? 1 : 0;

        if (is_free) {
            uint64_t vol_sec = fat_trim_cluster_to_vol_sec(bpb, clus);
            uint64_t slba = sc->part_base_lba +
                            fat_trim_vol_sec_to_nvme_lba(vol_sec, sc->bps_shift, sc->nvme_lba_shift);
            uint32_t nlb = sc->lbas_per_clus;

            if (sc->limit_lbas != 0ULL && (sc->limit_lbas - sc->queued_lbas) < (uint64_t)nlb) {
                break;
            }
            if (sc->run_nlb > 0u &&
                sc->run_slba + (uint64_t)sc->run_nlb == slba &&
                sc->run_nlb <= (0x7FFF0000u - nlb)) {
                sc->run_nlb += nlb;
            } else {
                if (sc->run_nlb > 0u) {
                    int rc = emit_fn(emit_ctx, sc->run_slba, sc->run_nlb);
                    if (rc != 0) return rc;
                }
                sc->run_slba = slba;
                sc->run_nlb  = nlb;
            }
            sc->queued_lbas += (uint64_t)nlb;
            sc->free_clusters++;
        } else if (sc->run_nlb > 0u) {
            int rc = emit_fn(emit_ctx, sc->run_slba, sc->run_nlb);
            sc->run_nlb = 0u;
            if (rc != 0) return rc;
        }
    }
    return 0;
}

static __inline int fat_trim_scanner_finish(
    fat_trim_scanner_t *sc,
    fat_trim_emit_fn emit_fn,
    void *emit_ctx)
{
    if (!sc || !emit_fn) return -1;
    if (sc->run_nlb > 0u) {
        uint32_t nlb = sc->run_nlb;
        sc->run_nlb = 0u;
        return emit_fn(emit_ctx, sc->run_slba, nlb);
    }
    return 0;
}

/* ---- NTFS VBR Parser & NT FSCTL_GET_VOLUME_BITMAP Free-Extent Scanner --- */

typedef struct ntfs_bpb_info {
    uint8_t  bps_shift;       /* log2(bytes_per_sec): 9..12 */
    uint8_t  spc_shift;       /* log2(sectors_per_cluster): 0..12 */
    uint8_t  clus_byte_shift; /* log2(bytes_per_cluster): 9..21 */
    uint8_t  rsvd;
    uint16_t bytes_per_sec;
    uint32_t bytes_per_clus;
    uint64_t total_secs;
    uint64_t cluster_count;
} ntfs_bpb_info_t;

typedef struct nt_bitmap_scanner {
    uint64_t lcn0_phys_lba;
    uint64_t total_clusters;
    uint64_t min_free_lcn;   /* 1 on NTFS (never trim LCN 0 $Boot), 0 on FAT */
    uint64_t anchor_lcn;     /* Active NVTRM_ID.TMP LCN (never trimmed) */
    uint64_t next_min_lcn;   /* Monotonic cursor across rounded StartingLcn chunks */
    uint32_t lbas_per_clus;
    uint8_t  spc_lba_shift;
    uint64_t limit_lbas;     /* 0 = trim 100% of unused clusters */
    uint64_t queued_lbas;
    uint64_t free_clusters;
    uint64_t run_slba;
    uint32_t run_nlb;
} nt_bitmap_scanner_t;

static __inline uint64_t fat_trim_rd64(const uint8_t *p) {
    return (uint64_t)fat_trim_rd32(p) | ((uint64_t)fat_trim_rd32(p + 4u) << 32);
}

static __inline int fat_trim_parse_ntfs_bpb(
    const uint8_t *vbr,
    uint32_t vbr_len,
    ntfs_bpb_info_t *out)
{
    static const uint8_t kNtfsOem[8] = { 'N','T','F','S',' ',' ',' ',' ' };
    uint16_t bps;
    uint8_t raw_spc, bps_sh = 0u, spc_sh = 0u, clus_sh = 0u;
    uint64_t tot_secs, clus_cnt;
    uint32_t i;

    if (!vbr || vbr_len < 512u || !out) return 0;
    for (i = 0u; i < sizeof(*out); i++) ((uint8_t *)out)[i] = 0u;

    if (vbr[510] != 0x55u || vbr[511] != 0xAAu) return 0;
    for (i = 0u; i < 8u; i++) {
        if (vbr[3u + i] != kNtfsOem[i]) return 0;
    }

    bps = fat_trim_rd16(vbr + 11u);
    raw_spc = vbr[13];
    if (!fat_trim_log2_u32((uint32_t)bps, 9u, 12u, &bps_sh)) return 0;

    /* NTFS BPB mandatory zero fields (RsvdSecCnt, NumFATs, RootEntCnt, TotSec16, FATSz16, TotSec32) */
    if (fat_trim_rd16(vbr + 14u) != 0u || vbr[16] != 0u ||
        fat_trim_rd16(vbr + 17u) != 0u || fat_trim_rd16(vbr + 19u) != 0u ||
        fat_trim_rd16(vbr + 22u) != 0u || fat_trim_rd32(vbr + 32u) != 0u) {
        return 0;
    }

    if (raw_spc <= 128u) {
        if (!fat_trim_log2_u32((uint32_t)raw_spc, 0u, 7u, &spc_sh)) return 0;
        clus_sh = (uint8_t)(bps_sh + spc_sh);
    } else if (raw_spc >= 244u) {
        /* NTFS large-cluster shift encoding: cluster_bytes = 2^(256 - raw_spc) */
        clus_sh = (uint8_t)(256u - (uint32_t)raw_spc);
        if (clus_sh < bps_sh || clus_sh > 21u) return 0;
        spc_sh = (uint8_t)(clus_sh - bps_sh);
    } else {
        return 0;
    }

    tot_secs = fat_trim_rd64(vbr + 40u);
    clus_cnt = tot_secs >> spc_sh;
    if (tot_secs == 0ULL || clus_cnt < 16ULL) return 0;

    out->bps_shift       = bps_sh;
    out->spc_shift       = spc_sh;
    out->clus_byte_shift = clus_sh;
    out->bytes_per_sec   = bps;
    out->bytes_per_clus  = 1u << clus_sh;
    out->total_secs      = tot_secs;
    out->cluster_count   = clus_cnt;
    return 1;
}

static __inline int nt_bitmap_scanner_init(
    nt_bitmap_scanner_t *sc,
    uint64_t lcn0_phys_lba,
    uint64_t total_clusters,
    uint8_t clus_byte_shift,
    uint8_t nvme_lba_shift,
    uint64_t min_free_lcn,
    uint64_t anchor_lcn,
    uint64_t limit_lbas)
{
    uint32_t i;
    uint8_t spc_lba_sh;
    if (!sc || total_clusters == 0ULL || nvme_lba_shift < 9u || nvme_lba_shift > 12u) {
        return 0;
    }
    if (clus_byte_shift < nvme_lba_shift ||
        ((uint32_t)clus_byte_shift - (uint32_t)nvme_lba_shift) > 20u) {
        return 0;
    }
    spc_lba_sh = (uint8_t)(clus_byte_shift - nvme_lba_shift);

    for (i = 0u; i < sizeof(*sc); i++) ((uint8_t *)sc)[i] = 0u;
    sc->lcn0_phys_lba  = lcn0_phys_lba;
    sc->total_clusters = total_clusters;
    sc->min_free_lcn   = min_free_lcn;
    sc->anchor_lcn     = anchor_lcn;
    sc->next_min_lcn   = min_free_lcn;
    sc->spc_lba_shift = spc_lba_sh;
    sc->lbas_per_clus  = 1u << spc_lba_sh;
    sc->limit_lbas     = limit_lbas;
    return 1;
}

static __inline int nt_bitmap_scanner_append_free(
    nt_bitmap_scanner_t *sc,
    uint64_t lcn,
    uint32_t clus_run,
    fat_trim_emit_fn emit_fn,
    void *emit_ctx)
{
    uint64_t slba = sc->lcn0_phys_lba + (lcn << sc->spc_lba_shift);
    uint32_t nlb  = clus_run << sc->spc_lba_shift;

    if (sc->run_nlb > 0u &&
        sc->run_slba + (uint64_t)sc->run_nlb == slba &&
        sc->run_nlb <= (0x7FFF0000u - nlb)) {
        sc->run_nlb += nlb;
    } else {
        if (sc->run_nlb > 0u) {
            int rc = emit_fn(emit_ctx, sc->run_slba, sc->run_nlb);
            if (rc != 0) return rc;
        }
        sc->run_slba = slba;
        sc->run_nlb  = nlb;
    }
    sc->queued_lbas += (uint64_t)nlb;
    sc->free_clusters += (uint64_t)clus_run;
    return 0;
}

static __inline int nt_bitmap_scanner_feed(
    nt_bitmap_scanner_t *sc,
    uint64_t chunk_start_lcn,
    const uint8_t *bitmap_bytes,
    uint32_t byte_count,
    fat_trim_emit_fn emit_fn,
    void *emit_ctx)
{
    uint32_t b;
    uint32_t lpc;
    if (!sc || !bitmap_bytes || !emit_fn) return -1;
    lpc = sc->lbas_per_clus;

    for (b = 0u; b < byte_count; b++) {
        uint64_t base_lcn = chunk_start_lcn + ((uint64_t)b << 3);
        uint8_t  bits = bitmap_bytes[b];
        unsigned bit;

        if (base_lcn >= sc->total_clusters) break;
        if (sc->limit_lbas != 0ULL && sc->queued_lbas >= sc->limit_lbas) break;
        if (base_lcn + 8ULL <= sc->next_min_lcn) continue;

        /* Fast path: all 8 clusters allocated */
        if (bits == 0xFFu) {
            if (sc->run_nlb > 0u && base_lcn >= sc->next_min_lcn) {
                int rc = emit_fn(emit_ctx, sc->run_slba, sc->run_nlb);
                sc->run_nlb = 0u;
                if (rc != 0) return rc;
            }
            if (base_lcn + 8ULL > sc->next_min_lcn) {
                sc->next_min_lcn = base_lcn + 8ULL;
            }
            continue;
        }

        /* Fast path: all 8 clusters free, interior, not hitting anchor or limit */
        if (bits == 0x00u &&
            base_lcn >= sc->next_min_lcn &&
            base_lcn + 8ULL <= sc->total_clusters &&
            (sc->anchor_lcn < base_lcn || sc->anchor_lcn >= base_lcn + 8ULL) &&
            (sc->limit_lbas == 0ULL || (sc->limit_lbas - sc->queued_lbas) >= (uint64_t)(lpc << 3))) {
            int rc = nt_bitmap_scanner_append_free(sc, base_lcn, 8u, emit_fn, emit_ctx);
            sc->next_min_lcn = base_lcn + 8ULL;
            if (rc != 0) return rc;
            continue;
        }

        for (bit = 0u; bit < 8u; bit++) {
            uint64_t lcn = base_lcn + (uint64_t)bit;
            int is_free;

            if (lcn < sc->next_min_lcn) continue;
            if (lcn >= sc->total_clusters) break;
            if (sc->limit_lbas != 0ULL && (sc->limit_lbas - sc->queued_lbas) < (uint64_t)lpc) {
                sc->next_min_lcn = lcn;
                return 0;
            }

            is_free = (((bits & (1u << bit)) == 0u) && (lcn != sc->anchor_lcn)) ? 1 : 0;
            if (is_free) {
                int rc = nt_bitmap_scanner_append_free(sc, lcn, 1u, emit_fn, emit_ctx);
                if (rc != 0) return rc;
            } else if (sc->run_nlb > 0u) {
                int rc = emit_fn(emit_ctx, sc->run_slba, sc->run_nlb);
                sc->run_nlb = 0u;
                if (rc != 0) return rc;
            }
            sc->next_min_lcn = lcn + 1ULL;
        }
    }
    return 0;
}

static __inline int nt_bitmap_scanner_finish(
    nt_bitmap_scanner_t *sc,
    fat_trim_emit_fn emit_fn,
    void *emit_ctx)
{
    if (!sc || !emit_fn) return -1;
    if (sc->run_nlb > 0u) {
        uint32_t nlb = sc->run_nlb;
        sc->run_nlb = 0u;
        return emit_fn(emit_ctx, sc->run_slba, nlb);
    }
    return 0;
}

#endif /* REBIOS_FAT_TRIM_H */
