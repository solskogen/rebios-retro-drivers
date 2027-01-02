/*
 * inst_universal.c - Universal Multi-OS Self-Contained Board Driver Installer
 *
 * Single PE32 GUI executable (<board>.exe, Subsystem 4.0, zero CRT DLLs,
 * importing ONLY kernel32.dll + user32.dll) that runs natively across:
 *   - Windows 95 / 98 / 98SE / Me   -> dispatches embedded Win98 sub-installer
 *   - Windows NT 4.0                -> dispatches embedded NT4 sub-installer
 *   - Windows 2000 SP4 / XP (x86)   -> dispatches embedded Win2k/XP sub-installer
 *   - Windows XP x64 Edition        -> detects WOW64 and spawns native 64-bit
 *                                      AMD64 XP x64 sub-installer
 *
 * All CLI flags (/PREPAREBOOT, /S, /SILENT, /NOREBOOT, /NOIGFX, /XHCITAKEOVER,
 * /NORAMLIMIT, /REINSTALL, /EXTRACT:<dir>, /UNPACK <dir>, /?) are forwarded
 * transparently, and temporary unpacked files in %TEMP% are cleaned up both on
 * exit and on subsequent startups (in case the child triggered an immediate reboot).
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stddef.h>
#include <stdint.h>

#include "unilz.h"
#include "cli_parse.h"
#include "universal_payload.h"

/* ---- Minimal freestanding string helpers -------------------------------- */

static char to_upper_ch(char c) {
    if (c >= 'a' && c <= 'z') return (char)(c - ('a' - 'A'));
    return c;
}

static size_t s_len(const char *s) {
    size_t n = 0u;
    while (s && s[n]) n++;
    return n;
}

static void s_copy(char *dst, size_t cap, const char *src) {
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

static void s_cat(char *dst, size_t cap, const char *src) {
    size_t d = s_len(dst);
    if (d < cap) {
        s_copy(dst + d, cap - d, src);
    }
}

static void s_join_path(char *dst, size_t cap, const char *dir, const char *file) {
    size_t n;
    s_copy(dst, cap, dir);
    n = s_len(dst);
    if (n > 0u && dst[n - 1u] != '\\' && dst[n - 1u] != '/' && n + 1u < cap) {
        dst[n] = '\\';
        dst[n + 1u] = '\0';
    }
    s_cat(dst, cap, file);
}

static void u32_to_hex(uint32_t v, char *out) {
    static const char kHex[16] = {
        '0','1','2','3','4','5','6','7','8','9','A','B','C','D','E','F'
    };
    int i;
    for (i = 0; i < 8; i++) {
        out[7 - i] = kHex[v & 0xFu];
        v >>= 4;
    }
    out[8] = '\0';
}

/* ---- Static global path buffers (keeps stack frames tiny) --------------- */

static char            g_TempDir[MAX_PATH];
static char            g_WinDir[MAX_PATH];
static char            g_ChildExe[MAX_PATH];
static char            g_SweepPattern[MAX_PATH];
static char            g_SweepPath[MAX_PATH];
static char            g_ChildCmd[2048];
static WIN32_FIND_DATAA g_FindData;

/* ---- OS Detection ------------------------------------------------------- */

static int DetectRunningOsSlot(void) {
    DWORD ver = GetVersion();
    DWORD major = ver & 0xFFu;
    DWORD minor = (ver >> 8) & 0xFFu;
    BOOL isWin9x = ((ver & 0x80000000u) != 0u) ? TRUE : FALSE;

    if (isWin9x) {
        if (major == 4u) {
            return (int)OS_SLOT_WIN98; /* Win95 / Win98 / Win98 SE / WinMe */
        }
        return -1;
    }

    /* Windows NT family: check WOW64 first for 64-bit Windows XP x64 */
    {
        typedef BOOL (WINAPI *PFN_ISWOW64PROCESS)(HANDLE, PBOOL);
        HMODULE hK32 = GetModuleHandleA("kernel32.dll");
        PFN_ISWOW64PROCESS pIsWow64 = NULL;
        if (hK32) {
            FARPROC fp = GetProcAddress(hK32, "IsWow64Process");
            memcpy(&pIsWow64, &fp, sizeof(pIsWow64));
        }
        if (pIsWow64) {
            BOOL isWow64 = FALSE;
            if (pIsWow64(GetCurrentProcess(), &isWow64) && isWow64) {
                if (major > 5u || (major == 5u && minor >= 2u)) {
                    return (int)OS_SLOT_WINXP64;
                }
                return -1;
            }
        }
    }

    if (major == 4u) {
        return (int)OS_SLOT_NT4;
    }
    if (major >= 5u) {
        return (int)OS_SLOT_WIN2K;
    }
    return -1;
}

/* ---- Command-line inspection -------------------------------------------- */

static void InspectCliFlags(const char *tail, BOOL *outSilent, BOOL *outHelp) {
    const char *p = tail;
    char tok[128];
    *outSilent = FALSE;
    *outHelp = FALSE;

    while (cli_next_token(&p, tok, sizeof(tok))) {
        if (cli_match_switch(tok, "S") || cli_match_switch(tok, "SILENT")) {
            *outSilent = TRUE;
        } else if (cli_match_switch(tok, "?") ||
                   cli_match_switch(tok, "H") ||
                   cli_match_switch(tok, "HELP")) {
            *outHelp = TRUE;
        }
    }
}

/* ---- Temporary directory & stale-binary cleanup ------------------------- */

static void ResolveWritableTempDir(void) {
    DWORD n;
    memset(g_TempDir, 0, sizeof(g_TempDir));
    memset(g_WinDir, 0, sizeof(g_WinDir));

    GetWindowsDirectoryA(g_WinDir, sizeof(g_WinDir));
    n = GetTempPathA(sizeof(g_TempDir), g_TempDir);
    if (n == 0u || n >= sizeof(g_TempDir) || g_TempDir[0] == '\0') {
        if (g_WinDir[0] != '\0') {
            s_join_path(g_TempDir, sizeof(g_TempDir), g_WinDir, "TEMP");
        } else {
            s_copy(g_TempDir, sizeof(g_TempDir), "C:\\");
        }
    }
    CreateDirectoryA(g_TempDir, NULL);
}

static void SweepStaleTempInstallers(void) {
    HANDLE hFind;
    char prefix[64];
    s_copy(prefix, sizeof(prefix), UNI_BOARD_ID "_inst_*.exe");
    s_join_path(g_SweepPattern, sizeof(g_SweepPattern), g_TempDir, prefix);

    hFind = FindFirstFileA(g_SweepPattern, &g_FindData);
    if (hFind == INVALID_HANDLE_VALUE) return;
    do {
        if ((g_FindData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
            s_join_path(g_SweepPath, sizeof(g_SweepPath), g_TempDir, g_FindData.cFileName);
            /* Ignore failure if another live instance currently holds its own EXE open */
            (void)DeleteFileA(g_SweepPath);
        }
    } while (FindNextFileA(hFind, &g_FindData));
    FindClose(hFind);
}

static BOOL WriteTempSubInstaller(int slot, const char *destPath) {
    const UNI_SLOT_META *m = &g_UniSlots[slot];
    uint8_t *rawBuf;
    const uint8_t *slice;
    uint32_t gotCrc;
    HANDLE hFile;
    DWORD written = 0u;

    if ((uint64_t)m->offset + (uint64_t)m->size > (uint64_t)UNI_RAW_TOTAL_BYTES) {
        return FALSE;
    }

    rawBuf = (uint8_t *)VirtualAlloc(NULL, UNI_RAW_TOTAL_BYTES,
                                     MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!rawBuf) {
        return FALSE;
    }

    if (unilz_decompress(g_UniCompData, UNI_COMP_TOTAL_BYTES,
                         rawBuf, UNI_RAW_TOTAL_BYTES) != 0) {
        VirtualFree(rawBuf, 0u, MEM_RELEASE);
        return FALSE;
    }

    slice = rawBuf + m->offset;
    gotCrc = unilz_crc32(slice, m->size);
    if (gotCrc != m->crc32) {
        VirtualFree(rawBuf, 0u, MEM_RELEASE);
        return FALSE;
    }

    hFile = CreateFileA(destPath, GENERIC_WRITE, 0u, NULL,
                        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) {
        VirtualFree(rawBuf, 0u, MEM_RELEASE);
        return FALSE;
    }

    if (!WriteFile(hFile, slice, m->size, &written, NULL) || written != m->size) {
        CloseHandle(hFile);
        DeleteFileA(destPath);
        VirtualFree(rawBuf, 0u, MEM_RELEASE);
        return FALSE;
    }

    CloseHandle(hFile);
    VirtualFree(rawBuf, 0u, MEM_RELEASE);
    return TRUE;
}

/* ---- Freestanding Win32 Entry Point ------------------------------------- */

void __stdcall WinMainCRTStartup(void) {
    const char *cmdTail = cli_skip_argv0(GetCommandLineA());
    BOOL bSilent = FALSE;
    BOOL bHelp = FALSE;
    int slot = DetectRunningOsSlot();
    char pidHex[16];
    char childName[64];
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    DWORD exitCode = 1u;

    InspectCliFlags(cmdTail, &bSilent, &bHelp);

    if (bHelp) {
        const char *osLabel = (slot >= 0 && slot < (int)OS_SLOT_COUNT)
                              ? g_UniSlots[slot].label
                              : "Unsupported Windows version";
        static char s_helpMsg[1536];
        memset(s_helpMsg, 0, sizeof(s_helpMsg));
        s_copy(s_helpMsg, sizeof(s_helpMsg),
               UNI_TITLE "\n"
               "Board: " UNI_BOARD_NAME " (" UNI_BOARD_SOC ")\n"
               "Detected OS: ");
        s_cat(s_helpMsg, sizeof(s_helpMsg), osLabel);
        s_cat(s_helpMsg, sizeof(s_helpMsg),
              "\n\nUsage: " UNI_EXE_NAME " [options]\n\n"
              "  (no args)         Open interactive GUI installer for this Windows version\n"
              "  /PREPAREBOOT      Stage boot-only Start=0 storage drivers inside VM (NT4/2k/XP/XP64)\n"
              "  /S, /SILENT       Unattended installation\n"
              "  /NOREBOOT         Suppress restart prompt after installation\n"
              "  /NOIGFX           Skip Intel display driver\n"
              "  /XHCITAKEOVER     Enable xHCI USB 3.x takeover (internal NVMe/eMMC boot only)\n"
              "  /NORAMLIMIT       Skip writing SYSTEM.INI >512 MB RAM limits (Win98/Me)\n"
              "  /REINSTALL             Re-queue already bound devices (Win98/Me)\n"
              "  /TRIM[:<ALL|Drv:|MiB>] Deallocate unused NTFS/FAT16/FAT32 NVMe blocks (all OSes)\n"
              "  /NVMEPROF              Save live Win98/Me NVMe telemetry to C:\\nvme98_prof.txt\n"
              "  /EXTRACT:<dir>    Extract embedded drivers & INFs for this OS to <dir>\n"
              "  /?, /H, /HELP     Show this help message (all switches are case-insensitive)");
        MessageBoxA(NULL, s_helpMsg, UNI_EXE_NAME, MB_OK | MB_ICONINFORMATION);
        ExitProcess(0u);
    }

    if (slot < 0 || slot >= (int)OS_SLOT_COUNT) {
        if (!bSilent) {
            MessageBoxA(
                NULL,
                UNI_EXE_NAME " supports Windows 98 / 98SE / Me, Windows NT 4.0,\n"
                "Windows 2000 SP4, Windows XP (32-bit), and Windows XP x64 Edition.",
                UNI_TITLE,
                MB_OK | MB_ICONERROR);
        }
        ExitProcess(1u);
    }

    ResolveWritableTempDir();
    SweepStaleTempInstallers();

    u32_to_hex((uint32_t)GetCurrentProcessId(), pidHex);
    s_copy(childName, sizeof(childName), UNI_BOARD_ID "_inst_");
    s_cat(childName, sizeof(childName), pidHex);
    s_cat(childName, sizeof(childName), ".exe");
    s_join_path(g_ChildExe, sizeof(g_ChildExe), g_TempDir, childName);

    if (!WriteTempSubInstaller(slot, g_ChildExe)) {
        /* Fallback to %WINDIR% if %TEMP% was on a read-only/full volume */
        if (g_WinDir[0] != '\0') {
            s_join_path(g_ChildExe, sizeof(g_ChildExe), g_WinDir, childName);
        }
        if (!WriteTempSubInstaller(slot, g_ChildExe)) {
            if (!bSilent) {
                MessageBoxA(
                    NULL,
                    "Failed to unpack or verify embedded driver installer payload.\n"
                    "Check free disk space in %TEMP% and verify the installer file is intact.",
                    UNI_TITLE,
                    MB_OK | MB_ICONERROR);
            }
            ExitProcess(1u);
        }
    }

    memset(g_ChildCmd, 0, sizeof(g_ChildCmd));
    s_copy(g_ChildCmd, sizeof(g_ChildCmd), "\"");
    s_cat(g_ChildCmd, sizeof(g_ChildCmd), g_ChildExe);
    s_cat(g_ChildCmd, sizeof(g_ChildCmd), "\"");
    if (cmdTail[0] != '\0') {
        s_cat(g_ChildCmd, sizeof(g_ChildCmd), " ");
        s_cat(g_ChildCmd, sizeof(g_ChildCmd), cmdTail);
    }

    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);

    if (!CreateProcessA(g_ChildExe, g_ChildCmd, NULL, NULL, FALSE,
                        0u, NULL, NULL, &si, &pi)) {
        DeleteFileA(g_ChildExe);
        if (!bSilent) {
            MessageBoxA(
                NULL,
                "Failed to launch unpacked OS installer module.",
                UNI_TITLE,
                MB_OK | MB_ICONERROR);
        }
        ExitProcess(1u);
    }

    WaitForSingleObject(pi.hProcess, INFINITE);
    if (!GetExitCodeProcess(pi.hProcess, &exitCode)) {
        exitCode = 1u;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    (void)DeleteFileA(g_ChildExe);
    ExitProcess(exitCode);
}
