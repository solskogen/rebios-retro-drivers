/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nt_trim.h - Consolidated User-Mode Zero-Write NTFS & FAT16/FAT32 NVMe TRIM Engine
 *
 * Shared across:
 *   - installer/instnt4.c          (Windows NT 4.0 x86)
 *   - installer/inst2k.c           (Windows 2000 SP4 & Windows XP x86)
 *   - installer/inst2k.c -DWINXP64 (Windows XP Professional x64 Edition AMD64)
 *
 * Architecture & Safety Invariants:
 *   1. Zero-CRT, zero floating-point, zero 64-bit division/modulo (i686 -nostdlib safe),
 *      importing ONLY Win32 base APIs present in Windows NT 4.0 SP0+ (kernel32 + user32).
 *   2. Ring-0 Anchor Correlation: writes a 4 KiB unbuffered anchor (<drv>:\NVTRM_ID.TMP)
 *      carrying a single-use hardware nonce from IOCTL_SCSI_MINIPORT ("NVME2KTR", 0x5501)
 *      so Ring-0 measures the exact physical NVMe LBA directly on flash (0x5503).
 *   3. Dual Geometry Cross-Check: cross-verifies FSCTL_GET_RETRIEVAL_POINTERS against
 *      IOCTL_DISK_GET_PARTITION_INFO(_EX) (automatically rejecting non-linear spanned/striped
 *      dynamic volumes) and requires Ring-0 IEEE CRC-32 verification of physical VBR sector 0
 *      before Ring-0 issues a session token (0x3B55).
 *   4. Supports NTFS, FAT32, and FAT16 via streaming FSCTL_GET_VOLUME_BITMAP (256 KiB chunks,
 *      253 ranges per NVMe DSM Deallocate command), with automatic raw-FAT1/FAT2 fallback
 *      if FSCTL_GET_VOLUME_BITMAP is unavailable on NT 4.0 FASTFAT, and automatic flush+retry
 *      on concurrent disk writes (NVME98_TRIM_ST_WRITE_RACE).
 */
#ifndef REBIOS_NT_TRIM_H
#define REBIOS_NT_TRIM_H

#include <windows.h>
#include <stddef.h>
#include <stdint.h>
#include "cli_parse.h"
#include "fat_trim.h"

#ifndef IOCTL_SCSI_MINIPORT
#define IOCTL_SCSI_MINIPORT                 0x0004D008u
#endif
#ifndef IOCTL_DISK_GET_PARTITION_INFO
#define IOCTL_DISK_GET_PARTITION_INFO       0x00074004u
#endif
#ifndef IOCTL_DISK_GET_PARTITION_INFO_EX
#define IOCTL_DISK_GET_PARTITION_INFO_EX    0x00070048u
#endif
#ifndef FSCTL_GET_VOLUME_BITMAP
#define FSCTL_GET_VOLUME_BITMAP             0x0009006Fu
#endif
#ifndef FSCTL_GET_RETRIEVAL_POINTERS
#define FSCTL_GET_RETRIEVAL_POINTERS        0x00090073u
#endif
#ifndef INVALID_SET_FILE_POINTER
#define INVALID_SET_FILE_POINTER            ((DWORD)0xFFFFFFFFu)
#endif

#define NT_TRIM_MAX_MINIPORTS               8u
#define NT_TRIM_BITMAP_BUF_BYTES            (262144u + 64u) /* 256 KiB bitmap = 2,097,152 clusters/call */
#define NT_TRIM_FAT_WIN_BYTES               65536u
#define NT_TRIM_IOCTL_MAX_BYTES             (28u + sizeof(nvme98_dsm_batch_t))

#pragma pack(push, 1)
typedef struct nt_srb_io_ctl {
    uint32_t HeaderLength;
    uint8_t  Signature[8];
    uint32_t Timeout;
    uint32_t ControlCode;
    uint32_t ReturnCode;
    uint32_t Length;
} nt_srb_io_ctl_t;
#pragma pack(pop)

typedef struct nt_retrieval_ptrs_buf {
    uint32_t ExtentCount;
    uint32_t Pad0;
    uint64_t StartingVcn;
    uint64_t NextVcn0;
    uint64_t Lcn0;
} nt_retrieval_ptrs_buf_t;

typedef struct nt_part_info_legacy {
    uint64_t StartingOffset;
    uint64_t PartitionLength;
    uint32_t HiddenSectors;
    uint32_t PartitionNumber;
    uint8_t  PartitionType;
    uint8_t  BootIndicator;
    uint8_t  RecognizedPartition;
    uint8_t  RewritePartition;
    uint32_t PadTail;
} nt_part_info_legacy_t;

typedef char nt_trim_srb_hdr_chk[(sizeof(nt_srb_io_ctl_t) == 28u) ? 1 : -1];
typedef char nt_trim_ret_ptrs_chk[(sizeof(nt_retrieval_ptrs_buf_t) == 32u) ? 1 : -1];
typedef char nt_trim_part_info_chk[(sizeof(nt_part_info_legacy_t) == 32u) ? 1 : -1];

typedef void (*nt_trim_log_fn)(const char *line);
typedef void (*nt_trim_status_fn)(const char *status);
typedef void (*nt_trim_pump_fn)(void);

typedef struct nt_trim_callbacks {
    HWND              hWnd;
    BOOL              silent;
    const char       *title;
    const char       *winDir;
    const char       *drvSysName; /* "nvment4.sys" or "nvme2k.sys" */
    nt_trim_log_fn    logLine;
    nt_trim_status_fn setStatus;
    nt_trim_pump_fn   pumpMsgs;
} nt_trim_callbacks_t;

typedef struct nt_trim_batch_ctx {
    HANDLE               hScsi;
    uint32_t             sessionNonce;
    uint32_t             expectedWriteGen;
    uint64_t             partBaseLba;
    uint64_t             dataStartLba;
    uint64_t             highWaterSlba;
    uint32_t             lastStatus;
    uint32_t             dsmCmds;
    uint32_t             extentsTrimmed;
    uint64_t             trimmedLbas;
    uint8_t             *ioctlBuf;
    nt_trim_pump_fn      pumpMsgs;
    nvme98_dsm_batch_t   batch;
} nt_trim_batch_ctx_t;

/* Shared static state so stack frames remain tiny across x86 & x64 */
static nt_trim_batch_ctx_t g_NtTrimCtx;
static uint8_t             g_NtTrimIoctlBuf[NT_TRIM_IOCTL_MAX_BYTES];

/* ---- Freestanding formatting helpers (zero 64-bit division) ------------- */

static char nt_trim_upper(char c) {
    if (c >= 'a' && c <= 'z') return (char)(c - ('a' - 'A'));
    return c;
}

static size_t nt_trim_slen(const char *s) {
    size_t n = 0u;
    while (s && s[n]) n++;
    return n;
}

static void nt_trim_scopy(char *dst, size_t cap, const char *src) {
    size_t i = 0u;
    if (cap == 0u) return;
    if (src) {
        while (i + 1u < cap && src[i]) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static void nt_trim_scat(char *dst, size_t cap, const char *src) {
    size_t n = nt_trim_slen(dst);
    if (n < cap) {
        nt_trim_scopy(dst + n, cap - n, src);
    }
}

static void nt_trim_u32_dec(uint32_t v, char *dst, size_t cap) {
    char tmp[16];
    unsigned n = 0u;
    size_t i = 0u;
    if (cap == 0u) return;
    if (v == 0u) {
        nt_trim_scopy(dst, cap, "0");
        return;
    }
    while (v != 0u && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0u && i + 1u < cap) {
        dst[i++] = tmp[--n];
    }
    dst[i] = '\0';
}

static void nt_trim_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static BOOL nt_trim_parse_switch(
    const char *tok,
    BOOL *outRunTrim,
    char *outDrive,
    uint32_t *outMib)
{
    const char *rest = NULL;
    if (cli_match_switch(tok, "TRIM") || cli_match_switch(tok, "NVMETRIM")) {
        *outRunTrim = TRUE;
        *outMib = 0u;
        return TRUE;
    }
    if (cli_match_switch_val(tok, "TRIM", &rest) ||
        cli_match_switch_val(tok, "NVMETRIM", &rest)) {
        *outRunTrim = TRUE;
        *outMib = 0u;
        if (rest &&
            ((rest[0] >= 'A' && rest[0] <= 'Z') || (rest[0] >= 'a' && rest[0] <= 'z')) &&
            (rest[1] == '\0' || (rest[1] == ':' && rest[2] == '\0'))) {
            *outDrive = nt_trim_upper(rest[0]);
        } else if (rest && rest[0] >= '0' && rest[0] <= '9') {
            uint32_t v = 0u;
            const char *q = rest;
            while (*q >= '0' && *q <= '9') {
                v = v * 10u + (uint32_t)(*q - '0');
                if (v > 2097152u) v = 2097152u;
                q++;
            }
            *outMib = v;
        }
        return TRUE;
    }
    return FALSE;
}

/* ---- Ring-0 IOCTL_SCSI_MINIPORT ("NVME2KTR") Transport ------------------ */

static BOOL nt_trim_miniport_call(
    HANDLE hScsi,
    uint32_t controlCode,
    const void *inPayload,
    uint32_t payloadLen,
    uint32_t *outStatus,
    uint32_t *outVal,
    uint32_t *outLba32)
{
    static const uint8_t kSig[8] = { 'N','V','M','E','2','K','T','R' };
    nt_srb_io_ctl_t *hdr = (nt_srb_io_ctl_t *)(void *)g_NtTrimIoctlBuf;
    uint8_t *pay = g_NtTrimIoctlBuf + sizeof(nt_srb_io_ctl_t);
    uint32_t sendPayLen = (payloadLen < 16u) ? 16u : payloadLen;
    DWORD totalBytes = (DWORD)(sizeof(nt_srb_io_ctl_t) + sendPayLen);
    DWORD bytesRet = 0u;
    uint32_t k;

    if (outStatus) *outStatus = NVME98_TRIM_ST_NONE;
    if (outVal)    *outVal    = 0u;
    if (outLba32)  *outLba32  = 0u;
    if (hScsi == INVALID_HANDLE_VALUE || totalBytes > sizeof(g_NtTrimIoctlBuf)) {
        return FALSE;
    }

    memset(g_NtTrimIoctlBuf, 0, totalBytes);
    hdr->HeaderLength = (uint32_t)sizeof(nt_srb_io_ctl_t);
    for (k = 0u; k < 8u; k++) hdr->Signature[k] = kSig[k];
    hdr->Timeout     = 15u;
    hdr->ControlCode = controlCode;
    hdr->ReturnCode  = 0u;
    hdr->Length      = sendPayLen;

    if (inPayload && payloadLen > 0u) {
        memcpy(pay, inPayload, payloadLen);
    }

    if (!DeviceIoControl(hScsi, IOCTL_SCSI_MINIPORT,
                         g_NtTrimIoctlBuf, totalBytes,
                         g_NtTrimIoctlBuf, totalBytes,
                         &bytesRet, NULL)) {
        return FALSE;
    }
    if ((hdr->ReturnCode != 0u && hdr->ReturnCode != 1u /* SRB_STATUS_SUCCESS */) ||
        fat_trim_rd32(pay + 0u) != NVME98_PROF_MAGIC) {
        return FALSE;
    }

    if (outStatus) *outStatus = fat_trim_rd32(pay + 4u);
    if (outVal)    *outVal    = fat_trim_rd32(pay + 8u);
    if (outLba32)  *outLba32  = fat_trim_rd32(pay + 12u);
    return TRUE;
}

static int nt_trim_flush_batch(nt_trim_batch_ctx_t *ctx) {
    uint32_t count = ctx->batch.range_count;
    uint32_t payLen, st = 0u, val = 0u, aux = 0u;
    uint64_t endSlba;

    if (count == 0u) return 0;

    ctx->batch.magic              = NVME98_DSM_BATCH_MAGIC;
    ctx->batch.session_nonce      = ctx->sessionNonce;
    ctx->batch.expected_write_gen = ctx->expectedWriteGen;
    ctx->batch.part_base_lba      = ctx->partBaseLba;
    ctx->batch.data_start_lba     = ctx->dataStartLba;
    payLen = 32u + count * 16u;

    if (!nt_trim_miniport_call(ctx->hScsi, 0x00003B56u, &ctx->batch, payLen, &st, &val, &aux)) {
        ctx->lastStatus = NVME98_TRIM_ST_IO_ERR;
        return -1;
    }
    ctx->lastStatus = st;
    if (st != NVME98_TRIM_ST_OK) {
        if (st == NVME98_TRIM_ST_WRITE_RACE) {
            ctx->expectedWriteGen = aux;
        }
        return -1;
    }

    endSlba = ctx->batch.ranges[count - 1u].slba +
              (uint64_t)ctx->batch.ranges[count - 1u].nlb;
    if (endSlba > ctx->highWaterSlba) {
        ctx->highWaterSlba = endSlba;
    }
    ctx->dsmCmds++;
    ctx->extentsTrimmed += count;
    ctx->trimmedLbas += (uint64_t)val;
    ctx->expectedWriteGen = aux;
    ctx->batch.range_count = 0u;

    if (ctx->pumpMsgs && (ctx->dsmCmds & 7u) == 0u) {
        ctx->pumpMsgs();
    }
    return 0;
}

static int nt_trim_emit_cb(void *opaque, uint64_t slba, uint32_t nlb) {
    nt_trim_batch_ctx_t *ctx = (nt_trim_batch_ctx_t *)opaque;
    uint32_t idx;

    if (nlb == 0u) return 0;
    if (slba + (uint64_t)nlb <= ctx->highWaterSlba) {
        return 0;
    }
    if (slba < ctx->highWaterSlba) {
        uint32_t trimAlready = (uint32_t)(ctx->highWaterSlba - slba);
        slba += (uint64_t)trimAlready;
        nlb  -= trimAlready;
    }

    idx = ctx->batch.range_count;
    ctx->batch.ranges[idx].cattr = 0u;
    ctx->batch.ranges[idx].nlb   = nlb;
    ctx->batch.ranges[idx].slba  = slba;
    ctx->batch.range_count = idx + 1u;

    if (ctx->batch.range_count >= NVME98_DSM_BATCH_MAX_RANGES) {
        return nt_trim_flush_batch(ctx);
    }
    return 0;
}

/* ---- Stale temp cleanup & volume helpers -------------------------------- */

static void nt_trim_sweep_stale_files(char drvLetter) {
    char pat[16];
    char full[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE hFind;

    pat[0] = drvLetter; pat[1] = ':'; pat[2] = '\\';
    pat[3] = '\0';
    nt_trim_scat(pat, sizeof(pat), "NVTRM*.TMP");

    memset(&fd, 0, sizeof(fd));
    hFind = FindFirstFileA(pat, &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
            full[0] = drvLetter; full[1] = ':'; full[2] = '\\'; full[3] = '\0';
            nt_trim_scat(full, sizeof(full), fd.cFileName);
            SetFileAttributesA(full, FILE_ATTRIBUTE_NORMAL);
            (void)DeleteFileA(full);
        }
    } while (FindNextFileA(hFind, &fd));
    FindClose(hFind);
}

static BOOL nt_trim_seek_read(HANDLE hFile, uint64_t byteOff, void *buf, uint32_t len) {
    LONG lo = (LONG)(uint32_t)(byteOff & 0xFFFFFFFFULL);
    LONG hi = (LONG)(uint32_t)(byteOff >> 32);
    DWORD rd = 0u;
    DWORD pos = SetFilePointer(hFile, lo, &hi, FILE_BEGIN);
    if (pos == INVALID_SET_FILE_POINTER && GetLastError() != NO_ERROR) {
        return FALSE;
    }
    return (ReadFile(hFile, buf, len, &rd, NULL) && rd == len) ? TRUE : FALSE;
}

static BOOL nt_trim_query_part_offset(HANDLE hVol, uint64_t *outStartBytes) {
    nt_part_info_legacy_t pinfo;
    uint8_t pinfoEx[160];
    DWORD bytesRet = 0u;

    memset(&pinfo, 0, sizeof(pinfo));
    if (DeviceIoControl(hVol, IOCTL_DISK_GET_PARTITION_INFO,
                        NULL, 0u, &pinfo, sizeof(pinfo), &bytesRet, NULL) &&
        bytesRet >= 16u && pinfo.StartingOffset != 0ULL) {
        *outStartBytes = pinfo.StartingOffset;
        return TRUE;
    }

    /* Fallback for GPT volumes on Windows XP / XP x64 */
    memset(pinfoEx, 0, sizeof(pinfoEx));
    bytesRet = 0u;
    if (DeviceIoControl(hVol, IOCTL_DISK_GET_PARTITION_INFO_EX,
                        NULL, 0u, pinfoEx, sizeof(pinfoEx), &bytesRet, NULL) &&
        bytesRet >= 24u) {
        uint64_t startOff = fat_trim_rd64(pinfoEx + 8u);
        if (startOff != 0ULL) {
            *outStartBytes = startOff;
            return TRUE;
        }
    }
    return FALSE;
}

static BOOL nt_trim_query_anchor_lcn(HANDLE hAnchor, uint64_t *outLcn) {
    uint64_t startVcn = 0ULL;
    nt_retrieval_ptrs_buf_t ret;
    DWORD bytesRet = 0u;

    memset(&ret, 0, sizeof(ret));
    if (!DeviceIoControl(hAnchor, FSCTL_GET_RETRIEVAL_POINTERS,
                         &startVcn, sizeof(startVcn),
                         &ret, sizeof(ret), &bytesRet, NULL) &&
        GetLastError() != ERROR_MORE_DATA) {
        return FALSE;
    }
    if (bytesRet < sizeof(ret) || ret.ExtentCount == 0u ||
        ret.Lcn0 == 0xFFFFFFFFFFFFFFFFULL) {
        return FALSE;
    }
    *outLcn = ret.Lcn0;
    return TRUE;
}

/* Raw FAT16/FAT32 table fallback for NT 4.0 FASTFAT if FSCTL_GET_VOLUME_BITMAP is unsupported */
static int nt_trim_scan_raw_fat_volume(
    HANDLE hVol,
    BOOL hVolCanFlush,
    const fat_bpb_info_t *bpb,
    uint64_t partBaseLba,
    uint8_t lbaShift,
    uint32_t anchorCluster,
    uint64_t limitLbas,
    uint8_t *workBuf,
    uint64_t *outFreeClusters)
{
    uint8_t *fat1Buf = workBuf;
    uint8_t *fat2Buf = workBuf + NT_TRIM_FAT_WIN_BYTES;
    BOOL useMirror = (bpb->mirror_fats != 0u && bpb->num_fats >= 2u) ? TRUE : FALSE;
    uint64_t fatTotalBytes = (uint64_t)bpb->fat_sz_secs << bpb->bps_shift;
    uint64_t fat1BaseBytes, fat2BaseBytes = 0ULL;
    uint32_t entryShift = bpb->is_fat32 ? 2u : 1u;
    unsigned stalledRetries = 0u;

    (void)hVolCanFlush;
    if (useMirror) {
        fat1BaseBytes = (uint64_t)bpb->rsvd_sec_cnt << bpb->bps_shift;
        fat2BaseBytes = ((uint64_t)bpb->rsvd_sec_cnt + (uint64_t)bpb->fat_sz_secs) << bpb->bps_shift;
    } else {
        fat1BaseBytes = ((uint64_t)bpb->rsvd_sec_cnt +
                         (uint64_t)bpb->active_fat * (uint64_t)bpb->fat_sz_secs) << bpb->bps_shift;
    }

    while (stalledRetries < 32u) {
        fat_trim_scanner_t sc;
        uint64_t prevHighWater = g_NtTrimCtx.highWaterSlba;
        uint64_t offBytes = 0ULL;
        int rc = 0;

        g_NtTrimCtx.batch.range_count = 0u;
        g_NtTrimCtx.lastStatus = NVME98_TRIM_ST_OK;

        if (!fat_trim_scanner_init(&sc, bpb, partBaseLba, lbaShift, anchorCluster, limitLbas)) {
            return -1;
        }
        if (g_NtTrimCtx.highWaterSlba > g_NtTrimCtx.dataStartLba) {
            uint64_t skipLbas = g_NtTrimCtx.highWaterSlba - g_NtTrimCtx.dataStartLba;
            uint8_t spcLbaShift = (uint8_t)((bpb->bps_shift + bpb->spc_shift) - lbaShift);
            uint64_t resumeClus = 2ULL + (skipLbas >> spcLbaShift);
            uint64_t resumeOff = (resumeClus << entryShift) & ~(uint64_t)(NT_TRIM_FAT_WIN_BYTES - 1u);
            if (resumeOff < fatTotalBytes) {
                offBytes = resumeOff;
            }
        }

        while (offBytes < fatTotalBytes) {
            uint64_t rem = fatTotalBytes - offBytes;
            uint32_t winBytes = (rem > (uint64_t)NT_TRIM_FAT_WIN_BYTES)
                                ? NT_TRIM_FAT_WIN_BYTES : (uint32_t)rem;
            uint32_t alignMask = (uint32_t)bpb->bytes_per_sec - 1u;
            uint32_t ioBytes = (winBytes + alignMask) & ~alignMask;
            uint32_t firstClus = (uint32_t)(offBytes >> entryShift);

            if (!nt_trim_seek_read(hVol, fat1BaseBytes + offBytes, fat1Buf, ioBytes)) {
                return -2;
            }
            if (useMirror && !nt_trim_seek_read(hVol, fat2BaseBytes + offBytes, fat2Buf, ioBytes)) {
                return -2;
            }
            rc = fat_trim_scanner_feed_window(
                &sc, bpb, firstClus, fat1Buf, useMirror ? fat2Buf : NULL,
                winBytes, nt_trim_emit_cb, &g_NtTrimCtx);
            if (rc != 0) break;
            if (limitLbas != 0ULL && sc.queued_lbas >= limitLbas) break;
            offBytes += (uint64_t)winBytes;
        }

        if (rc == 0) {
            rc = fat_trim_scanner_finish(&sc, nt_trim_emit_cb, &g_NtTrimCtx);
        }
        if (rc == 0 && g_NtTrimCtx.batch.range_count > 0u) {
            rc = nt_trim_flush_batch(&g_NtTrimCtx);
        }
        if (rc == 0) {
            *outFreeClusters = (uint64_t)sc.free_clusters;
            return 0;
        }

        if (g_NtTrimCtx.lastStatus == NVME98_TRIM_ST_WRITE_RACE) {
            uint32_t st5 = 0u, val5 = 0u, gen5 = 0u;
            if (g_NtTrimCtx.highWaterSlba > prevHighWater) {
                stalledRetries = 0u;
            } else {
                stalledRetries++;
                Sleep(25u);
            }
            if (nt_trim_miniport_call(g_NtTrimCtx.hScsi, 0x00005505u, NULL, 16u, &st5, &val5, &gen5) &&
                st5 == NVME98_TRIM_ST_OK) {
                g_NtTrimCtx.expectedWriteGen = gen5;
                continue;
            }
        }
        return -3;
    }
    return -3;
}

/*
 * Trim a single drive letter against the discovered list of active NVMe miniports.
 * Returns:
 *    1  Volume is backed by our NVMe driver and was trimmed successfully
 *    0  Volume is NOT backed by our NVMe driver (e.g. eMMC/SATA/IDE) -> caller may skip
 *   -1  Error occurred while trimming an NVMe volume (logged via cb->logLine)
 */
static int nt_trim_process_volume(
    const nt_trim_callbacks_t *cb,
    char drvLetter,
    const HANDLE *scsiHandles,
    const uint8_t *scsiShifts,
    uint32_t scsiCount,
    uint32_t limitMib,
    uint8_t *page4k,
    uint8_t *bmpBuf,
    char *outFsLabel,
    size_t outFsCap,
    uint64_t *ioTotalTrimmedMib,
    uint64_t *ioTotalFreeClusters,
    uint32_t *ioTotalExtents,
    uint32_t *ioTotalDsmCmds)
{
    static const uint8_t kAnchorSig[12] = {
        'N','V','9','8','A','N','C','H','O','R','!','!'
    };
    char anchorPath[24];
    char volPath[16];
    char line[256];
    char numA[20], numB[20], numC[20];
    HANDLE hAnchor = INVALID_HANDLE_VALUE;
    HANDLE hVol = INVALID_HANDLE_VALUE;
    HANDLE hMatchedScsi = INVALID_HANDLE_VALUE;
    BOOL hVolCanFlush = FALSE;
    uint8_t lbaShift = 9u;
    uint32_t anchorNonce = 0u;
    uint64_t anchorPhysLba = 0ULL;
    uint32_t c;

    nt_trim_sweep_stale_files(drvLetter);

    anchorPath[0] = drvLetter; anchorPath[1] = ':'; anchorPath[2] = '\\'; anchorPath[3] = '\0';
    nt_trim_scat(anchorPath, sizeof(anchorPath), "NVTRM_ID.TMP");

    hAnchor = CreateFileA(anchorPath,
                          GENERIC_READ | GENERIC_WRITE,
                          FILE_SHARE_READ,
                          NULL,
                          CREATE_ALWAYS,
                          FILE_ATTRIBUTE_HIDDEN |
                          FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH,
                          NULL);
    if (hAnchor == INVALID_HANDLE_VALUE) {
        return 0;
    }

    /* Pre-allocate and flush 4 KiB cluster(s) BEFORE arming Ring-0 write capture so
     * NTFS $MFT/$Bitmap/$LogFile metadata writes finish prior to 0x5501..0x5503. */
    {
        DWORD wr0 = 0u;
        LONG zeroHi0 = 0;
        memset(page4k, 0, 4096u);
        (void)SetFilePointer(hAnchor, 0, &zeroHi0, FILE_BEGIN);
        if (!WriteFile(hAnchor, page4k, 4096u, &wr0, NULL) || wr0 != 4096u) {
            CloseHandle(hAnchor);
            SetFileAttributesA(anchorPath, FILE_ATTRIBUTE_NORMAL);
            (void)DeleteFileA(anchorPath);
            return 0;
        }
        (void)FlushFileBuffers(hAnchor);
    }

    /* Probe each NVMe miniport to see if <drv>: resides on it */
    for (c = 0u; c < scsiCount; c++) {
        uint32_t st = 0u, nonce = 0u, aux = 0u, hi32 = 0u, lo32 = 0u;
        DWORD wr = 0u;
        LONG zeroHi = 0;

        if (!nt_trim_miniport_call(scsiHandles[c], 0x00005501u, NULL, 16u, &st, &nonce, &aux) ||
            st != NVME98_TRIM_ST_OK || nonce == 0u) {
            continue;
        }

        memset(page4k, 0, 4096u);
        memcpy(page4k, kAnchorSig, 12u);
        nt_trim_wr32(page4k + 12u, nonce);
        nt_trim_wr32(page4k + 16u, (uint32_t)drvLetter);

        (void)SetFilePointer(hAnchor, 0, &zeroHi, FILE_BEGIN);
        if (!WriteFile(hAnchor, page4k, 4096u, &wr, NULL) || wr != 4096u) {
            (void)nt_trim_miniport_call(scsiHandles[c], 0x00005500u, NULL, 16u, NULL, NULL, NULL);
            break;
        }
        (void)FlushFileBuffers(hAnchor);

        if (nt_trim_miniport_call(scsiHandles[c], 0x00005503u, NULL, 16u, &st, &hi32, &lo32) &&
            st == NVME98_TRIM_ST_OK) {
            hMatchedScsi  = scsiHandles[c];
            lbaShift      = (scsiShifts[c] >= 9u && scsiShifts[c] <= 12u) ? scsiShifts[c] : 9u;
            anchorNonce   = nonce;
            anchorPhysLba = ((uint64_t)hi32 << 32) | (uint64_t)lo32;
            break;
        }
        (void)nt_trim_miniport_call(scsiHandles[c], 0x00005500u, NULL, 16u, NULL, NULL, NULL);
    }

    if (hMatchedScsi == INVALID_HANDLE_VALUE) {
        CloseHandle(hAnchor);
        SetFileAttributesA(anchorPath, FILE_ATTRIBUTE_NORMAL);
        (void)DeleteFileA(anchorPath);
        return 0; /* Drive is not on NVMe */
    }

    /* Open volume \\.\<drv>: and flush filesystem metadata ($Bitmap / FAT) */
    volPath[0] = '\\'; volPath[1] = '\\'; volPath[2] = '.'; volPath[3] = '\\';
    volPath[4] = drvLetter; volPath[5] = ':'; volPath[6] = '\0';

    hVol = CreateFileA(volPath,
                       GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE,
                       NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hVol != INVALID_HANDLE_VALUE) {
        hVolCanFlush = TRUE;
        (void)FlushFileBuffers(hVol);
    } else {
        hVol = CreateFileA(volPath,
                           GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    }

    if (hVol == INVALID_HANDLE_VALUE) {
        if (cb->logLine) {
            cb->logLine("  [FAIL] Could not open raw volume handle (Administrator rights required).");
        }
        (void)nt_trim_miniport_call(hMatchedScsi, 0x00005500u, NULL, 16u, NULL, NULL, NULL);
        CloseHandle(hAnchor);
        SetFileAttributesA(anchorPath, FILE_ATTRIBUTE_NORMAL);
        (void)DeleteFileA(anchorPath);
        return -1;
    }

    /* Read VBR sector 0 (4 KiB read satisfies both 512e and 4Kn sector alignment) */
    memset(page4k, 0, 4096u);
    if (!nt_trim_seek_read(hVol, 0ULL, page4k, 4096u)) {
        if (cb->logLine) cb->logLine("  [FAIL] Failed reading Volume Boot Record (VBR).");
        CloseHandle(hVol);
        (void)nt_trim_miniport_call(hMatchedScsi, 0x00005500u, NULL, 16u, NULL, NULL, NULL);
        CloseHandle(hAnchor);
        SetFileAttributesA(anchorPath, FILE_ATTRIBUTE_NORMAL);
        (void)DeleteFileA(anchorPath);
        return -1;
    }

    {
        uint32_t vbrCrc32 = fat_trim_crc32(page4k, 512u);
        ntfs_bpb_info_t ntfsBpb;
        fat_bpb_info_t  fatBpb;
        BOOL isNtfs = FALSE;
        BOOL isFat  = FALSE;
        const char *fsName = "UNKNOWN";
        uint8_t clusByteShift = 12u;
        uint8_t spcLbaShift = 3u;
        uint32_t lbasPerClus = 8u;
        uint64_t firstDataLbas = 0ULL;
        uint64_t volTotalLbas = 0ULL;
        uint64_t bpbClusters = 0ULL;
        uint64_t minFreeLcn = 0ULL;
        uint64_t retAnchorLcn = 0ULL, diskPartStartBytes = 0ULL;
        BOOL haveRetPtrs = FALSE, havePartInfo = FALSE;
        uint64_t partBaseLba = 0ULL, lcn0PhysLba = 0ULL, dataStartLba = 0ULL, partEndLba = 0ULL;
        uint64_t anchorLcn = 0ULL;
        uint64_t limitLbas = (limitMib > 0u) ? (((uint64_t)limitMib << 20) >> lbaShift) : 0ULL;
        nvme98_dsm_session_init_t initPkt;
        uint32_t stInit = 0u, sessNonce = 0u, startWriteGen = 0u;
        uint64_t volFreeClusters = 0ULL;
        int scanRc = 0;

        if (fat_trim_parse_ntfs_bpb(page4k, 512u, &ntfsBpb)) {
            isNtfs        = TRUE;
            fsName        = "NTFS";
            clusByteShift = ntfsBpb.clus_byte_shift;
            volTotalLbas  = fat_trim_vol_sec_to_nvme_lba(ntfsBpb.total_secs, ntfsBpb.bps_shift, lbaShift);
            bpbClusters   = ntfsBpb.cluster_count;
            minFreeLcn    = 1ULL; /* Protect LCN 0 ($Boot) in both user-mode & Ring-0 bounds */
        } else if (fat_trim_parse_bpb(page4k, 512u, &fatBpb)) {
            isFat         = TRUE;
            fsName        = fatBpb.is_fat32 ? "FAT32" : "FAT16";
            clusByteShift = (uint8_t)(fatBpb.bps_shift + fatBpb.spc_shift);
            firstDataLbas = fat_trim_vol_sec_to_nvme_lba((uint64_t)fatBpb.first_data_sec, fatBpb.bps_shift, lbaShift);
            volTotalLbas  = fat_trim_vol_sec_to_nvme_lba((uint64_t)fatBpb.total_secs, fatBpb.bps_shift, lbaShift);
            bpbClusters   = (uint64_t)fatBpb.cluster_count;
            minFreeLcn    = 0ULL; /* LCN 0 on FAT is Cluster 2 (FirstDataSector) */
        }

        if ((!isNtfs && !isFat) || clusByteShift < lbaShift ||
            ((uint32_t)clusByteShift - (uint32_t)lbaShift) > 20u) {
            if (cb->logLine) {
                cb->logLine("  [SKIP] Unsupported filesystem on NVMe volume (requires NTFS, FAT32, or FAT16).");
            }
            CloseHandle(hVol);
            (void)nt_trim_miniport_call(hMatchedScsi, 0x00005500u, NULL, 16u, NULL, NULL, NULL);
            CloseHandle(hAnchor);
            SetFileAttributesA(anchorPath, FILE_ATTRIBUTE_NORMAL);
            (void)DeleteFileA(anchorPath);
            return -1;
        }

        spcLbaShift = (uint8_t)(clusByteShift - lbaShift);
        lbasPerClus = 1u << spcLbaShift;

        haveRetPtrs  = nt_trim_query_anchor_lcn(hAnchor, &retAnchorLcn);
        havePartInfo = nt_trim_query_part_offset(hVol, &diskPartStartBytes);

        if (haveRetPtrs) {
            uint64_t anchorOffLbas = retAnchorLcn << spcLbaShift;
            if (anchorPhysLba <= anchorOffLbas + firstDataLbas) {
                haveRetPtrs = FALSE;
            } else {
                lcn0PhysLba = anchorPhysLba - anchorOffLbas;
                partBaseLba = isNtfs ? lcn0PhysLba : (lcn0PhysLba - firstDataLbas);
                anchorLcn   = retAnchorLcn;
            }
        }

        if (havePartInfo) {
            uint64_t diskBaseLba = diskPartStartBytes >> lbaShift;
            uint64_t diskLcn0Lba = isNtfs ? diskBaseLba : (diskBaseLba + firstDataLbas);
            if (diskBaseLba == 0ULL || anchorPhysLba < diskLcn0Lba ||
                ((anchorPhysLba - diskLcn0Lba) & ((uint64_t)lbasPerClus - 1ULL)) != 0ULL) {
                if (cb->logLine) {
                    cb->logLine("  [FAIL] Non-linear or unaligned volume geometry (spanned/striped dynamic volume?).");
                }
                CloseHandle(hVol);
                (void)nt_trim_miniport_call(hMatchedScsi, 0x00005500u, NULL, 16u, NULL, NULL, NULL);
                CloseHandle(hAnchor);
                SetFileAttributesA(anchorPath, FILE_ATTRIBUTE_NORMAL);
                (void)DeleteFileA(anchorPath);
                return -1;
            }
            if (haveRetPtrs) {
                uint64_t diskAnchorLcn = (anchorPhysLba - diskLcn0Lba) >> spcLbaShift;
                if (partBaseLba != diskBaseLba || anchorLcn != diskAnchorLcn) {
                    if (cb->logLine) {
                        cb->logLine("  [FAIL] Retrieval-pointer LCN disagrees with physical partition offset; aborting TRIM.");
                    }
                    CloseHandle(hVol);
                    (void)nt_trim_miniport_call(hMatchedScsi, 0x00005500u, NULL, 16u, NULL, NULL, NULL);
                    CloseHandle(hAnchor);
                    SetFileAttributesA(anchorPath, FILE_ATTRIBUTE_NORMAL);
                    (void)DeleteFileA(anchorPath);
                    return -1;
                }
            } else {
                partBaseLba = diskBaseLba;
                lcn0PhysLba = diskLcn0Lba;
                anchorLcn   = (anchorPhysLba - diskLcn0Lba) >> spcLbaShift;
            }
        } else if (!haveRetPtrs) {
            if (cb->logLine) {
                cb->logLine("  [FAIL] Could not query volume LCN mapping or partition offset.");
            }
            CloseHandle(hVol);
            (void)nt_trim_miniport_call(hMatchedScsi, 0x00005500u, NULL, 16u, NULL, NULL, NULL);
            CloseHandle(hAnchor);
            SetFileAttributesA(anchorPath, FILE_ATTRIBUTE_NORMAL);
            (void)DeleteFileA(anchorPath);
            return -1;
        }

        dataStartLba = isNtfs ? (partBaseLba + (uint64_t)lbasPerClus) : lcn0PhysLba;
        partEndLba   = partBaseLba + volTotalLbas;

        memset(&initPkt, 0, sizeof(initPkt));
        initPkt.magic          = NVME98_DSM_INIT_MAGIC;
        initPkt.anchor_nonce   = anchorNonce;
        initPkt.vbr_crc32      = vbrCrc32;
        initPkt.part_base_lba  = partBaseLba;
        initPkt.data_start_lba = dataStartLba;
        initPkt.part_end_lba   = partEndLba;

        if (!nt_trim_miniport_call(hMatchedScsi, 0x00003B55u, &initPkt, sizeof(initPkt),
                                   &stInit, &sessNonce, &startWriteGen) ||
            stInit != NVME98_TRIM_ST_OK || sessNonce == 0u) {
            if (cb->logLine) {
                cb->logLine("  [FAIL] Ring-0 VBR CRC-32 / partition bounds verification rejected TRIM session.");
            }
            CloseHandle(hVol);
            (void)nt_trim_miniport_call(hMatchedScsi, 0x00005500u, NULL, 16u, NULL, NULL, NULL);
            CloseHandle(hAnchor);
            SetFileAttributesA(anchorPath, FILE_ATTRIBUTE_NORMAL);
            (void)DeleteFileA(anchorPath);
            return -1;
        }

        memset(&g_NtTrimCtx, 0, sizeof(g_NtTrimCtx));
        g_NtTrimCtx.hScsi            = hMatchedScsi;
        g_NtTrimCtx.sessionNonce     = sessNonce;
        g_NtTrimCtx.expectedWriteGen = startWriteGen;
        g_NtTrimCtx.partBaseLba      = partBaseLba;
        g_NtTrimCtx.dataStartLba     = dataStartLba;
        g_NtTrimCtx.highWaterSlba    = dataStartLba;
        g_NtTrimCtx.ioctlBuf         = g_NtTrimIoctlBuf;
        g_NtTrimCtx.pumpMsgs         = cb->pumpMsgs;

        /* Primary fast path: FSCTL_GET_VOLUME_BITMAP (NTFS + FAT16/FAT32) */
        {
            BOOL useRawFatFallback = FALSE;
            unsigned stalledRetries = 0u;

            while (stalledRetries < 32u) {
                nt_bitmap_scanner_t sc;
                BOOL scInited = FALSE;
                uint64_t prevHighWater = g_NtTrimCtx.highWaterSlba;
                uint64_t reqStartLcn = 0ULL;
                uint64_t totalClusters = bpbClusters;
                int rc = 0;

                g_NtTrimCtx.batch.range_count = 0u;
                g_NtTrimCtx.lastStatus = NVME98_TRIM_ST_OK;

                if (g_NtTrimCtx.highWaterSlba > lcn0PhysLba) {
                    reqStartLcn = (g_NtTrimCtx.highWaterSlba - lcn0PhysLba) >> spcLbaShift;
                }

                for (;;) {
                    DWORD bytesRet = 0u;
                    BOOL ok = DeviceIoControl(hVol, FSCTL_GET_VOLUME_BITMAP,
                                              &reqStartLcn, sizeof(reqStartLcn),
                                              bmpBuf, NT_TRIM_BITMAP_BUF_BYTES,
                                              &bytesRet, NULL);
                    DWORD err = ok ? ERROR_SUCCESS : GetLastError();
                    uint64_t chunkStartLcn, remClusters, fsTotal, nextReqLcn;
                    uint32_t dataBytes;

                    if (!ok && err != ERROR_MORE_DATA) {
                        if (isFat && stalledRetries == 0u && !scInited && g_NtTrimCtx.dsmCmds == 0u) {
                            useRawFatFallback = TRUE;
                        }
                        rc = -2;
                        break;
                    }
                    if (bytesRet <= 16u) {
                        if (!scInited && isFat && stalledRetries == 0u) {
                            useRawFatFallback = TRUE;
                        }
                        rc = scInited ? 0 : -2;
                        break;
                    }

                    chunkStartLcn = fat_trim_rd64(bmpBuf + 0u);
                    remClusters   = fat_trim_rd64(bmpBuf + 8u);
                    dataBytes     = (uint32_t)(bytesRet - 16u);
                    fsTotal       = chunkStartLcn + remClusters;

                    if (!scInited) {
                        if (fsTotal > 0ULL && fsTotal < totalClusters) {
                            totalClusters = fsTotal;
                        }
                        if (!nt_bitmap_scanner_init(&sc, lcn0PhysLba, totalClusters,
                                                    clusByteShift, lbaShift,
                                                    minFreeLcn, anchorLcn, limitLbas)) {
                            rc = -2;
                            break;
                        }
                        if (reqStartLcn > sc.next_min_lcn) {
                            sc.next_min_lcn = reqStartLcn;
                        }
                        scInited = TRUE;
                    }

                    rc = nt_bitmap_scanner_feed(&sc, chunkStartLcn, bmpBuf + 16u, dataBytes,
                                                nt_trim_emit_cb, &g_NtTrimCtx);
                    if (rc != 0) break;
                    if (limitLbas != 0ULL && sc.queued_lbas >= limitLbas) break;
                    if (ok) break; /* Entire remaining bitmap fit in this chunk */

                    nextReqLcn = chunkStartLcn + ((uint64_t)dataBytes << 3);
                    if (nextReqLcn >= totalClusters || nextReqLcn <= reqStartLcn) {
                        break;
                    }
                    reqStartLcn = nextReqLcn;
                    if (cb->pumpMsgs) cb->pumpMsgs();
                }

                if (useRawFatFallback) {
                    break;
                }
                if (rc == 0 && scInited) {
                    rc = nt_bitmap_scanner_finish(&sc, nt_trim_emit_cb, &g_NtTrimCtx);
                }
                if (rc == 0 && g_NtTrimCtx.batch.range_count > 0u) {
                    rc = nt_trim_flush_batch(&g_NtTrimCtx);
                }
                if (rc == 0 && scInited) {
                    volFreeClusters = sc.free_clusters;
                    scanRc = 0;
                    break;
                }

                if (g_NtTrimCtx.lastStatus == NVME98_TRIM_ST_WRITE_RACE) {
                    uint32_t st5 = 0u, val5 = 0u, gen5 = 0u;
                    if (g_NtTrimCtx.highWaterSlba > prevHighWater) {
                        stalledRetries = 0u;
                    } else {
                        stalledRetries++;
                        Sleep(25u);
                    }
                    if (nt_trim_miniport_call(hMatchedScsi, 0x00005505u, NULL, 16u, &st5, &val5, &gen5) &&
                        st5 == NVME98_TRIM_ST_OK) {
                        g_NtTrimCtx.expectedWriteGen = gen5;
                        continue;
                    }
                }
                scanRc = -1;
                break;
            }

            if (useRawFatFallback) {
                scanRc = nt_trim_scan_raw_fat_volume(
                    hVol, hVolCanFlush, &fatBpb, partBaseLba, lbaShift,
                    (uint32_t)(anchorLcn + 2ULL), limitLbas, bmpBuf, &volFreeClusters);
            }
        }

        /* Disarm session & clean up anchor file */
        (void)nt_trim_miniport_call(hMatchedScsi, 0x00005500u, NULL, 16u, NULL, NULL, NULL);
        CloseHandle(hVol);
        CloseHandle(hAnchor);
        SetFileAttributesA(anchorPath, FILE_ATTRIBUTE_NORMAL);
        (void)DeleteFileA(anchorPath);

        if (scanRc != 0) {
            if (cb->logLine) {
                cb->logLine("  [FAIL] Volume bitmap / NVMe DSM Deallocate pass failed.");
            }
            return -1;
        }

        {
            uint64_t volTrimmedBytes = g_NtTrimCtx.trimmedLbas << lbaShift;
            uint32_t volMib = (uint32_t)(volTrimmedBytes >> 20);

            *ioTotalTrimmedMib   += (uint64_t)volMib;
            *ioTotalFreeClusters += volFreeClusters;
            *ioTotalExtents      += g_NtTrimCtx.extentsTrimmed;
            *ioTotalDsmCmds      += g_NtTrimCtx.dsmCmds;

            if (outFsLabel && outFsCap > 0u) {
                char entry[32];
                entry[0] = drvLetter; entry[1] = ':'; entry[2] = ' '; entry[3] = '('; entry[4] = '\0';
                nt_trim_scat(entry, sizeof(entry), fsName);
                nt_trim_scat(entry, sizeof(entry), ")");
                if (outFsLabel[0] != '\0') {
                    nt_trim_scat(outFsLabel, outFsCap, ", ");
                }
                nt_trim_scat(outFsLabel, outFsCap, entry);
            }

            if (cb->logLine) {
                nt_trim_u32_dec(volMib, numA, sizeof(numA));
                nt_trim_u32_dec(g_NtTrimCtx.extentsTrimmed, numB, sizeof(numB));
                nt_trim_u32_dec(g_NtTrimCtx.dsmCmds, numC, sizeof(numC));

                line[0] = '\0';
                nt_trim_scat(line, sizeof(line), "  [OK]   ");
                {
                    char drvTag[4] = { drvLetter, ':', ' ', '\0' };
                    nt_trim_scat(line, sizeof(line), drvTag);
                }
                nt_trim_scat(line, sizeof(line), "(");
                nt_trim_scat(line, sizeof(line), fsName);
                nt_trim_scat(line, sizeof(line), "): TRIMmed ");
                nt_trim_scat(line, sizeof(line), numA);
                nt_trim_scat(line, sizeof(line), " MiB across ");
                nt_trim_scat(line, sizeof(line), numB);
                nt_trim_scat(line, sizeof(line), " free extents (");
                nt_trim_scat(line, sizeof(line), numC);
                nt_trim_scat(line, sizeof(line), " NVMe DSM commands).");
                cb->logLine(line);
            }
        }
        return 1;
    }
}

static BOOL nt_trim_run(
    const nt_trim_callbacks_t *cb,
    char targetDrive,
    uint32_t limitMib,
    BOOL showModalResult)
{
    HANDLE scsiHandles[NT_TRIM_MAX_MINIPORTS];
    uint8_t scsiShifts[NT_TRIM_MAX_MINIPORTS];
    uint32_t scsiCount = 0u;
    BOOL anyMiniportFound = FALSE;
    BOOL anyDsmSupported = FALSE;
    uint8_t *rawMem = NULL;
    uint8_t *page4k = NULL;
    uint8_t *bmpBuf = NULL;
    char drivesToTry[28];
    uint32_t driveCount = 0u;
    uint32_t idx;
    uint32_t trimmedVolCount = 0u;
    BOOL hadError = FALSE;
    uint64_t totalTrimmedMib = 0ULL;
    uint64_t totalFreeClusters = 0ULL;
    uint32_t totalExtents = 0u;
    uint32_t totalDsmCmds = 0u;
    char volSummary[128];

    volSummary[0] = '\0';
    for (idx = 0u; idx < NT_TRIM_MAX_MINIPORTS; idx++) {
        scsiHandles[idx] = INVALID_HANDLE_VALUE;
        scsiShifts[idx] = 9u;
    }

    if (cb->setStatus) cb->setStatus("Running zero-write NVMe SSD TRIM...");
    if (cb->logLine) {
        cb->logLine("--- Running Zero-Write NVMe SSD Free-Space TRIM (NTFS / FAT32 / FAT16) ---");
    }

    /* 1. Discover active ReBIOS NVMe miniports via \\.\Scsi0: .. \\.\Scsi15: */
    for (idx = 0u; idx < 16u && scsiCount < NT_TRIM_MAX_MINIPORTS; idx++) {
        char scsiPath[24];
        char idxStr[8];
        HANDLE h;
        uint32_t st = 0u, val = 0u, aux = 0u;

        nt_trim_scopy(scsiPath, sizeof(scsiPath), "\\\\.\\Scsi");
        nt_trim_u32_dec(idx, idxStr, sizeof(idxStr));
        nt_trim_scat(scsiPath, sizeof(scsiPath), idxStr);
        nt_trim_scat(scsiPath, sizeof(scsiPath), ":");

        h = CreateFileA(scsiPath,
                        GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h == INVALID_HANDLE_VALUE) continue;

        if (nt_trim_miniport_call(h, 0x00005500u, NULL, 16u, &st, &val, &aux)) {
            anyMiniportFound = TRUE;
            if (st == NVME98_TRIM_ST_OK) {
                anyDsmSupported = TRUE;
                scsiHandles[scsiCount] = h;
                scsiShifts[scsiCount]  = (val >= 9u && val <= 12u) ? (uint8_t)val : 9u;
                scsiCount++;
                continue;
            }
        }
        CloseHandle(h);
    }

    if (scsiCount == 0u) {
        const char *msg;
        if (anyMiniportFound && !anyDsmSupported) {
            msg = "The active NVMe SSD reports that Dataset Management (DSM Deallocate / TRIM) is not supported.";
        } else {
            msg = "Active ReBIOS NVMe TRIM miniport was not detected.\n\n"
                  "Ensure Administrator privileges, install the latest storage driver from this pack, "
                  "and restart Windows so the updated NVMe miniport is active in memory.";
        }
        if (cb->logLine)   cb->logLine(msg);
        if (cb->setStatus) cb->setStatus("NVMe TRIM unavailable (install storage driver & reboot).");
        if (showModalResult && !cb->silent) {
            MessageBoxA(cb->hWnd, msg, cb->title ? cb->title : "NVMe TRIM", MB_OK | MB_ICONWARNING);
        }
        return FALSE;
    }

    /* 2. Allocate 4K-aligned anchor buffer + 256 KiB bitmap buffer via VirtualAlloc */
    rawMem = (uint8_t *)VirtualAlloc(NULL, 8192u + NT_TRIM_BITMAP_BUF_BYTES,
                                     MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!rawMem) {
        for (idx = 0u; idx < scsiCount; idx++) CloseHandle(scsiHandles[idx]);
        if (cb->logLine) cb->logLine("  [FAIL] VirtualAlloc failed.");
        return FALSE;
    }
    page4k = (uint8_t *)(((uintptr_t)rawMem + 4095u) & ~(uintptr_t)4095u);
    bmpBuf = page4k + 4096u;

    /* 3. Build candidate fixed-drive list */
    if (targetDrive != '\0') {
        drivesToTry[driveCount++] = nt_trim_upper(targetDrive);
    } else {
        char winDrv = '\0';
        char d;
        if (cb->winDir &&
            ((cb->winDir[0] >= 'A' && cb->winDir[0] <= 'Z') ||
             (cb->winDir[0] >= 'a' && cb->winDir[0] <= 'z')) &&
            cb->winDir[1] == ':') {
            winDrv = nt_trim_upper(cb->winDir[0]);
            drivesToTry[driveCount++] = winDrv;
        }
        for (d = 'C'; d <= 'Z'; d++) {
            char root[4] = { d, ':', '\\', '\0' };
            if (d == winDrv) continue;
            if (GetDriveTypeA(root) == DRIVE_FIXED) {
                drivesToTry[driveCount++] = d;
            }
        }
    }

    /* 4. Execute zero-write TRIM across matching NVMe volumes */
    for (idx = 0u; idx < driveCount; idx++) {
        uint32_t remLimit = 0u;
        int rc;

        if (limitMib > 0u) {
            if (totalTrimmedMib >= (uint64_t)limitMib) break;
            remLimit = limitMib - (uint32_t)totalTrimmedMib;
        }
        rc = nt_trim_process_volume(
            cb, drivesToTry[idx], scsiHandles, scsiShifts, scsiCount,
            remLimit, page4k, bmpBuf, volSummary, sizeof(volSummary),
            &totalTrimmedMib, &totalFreeClusters, &totalExtents, &totalDsmCmds);
        if (rc > 0) {
            trimmedVolCount++;
        } else if (rc < 0) {
            hadError = TRUE;
        }
    }

    VirtualFree(rawMem, 0u, MEM_RELEASE);
    for (idx = 0u; idx < scsiCount; idx++) {
        (void)nt_trim_miniport_call(scsiHandles[idx], 0x00005500u, NULL, 16u, NULL, NULL, NULL);
        CloseHandle(scsiHandles[idx]);
    }

    if (trimmedVolCount == 0u) {
        const char *failMsg = hadError
            ? "NVMe SSD TRIM failed. Check the installer log and ensure Administrator privileges."
            : "No NTFS, FAT32, or FAT16 volume backed by the ReBIOS NVMe driver was found.";
        if (cb->logLine)   cb->logLine(failMsg);
        if (cb->setStatus) cb->setStatus("NVMe TRIM did not complete.");
        if (showModalResult && !cb->silent) {
            MessageBoxA(cb->hWnd, failMsg, cb->title ? cb->title : "NVMe TRIM", MB_OK | MB_ICONWARNING);
        }
        return FALSE;
    }

    {
        char msg[384];
        char mibStr[20], extStr[20], cmdStr[20];

        nt_trim_u32_dec((uint32_t)totalTrimmedMib, mibStr, sizeof(mibStr));
        nt_trim_u32_dec(totalExtents, extStr, sizeof(extStr));
        nt_trim_u32_dec(totalDsmCmds, cmdStr, sizeof(cmdStr));

        nt_trim_scopy(msg, sizeof(msg), "NVMe SSD TRIM complete!\n\nVolumes: ");
        nt_trim_scat(msg, sizeof(msg), volSummary);
        nt_trim_scat(msg, sizeof(msg), "\nDeallocated: ");
        nt_trim_scat(msg, sizeof(msg), mibStr);
        nt_trim_scat(msg, sizeof(msg), " MiB across ");
        nt_trim_scat(msg, sizeof(msg), extStr);
        nt_trim_scat(msg, sizeof(msg), " free extents (");
        nt_trim_scat(msg, sizeof(msg), cmdStr);
        nt_trim_scat(msg, sizeof(msg), " NVMe DSM commands, 0 bulk flash writes).");

        if (cb->setStatus) {
            char stLine[160];
            nt_trim_scopy(stLine, sizeof(stLine), "NVMe TRIM complete: ");
            nt_trim_scat(stLine, sizeof(stLine), mibStr);
            nt_trim_scat(stLine, sizeof(stLine), " MiB deallocated on ");
            nt_trim_scat(stLine, sizeof(stLine), volSummary);
            cb->setStatus(stLine);
        }
        if (showModalResult && !cb->silent) {
            MessageBoxA(cb->hWnd, msg, cb->title ? cb->title : "NVMe TRIM", MB_OK | MB_ICONINFORMATION);
        }
    }

    return !hadError;
}

#endif /* REBIOS_NT_TRIM_H */
