/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * hdant4_dll.c - Windows NT 4.0 (x86) User-Mode WinMM Audio Driver (hdant4.dll)
 *
 * Pure freestanding Win32 DLL (OS/Subsys v4.0, zero CRT; imports strictly
 * kernel32.dll and winmm.dll). Communicates with kernel-mode hdant4.sys via
 * \\.\HdaNt4 IOCTLs.
 *
 * Exports:
 *   - DriverProc (installable multimedia driver lifecycle)
 *   - wodMessage (Waveform Output with HDMI-safe integer-only PCM resampler)
 *   - widMessage (Waveform Input / Microphone capture)
 *   - mxdMessage (Audio Mixer for sndvol32.exe & taskbar speaker icon)
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <mmddk.h>
#include <stdint.h>
#include <stddef.h>

#include "hdant4_ioctl.h"

void *memcpy(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);

#define HDANT4_DRIVER_VER       0x0100u
#define HDANT4_MID              0xFFFFu
#define HDANT4_PID              0xFFFFu
#define HDANT4_STAGE_BYTES      4096u
#define HDANT4_PREBUF_BYTES     8192u
#define HDANT4_MAX_MIXER_CLIENTS 16u

static const WCHAR g_DevNameW[] = L"Intel HD Audio (ReBIOS)";

/* All standard WinMM PCM format bits (8/16-bit, mono/stereo, 11/22/44.1 kHz) */
#define HDANT4_WAVE_FORMATS ( \
    WAVE_FORMAT_1M08 | WAVE_FORMAT_1S08 | WAVE_FORMAT_1M16 | WAVE_FORMAT_1S16 | \
    WAVE_FORMAT_2M08 | WAVE_FORMAT_2S08 | WAVE_FORMAT_2M16 | WAVE_FORMAT_2S16 | \
    WAVE_FORMAT_4M08 | WAVE_FORMAT_4S08 | WAVE_FORMAT_4M16 | WAVE_FORMAT_4S16)

/* Mixer Line & Control IDs */
#define LINEID_DST_SPEAKERS     0xFFFF0000u
#define LINEID_SRC_WAVEOUT      0x00000000u
#define LINEID_DST_WAVEIN       0xFFFF0001u
#define LINEID_SRC_MIC          0x00000001u

#define CTLID_OUT_VOL           0x00000000u
#define CTLID_OUT_MUTE          0x00000001u
#define CTLID_WAVE_VOL          0x00000002u
#define CTLID_WAVE_MUTE         0x00000003u
#define CTLID_IN_VOL            0x00000004u
#define CTLID_IN_MUTE           0x00000005u
#define CTLID_MIC_VOL           0x00000006u

/* =========================================================================
 * Minimal Freestanding Helpers
 * ========================================================================= */
static void w_copy(WCHAR *dst, size_t cap, const WCHAR *src) {
    size_t i = 0;
    if (!dst || cap == 0) return;
    if (src) {
        while (i + 1 < cap && src[i] != 0) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = 0;
}

static void *h_alloc(size_t n) {
    return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n);
}

static void h_free(void *p) {
    if (p) HeapFree(GetProcessHeap(), 0, p);
}

static HANDLE open_kernel_dev(void) {
    return CreateFileA(HDANT4_WIN32_PATH,
                       GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE,
                       NULL, OPEN_EXISTING, 0, NULL);
}

static BOOL dev_ioctl(
    HANDLE hDev, DWORD code,
    const void *inBuf, DWORD inLen,
    void *outBuf, DWORD outLen,
    DWORD *bytesRet)
{
    DWORD dummy = 0;
    if (hDev == NULL || hDev == INVALID_HANDLE_VALUE)
        return FALSE;
    return DeviceIoControl(hDev, code,
                           (LPVOID)(uintptr_t)inBuf, inLen,
                           outBuf, outLen,
                           bytesRet ? bytesRet : &dummy, NULL);
}

static BOOL query_hw_caps(hdant4_caps_t *caps) {
    HANDLE h = open_kernel_dev();
    BOOL ok = FALSE;
    DWORD ret = 0;
    if (h == INVALID_HANDLE_VALUE)
        return FALSE;
    ok = dev_ioctl(h, IOCTL_HDANT4_GET_CAPS, NULL, 0, caps, sizeof(*caps), &ret);
    CloseHandle(h);
    return (ok && ret >= sizeof(*caps) && caps->version == HDANT4_ABI_VERSION);
}

/* =========================================================================
 * Mixer Client Table (for MM_MIXM_CONTROL_CHANGE broadcast)
 * ========================================================================= */
typedef struct _MX_CLIENT {
    BOOL      used;
    HMIXER    hmx;
    DWORD_PTR dwCallback;
    DWORD_PTR dwInstance;
    DWORD     dwFlags;
} MX_CLIENT;

static CRITICAL_SECTION g_MixerLock;
static BOOL             g_MixerLockInit = FALSE;
static MX_CLIENT        g_MixerClients[HDANT4_MAX_MIXER_CLIENTS];

static void notify_mixer_control_change(DWORD ctlId) {
    MX_CLIENT snap[HDANT4_MAX_MIXER_CLIENTS];
    DWORD count = 0, i;

    if (!g_MixerLockInit) return;
    EnterCriticalSection(&g_MixerLock);
    for (i = 0; i < HDANT4_MAX_MIXER_CLIENTS; i++) {
        if (g_MixerClients[i].used && g_MixerClients[i].dwCallback != 0) {
            snap[count++] = g_MixerClients[i];
        }
    }
    LeaveCriticalSection(&g_MixerLock);

    for (i = 0; i < count; i++) {
        DriverCallback(snap[i].dwCallback, HIWORD(snap[i].dwFlags),
                       (HDRVR)snap[i].hmx, MM_MIXM_CONTROL_CHANGE,
                       snap[i].dwInstance, ctlId, 0);
    }
}

/* =========================================================================
 * Waveform Output Stream (wodMessage)
 * ========================================================================= */
typedef struct _WAVE_HDR_NODE {
    struct _WAVE_HDR_NODE *next;
    LPWAVEHDR              hdr;
    DWORD                  offset;
    uint64_t               end_hw_byte;
} WAVE_HDR_NODE;

typedef struct _OUT_STREAM {
    HANDLE           hDev;
    HWAVE            hWave;
    DWORD_PTR        dwCallback;
    DWORD_PTR        dwInstance;
    DWORD            dwFlags;

    CRITICAL_SECTION lock;
    HANDLE           wakeEvent;
    HANDLE           thread;
    volatile LONG    closing;

    BOOL             paused;
    BOOL             hwStarted;
    hdant4_conv_t    conv;

    WAVE_HDR_NODE   *feedHead;
    WAVE_HDR_NODE   *feedTail;
    WAVE_HDR_NODE   *playHead;
    WAVE_HDR_NODE   *playTail;

    uint64_t         hwBytesEnqueued;
    uint64_t         lastHwPlayed;
    uint32_t         totalClientFrames;

    uint8_t          stageBuf[HDANT4_STAGE_BYTES];
    uint32_t         stagePos;
    uint32_t         stageLen;
} OUT_STREAM;

static void out_notify(const OUT_STREAM *st, DWORD msg, DWORD_PTR p1, DWORD_PTR p2) {
    if (st && st->dwCallback != 0) {
        DriverCallback(st->dwCallback, HIWORD(st->dwFlags),
                       (HDRVR)st->hWave, msg, st->dwInstance, p1, p2);
    }
}

static void out_push_play(OUT_STREAM *st, WAVE_HDR_NODE *node) {
    node->next = NULL;
    if (st->playTail) {
        st->playTail->next = node;
    } else {
        st->playHead = node;
    }
    st->playTail = node;
}

static DWORD WINAPI OutWorkerThread(LPVOID lpParam) {
    OUT_STREAM *st = (OUT_STREAM *)lpParam;

    while (!st->closing) {
        WAVE_HDR_NODE *doneHead = NULL;
        WAVE_HDR_NODE *doneTail = NULL;
        BOOL active = FALSE;

        EnterCriticalSection(&st->lock);

        /* Step 1: Convert queued WAVEHDRs and write PCM chunks to hdant4.sys */
        if (!st->paused) {
            for (;;) {
                if (st->stagePos >= st->stageLen) {
                    st->stagePos = 0u;
                    st->stageLen = 0u;
                    if (st->feedHead) {
                        WAVE_HDR_NODE *cur = st->feedHead;
                        LPWAVEHDR hdr = cur->hdr;
                        DWORD rem = (hdr->dwBufferLength > cur->offset)
                                    ? (hdr->dwBufferLength - cur->offset) : 0u;
                        uint32_t consumed = 0u;
                        uint32_t produced = 0u;

                        if (rem > 0u && hdr->lpData != NULL) {
                            produced = hdant4_conv_process(
                                &st->conv,
                                (const uint8_t *)hdr->lpData + cur->offset,
                                rem,
                                st->stageBuf,
                                HDANT4_STAGE_BYTES,
                                &consumed);
                            cur->offset += consumed;
                            st->stagePos = 0u;
                            st->stageLen = produced;
                        }

                        /* If remaining bytes are less than one input frame, finish this header */
                        if (cur->offset + (DWORD)st->conv.in_frame_bytes > hdr->dwBufferLength) {
                            cur->end_hw_byte = st->hwBytesEnqueued + (uint64_t)st->stageLen;
                            st->feedHead = cur->next;
                            if (!st->feedHead) st->feedTail = NULL;
                            out_push_play(st, cur);
                            /* Loop again if nothing was produced yet and more headers await */
                            if (st->stageLen == 0u && st->feedHead) {
                                continue;
                            }
                        }
                    }
                }

                if (st->stageLen > st->stagePos) {
                    hdant4_write_reply_t rep;
                    DWORD ret = 0u;
                    DWORD chunk = st->stageLen - st->stagePos;
                    BOOL ok = dev_ioctl(st->hDev, IOCTL_HDANT4_OUT_WRITE,
                                        st->stageBuf + st->stagePos, chunk,
                                        &rep, sizeof(rep), &ret);
                    if (!ok || ret < sizeof(rep)) {
                        break;
                    }
                    st->lastHwPlayed = ((uint64_t)rep.played_hi << 32) | (uint64_t)rep.played_lo;
                    if (rep.written > 0u) {
                        st->stagePos += rep.written;
                        st->hwBytesEnqueued += (uint64_t)rep.written;
                        if (st->stagePos >= st->stageLen) {
                            st->stagePos = 0u;
                            st->stageLen = 0u;
                        }
                        if (!st->hwStarted && !st->paused &&
                            (rep.buffered_bytes >= HDANT4_PREBUF_BYTES || st->feedHead == NULL)) {
                            if (dev_ioctl(st->hDev, IOCTL_HDANT4_OUT_START, NULL, 0, NULL, 0, NULL)) {
                                st->hwStarted = TRUE;
                            }
                        }
                        if (st->stagePos < st->stageLen) {
                            break; /* Kernel ring is full; wait for DMA to drain */
                        }
                    } else {
                        if (!st->hwStarted && !st->paused && rep.buffered_bytes > 0u) {
                            if (dev_ioctl(st->hDev, IOCTL_HDANT4_OUT_START, NULL, 0, NULL, 0, NULL)) {
                                st->hwStarted = TRUE;
                            }
                        }
                        break; /* Kernel ring is full */
                    }
                } else {
                    break;
                }
            }
        }

        /* Step 2: Poll playback progress and retire completed headers */
        if (st->hwStarted && !st->paused && st->playHead != NULL) {
            hdant4_status_t kst;
            DWORD ret = 0u;
            if (dev_ioctl(st->hDev, IOCTL_HDANT4_OUT_GET_STATUS, NULL, 0, &kst, sizeof(kst), &ret) &&
                ret >= sizeof(kst)) {
                st->lastHwPlayed = ((uint64_t)kst.played_hi << 32) | (uint64_t)kst.played_lo;
            }
        }

        while (st->playHead != NULL && st->playHead->end_hw_byte <= st->lastHwPlayed) {
            WAVE_HDR_NODE *n = st->playHead;
            st->playHead = n->next;
            if (!st->playHead) st->playTail = NULL;
            n->next = NULL;
            if (doneTail) doneTail->next = n; else doneHead = n;
            doneTail = n;
        }

        active = (st->feedHead != NULL || st->playHead != NULL || st->stageLen > st->stagePos);
        LeaveCriticalSection(&st->lock);

        /* Step 3: Invoke WOM_DONE callbacks OUTSIDE the lock (prevents re-entrancy deadlock) */
        while (doneHead) {
            WAVE_HDR_NODE *n = doneHead;
            LPWAVEHDR hdr = n->hdr;
            doneHead = n->next;
            h_free(n);
            hdr->dwFlags = (hdr->dwFlags & ~WHDR_INQUEUE) | WHDR_DONE;
            out_notify(st, WOM_DONE, (DWORD_PTR)hdr, 0);
        }

        if (st->closing) break;
        WaitForSingleObject(st->wakeEvent, active ? 5u : INFINITE);
    }

    return 0;
}

static DWORD wod_open(DWORD_PTR dwUser, LPWAVEOPENDESC pDesc, DWORD dwFlags) {
    const WAVEFORMATEX *wfx;
    hdant4_conv_t conv;
    hdant4_stream_fmt_t hwFmt;
    OUT_STREAM *st;
    HANDLE hDev;
    DWORD tid = 0;

    if (!pDesc || !pDesc->lpFormat)
        return MMSYSERR_INVALPARAM;

    wfx = (const WAVEFORMATEX *)pDesc->lpFormat;
    if (wfx->wFormatTag != WAVE_FORMAT_PCM)
        return WAVERR_BADFORMAT;
    if (hdant4_conv_init(&conv, wfx->nSamplesPerSec, wfx->nChannels, wfx->wBitsPerSample) != 0)
        return WAVERR_BADFORMAT;

    if (dwFlags & WAVE_FORMAT_QUERY)
        return MMSYSERR_NOERROR;

    hDev = open_kernel_dev();
    if (hDev == INVALID_HANDLE_VALUE)
        return MMSYSERR_NODRIVER;

    hwFmt.sample_rate     = conv.out_rate;
    hwFmt.channels        = 2u;
    hwFmt.bits_per_sample = 16u;
    if (!dev_ioctl(hDev, IOCTL_HDANT4_OUT_OPEN, &hwFmt, sizeof(hwFmt), NULL, 0, NULL)) {
        DWORD err = GetLastError();
        CloseHandle(hDev);
        return (err == ERROR_BUSY) ? MMSYSERR_ALLOCATED : WAVERR_BADFORMAT;
    }

    st = (OUT_STREAM *)h_alloc(sizeof(OUT_STREAM));
    if (!st) {
        dev_ioctl(hDev, IOCTL_HDANT4_OUT_CLOSE, NULL, 0, NULL, 0, NULL);
        CloseHandle(hDev);
        return MMSYSERR_NOMEM;
    }

    st->hDev       = hDev;
    st->hWave      = pDesc->hWave;
    st->dwCallback = pDesc->dwCallback;
    st->dwInstance = pDesc->dwInstance;
    st->dwFlags    = dwFlags;
    st->conv       = conv;

    InitializeCriticalSection(&st->lock);
    st->wakeEvent = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!st->wakeEvent) {
        DeleteCriticalSection(&st->lock);
        dev_ioctl(hDev, IOCTL_HDANT4_OUT_CLOSE, NULL, 0, NULL, 0, NULL);
        CloseHandle(hDev);
        h_free(st);
        return MMSYSERR_NOMEM;
    }

    st->thread = CreateThread(NULL, 0, OutWorkerThread, st, 0, &tid);
    if (!st->thread) {
        CloseHandle(st->wakeEvent);
        DeleteCriticalSection(&st->lock);
        dev_ioctl(hDev, IOCTL_HDANT4_OUT_CLOSE, NULL, 0, NULL, 0, NULL);
        CloseHandle(hDev);
        h_free(st);
        return MMSYSERR_NOMEM;
    }
    SetThreadPriority(st->thread, THREAD_PRIORITY_TIME_CRITICAL);

    *(DWORD_PTR *)dwUser = (DWORD_PTR)st;
    out_notify(st, WOM_OPEN, 0, 0);
    return MMSYSERR_NOERROR;
}

static DWORD wod_close(OUT_STREAM *st) {
    if (!st) return MMSYSERR_INVALHANDLE;

    EnterCriticalSection(&st->lock);
    if (st->feedHead != NULL || st->playHead != NULL) {
        LeaveCriticalSection(&st->lock);
        return WAVERR_STILLPLAYING;
    }
    st->closing = 1;
    LeaveCriticalSection(&st->lock);

    SetEvent(st->wakeEvent);
    WaitForSingleObject(st->thread, 5000u);
    CloseHandle(st->thread);
    CloseHandle(st->wakeEvent);

    dev_ioctl(st->hDev, IOCTL_HDANT4_OUT_CLOSE, NULL, 0, NULL, 0, NULL);
    CloseHandle(st->hDev);
    DeleteCriticalSection(&st->lock);

    out_notify(st, WOM_CLOSE, 0, 0);
    h_free(st);
    return MMSYSERR_NOERROR;
}

static DWORD wod_write(OUT_STREAM *st, LPWAVEHDR hdr) {
    WAVE_HDR_NODE *node;
    if (!st || !hdr) return MMSYSERR_INVALPARAM;
    if (!(hdr->dwFlags & WHDR_PREPARED)) return WAVERR_UNPREPARED;
    if (hdr->dwFlags & WHDR_INQUEUE) return WAVERR_STILLPLAYING;

    node = (WAVE_HDR_NODE *)h_alloc(sizeof(WAVE_HDR_NODE));
    if (!node) return MMSYSERR_NOMEM;
    node->hdr = hdr;

    hdr->dwFlags = (hdr->dwFlags & ~WHDR_DONE) | WHDR_INQUEUE;

    EnterCriticalSection(&st->lock);
    if (st->conv.in_frame_bytes > 0u) {
        st->totalClientFrames += hdr->dwBufferLength / (DWORD)st->conv.in_frame_bytes;
    }
    if (st->feedTail) {
        st->feedTail->next = node;
    } else {
        st->feedHead = node;
    }
    st->feedTail = node;
    LeaveCriticalSection(&st->lock);

    SetEvent(st->wakeEvent);
    return MMSYSERR_NOERROR;
}

static DWORD wod_reset(OUT_STREAM *st) {
    WAVE_HDR_NODE *abortedHead = NULL;
    WAVE_HDR_NODE *abortedTail = NULL;

    if (!st) return MMSYSERR_INVALHANDLE;

    EnterCriticalSection(&st->lock);
    if (st->playHead) {
        abortedHead = st->playHead;
        abortedTail = st->playTail;
        st->playHead = st->playTail = NULL;
    }
    if (st->feedHead) {
        if (abortedTail) abortedTail->next = st->feedHead; else abortedHead = st->feedHead;
        st->feedHead = st->feedTail = NULL;
    }
    st->stagePos = 0u;
    st->stageLen = 0u;
    st->hwBytesEnqueued = 0u;
    st->lastHwPlayed = 0u;
    st->totalClientFrames = 0u;
    st->hwStarted = FALSE;
    st->paused = FALSE;
    hdant4_conv_reset(&st->conv);
    dev_ioctl(st->hDev, IOCTL_HDANT4_OUT_RESET, NULL, 0, NULL, 0, NULL);
    LeaveCriticalSection(&st->lock);

    while (abortedHead) {
        WAVE_HDR_NODE *n = abortedHead;
        LPWAVEHDR hdr = n->hdr;
        abortedHead = n->next;
        h_free(n);
        hdr->dwFlags = (hdr->dwFlags & ~WHDR_INQUEUE) | WHDR_DONE;
        out_notify(st, WOM_DONE, (DWORD_PTR)hdr, 0);
    }

    return MMSYSERR_NOERROR;
}

static DWORD wod_get_pos(OUT_STREAM *st, LPMMTIME pmmt, DWORD cbSize) {
    hdant4_status_t kst;
    DWORD ret = 0u;
    uint64_t hwPlayed;
    uint32_t clientFrames, maxFrames;

    if (!st || !pmmt || cbSize < sizeof(MMTIME))
        return MMSYSERR_INVALPARAM;

    EnterCriticalSection(&st->lock);
    if (dev_ioctl(st->hDev, IOCTL_HDANT4_OUT_GET_STATUS, NULL, 0, &kst, sizeof(kst), &ret) &&
        ret >= sizeof(kst)) {
        st->lastHwPlayed = ((uint64_t)kst.played_hi << 32) | (uint64_t)kst.played_lo;
    }
    hwPlayed = st->lastHwPlayed;
    maxFrames = st->totalClientFrames;
    clientFrames = hdant4_conv_hw_bytes_to_client_frames(&st->conv, hwPlayed);
    if (clientFrames > maxFrames) clientFrames = maxFrames;
    LeaveCriticalSection(&st->lock);

    switch (pmmt->wType) {
    case TIME_SAMPLES:
        pmmt->u.sample = clientFrames;
        break;
    case TIME_MS: {
        uint32_t rate = st->conv.in_rate ? st->conv.in_rate : 48000u;
        uint32_t sec  = clientFrames / rate;
        uint32_t rem  = clientFrames % rate;
        pmmt->u.ms = sec * 1000u + (rem * 1000u) / rate;
        break;
    }
    default:
        pmmt->wType = TIME_BYTES;
        pmmt->u.cb  = clientFrames * (DWORD)st->conv.in_frame_bytes;
        break;
    }
    return MMSYSERR_NOERROR;
}

static DWORD get_out_volume_word(HANDLE hDevOpt, DWORD *outVol) {
    HANDLE h = hDevOpt;
    BOOL closeIt = FALSE;
    hdant4_mixer_t mx;
    DWORD ret = 0u;

    if (!outVol) return MMSYSERR_INVALPARAM;
    if (!h || h == INVALID_HANDLE_VALUE) {
        h = open_kernel_dev();
        if (h == INVALID_HANDLE_VALUE) return MMSYSERR_NODRIVER;
        closeIt = TRUE;
    }
    if (!dev_ioctl(h, IOCTL_HDANT4_GET_MIXER, NULL, 0, &mx, sizeof(mx), &ret) || ret < sizeof(mx)) {
        if (closeIt) CloseHandle(h);
        return MMSYSERR_ERROR;
    }
    if (closeIt) CloseHandle(h);
    *outVol = ((DWORD)mx.out_vol_r << 16) | (DWORD)mx.out_vol_l;
    return MMSYSERR_NOERROR;
}

static DWORD set_out_volume_word(HANDLE hDevOpt, DWORD vol) {
    HANDLE h = hDevOpt;
    BOOL closeIt = FALSE;
    hdant4_mixer_t mx;
    BOOL ok;

    if (!h || h == INVALID_HANDLE_VALUE) {
        h = open_kernel_dev();
        if (h == INVALID_HANDLE_VALUE) return MMSYSERR_NODRIVER;
        closeIt = TRUE;
    }
    memset(&mx, 0, sizeof(mx));
    mx.mask      = HDANT4_MIXER_SET_OUT_VOL;
    mx.out_vol_l = (uint16_t)(vol & 0xFFFFu);
    mx.out_vol_r = (uint16_t)((vol >> 16) & 0xFFFFu);
    ok = dev_ioctl(h, IOCTL_HDANT4_SET_MIXER, &mx, sizeof(mx), NULL, 0, NULL);
    if (closeIt) CloseHandle(h);
    if (ok) {
        notify_mixer_control_change(CTLID_OUT_VOL);
        notify_mixer_control_change(CTLID_WAVE_VOL);
    }
    return ok ? MMSYSERR_NOERROR : MMSYSERR_ERROR;
}

DWORD APIENTRY wodMessage(
    UINT uDeviceID, UINT uMsg, DWORD_PTR dwUser, DWORD_PTR dwParam1, DWORD_PTR dwParam2)
{
    OUT_STREAM *st = (OUT_STREAM *)dwUser;

    switch (uMsg) {
    case WODM_GETNUMDEVS: {
        hdant4_caps_t caps;
        return (query_hw_caps(&caps) && (caps.flags & HDANT4_CAP_PLAYBACK)) ? 1u : 0u;
    }
    case WODM_GETDEVCAPS: {
        WAVEOUTCAPSW caps;
        DWORD sz;
        if (uDeviceID != 0u) return MMSYSERR_BADDEVICEID;
        if (!dwParam1 || dwParam2 == 0) return MMSYSERR_INVALPARAM;
        memset(&caps, 0, sizeof(caps));
        caps.wMid           = HDANT4_MID;
        caps.wPid           = HDANT4_PID;
        caps.vDriverVersion = HDANT4_DRIVER_VER;
        w_copy(caps.szPname, MAXPNAMELEN, g_DevNameW);
        caps.dwFormats      = HDANT4_WAVE_FORMATS;
        caps.wChannels      = 2u;
        caps.dwSupport      = WAVECAPS_VOLUME | WAVECAPS_LRVOLUME;
        sz = (dwParam2 < sizeof(caps)) ? (DWORD)dwParam2 : (DWORD)sizeof(caps);
        memcpy((void *)dwParam1, &caps, sz);
        return MMSYSERR_NOERROR;
    }
    case WODM_OPEN:
        if (uDeviceID != 0u) return MMSYSERR_BADDEVICEID;
        return wod_open(dwUser, (LPWAVEOPENDESC)dwParam1, (DWORD)dwParam2);
    case WODM_CLOSE:
        return wod_close(st);
    case WODM_WRITE:
        return wod_write(st, (LPWAVEHDR)dwParam1);
    case WODM_PAUSE:
        if (!st) return MMSYSERR_INVALHANDLE;
        EnterCriticalSection(&st->lock);
        st->paused = TRUE;
        if (st->hwStarted) {
            dev_ioctl(st->hDev, IOCTL_HDANT4_OUT_PAUSE, NULL, 0, NULL, 0, NULL);
        }
        LeaveCriticalSection(&st->lock);
        return MMSYSERR_NOERROR;
    case WODM_RESTART:
        if (!st) return MMSYSERR_INVALHANDLE;
        EnterCriticalSection(&st->lock);
        if (st->paused) {
            st->paused = FALSE;
            if (st->hwStarted) {
                dev_ioctl(st->hDev, IOCTL_HDANT4_OUT_START, NULL, 0, NULL, 0, NULL);
            }
        }
        LeaveCriticalSection(&st->lock);
        SetEvent(st->wakeEvent);
        return MMSYSERR_NOERROR;
    case WODM_RESET:
        return wod_reset(st);
    case WODM_GETPOS:
        return wod_get_pos(st, (LPMMTIME)dwParam1, (DWORD)dwParam2);
    case WODM_GETVOLUME:
        return get_out_volume_word(st ? st->hDev : NULL, (DWORD *)dwParam1);
    case WODM_SETVOLUME:
        return set_out_volume_word(st ? st->hDev : NULL, (DWORD)dwParam1);
    case DRVM_INIT:
    case DRVM_EXIT:
    case DRVM_ENABLE:
    case DRVM_DISABLE:
        return MMSYSERR_NOERROR;
    case WODM_PREPARE:
    case WODM_UNPREPARE:
    default:
        /* Let winmm.dll handle default prepare/unprepare */
        return MMSYSERR_NOTSUPPORTED;
    }
}

/* =========================================================================
 * Waveform Input Stream (widMessage - Best-Effort Microphone Capture)
 * ========================================================================= */
typedef struct _IN_STREAM {
    HANDLE           hDev;
    HWAVE            hWave;
    DWORD_PTR        dwCallback;
    DWORD_PTR        dwInstance;
    DWORD            dwFlags;

    CRITICAL_SECTION lock;
    HANDLE           wakeEvent;
    HANDLE           thread;
    volatile LONG    closing;

    BOOL             started;
    DWORD            sampleRate;
    WORD             channels;
    WORD             bitsPerSample;
    WORD             frameBytes;
    uint32_t         totalBytesRecorded;

    WAVE_HDR_NODE   *head;
    WAVE_HDR_NODE   *tail;
    hdant4_capconv_t cc;                       /* 48k/16/stereo hardware -> client format */
    uint32_t         capInPos;
    uint32_t         capInLen;
    uint8_t          capIn[HDANT4_STAGE_BYTES];
} IN_STREAM;

static void in_notify(const IN_STREAM *st, DWORD msg, DWORD_PTR p1, DWORD_PTR p2) {
    if (st && st->dwCallback != 0) {
        DriverCallback(st->dwCallback, HIWORD(st->dwFlags),
                       (HDRVR)st->hWave, msg, st->dwInstance, p1, p2);
    }
}

static DWORD WINAPI InWorkerThread(LPVOID lpParam) {
    IN_STREAM *st = (IN_STREAM *)lpParam;

    while (!st->closing) {
        WAVE_HDR_NODE *doneHead = NULL;
        WAVE_HDR_NODE *doneTail = NULL;
        BOOL active = FALSE;

        EnterCriticalSection(&st->lock);
        if (st->started && st->head != NULL) {
            active = TRUE;
            while (st->head != NULL) {
                WAVE_HDR_NODE *cur = st->head;
                LPWAVEHDR hdr = cur->hdr;
                DWORD space = (hdr->dwBufferLength > hdr->dwBytesRecorded)
                              ? (hdr->dwBufferLength - hdr->dwBytesRecorded) : 0u;

                if (space >= (DWORD)st->frameBytes && hdr->lpData != NULL) {
                    uint32_t consumed = 0u, produced;
                    if (st->capInPos >= st->capInLen) {
                        DWORD got = 0u;
                        st->capInPos = 0u;
                        st->capInLen = 0u;
                        if (!dev_ioctl(st->hDev, IOCTL_HDANT4_IN_READ, NULL, 0,
                                       st->capIn, (DWORD)sizeof(st->capIn), &got) || got < 4u) {
                            break;
                        }
                        st->capInLen = got & ~3u;
                    }
                    produced = hdant4_capconv_process(
                        &st->cc, st->capIn + st->capInPos, st->capInLen - st->capInPos,
                        (uint8_t *)hdr->lpData + hdr->dwBytesRecorded, space, &consumed);
                    st->capInPos += consumed;
                    hdr->dwBytesRecorded += produced;
                    st->totalBytesRecorded += produced;
                    space -= produced;
                    if (produced == 0u && consumed == 0u) {
                        break;
                    }
                }

                if (space < (DWORD)st->frameBytes || hdr->lpData == NULL) {
                    st->head = cur->next;
                    if (!st->head) st->tail = NULL;
                    cur->next = NULL;
                    if (doneTail) doneTail->next = cur; else doneHead = cur;
                    doneTail = cur;
                }
            }
        }
        LeaveCriticalSection(&st->lock);

        while (doneHead) {
            WAVE_HDR_NODE *n = doneHead;
            LPWAVEHDR hdr = n->hdr;
            doneHead = n->next;
            h_free(n);
            hdr->dwFlags = (hdr->dwFlags & ~WHDR_INQUEUE) | WHDR_DONE;
            in_notify(st, WIM_DATA, (DWORD_PTR)hdr, 0);
        }

        if (st->closing) break;
        WaitForSingleObject(st->wakeEvent, active ? 5u : INFINITE);
    }
    return 0;
}

static DWORD wid_open(DWORD_PTR dwUser, LPWAVEOPENDESC pDesc, DWORD dwFlags) {
    const WAVEFORMATEX *wfx;
    hdant4_stream_fmt_t fmt;
    hdant4_capconv_t cc;
    IN_STREAM *st;
    HANDLE hDev;
    DWORD tid = 0;

    if (!pDesc || !pDesc->lpFormat) return MMSYSERR_INVALPARAM;
    wfx = (const WAVEFORMATEX *)pDesc->lpFormat;
    if (wfx->wFormatTag != WAVE_FORMAT_PCM ||
        hdant4_capconv_init(&cc, wfx->nSamplesPerSec, wfx->nChannels, wfx->wBitsPerSample) != 0) {
        return WAVERR_BADFORMAT;
    }

    if (dwFlags & WAVE_FORMAT_QUERY)
        return MMSYSERR_NOERROR;

    hDev = open_kernel_dev();
    if (hDev == INVALID_HANDLE_VALUE)
        return MMSYSERR_NODRIVER;

    /* Hardware always captures 48 kHz / 16-bit / stereo; the DLL converts to the client format. */
    fmt.sample_rate     = HDANT4_CAP_HW_RATE;
    fmt.channels        = 2u;
    fmt.bits_per_sample = 16u;
    if (!dev_ioctl(hDev, IOCTL_HDANT4_IN_OPEN, &fmt, sizeof(fmt), NULL, 0, NULL)) {
        DWORD err = GetLastError();
        CloseHandle(hDev);
        return (err == ERROR_BUSY) ? MMSYSERR_ALLOCATED : WAVERR_BADFORMAT;
    }

    st = (IN_STREAM *)h_alloc(sizeof(IN_STREAM));
    if (!st) {
        dev_ioctl(hDev, IOCTL_HDANT4_IN_CLOSE, NULL, 0, NULL, 0, NULL);
        CloseHandle(hDev);
        return MMSYSERR_NOMEM;
    }

    st->hDev          = hDev;
    st->hWave         = pDesc->hWave;
    st->dwCallback    = pDesc->dwCallback;
    st->dwInstance    = pDesc->dwInstance;
    st->dwFlags       = dwFlags;
    st->sampleRate    = wfx->nSamplesPerSec;
    st->channels      = wfx->nChannels;
    st->bitsPerSample = wfx->wBitsPerSample;
    st->frameBytes    = cc.out_frame_bytes;
    st->cc            = cc;

    InitializeCriticalSection(&st->lock);
    st->wakeEvent = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!st->wakeEvent) {
        DeleteCriticalSection(&st->lock);
        dev_ioctl(hDev, IOCTL_HDANT4_IN_CLOSE, NULL, 0, NULL, 0, NULL);
        CloseHandle(hDev);
        h_free(st);
        return MMSYSERR_NOMEM;
    }
    st->thread = CreateThread(NULL, 0, InWorkerThread, st, 0, &tid);
    if (!st->thread) {
        CloseHandle(st->wakeEvent);
        DeleteCriticalSection(&st->lock);
        dev_ioctl(hDev, IOCTL_HDANT4_IN_CLOSE, NULL, 0, NULL, 0, NULL);
        CloseHandle(hDev);
        h_free(st);
        return MMSYSERR_NOMEM;
    }
    SetThreadPriority(st->thread, THREAD_PRIORITY_HIGHEST);

    *(DWORD_PTR *)dwUser = (DWORD_PTR)st;
    in_notify(st, WIM_OPEN, 0, 0);
    return MMSYSERR_NOERROR;
}

static DWORD wid_stop_or_reset(IN_STREAM *st, BOOL resetAll) {
    WAVE_HDR_NODE *retHead = NULL;
    if (!st) return MMSYSERR_INVALHANDLE;

    EnterCriticalSection(&st->lock);
    st->started = FALSE;
    dev_ioctl(st->hDev, resetAll ? IOCTL_HDANT4_IN_RESET : IOCTL_HDANT4_IN_STOP,
              NULL, 0, NULL, 0, NULL);
    if (resetAll) {
        retHead = st->head;
        st->head = st->tail = NULL;
        st->totalBytesRecorded = 0u;
        st->capInPos = st->capInLen = 0u;
        hdant4_capconv_reset(&st->cc);
    } else if (st->head && st->head->hdr->dwBytesRecorded > 0u) {
        retHead = st->head;
        st->head = retHead->next;
        if (!st->head) st->tail = NULL;
        retHead->next = NULL;
    }
    LeaveCriticalSection(&st->lock);

    while (retHead) {
        WAVE_HDR_NODE *n = retHead;
        LPWAVEHDR hdr = n->hdr;
        retHead = n->next;
        h_free(n);
        hdr->dwFlags = (hdr->dwFlags & ~WHDR_INQUEUE) | WHDR_DONE;
        in_notify(st, WIM_DATA, (DWORD_PTR)hdr, 0);
    }
    return MMSYSERR_NOERROR;
}

DWORD APIENTRY widMessage(
    UINT uDeviceID, UINT uMsg, DWORD_PTR dwUser, DWORD_PTR dwParam1, DWORD_PTR dwParam2)
{
    IN_STREAM *st = (IN_STREAM *)dwUser;

    switch (uMsg) {
    case WIDM_GETNUMDEVS: {
        hdant4_caps_t caps;
        return (query_hw_caps(&caps) && (caps.flags & HDANT4_CAP_CAPTURE)) ? 1u : 0u;
    }
    case WIDM_GETDEVCAPS: {
        WAVEINCAPSW caps;
        DWORD sz;
        if (uDeviceID != 0u) return MMSYSERR_BADDEVICEID;
        if (!dwParam1 || dwParam2 == 0) return MMSYSERR_INVALPARAM;
        memset(&caps, 0, sizeof(caps));
        caps.wMid           = HDANT4_MID;
        caps.wPid           = HDANT4_PID;
        caps.vDriverVersion = HDANT4_DRIVER_VER;
        w_copy(caps.szPname, MAXPNAMELEN, g_DevNameW);
        caps.dwFormats      = HDANT4_WAVE_FORMATS;
        caps.wChannels      = 2u;
        sz = (dwParam2 < sizeof(caps)) ? (DWORD)dwParam2 : (DWORD)sizeof(caps);
        memcpy((void *)dwParam1, &caps, sz);
        return MMSYSERR_NOERROR;
    }
    case WIDM_OPEN:
        if (uDeviceID != 0u) return MMSYSERR_BADDEVICEID;
        return wid_open(dwUser, (LPWAVEOPENDESC)dwParam1, (DWORD)dwParam2);
    case WIDM_CLOSE:
        if (!st) return MMSYSERR_INVALHANDLE;
        EnterCriticalSection(&st->lock);
        if (st->head != NULL) {
            LeaveCriticalSection(&st->lock);
            return WAVERR_STILLPLAYING;
        }
        st->closing = 1;
        LeaveCriticalSection(&st->lock);
        SetEvent(st->wakeEvent);
        WaitForSingleObject(st->thread, 5000u);
        CloseHandle(st->thread);
        CloseHandle(st->wakeEvent);
        dev_ioctl(st->hDev, IOCTL_HDANT4_IN_CLOSE, NULL, 0, NULL, 0, NULL);
        CloseHandle(st->hDev);
        DeleteCriticalSection(&st->lock);
        in_notify(st, WIM_CLOSE, 0, 0);
        h_free(st);
        return MMSYSERR_NOERROR;
    case WIDM_ADDBUFFER: {
        LPWAVEHDR hdr = (LPWAVEHDR)dwParam1;
        WAVE_HDR_NODE *node;
        if (!st || !hdr) return MMSYSERR_INVALPARAM;
        if (!(hdr->dwFlags & WHDR_PREPARED)) return WAVERR_UNPREPARED;
        if (hdr->dwFlags & WHDR_INQUEUE) return WAVERR_STILLPLAYING;
        node = (WAVE_HDR_NODE *)h_alloc(sizeof(WAVE_HDR_NODE));
        if (!node) return MMSYSERR_NOMEM;
        node->hdr = hdr;
        hdr->dwBytesRecorded = 0u;
        hdr->dwFlags = (hdr->dwFlags & ~WHDR_DONE) | WHDR_INQUEUE;
        EnterCriticalSection(&st->lock);
        if (st->tail) st->tail->next = node; else st->head = node;
        st->tail = node;
        LeaveCriticalSection(&st->lock);
        SetEvent(st->wakeEvent);
        return MMSYSERR_NOERROR;
    }
    case WIDM_START:
        if (!st) return MMSYSERR_INVALHANDLE;
        EnterCriticalSection(&st->lock);
        if (!st->started) {
            if (dev_ioctl(st->hDev, IOCTL_HDANT4_IN_START, NULL, 0, NULL, 0, NULL)) {
                st->started = TRUE;
            }
        }
        LeaveCriticalSection(&st->lock);
        SetEvent(st->wakeEvent);
        return MMSYSERR_NOERROR;
    case WIDM_STOP:
        return wid_stop_or_reset(st, FALSE);
    case WIDM_RESET:
        return wid_stop_or_reset(st, TRUE);
    case WIDM_GETPOS: {
        LPMMTIME pmmt = (LPMMTIME)dwParam1;
        uint32_t bytes, frames;
        if (!st || !pmmt || dwParam2 < sizeof(MMTIME)) return MMSYSERR_INVALPARAM;
        EnterCriticalSection(&st->lock);
        bytes = st->totalBytesRecorded;
        LeaveCriticalSection(&st->lock);
        frames = st->frameBytes ? (bytes / st->frameBytes) : 0u;
        if (pmmt->wType == TIME_SAMPLES) {
            pmmt->u.sample = frames;
        } else if (pmmt->wType == TIME_MS) {
            uint32_t rate = st->sampleRate ? st->sampleRate : 48000u;
            pmmt->u.ms = (frames / rate) * 1000u + ((frames % rate) * 1000u) / rate;
        } else {
            pmmt->wType = TIME_BYTES;
            pmmt->u.cb  = bytes;
        }
        return MMSYSERR_NOERROR;
    }
    case DRVM_INIT:
    case DRVM_EXIT:
    case DRVM_ENABLE:
    case DRVM_DISABLE:
        return MMSYSERR_NOERROR;
    case WIDM_PREPARE:
    case WIDM_UNPREPARE:
    default:
        return MMSYSERR_NOTSUPPORTED;
    }
}

/* =========================================================================
 * Audio Mixer Driver (mxdMessage - sndvol32.exe & Taskbar Speaker Icon)
 * ========================================================================= */
static void fill_mixer_line(LPMIXERLINEW ml, DWORD lineId) {
    DWORD cbStruct = ml->cbStruct;
    memset(ml, 0, cbStruct);
    ml->cbStruct = cbStruct;

    switch (lineId) {
    case LINEID_DST_SPEAKERS:
        ml->dwDestination   = 0u;
        ml->dwSource        = 0u;
        ml->dwLineID        = LINEID_DST_SPEAKERS;
        ml->fdwLine         = MIXERLINE_LINEF_ACTIVE;
        ml->dwComponentType = MIXERLINE_COMPONENTTYPE_DST_SPEAKERS;
        ml->cChannels       = 2u;
        ml->cConnections    = 1u;
        ml->cControls       = 2u;
        w_copy(ml->szShortName, MIXER_SHORT_NAME_CHARS, L"Volume");
        w_copy(ml->szName, MIXER_LONG_NAME_CHARS, L"Volume Control");
        ml->Target.dwType   = MIXERLINE_TARGETTYPE_UNDEFINED;
        break;

    case LINEID_SRC_WAVEOUT:
        ml->dwDestination   = 0u;
        ml->dwSource        = 0u;
        ml->dwLineID        = LINEID_SRC_WAVEOUT;
        ml->fdwLine         = MIXERLINE_LINEF_ACTIVE | MIXERLINE_LINEF_SOURCE;
        ml->dwComponentType = MIXERLINE_COMPONENTTYPE_SRC_WAVEOUT;
        ml->cChannels       = 2u;
        ml->cConnections    = 0u;
        ml->cControls       = 2u;
        w_copy(ml->szShortName, MIXER_SHORT_NAME_CHARS, L"Wave");
        w_copy(ml->szName, MIXER_LONG_NAME_CHARS, L"Wave");
        ml->Target.dwType         = MIXERLINE_TARGETTYPE_WAVEOUT;
        ml->Target.dwDeviceID     = 0u;
        ml->Target.wMid           = HDANT4_MID;
        ml->Target.wPid           = HDANT4_PID;
        ml->Target.vDriverVersion = HDANT4_DRIVER_VER;
        w_copy(ml->Target.szPname, MAXPNAMELEN, g_DevNameW);
        break;

    case LINEID_DST_WAVEIN:
        ml->dwDestination   = 1u;
        ml->dwSource        = 0u;
        ml->dwLineID        = LINEID_DST_WAVEIN;
        ml->fdwLine         = MIXERLINE_LINEF_ACTIVE;
        ml->dwComponentType = MIXERLINE_COMPONENTTYPE_DST_WAVEIN;
        ml->cChannels       = 2u;
        ml->cConnections    = 1u;
        ml->cControls       = 2u;
        w_copy(ml->szShortName, MIXER_SHORT_NAME_CHARS, L"Record");
        w_copy(ml->szName, MIXER_LONG_NAME_CHARS, L"Recording Control");
        ml->Target.dwType         = MIXERLINE_TARGETTYPE_WAVEIN;
        ml->Target.dwDeviceID     = 0u;
        ml->Target.wMid           = HDANT4_MID;
        ml->Target.wPid           = HDANT4_PID;
        ml->Target.vDriverVersion = HDANT4_DRIVER_VER;
        w_copy(ml->Target.szPname, MAXPNAMELEN, g_DevNameW);
        break;

    case LINEID_SRC_MIC:
        ml->dwDestination   = 1u;
        ml->dwSource        = 0u;
        ml->dwLineID        = LINEID_SRC_MIC;
        ml->fdwLine         = MIXERLINE_LINEF_ACTIVE | MIXERLINE_LINEF_SOURCE;
        ml->dwComponentType = MIXERLINE_COMPONENTTYPE_SRC_MICROPHONE;
        ml->cChannels       = 2u;
        ml->cConnections    = 0u;
        ml->cControls       = 1u;
        w_copy(ml->szShortName, MIXER_SHORT_NAME_CHARS, L"Mic");
        w_copy(ml->szName, MIXER_LONG_NAME_CHARS, L"Microphone");
        ml->Target.dwType   = MIXERLINE_TARGETTYPE_UNDEFINED;
        break;

    default:
        break;
    }
}

static void fill_mixer_control(LPMIXERCONTROLW mc, DWORD ctlId) {
    memset(mc, 0, sizeof(*mc));
    mc->cbStruct    = sizeof(MIXERCONTROLW);
    mc->dwControlID = ctlId;

    switch (ctlId) {
    case CTLID_OUT_VOL:
    case CTLID_WAVE_VOL:
    case CTLID_IN_VOL:
    case CTLID_MIC_VOL:
        mc->dwControlType         = MIXERCONTROL_CONTROLTYPE_VOLUME;
        mc->fdwControl            = 0u;
        mc->cMultipleItems        = 0u;
        mc->Bounds.dwMinimum      = 0u;
        mc->Bounds.dwMaximum      = 0xFFFFu;
        mc->Metrics.cSteps        = 64u;
        w_copy(mc->szShortName, MIXER_SHORT_NAME_CHARS, L"Volume");
        w_copy(mc->szName, MIXER_LONG_NAME_CHARS,
               (ctlId == CTLID_OUT_VOL)  ? L"Master Volume" :
               (ctlId == CTLID_WAVE_VOL) ? L"Wave Volume" :
               (ctlId == CTLID_IN_VOL)   ? L"Record Volume" : L"Mic Volume");
        break;

    case CTLID_OUT_MUTE:
    case CTLID_WAVE_MUTE:
    case CTLID_IN_MUTE:
        mc->dwControlType         = MIXERCONTROL_CONTROLTYPE_MUTE;
        mc->fdwControl            = MIXERCONTROL_CONTROLF_UNIFORM;
        mc->cMultipleItems        = 0u;
        mc->Bounds.lMinimum       = 0;
        mc->Bounds.lMaximum       = 1;
        mc->Metrics.cSteps        = 0u;
        w_copy(mc->szShortName, MIXER_SHORT_NAME_CHARS, L"Mute");
        w_copy(mc->szName, MIXER_LONG_NAME_CHARS,
               (ctlId == CTLID_OUT_MUTE)  ? L"Master Mute" :
               (ctlId == CTLID_WAVE_MUTE) ? L"Wave Mute" : L"Record Mute");
        break;

    default:
        break;
    }
}

static DWORD mxd_get_line_info_impl(LPMIXERLINEW ml, DWORD flags) {
    if (!ml || ml->cbStruct < sizeof(MIXERLINEW))
        return MMSYSERR_INVALPARAM;

    switch (flags & MIXER_GETLINEINFOF_QUERYMASK) {
    case MIXER_GETLINEINFOF_DESTINATION:
        if (ml->dwDestination == 0u) { fill_mixer_line(ml, LINEID_DST_SPEAKERS); return MMSYSERR_NOERROR; }
        if (ml->dwDestination == 1u) { fill_mixer_line(ml, LINEID_DST_WAVEIN);   return MMSYSERR_NOERROR; }
        return MIXERR_INVALLINE;

    case MIXER_GETLINEINFOF_SOURCE:
        if (ml->dwDestination == 0u && ml->dwSource == 0u) { fill_mixer_line(ml, LINEID_SRC_WAVEOUT); return MMSYSERR_NOERROR; }
        if (ml->dwDestination == 1u && ml->dwSource == 0u) { fill_mixer_line(ml, LINEID_SRC_MIC);     return MMSYSERR_NOERROR; }
        return MIXERR_INVALLINE;

    case MIXER_GETLINEINFOF_LINEID:
        if (ml->dwLineID == LINEID_DST_SPEAKERS || ml->dwLineID == LINEID_SRC_WAVEOUT ||
            ml->dwLineID == LINEID_DST_WAVEIN   || ml->dwLineID == LINEID_SRC_MIC) {
            fill_mixer_line(ml, ml->dwLineID);
            return MMSYSERR_NOERROR;
        }
        return MIXERR_INVALLINE;

    case MIXER_GETLINEINFOF_COMPONENTTYPE:
        switch (ml->dwComponentType) {
        case MIXERLINE_COMPONENTTYPE_DST_SPEAKERS:   fill_mixer_line(ml, LINEID_DST_SPEAKERS); return MMSYSERR_NOERROR;
        case MIXERLINE_COMPONENTTYPE_SRC_WAVEOUT:    fill_mixer_line(ml, LINEID_SRC_WAVEOUT);  return MMSYSERR_NOERROR;
        case MIXERLINE_COMPONENTTYPE_DST_WAVEIN:     fill_mixer_line(ml, LINEID_DST_WAVEIN);   return MMSYSERR_NOERROR;
        case MIXERLINE_COMPONENTTYPE_SRC_MICROPHONE: fill_mixer_line(ml, LINEID_SRC_MIC);      return MMSYSERR_NOERROR;
        default: return MIXERR_INVALLINE;
        }

    case MIXER_GETLINEINFOF_TARGETTYPE:
        if (ml->Target.dwType == MIXERLINE_TARGETTYPE_WAVEOUT) {
            fill_mixer_line(ml, LINEID_SRC_WAVEOUT);
            return MMSYSERR_NOERROR;
        }
        if (ml->Target.dwType == MIXERLINE_TARGETTYPE_WAVEIN) {
            fill_mixer_line(ml, LINEID_DST_WAVEIN);
            return MMSYSERR_NOERROR;
        }
        return MIXERR_INVALLINE;

    default:
        return MMSYSERR_INVALFLAG;
    }
}

/* Hide the recording destination and microphone line when there is no capture path. */
static DWORD mxd_get_line_info(LPMIXERLINEW ml, DWORD flags) {
    hdant4_caps_t caps;
    DWORD rc = mxd_get_line_info_impl(ml, flags);
    if (rc == MMSYSERR_NOERROR &&
        (ml->dwLineID == LINEID_DST_WAVEIN || ml->dwLineID == LINEID_SRC_MIC) &&
        !(query_hw_caps(&caps) && (caps.flags & HDANT4_CAP_CAPTURE))) {
        return MIXERR_INVALLINE;
    }
    return rc;
}

static DWORD mxd_get_line_controls(LPMIXERLINECONTROLSW mlc, DWORD flags) {
    if (!mlc || mlc->cbStruct < sizeof(MIXERLINECONTROLSW) ||
        !mlc->pamxctrl || mlc->cbmxctrl < sizeof(MIXERCONTROLW)) {
        return MMSYSERR_INVALPARAM;
    }

    switch (flags & MIXER_GETLINECONTROLSF_QUERYMASK) {
    case MIXER_GETLINECONTROLSF_ALL:
        if (mlc->dwLineID == LINEID_DST_SPEAKERS && mlc->cControls >= 2u) {
            fill_mixer_control(&mlc->pamxctrl[0], CTLID_OUT_VOL);
            fill_mixer_control(&mlc->pamxctrl[1], CTLID_OUT_MUTE);
            return MMSYSERR_NOERROR;
        }
        if (mlc->dwLineID == LINEID_SRC_WAVEOUT && mlc->cControls >= 2u) {
            fill_mixer_control(&mlc->pamxctrl[0], CTLID_WAVE_VOL);
            fill_mixer_control(&mlc->pamxctrl[1], CTLID_WAVE_MUTE);
            return MMSYSERR_NOERROR;
        }
        if (mlc->dwLineID == LINEID_DST_WAVEIN && mlc->cControls >= 2u) {
            fill_mixer_control(&mlc->pamxctrl[0], CTLID_IN_VOL);
            fill_mixer_control(&mlc->pamxctrl[1], CTLID_IN_MUTE);
            return MMSYSERR_NOERROR;
        }
        if (mlc->dwLineID == LINEID_SRC_MIC && mlc->cControls >= 1u) {
            fill_mixer_control(&mlc->pamxctrl[0], CTLID_MIC_VOL);
            return MMSYSERR_NOERROR;
        }
        return MIXERR_INVALLINE;

    case MIXER_GETLINECONTROLSF_ONEBYID:
        if (mlc->dwControlID <= CTLID_MIC_VOL && mlc->cControls >= 1u) {
            fill_mixer_control(&mlc->pamxctrl[0], mlc->dwControlID);
            return MMSYSERR_NOERROR;
        }
        return MIXERR_INVALCONTROL;

    case MIXER_GETLINECONTROLSF_ONEBYTYPE:
        if (mlc->cControls < 1u) return MMSYSERR_INVALPARAM;
        if (mlc->dwControlType == MIXERCONTROL_CONTROLTYPE_VOLUME) {
            if (mlc->dwLineID == LINEID_DST_SPEAKERS) { fill_mixer_control(&mlc->pamxctrl[0], CTLID_OUT_VOL);  return MMSYSERR_NOERROR; }
            if (mlc->dwLineID == LINEID_SRC_WAVEOUT)  { fill_mixer_control(&mlc->pamxctrl[0], CTLID_WAVE_VOL); return MMSYSERR_NOERROR; }
            if (mlc->dwLineID == LINEID_DST_WAVEIN)   { fill_mixer_control(&mlc->pamxctrl[0], CTLID_IN_VOL);   return MMSYSERR_NOERROR; }
            if (mlc->dwLineID == LINEID_SRC_MIC)      { fill_mixer_control(&mlc->pamxctrl[0], CTLID_MIC_VOL);  return MMSYSERR_NOERROR; }
        }
        if (mlc->dwControlType == MIXERCONTROL_CONTROLTYPE_MUTE) {
            if (mlc->dwLineID == LINEID_DST_SPEAKERS) { fill_mixer_control(&mlc->pamxctrl[0], CTLID_OUT_MUTE);  return MMSYSERR_NOERROR; }
            if (mlc->dwLineID == LINEID_SRC_WAVEOUT)  { fill_mixer_control(&mlc->pamxctrl[0], CTLID_WAVE_MUTE); return MMSYSERR_NOERROR; }
            if (mlc->dwLineID == LINEID_DST_WAVEIN)   { fill_mixer_control(&mlc->pamxctrl[0], CTLID_IN_MUTE);   return MMSYSERR_NOERROR; }
        }
        return MIXERR_INVALCONTROL;

    default:
        return MMSYSERR_INVALFLAG;
    }
}

static DWORD mxd_get_control_details(LPMIXERCONTROLDETAILS mcd, DWORD flags) {
    HANDLE h;
    hdant4_mixer_t mx;
    DWORD ret = 0u;

    if (!mcd || mcd->cbStruct < sizeof(MIXERCONTROLDETAILS) || !mcd->paDetails || mcd->cChannels == 0u)
        return MMSYSERR_INVALPARAM;
    if ((flags & MIXER_GETCONTROLDETAILSF_QUERYMASK) != MIXER_GETCONTROLDETAILSF_VALUE)
        return MMSYSERR_NOTSUPPORTED;

    h = open_kernel_dev();
    if (h == INVALID_HANDLE_VALUE) return MMSYSERR_NODRIVER;
    if (!dev_ioctl(h, IOCTL_HDANT4_GET_MIXER, NULL, 0, &mx, sizeof(mx), &ret) || ret < sizeof(mx)) {
        CloseHandle(h);
        return MMSYSERR_ERROR;
    }
    CloseHandle(h);

    switch (mcd->dwControlID) {
    case CTLID_OUT_VOL:
    case CTLID_WAVE_VOL: {
        LPMIXERCONTROLDETAILS_UNSIGNED u = (LPMIXERCONTROLDETAILS_UNSIGNED)mcd->paDetails;
        if (mcd->cbDetails < sizeof(*u)) return MMSYSERR_INVALPARAM;
        if (mcd->cChannels == 1u) {
            u[0].dwValue = (mx.out_vol_l > mx.out_vol_r) ? mx.out_vol_l : mx.out_vol_r;
        } else {
            u[0].dwValue = mx.out_vol_l;
            u[1].dwValue = mx.out_vol_r;
        }
        return MMSYSERR_NOERROR;
    }
    case CTLID_OUT_MUTE:
    case CTLID_WAVE_MUTE: {
        LPMIXERCONTROLDETAILS_BOOLEAN b = (LPMIXERCONTROLDETAILS_BOOLEAN)mcd->paDetails;
        if (mcd->cbDetails < sizeof(*b)) return MMSYSERR_INVALPARAM;
        b[0].fValue = mx.out_mute ? 1 : 0;
        return MMSYSERR_NOERROR;
    }
    case CTLID_IN_VOL:
    case CTLID_MIC_VOL: {
        LPMIXERCONTROLDETAILS_UNSIGNED u = (LPMIXERCONTROLDETAILS_UNSIGNED)mcd->paDetails;
        if (mcd->cbDetails < sizeof(*u)) return MMSYSERR_INVALPARAM;
        if (mcd->cChannels == 1u) {
            u[0].dwValue = (mx.in_vol_l > mx.in_vol_r) ? mx.in_vol_l : mx.in_vol_r;
        } else {
            u[0].dwValue = mx.in_vol_l;
            u[1].dwValue = mx.in_vol_r;
        }
        return MMSYSERR_NOERROR;
    }
    case CTLID_IN_MUTE: {
        LPMIXERCONTROLDETAILS_BOOLEAN b = (LPMIXERCONTROLDETAILS_BOOLEAN)mcd->paDetails;
        if (mcd->cbDetails < sizeof(*b)) return MMSYSERR_INVALPARAM;
        b[0].fValue = mx.in_mute ? 1 : 0;
        return MMSYSERR_NOERROR;
    }
    default:
        return MIXERR_INVALCONTROL;
    }
}

static DWORD mxd_set_control_details(LPMIXERCONTROLDETAILS mcd, DWORD flags) {
    HANDLE h;
    hdant4_mixer_t mx;
    BOOL ok;

    if (!mcd || mcd->cbStruct < sizeof(MIXERCONTROLDETAILS) || !mcd->paDetails || mcd->cChannels == 0u)
        return MMSYSERR_INVALPARAM;
    if ((flags & MIXER_SETCONTROLDETAILSF_QUERYMASK) != MIXER_SETCONTROLDETAILSF_VALUE)
        return MMSYSERR_NOTSUPPORTED;

    memset(&mx, 0, sizeof(mx));
    switch (mcd->dwControlID) {
    case CTLID_OUT_VOL:
    case CTLID_WAVE_VOL: {
        const MIXERCONTROLDETAILS_UNSIGNED *u = (const MIXERCONTROLDETAILS_UNSIGNED *)mcd->paDetails;
        if (mcd->cbDetails < sizeof(*u)) return MMSYSERR_INVALPARAM;
        mx.mask = HDANT4_MIXER_SET_OUT_VOL;
        mx.out_vol_l = (uint16_t)(u[0].dwValue > 0xFFFFu ? 0xFFFFu : u[0].dwValue);
        mx.out_vol_r = (mcd->cChannels >= 2u)
                       ? (uint16_t)(u[1].dwValue > 0xFFFFu ? 0xFFFFu : u[1].dwValue)
                       : mx.out_vol_l;
        break;
    }
    case CTLID_OUT_MUTE:
    case CTLID_WAVE_MUTE: {
        const MIXERCONTROLDETAILS_BOOLEAN *b = (const MIXERCONTROLDETAILS_BOOLEAN *)mcd->paDetails;
        if (mcd->cbDetails < sizeof(*b)) return MMSYSERR_INVALPARAM;
        mx.mask = HDANT4_MIXER_SET_OUT_MUTE;
        mx.out_mute = b[0].fValue ? 1u : 0u;
        break;
    }
    case CTLID_IN_VOL:
    case CTLID_MIC_VOL: {
        const MIXERCONTROLDETAILS_UNSIGNED *u = (const MIXERCONTROLDETAILS_UNSIGNED *)mcd->paDetails;
        if (mcd->cbDetails < sizeof(*u)) return MMSYSERR_INVALPARAM;
        mx.mask = HDANT4_MIXER_SET_IN_VOL;
        mx.in_vol_l = (uint16_t)(u[0].dwValue > 0xFFFFu ? 0xFFFFu : u[0].dwValue);
        mx.in_vol_r = (mcd->cChannels >= 2u)
                      ? (uint16_t)(u[1].dwValue > 0xFFFFu ? 0xFFFFu : u[1].dwValue)
                      : mx.in_vol_l;
        break;
    }
    case CTLID_IN_MUTE: {
        const MIXERCONTROLDETAILS_BOOLEAN *b = (const MIXERCONTROLDETAILS_BOOLEAN *)mcd->paDetails;
        if (mcd->cbDetails < sizeof(*b)) return MMSYSERR_INVALPARAM;
        mx.mask = HDANT4_MIXER_SET_IN_MUTE;
        mx.in_mute = b[0].fValue ? 1u : 0u;
        break;
    }
    default:
        return MIXERR_INVALCONTROL;
    }

    h = open_kernel_dev();
    if (h == INVALID_HANDLE_VALUE) return MMSYSERR_NODRIVER;
    ok = dev_ioctl(h, IOCTL_HDANT4_SET_MIXER, &mx, sizeof(mx), NULL, 0, NULL);
    CloseHandle(h);
    if (!ok) return MMSYSERR_ERROR;

    notify_mixer_control_change(mcd->dwControlID);
    if (mcd->dwControlID == CTLID_OUT_VOL)  notify_mixer_control_change(CTLID_WAVE_VOL);
    if (mcd->dwControlID == CTLID_WAVE_VOL) notify_mixer_control_change(CTLID_OUT_VOL);
    if (mcd->dwControlID == CTLID_OUT_MUTE)  notify_mixer_control_change(CTLID_WAVE_MUTE);
    if (mcd->dwControlID == CTLID_WAVE_MUTE) notify_mixer_control_change(CTLID_OUT_MUTE);
    return MMSYSERR_NOERROR;
}

DWORD APIENTRY mxdMessage(
    UINT uDeviceID, UINT uMsg, DWORD_PTR dwUser, DWORD_PTR dwParam1, DWORD_PTR dwParam2)
{
    switch (uMsg) {
    case MXDM_GETNUMDEVS: {
        hdant4_caps_t caps;
        return query_hw_caps(&caps) ? 1u : 0u;
    }
    case MXDM_GETDEVCAPS: {
        MIXERCAPSW caps;
        hdant4_caps_t hwCaps;
        DWORD sz;
        if (uDeviceID != 0u) return MMSYSERR_BADDEVICEID;
        if (!dwParam1 || dwParam2 == 0) return MMSYSERR_INVALPARAM;
        memset(&caps, 0, sizeof(caps));
        caps.wMid           = HDANT4_MID;
        caps.wPid           = HDANT4_PID;
        caps.vDriverVersion = HDANT4_DRIVER_VER;
        w_copy(caps.szPname, MAXPNAMELEN, g_DevNameW);
        caps.fdwSupport     = 0u;
        caps.cDestinations  = (query_hw_caps(&hwCaps) && (hwCaps.flags & HDANT4_CAP_CAPTURE)) ? 2u : 1u;
        sz = (dwParam2 < sizeof(caps)) ? (DWORD)dwParam2 : (DWORD)sizeof(caps);
        memcpy((void *)dwParam1, &caps, sz);
        return MMSYSERR_NOERROR;
    }
    case MXDM_OPEN: {
        LPMIXEROPENDESC desc = (LPMIXEROPENDESC)dwParam1;
        DWORD i;
        if (uDeviceID != 0u) return MMSYSERR_BADDEVICEID;
        if (!desc) return MMSYSERR_INVALPARAM;
        EnterCriticalSection(&g_MixerLock);
        for (i = 0; i < HDANT4_MAX_MIXER_CLIENTS; i++) {
            if (!g_MixerClients[i].used) {
                g_MixerClients[i].used       = TRUE;
                g_MixerClients[i].hmx        = desc->hmx;
                g_MixerClients[i].dwCallback = desc->dwCallback;
                g_MixerClients[i].dwInstance = desc->dwInstance;
                g_MixerClients[i].dwFlags    = (DWORD)dwParam2;
                *(DWORD_PTR *)dwUser         = (DWORD_PTR)(i + 1u);
                LeaveCriticalSection(&g_MixerLock);
                return MMSYSERR_NOERROR;
            }
        }
        LeaveCriticalSection(&g_MixerLock);
        return MMSYSERR_ALLOCATED;
    }
    case MXDM_CLOSE: {
        DWORD idx = (DWORD)dwUser;
        if (idx >= 1u && idx <= HDANT4_MAX_MIXER_CLIENTS) {
            EnterCriticalSection(&g_MixerLock);
            memset(&g_MixerClients[idx - 1u], 0, sizeof(g_MixerClients[0]));
            LeaveCriticalSection(&g_MixerLock);
        }
        return MMSYSERR_NOERROR;
    }
    case MXDM_GETLINEINFO:
        return mxd_get_line_info((LPMIXERLINEW)dwParam1, (DWORD)dwParam2);
    case MXDM_GETLINECONTROLS:
        return mxd_get_line_controls((LPMIXERLINECONTROLSW)dwParam1, (DWORD)dwParam2);
    case MXDM_GETCONTROLDETAILS:
        return mxd_get_control_details((LPMIXERCONTROLDETAILS)dwParam1, (DWORD)dwParam2);
    case MXDM_SETCONTROLDETAILS:
        return mxd_set_control_details((LPMIXERCONTROLDETAILS)dwParam1, (DWORD)dwParam2);
    case DRVM_INIT:
    case DRVM_EXIT:
    case DRVM_ENABLE:
    case DRVM_DISABLE:
        return MMSYSERR_NOERROR;
    default:
        return MMSYSERR_NOTSUPPORTED;
    }
}

/* =========================================================================
 * Installable Driver Lifecycle (DriverProc & DllMain)
 * ========================================================================= */
LRESULT CALLBACK DriverProc(
    DWORD_PTR dwDriverId, HDRVR hDriver, UINT uMsg, LPARAM lParam1, LPARAM lParam2)
{
    switch (uMsg) {
    case DRV_LOAD:
    case DRV_FREE:
    case DRV_ENABLE:
    case DRV_DISABLE:
    case DRV_OPEN:
    case DRV_CLOSE:
    case DRV_INSTALL:
    case DRV_REMOVE:
        return 1;
    case DRV_QUERYCONFIGURE:
        return 0;
    default:
        return DefDriverProc(dwDriverId, hDriver, uMsg, lParam1, lParam2);
    }
}

BOOL WINAPI DllMain(HINSTANCE hInst, DWORD fdwReason, LPVOID lpvReserved) {
    (void)lpvReserved;
    if (fdwReason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hInst);
        InitializeCriticalSection(&g_MixerLock);
        g_MixerLockInit = TRUE;
        memset(g_MixerClients, 0, sizeof(g_MixerClients));
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        if (g_MixerLockInit) {
            DeleteCriticalSection(&g_MixerLock);
            g_MixerLockInit = FALSE;
        }
    }
    return TRUE;
}
