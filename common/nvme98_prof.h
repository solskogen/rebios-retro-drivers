/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nvme98_prof.h - Shared Win98/Me Ring-0 <-> User-mode NVMe Diagnostic Snapshot
 *
 * Kept <= 252 bytes so it transfers in a single 6-byte SCSI INQUIRY CDB
 * (1-byte Allocation Length field <= 255).
 */
#ifndef REBIOS_NVME98_PROF_H
#define REBIOS_NVME98_PROF_H

#include <stdint.h>

#define NVME98_PROF_MAGIC       0x3839564Eu /* "NV98" */
#define NVME98_PROF_VERSION     5u
#define NVME98_PROF_TRACE_LEN   2u

#pragma pack(push, 1)
typedef struct nvme98_prof {
    uint32_t magic;
    uint32_t version;
    uint32_t prefetch_pages;
    uint16_t alloc_source;       /* 1 = _PageAllocate, 2 = _HeapAllocate */
    uint16_t lba_shift;
    uint16_t fast_map_ok;        /* 1 = FastMapPte self-test passed */
    uint16_t fast_map_step;      /* diagnostic step reached in FastMap init */
    uint32_t max_xfer_bytes;

    uint16_t nvme_vid;
    uint16_t nvme_did;
    uint16_t pcie_lnksta;        /* bits 3:0 = speed (Gen1/2/3), bits 9:4 = width */
    uint16_t pcie_devctl;        /* bits 7:5 = MPS, bits 14:12 = MRRS */
    uint32_t nvme_power_info;    /* bits 7:0 = PS, 15:8 = NPSS, bit 16 = APSTA, bit 17 = VWC */
    uint16_t iocq_wb;            /* 1 = IOCQ mapped Write-Back cacheable */
    uint16_t smart_temp_k;       /* SMART Composite Temperature in Kelvin */
    uint8_t  smart_valid;        /* 1 = SMART/Health log 0x02 read ok */
    uint8_t  smart_warn;         /* SMART Critical Warning bits */
    uint8_t  smart_avail_spare;  /* SMART Available Spare (%) */
    uint8_t  smart_pct_used;     /* SMART Percentage Used (%) */
    uint32_t smart_written_gib;  /* SMART Data Units Written in GiB */
    uint32_t rp_info;            /* bits 15:0 = Root Port DID, bits 31:16 = RP DEVCTL */
    char     model[12];          /* ASCII controller model prefix */

    uint32_t read_srbs;
    uint32_t read_sectors;
    uint32_t read_min_blks;
    uint32_t read_max_blks;
    uint32_t read_pf_hits;
    uint32_t read_pf_partial;
    uint32_t read_pf_refills;
    uint32_t read_async_launches;
    uint32_t read_async_ready;
    uint32_t read_zero_copy;
    uint32_t read_bounce;
    uint32_t read_fast_copy;
    uint32_t read_slow_copy;

    uint32_t write_srbs;
    uint32_t write_sectors;
    uint32_t write_min_blks;
    uint32_t write_max_blks;
    uint32_t write_zero_copy;
    uint32_t write_bounce;

    /* RDTSC cycle accumulators shifted right by 10 (1 unit = 1024 CPU cycles) */
    uint32_t tsc_read_total_k;
    uint32_t tsc_read_pf_io_k;
    uint32_t tsc_read_zc_io_k;
    uint32_t tsc_read_copy_k;
    uint32_t tsc_write_total_k;

    /* On-demand 16 MiB contiguous Ring-0 NVMe Read micro-benchmark (tsc >> 10) */
    uint32_t raw_probe_lba;
    uint32_t raw_unmap_qd16_tsc_k;
    uint32_t raw_qd1_tsc_k;
    uint32_t raw_qd4_tsc_k;
    uint32_t raw_qd16_tsc_k;

    /* Buckets: [0]<=4K, [1]<=8K, [2]<=16K, [3]<=32K, [4]<=64K, [5]>64K */
    uint32_t hist_read[6];
    uint32_t hist_write[6];

    uint32_t flush_count;
    uint32_t trace_idx;
    uint32_t trace_lba[NVME98_PROF_TRACE_LEN];
    uint16_t trace_blks[NVME98_PROF_TRACE_LEN];
    uint16_t trace_kind[NVME98_PROF_TRACE_LEN]; /* 1=hit, 2=part, 3=refill, 4=zc, 5=bnc */
} nvme98_prof_t;
#pragma pack(pop)

typedef char nvme98_prof_size_check[(sizeof(nvme98_prof_t) <= 252u) ? 1 : -1];

#endif /* REBIOS_NVME98_PROF_H */
