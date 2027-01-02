/*
 * inst98.c - Unified Self-Contained Windows 98 / 98SE / Me Driver Pack Installer
 *            for ReBIOS Retro Drivers (board metadata generated from boards/<board>.json)
 *
 * Toolchain: i686-w64-mingw32-gcc -nostdlib (freestanding Win32 GUI/CLI app).
 * Target OS: Windows 95 / 98 / 98SE / Millennium Edition (Me) (strict Win9x
 *            KERNEL32/USER32/GDI32/ADVAPI32 imports only; zero CRT DLL or
 *            NT-only API dependencies).
 *
 * CLI flags (case-insensitive):
 *   /S or /SILENT     Unattended silent install of selected groups (writes INSTALL.LOG)
 *   /NOREBOOT         Do not prompt to restart Windows on completion
 *   /NOIGFX           Skip Display VBE/GOP driver (igfx98.drv / igfx98.vxd)
 *   /XHCITAKEOVER     Enable xHCI full USB 3.2 takeover (internal eMMC boot only)
 *   /NORAMLIMIT       Skip adding SYSTEM.INI 512 MB RAM safety limits
 *   /EXTRACT:<dir>    Extract all embedded drivers & INFs to <dir> only
 *   /? or /H          Show command-line usage
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stddef.h>
#include "payload_data.h"
#include "cli_parse.h"
#include "../common/nvme98_prof.h"
#include "../common/fat_trim.h"

/* Win98 Setup/Configuration Manager flags */
#ifndef CONFIGFLAG_DISABLED
#define CONFIGFLAG_DISABLED       0x00000001u
#endif
#ifndef CONFIGFLAG_REINSTALL
#define CONFIGFLAG_REINSTALL      0x00000020u
#endif
#ifndef CONFIGFLAG_FAILEDINSTALL
#define CONFIGFLAG_FAILEDINSTALL  0x00000040u
#endif
#ifndef HKEY_DYN_DATA
#define HKEY_DYN_DATA             ((HKEY)(ULONG_PTR)0x80000006u)
#endif

/* Control IDs */
#define ID_CHK_BASE     100
#define ID_CHK_CHIPSET  (ID_CHK_BASE + 0)
#define ID_CHK_EMMC     (ID_CHK_BASE + 1)
#define ID_CHK_USB      (ID_CHK_BASE + 2)
#define ID_CHK_AUDIO    (ID_CHK_BASE + 3)
#define ID_CHK_DISPLAY  (ID_CHK_BASE + 4)
#define ID_CHK_NET      (ID_CHK_BASE + 5)
#define ID_CHK_PLATFORM      (ID_CHK_BASE + 6)
#define ID_CHK_XHCI_TAKEOVER (ID_CHK_BASE + NUM_GROUPS)
#define ID_CHK_RAM_LIMIT     (ID_CHK_BASE + NUM_GROUPS + 1)

#define ID_EDIT_LOG     200
#define ID_BTN_INSTALL  IDOK
#define ID_BTN_EXTRACT  201
#define ID_BTN_CLOSE    IDCANCEL
#define ID_LBL_STATUS   202
#define ID_BTN_TRIM     203

#define NUM_GROUPS      7

static const char * const g_GroupLabels[NUM_GROUPS] = {
    BOARD_GROUP_LABEL_0,
    BOARD_GROUP_LABEL_1,
    BOARD_GROUP_LABEL_2,
    BOARD_GROUP_LABEL_3,
    BOARD_GROUP_LABEL_4,
    BOARD_GROUP_LABEL_5,
    BOARD_GROUP_LABEL_6
};

/* Global static buffers (keep stack frames tiny to avoid __chkstk) */
static HWND   g_hMainWnd    = NULL;
static HWND   g_hEditLog    = NULL;
static HWND   g_hLblStatus  = NULL;
static HANDLE g_hLogFile    = INVALID_HANDLE_VALUE;
static BOOL   g_bBusy       = FALSE;
static BOOL   g_bSilent     = FALSE;
static BOOL   g_bNoReboot   = FALSE;
static BOOL   g_bNoIgfx     = FALSE;
static BOOL   g_bXhciTakeover = FALSE;
static BOOL   g_bRamLimit     = TRUE;
static BOOL   g_bForceReinstall = FALSE;
static BOOL   g_bIsWinMe      = FALSE;
static BOOL   g_bDumpNvmeProf = FALSE;
static BOOL   g_bRunNvmeTrim  = FALSE;
static DWORD  g_NvmeTrimMib   = 0u; /* 0 = trim 100% of unused FAT16/FAT32 clusters */
static char   g_NvmeTrimDrive = '\0';
static char   g_NvmeProfPath[MAX_PATH];
static char   g_ExtractArg[MAX_PATH];

static char   g_WinDir[MAX_PATH];
static char   g_StageDir[MAX_PATH];
static char   g_LogBuf[32768];
static DWORD  g_LogLen      = 0;

static char   g_TmpPath[MAX_PATH];
static char   g_TmpPath2[MAX_PATH];
static char   g_WinInit[MAX_PATH];
static char   g_ShortDest[MAX_PATH];
static char   g_ShortNew[MAX_PATH];
static char   g_RegBuf[8192];
static char   g_HwBuf[1024];
static char   g_CompBuf[1024];
static char   g_DrvVal[256];
static char   g_ClassSub[512];
static char   g_InfPathVal[MAX_PATH];
static char   g_EnumSub[512];
static char   g_BusSub[256];
static char   g_DevSub[256];
static char   g_InstKey[256];
static char   g_DevKey[256];
static char   g_MaxPhysBuf[64];
static WIN32_FIND_DATAA g_FindData;
static WIN32_FIND_DATAA g_ScanFindData;
static char   g_SrcPathBuf[MAX_PATH];
static char   g_CabProbeBuf[MAX_PATH];
static char   g_SysDir[MAX_PATH];
static char   g_SysDriversDir[MAX_PATH];
static char   g_IoSubsysDir[MAX_PATH];
static char   g_InfDir[MAX_PATH];
static char   g_DefDevPath[MAX_PATH];
static char   g_CabCands[14][MAX_PATH];
static char   g_ScanPattern[MAX_PATH];
static char   g_ScanSubDir[MAX_PATH];
static char   g_ScanSubWin98[MAX_PATH];
static char   g_ExtractExe[MAX_PATH];
static char   g_ShortExtExe[MAX_PATH];
static char   g_ShortCabDir[MAX_PATH];
static char   g_ShortCabFile[MAX_PATH];
static char   g_ShortDestDir[MAX_PATH];
static char   g_ExtractCmd[1024];
static char   g_WdmInfPath[MAX_PATH];
static char   g_SvcVal[MAX_PATH];
static char   g_IniDrvBuf[1024];
static unsigned char g_InfBuf[8192];

/* ---- Minimal CRT-free helpers ------------------------------------------- */

static char to_upper_ch(char c) {
    if (c >= 'a' && c <= 'z') return (char)(c - ('a' - 'A'));
    return c;
}

static size_t s_len(const char *s) {
    return (size_t)lstrlenA(s);
}

static void s_copy(char *dst, size_t cap, const char *src) {
    size_t i = 0;
    if (cap == 0) return;
    while (src[i] && i + 1 < cap) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static void s_cat(char *dst, size_t cap, const char *src) {
    size_t d = s_len(dst);
    size_t i = 0;
    if (d + 1 >= cap) return;
    while (src[i] && d + i + 1 < cap) {
        dst[d + i] = src[i];
        i++;
    }
    dst[d + i] = '\0';
}

static void s_join_path(char *dst, size_t cap, const char *dir, const char *file) {
    size_t n;
    s_copy(dst, cap, dir);
    n = s_len(dst);
    if (n > 0 && dst[n - 1] != '\\' && n + 1 < cap) {
        dst[n] = '\\';
        dst[n + 1] = '\0';
    }
    s_cat(dst, cap, file);
}

static const char *s_basename(const char *path) {
    const char *p = path;
    const char *last = path;
    while (*p) {
        if (*p == '\\' || *p == '/') last = p + 1;
        p++;
    }
    return last;
}

static BOOL s_contains_ci_token(const char *list, char sep, const char *item) {
    size_t ilen = s_len(item);
    const char *p = list;
    while (*p) {
        const char *start;
        size_t tlen;
        while (*p == sep || *p == ' ' || *p == '\t') p++;
        if (!*p) break;
        start = p;
        while (*p && *p != sep) p++;
        tlen = (size_t)(p - start);
        while (tlen > 0 && (start[tlen - 1] == ' ' || start[tlen - 1] == '\t')) {
            tlen--;
        }
        if (tlen == ilen) {
            size_t k;
            BOOL eq = TRUE;
            for (k = 0; k < tlen; k++) {
                if (to_upper_ch(start[k]) != to_upper_ch(item[k])) {
                    eq = FALSE;
                    break;
                }
            }
            if (eq) return TRUE;
        }
    }
    return FALSE;
}

static BOOL s_contains_ci(const char *hay, const char *needle) {
    size_t nlen;
    size_t i;
    if (!needle || !*needle) return TRUE;
    if (!hay) return FALSE;
    nlen = s_len(needle);
    for (i = 0; hay[i]; i++) {
        size_t k = 0;
        while (k < nlen && hay[i + k] &&
               to_upper_ch(hay[i + k]) == to_upper_ch(needle[k])) {
            k++;
        }
        if (k == nlen) return TRUE;
    }
    return FALSE;
}

static void u32_to_dec(DWORD v, char *out, size_t cap) {
    char tmp[16];
    size_t n = 0, i = 0;
    if (cap == 0) return;
    if (v == 0) {
        if (cap >= 2) { out[0] = '0'; out[1] = '\0'; }
        else out[0] = '\0';
        return;
    }
    while (v && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0 && i + 1 < cap) {
        out[i++] = tmp[--n];
    }
    out[i] = '\0';
}

/* ---- Logging & UI pumping ----------------------------------------------- */

static void PumpMessages(void) {
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (!g_hMainWnd || !IsDialogMessageA(g_hMainWnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
    }
}

static void LogAppendRaw(const char *text) {
    DWORD len = (DWORD)s_len(text);
    DWORD written = 0;

    if (g_hLogFile != INVALID_HANDLE_VALUE && len > 0) {
        WriteFile(g_hLogFile, text, len, &written, NULL);
    }

    if (g_hEditLog) {
        if (g_LogLen + len + 1 >= sizeof(g_LogBuf)) {
            /* Keep tail half when nearing buffer capacity */
            DWORD drop = sizeof(g_LogBuf) / 2u;
            DWORD remaining = g_LogLen > drop ? (g_LogLen - drop) : 0u;
            if (remaining > 0) {
                memmove(g_LogBuf, g_LogBuf + drop, remaining);
            }
            g_LogLen = remaining;
        }
        memcpy(g_LogBuf + g_LogLen, text, len);
        g_LogLen += len;
        g_LogBuf[g_LogLen] = '\0';
        SetWindowTextA(g_hEditLog, g_LogBuf);
        SendMessageA(g_hEditLog, EM_SETSEL, (WPARAM)g_LogLen, (LPARAM)g_LogLen);
        SendMessageA(g_hEditLog, EM_SCROLLCARET, 0, 0);
        PumpMessages();
    }
}

static void LogLine(const char *msg) {
    LogAppendRaw(msg);
    LogAppendRaw("\r\n");
}

static void LogKV(const char *prefix, const char *val) {
    LogAppendRaw(prefix);
    LogAppendRaw(val);
    LogAppendRaw("\r\n");
}

static void SetStatusText(const char *txt) {
    if (g_hLblStatus) {
        SetWindowTextA(g_hLblStatus, txt);
        PumpMessages();
    }
}

/* ---- Filesystem & WININIT helpers --------------------------------------- */

static void EnsureDirTree(const char *path) {
    char buf[MAX_PATH];
    size_t i = 0;
    s_copy(buf, sizeof(buf), path);
    while (buf[i]) {
        if (buf[i] == '\\' && i > 2) {
            buf[i] = '\0';
            CreateDirectoryA(buf, NULL);
            buf[i] = '\\';
        }
        i++;
    }
    if (i > 2) {
        CreateDirectoryA(buf, NULL);
    }
}

static BOOL FileExists(const char *path) {
    HANDLE h = FindFirstFileA(path, &g_FindData);
    BOOL ok = FALSE;
    if (h != INVALID_HANDLE_VALUE) {
        ok = ((g_FindData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0);
        FindClose(h);
    }
    return ok;
}

static BOOL HasWin98Cabs(const char *dir) {
    static const char *const kCabProbes[] = {
        /* Win98 / Win98 SE CABs + Windows ME CABs (BASE2.CAB, WIN_8..22.CAB, DRIVER5..7.CAB) */
        "PRECOPY1.CAB", "BASE4.CAB", "WIN98_22.CAB", "DRIVER11.CAB",
        "BASE2.CAB", "WIN_8.CAB", "DRIVER5.CAB"
    };
    UINT i;
    if (!dir || dir[0] == '\0') return FALSE;
    for (i = 0; i < (sizeof(kCabProbes) / sizeof(kCabProbes[0])); i++) {
        s_join_path(g_CabProbeBuf, sizeof(g_CabProbeBuf), dir, kCabProbes[i]);
        if (FileExists(g_CabProbeBuf)) {
            return TRUE;
        }
    }
    return FALSE;
}

static void StripNonRootTrailingSlash(char *p) {
    size_t n = s_len(p);
    while (n > 3 && (p[n - 1] == '\\' || p[n - 1] == '/')) {
        p[--n] = '\0';
    }
}

static BOOL TryStoreSourcePath(HKEY hSetup, const char *dir) {
    size_t len;
    BOOL regOk = FALSE;
    s_copy(g_SrcPathBuf, sizeof(g_SrcPathBuf), dir);
    len = s_len(g_SrcPathBuf);
    if (len > 0 && g_SrcPathBuf[len - 1] != '\\' && len + 1 < sizeof(g_SrcPathBuf)) {
        g_SrcPathBuf[len] = '\\';
        g_SrcPathBuf[len + 1] = '\0';
    }
    if (hSetup) {
        if (RegSetValueExA(hSetup, "SourcePath", 0, REG_SZ,
                           (const BYTE *)g_SrcPathBuf, (DWORD)(s_len(g_SrcPathBuf) + 1)) == ERROR_SUCCESS) {
            LogKV("  [OK]   Updated Setup\\SourcePath -> ", g_SrcPathBuf);
            regOk = TRUE;
        }
    }
    return regOk;
}

static BOOL IsSkippedRootScanDir(const char *name) {
    if (!name || !name[0]) return TRUE;
    if (lstrcmpiA(name, ".") == 0 || lstrcmpiA(name, "..") == 0) return TRUE;
    if (lstrcmpiA(name, "WINDOWS") == 0 || lstrcmpiA(name, "RECYCLED") == 0) return TRUE;
    if (lstrcmpiA(name, "PROGRA~1") == 0 || lstrcmpiA(name, "PROGRAM FILES") == 0) return TRUE;
    if (lstrcmpiA(name, "MYDOCU~1") == 0 || lstrcmpiA(name, "MY DOCUMENTS") == 0) return TRUE;
    return FALSE;
}

static BOOL EnsureWin98SourcePath(void) {
    HKEY hSetup = NULL;
    DWORD type = 0;
    DWORD cb = sizeof(g_SrcPathBuf) - 1;
    char drv;
    UINT i;
    HANDLE hScan;
    UINT prevErrMode = SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);

    memset(g_SrcPathBuf, 0, sizeof(g_SrcPathBuf));
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                      "Software\\Microsoft\\Windows\\CurrentVersion\\Setup",
                      0, KEY_READ | KEY_WRITE, &hSetup) != ERROR_SUCCESS) {
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                          "Software\\Microsoft\\Windows\\CurrentVersion\\Setup",
                          0, KEY_READ, &hSetup) != ERROR_SUCCESS) {
            hSetup = NULL;
        }
    }

    if (hSetup &&
        RegQueryValueExA(hSetup, "SourcePath", NULL, &type, (LPBYTE)g_SrcPathBuf, &cb) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ) &&
        g_SrcPathBuf[0] != '\0' &&
        HasWin98Cabs(g_SrcPathBuf)) {
        LogKV("  [OK]   Win9x/Me CAB SourcePath: ", g_SrcPathBuf);
        RegCloseKey(hSetup);
        SetErrorMode(prevErrMode);
        return TRUE;
    }

    drv = ((g_WinDir[0] >= 'A' && g_WinDir[0] <= 'Z') ||
           (g_WinDir[0] >= 'a' && g_WinDir[0] <= 'z')) ? g_WinDir[0] : 'C';

    /* Windows ME stages CABs in %WINDIR%\OPTIONS\INSTALL by default (and \WIN9X on CD);
     * Windows 98 / 98SE uses %WINDIR%\OPTIONS\CABS (and \WIN98 on CD). */
    s_join_path(g_CabCands[0], sizeof(g_CabCands[0]), g_WinDir,
                g_bIsWinMe ? "OPTIONS\\INSTALL" : "OPTIONS\\CABS");
    s_join_path(g_CabCands[1], sizeof(g_CabCands[1]), g_WinDir,
                g_bIsWinMe ? "OPTIONS\\CABS" : "OPTIONS\\INSTALL");
    g_CabCands[2][0]  = drv; g_CabCands[2][1]  = ':'; g_CabCands[2][2]  = '\0'; s_cat(g_CabCands[2],  sizeof(g_CabCands[2]),  "\\WIN9X");
    g_CabCands[3][0]  = drv; g_CabCands[3][1]  = ':'; g_CabCands[3][2]  = '\0'; s_cat(g_CabCands[3],  sizeof(g_CabCands[3]),  "\\WINME");
    g_CabCands[4][0]  = drv; g_CabCands[4][1]  = ':'; g_CabCands[4][2]  = '\0'; s_cat(g_CabCands[4],  sizeof(g_CabCands[4]),  "\\WINCD");
    g_CabCands[5][0]  = drv; g_CabCands[5][1]  = ':'; g_CabCands[5][2]  = '\0'; s_cat(g_CabCands[5],  sizeof(g_CabCands[5]),  "\\WINCD\\WIN9X");
    g_CabCands[6][0]  = drv; g_CabCands[6][1]  = ':'; g_CabCands[6][2]  = '\0'; s_cat(g_CabCands[6],  sizeof(g_CabCands[6]),  "\\WIN98");
    g_CabCands[7][0]  = drv; g_CabCands[7][1]  = ':'; g_CabCands[7][2]  = '\0'; s_cat(g_CabCands[7],  sizeof(g_CabCands[7]),  "\\WIN98SE");
    g_CabCands[8][0]  = drv; g_CabCands[8][1]  = ':'; g_CabCands[8][2]  = '\0'; s_cat(g_CabCands[8],  sizeof(g_CabCands[8]),  "\\CABS");
    g_CabCands[9][0]  = drv; g_CabCands[9][1]  = ':'; g_CabCands[9][2]  = '\0'; s_cat(g_CabCands[9],  sizeof(g_CabCands[9]),  "\\WIN98CD");
    g_CabCands[10][0] = drv; g_CabCands[10][1] = ':'; g_CabCands[10][2] = '\0'; s_cat(g_CabCands[10], sizeof(g_CabCands[10]), "\\WINCD\\WIN98");
    g_CabCands[11][0] = drv; g_CabCands[11][1] = ':'; g_CabCands[11][2] = '\0'; s_cat(g_CabCands[11], sizeof(g_CabCands[11]), "\\WIN98\\WIN98");
    g_CabCands[12][0] = drv; g_CabCands[12][1] = ':'; g_CabCands[12][2] = '\0'; s_cat(g_CabCands[12], sizeof(g_CabCands[12]), "\\WINME\\WIN9X");
    g_CabCands[13][0] = drv; g_CabCands[13][1] = ':'; g_CabCands[13][2] = '\0'; s_cat(g_CabCands[13], sizeof(g_CabCands[13]), "\\WIN9X\\WIN9X");

    for (i = 0; i < 14; i++) {
        if (HasWin98Cabs(g_CabCands[i])) {
            BOOL regOk = TryStoreSourcePath(hSetup, g_CabCands[i]);
            if (hSetup) RegCloseKey(hSetup);
            SetErrorMode(prevErrMode);
            return regOk;
        }
    }

    /* Dynamic scan of top-level subdirectories on <drv>:\* for CAB folders */
    g_ScanPattern[0] = drv;
    g_ScanPattern[1] = ':';
    g_ScanPattern[2] = '\\';
    g_ScanPattern[3] = '*';
    g_ScanPattern[4] = '\0';
    hScan = FindFirstFileA(g_ScanPattern, &g_ScanFindData);
    if (hScan != INVALID_HANDLE_VALUE) {
        do {
            if ((g_ScanFindData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                !IsSkippedRootScanDir(g_ScanFindData.cFileName)) {
                static const char *const kSubProbeDirs[3] = { "WIN9X", "WINME", "WIN98" };
                UINT si;
                g_ScanSubDir[0] = drv;
                g_ScanSubDir[1] = ':';
                g_ScanSubDir[2] = '\\';
                g_ScanSubDir[3] = '\0';
                s_cat(g_ScanSubDir, sizeof(g_ScanSubDir), g_ScanFindData.cFileName);
                if (HasWin98Cabs(g_ScanSubDir)) {
                    BOOL regOk = TryStoreSourcePath(hSetup, g_ScanSubDir);
                    FindClose(hScan);
                    if (hSetup) RegCloseKey(hSetup);
                    SetErrorMode(prevErrMode);
                    return regOk;
                }
                for (si = 0u; si < 3u; si++) {
                    s_join_path(g_ScanSubWin98, sizeof(g_ScanSubWin98), g_ScanSubDir, kSubProbeDirs[si]);
                    if (HasWin98Cabs(g_ScanSubWin98)) {
                        BOOL regOk = TryStoreSourcePath(hSetup, g_ScanSubWin98);
                        FindClose(hScan);
                        if (hSetup) RegCloseKey(hSetup);
                        SetErrorMode(prevErrMode);
                        return regOk;
                    }
                }
            }
        } while (FindNextFileA(hScan, &g_ScanFindData));
        FindClose(hScan);
    }

    /* Probe secondary drives D:..Z: (\WIN9X for WinMe CD, \WIN98 for Win98 CD) */
    {
        int cdDrv;
        for (cdDrv = 'D'; cdDrv <= 'Z'; cdDrv++) {
            static const char *const kCdSub[2] = { "\\WIN9X", "\\WIN98" };
            UINT ci;
            if ((int)(unsigned char)to_upper_ch(drv) == cdDrv) continue;
            for (ci = 0u; ci < 2u; ci++) {
                g_ScanSubDir[0] = (char)cdDrv;
                g_ScanSubDir[1] = ':';
                g_ScanSubDir[2] = '\0';
                s_cat(g_ScanSubDir, sizeof(g_ScanSubDir), kCdSub[ci]);
                if (HasWin98Cabs(g_ScanSubDir)) {
                    BOOL regOk = TryStoreSourcePath(hSetup, g_ScanSubDir);
                    if (hSetup) RegCloseKey(hSetup);
                    SetErrorMode(prevErrMode);
                    return regOk;
                }
            }
        }
    }

    if (hSetup) RegCloseKey(hSetup);
    SetErrorMode(prevErrMode);
    return FALSE;
}

static BOOL HasCoreWdmAudioFiles(const char *sysDir, const char *sysDriversDir) {
    static const char *const kDrvFiles[] = {
        "PORTCLS.SYS", "KS.SYS", "WDMAUD.SYS", "KMIXER.SYS", "SYSAUDIO.SYS", "SWENUM.SYS"
    };
    static const char *const kSysFiles[] = {
        "WDMAUD.DRV", "KSUSER.DLL"
    };
    UINT i;

    for (i = 0; i < (sizeof(kDrvFiles) / sizeof(kDrvFiles[0])); i++) {
        s_join_path(g_CabProbeBuf, sizeof(g_CabProbeBuf), sysDriversDir, kDrvFiles[i]);
        if (!FileExists(g_CabProbeBuf)) return FALSE;
    }
    for (i = 0; i < (sizeof(kSysFiles) / sizeof(kSysFiles[0])); i++) {
        s_join_path(g_CabProbeBuf, sizeof(g_CabProbeBuf), sysDir, kSysFiles[i]);
        if (!FileExists(g_CabProbeBuf)) return FALSE;
    }
    return TRUE;
}

static BOOL IsWdmAudioInstalled(const char *sysDir, const char *sysDriversDir) {
    HKEY hKey = NULL;
    if (!HasCoreWdmAudioFiles(sysDir, sysDriversDir)) {
        return FALSE;
    }
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                      "System\\CurrentControlSet\\Control\\MediaCategories",
                      0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return FALSE;
    }
    RegCloseKey(hKey);
    return TRUE;
}

static void RunHiddenExtract(const char *extractExeShort, const char *shortDest,
                             const char *shortCabFile, const char *cabWorkDir,
                             const char *fileName) {
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    DWORD ticks;

    s_copy(g_ExtractCmd, sizeof(g_ExtractCmd), extractExeShort);
    s_cat(g_ExtractCmd, sizeof(g_ExtractCmd), " /Y /A /L ");
    s_cat(g_ExtractCmd, sizeof(g_ExtractCmd), shortDest);
    s_cat(g_ExtractCmd, sizeof(g_ExtractCmd), " ");
    s_cat(g_ExtractCmd, sizeof(g_ExtractCmd), shortCabFile);
    s_cat(g_ExtractCmd, sizeof(g_ExtractCmd), " ");
    s_cat(g_ExtractCmd, sizeof(g_ExtractCmd), fileName);

    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    if (!CreateProcessA(NULL, g_ExtractCmd, NULL, NULL, FALSE, 0, NULL, cabWorkDir, &si, &pi)) {
        return;
    }
    for (ticks = 0; ticks < 300; ticks++) {
        if (WaitForSingleObject(pi.hProcess, 100) != WAIT_TIMEOUT) {
            break;
        }
        PumpMessages();
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
}

static void PreExtractWdmAudioFromCabs(const char *cabDir, const char *sysDir, const char *sysDriversDir) {
    /* Win98 chains: DRIVER11.CAB, WIN98_22.CAB, BASE4.CAB
     * WinMe chains: BASE2.CAB (-> WIN_8..WIN_22.CAB), DRIVER5.CAB (-> DRIVER6..7.CAB), WIN_8.CAB */
    static const char *const kCabChains98[6] = {
        "DRIVER11.CAB", "WIN98_22.CAB", "BASE4.CAB",
        "BASE2.CAB", "DRIVER5.CAB", "WIN_8.CAB"
    };
    static const char *const kCabChainsMe[6] = {
        "BASE2.CAB", "DRIVER5.CAB", "WIN_8.CAB",
        "DRIVER11.CAB", "WIN98_22.CAB", "BASE4.CAB"
    };
    static const char *const kExtWinRel[4] = {
        "COMMAND\\EXTRACT.EXE",
        "COMMAND\\EBD\\EXTRACT.EXE",      /* Windows ME standard EXTRACT.EXE location */
        "OPTIONS\\INSTALL\\EXTRACT.EXE",  /* Windows ME staged CAB directory */
        "OPTIONS\\CABS\\EXTRACT.EXE"
    };
    static const char *const kDrvTargets[] = {
        "KS.SYS", "PORTCLS.SYS", "WDMAUD.SYS", "KMIXER.SYS",
        "SYSAUDIO.SYS", "SWENUM.SYS", "STREAM.SYS", "REDBOOK.SYS", "SWMIDI.SYS"
    };
    static const char *const kSysTargets[] = {
        "WDMAUD.DRV", "KSUSER.DLL", "STREAMCI.DLL"
    };
    const char *const *cabChains = g_bIsWinMe ? kCabChainsMe : kCabChains98;
    UINT c, i;
    DWORD extracted = 0;
    DWORD rc;
    char cabChainExists[6];
    BOOL foundExt = FALSE;

    if (!cabDir || !cabDir[0]) return;

    for (i = 0; i < 4u; i++) {
        s_join_path(g_ExtractExe, sizeof(g_ExtractExe), g_WinDir, kExtWinRel[i]);
        if (FileExists(g_ExtractExe)) {
            foundExt = TRUE;
            break;
        }
    }
    if (!foundExt) {
        s_join_path(g_ExtractExe, sizeof(g_ExtractExe), cabDir, "EXTRACT.EXE");
        if (FileExists(g_ExtractExe)) {
            foundExt = TRUE;
        }
    }
    if (!foundExt) {
        LogLine("  [WARN] EXTRACT.EXE not found; cannot pre-extract WDM audio files from CABs.");
        return;
    }

    rc = GetShortPathNameA(g_ExtractExe, g_ShortExtExe, sizeof(g_ShortExtExe));
    if (rc == 0 || rc >= sizeof(g_ShortExtExe)) {
        s_copy(g_ShortExtExe, sizeof(g_ShortExtExe), g_ExtractExe);
    }

    s_copy(g_ShortCabDir, sizeof(g_ShortCabDir), cabDir);
    StripNonRootTrailingSlash(g_ShortCabDir);
    rc = GetShortPathNameA(g_ShortCabDir, g_TmpPath, sizeof(g_TmpPath));
    if (rc > 0 && rc < sizeof(g_ShortCabDir)) {
        s_copy(g_ShortCabDir, sizeof(g_ShortCabDir), g_TmpPath);
        StripNonRootTrailingSlash(g_ShortCabDir);
    }

    for (c = 0; c < 6u; c++) {
        s_join_path(g_CabProbeBuf, sizeof(g_CabProbeBuf), g_ShortCabDir, cabChains[c]);
        cabChainExists[c] = FileExists(g_CabProbeBuf) ? 1 : 0;
    }

    /* Extract SYSTEM32\DRIVERS targets (never overwrites existing WinMe SFP-protected files) */
    rc = GetShortPathNameA(sysDriversDir, g_ShortDestDir, sizeof(g_ShortDestDir));
    if (rc == 0 || rc >= sizeof(g_ShortDestDir)) {
        s_copy(g_ShortDestDir, sizeof(g_ShortDestDir), sysDriversDir);
    }
    StripNonRootTrailingSlash(g_ShortDestDir);

    for (i = 0; i < (sizeof(kDrvTargets) / sizeof(kDrvTargets[0])); i++) {
        s_join_path(g_TmpPath, sizeof(g_TmpPath), sysDriversDir, kDrvTargets[i]);
        if (FileExists(g_TmpPath)) continue;
        for (c = 0; c < 6u; c++) {
            if (!cabChainExists[c]) continue;
            s_join_path(g_ShortCabFile, sizeof(g_ShortCabFile), g_ShortCabDir, cabChains[c]);
            RunHiddenExtract(g_ShortExtExe, g_ShortDestDir, g_ShortCabFile, g_ShortCabDir, kDrvTargets[i]);
            if (FileExists(g_TmpPath)) {
                LogKV("  [CAB]  Extracted ", g_TmpPath);
                extracted++;
                break;
            }
        }
    }

    /* Extract SYSTEM targets */
    rc = GetShortPathNameA(sysDir, g_ShortDestDir, sizeof(g_ShortDestDir));
    if (rc == 0 || rc >= sizeof(g_ShortDestDir)) {
        s_copy(g_ShortDestDir, sizeof(g_ShortDestDir), sysDir);
    }
    StripNonRootTrailingSlash(g_ShortDestDir);

    for (i = 0; i < (sizeof(kSysTargets) / sizeof(kSysTargets[0])); i++) {
        s_join_path(g_TmpPath, sizeof(g_TmpPath), sysDir, kSysTargets[i]);
        if (FileExists(g_TmpPath)) continue;
        for (c = 0; c < 6u; c++) {
            if (!cabChainExists[c]) continue;
            s_join_path(g_ShortCabFile, sizeof(g_ShortCabFile), g_ShortCabDir, cabChains[c]);
            RunHiddenExtract(g_ShortExtExe, g_ShortDestDir, g_ShortCabFile, g_ShortCabDir, kSysTargets[i]);
            if (FileExists(g_TmpPath)) {
                LogKV("  [CAB]  Extracted ", g_TmpPath);
                extracted++;
                break;
            }
        }
    }

    if (extracted > 0) {
        char num[16];
        u32_to_dec(extracted, num, sizeof(num));
        LogKV("  [OK]   Pre-extracted Win9x/Me WDM audio files from CABs: ", num);
    }
}

static void EnsureRegStringIfMissing(HKEY hRoot, const char *subKey, const char *valName, const char *valData) {
    HKEY hKey = NULL;
    DWORD type = 0, cb = sizeof(g_SvcVal) - 1;
    if (RegCreateKeyExA(hRoot, subKey, 0, NULL, 0, KEY_READ | KEY_WRITE, NULL, &hKey, NULL) != ERROR_SUCCESS) {
        return;
    }
    memset(g_SvcVal, 0, sizeof(g_SvcVal));
    if (RegQueryValueExA(hKey, valName, NULL, &type, (LPBYTE)g_SvcVal, &cb) != ERROR_SUCCESS ||
        type != REG_SZ || g_SvcVal[0] == '\0') {
        RegSetValueExA(hKey, valName, 0, REG_SZ, (const BYTE *)valData, (DWORD)(s_len(valData) + 1));
    }
    RegCloseKey(hKey);
}

#pragma pack(push, 1)
typedef struct _ASPI_SRB_EXEC {
    BYTE   SRB_Cmd;
    BYTE   SRB_Status;
    BYTE   SRB_HaId;
    BYTE   SRB_Flags;
    DWORD  SRB_Hdr_Rsvd;
    BYTE   SRB_Target;
    BYTE   SRB_Lun;
    WORD   SRB_Rsvd1;
    DWORD  SRB_BufLen;
    BYTE  *SRB_BufPointer;
    BYTE   SRB_SenseLen;
    BYTE   SRB_CDBLen;
    BYTE   SRB_HaStat;
    BYTE   SRB_TargStat;
    VOID  *SRB_PostProc;
    BYTE   SRB_Rsvd2[20];
    BYTE   CDBByte[16];
    BYTE   SenseArea[16];
} ASPI_SRB_EXEC;
#pragma pack(pop)

static void AppendProfKV(char *out, size_t cap, const char *k, DWORD v) {
    char num[16];
    u32_to_dec(v, num, sizeof(num));
    s_cat(out, cap, k);
    s_cat(out, cap, num);
    s_cat(out, cap, "\r\n");
}

static void AppendProfHex16(char *out, size_t cap, const char *k, DWORD v) {
    static const char kHx[16] = {
        '0','1','2','3','4','5','6','7','8','9','A','B','C','D','E','F'
    };
    char buf[8];
    buf[0] = '0';
    buf[1] = 'x';
    buf[2] = kHx[(v >> 12) & 0xFu];
    buf[3] = kHx[(v >> 8) & 0xFu];
    buf[4] = kHx[(v >> 4) & 0xFu];
    buf[5] = kHx[v & 0xFu];
    buf[6] = '\0';
    s_cat(out, cap, k);
    s_cat(out, cap, buf);
    s_cat(out, cap, "\r\n");
}

static BOOL QueryNvmeProfViaAspi(nvme98_prof_t *outProf) {
    typedef DWORD (__cdecl *PFN_ASPI_INFO)(void);
    typedef DWORD (__cdecl *PFN_ASPI_SEND)(void *);
    HMODULE hAspi = LoadLibraryA("WNASPI32.DLL");
    PFN_ASPI_INFO pInfo = NULL;
    PFN_ASPI_SEND pSend = NULL;
    FARPROC fp;
    DWORD info, haCount, ha, tgt;
    BOOL found = FALSE;

    if (!hAspi) return FALSE;
    fp = GetProcAddress(hAspi, "GetASPI32SupportInfo");
    memcpy(&pInfo, &fp, sizeof(pInfo));
    fp = GetProcAddress(hAspi, "SendASPI32Command");
    memcpy(&pSend, &fp, sizeof(pSend));

    if (pInfo && pSend) {
        info = pInfo();
        if (((info >> 8) & 0xFFu) == 0x01u) {
            haCount = info & 0xFFu;
            if (haCount > 8u) haCount = 8u;
            for (ha = 0u; ha < haCount && !found; ha++) {
                for (tgt = 0u; tgt < 2u && !found; tgt++) {
                    ASPI_SRB_EXEC srb;
                    nvme98_prof_t tmp;
                    HANDLE hEv = CreateEventA(NULL, TRUE, FALSE, NULL);
                    DWORD rc;
                    if (!hEv) break;
                    memset(&srb, 0, sizeof(srb));
                    memset(&tmp, 0, sizeof(tmp));
                    srb.SRB_Cmd = 0x02u;          /* SC_EXEC_SCSI_CMD */
                    srb.SRB_HaId = (BYTE)ha;
                    srb.SRB_Flags = 0x08u | 0x40u;/* SRB_DIR_IN | SRB_EVENT_NOTIFY */
                    srb.SRB_Target = (BYTE)tgt;
                    srb.SRB_BufLen = (DWORD)sizeof(tmp);
                    srb.SRB_BufPointer = (BYTE *)&tmp;
                    srb.SRB_SenseLen = 14u;
                    srb.SRB_CDBLen = 6u;
                    srb.SRB_PostProc = (VOID *)hEv;
                    srb.CDBByte[0] = 0x12u;       /* SCSIOP_INQUIRY */
                    srb.CDBByte[2] = 0xDFu;
                    srb.CDBByte[3] = 0x52u;
                    srb.CDBByte[4] = (BYTE)sizeof(tmp);

                    rc = pSend(&srb);
                    if (rc == 0x00u) {
                        WaitForSingleObject(hEv, 5000u);
                    }
                    CloseHandle(hEv);
                    if (srb.SRB_Status == 0x01u && tmp.magic == NVME98_PROF_MAGIC) {
                        *outProf = tmp;
                        found = TRUE;
                    }
                }
            }
        }
    }
    FreeLibrary(hAspi);
    return found;
}

static BOOL QueryNvmeScratchOpViaAspiEx(
    BYTE subCmd,
    BYTE subArg,
    DWORD *outStatus,
    DWORD *outVal,
    DWORD *outLba)
{
    typedef DWORD (__cdecl *PFN_ASPI_INFO)(void);
    typedef DWORD (__cdecl *PFN_ASPI_SEND)(void *);
    HMODULE hAspi = LoadLibraryA("WNASPI32.DLL");
    PFN_ASPI_INFO pInfo = NULL;
    PFN_ASPI_SEND pSend = NULL;
    FARPROC fp;
    DWORD info, haCount, ha, tgt;
    BOOL found = FALSE;

    if (outStatus) *outStatus = 0u;
    if (outVal) *outVal = 0u;
    if (outLba) *outLba = 0u;
    if (!hAspi) return FALSE;
    fp = GetProcAddress(hAspi, "GetASPI32SupportInfo");
    memcpy(&pInfo, &fp, sizeof(pInfo));
    fp = GetProcAddress(hAspi, "SendASPI32Command");
    memcpy(&pSend, &fp, sizeof(pSend));

    if (pInfo && pSend) {
        info = pInfo();
        if (((info >> 8) & 0xFFu) == 0x01u) {
            haCount = info & 0xFFu;
            if (haCount > 8u) haCount = 8u;
            for (ha = 0u; ha < haCount && !found; ha++) {
                for (tgt = 0u; tgt < 2u && !found; tgt++) {
                    ASPI_SRB_EXEC srb;
                    BYTE res[16];
                    HANDLE hEv = CreateEventA(NULL, TRUE, FALSE, NULL);
                    DWORD rc, magic;
                    if (!hEv) break;
                    memset(&srb, 0, sizeof(srb));
                    memset(res, 0, sizeof(res));
                    srb.SRB_Cmd = 0x02u;
                    srb.SRB_HaId = (BYTE)ha;
                    srb.SRB_Flags = 0x08u | 0x40u;
                    srb.SRB_Target = (BYTE)tgt;
                    srb.SRB_BufLen = 16u;
                    srb.SRB_BufPointer = res;
                    srb.SRB_SenseLen = 14u;
                    srb.SRB_CDBLen = 6u;
                    srb.SRB_PostProc = (VOID *)hEv;
                    srb.CDBByte[0] = 0x12u;
                    srb.CDBByte[2] = 0xDFu;
                    srb.CDBByte[3] = subCmd;
                    srb.CDBByte[4] = 16u;
                    srb.CDBByte[5] = subArg;

                    rc = pSend(&srb);
                    if (rc == 0x00u) {
                        WaitForSingleObject(hEv, 5000u);
                    }
                    CloseHandle(hEv);
                    magic = (DWORD)res[0] | ((DWORD)res[1] << 8) |
                            ((DWORD)res[2] << 16) | ((DWORD)res[3] << 24);
                    if (srb.SRB_Status == 0x01u && magic == NVME98_PROF_MAGIC) {
                        if (outStatus) {
                            *outStatus = (DWORD)res[4] | ((DWORD)res[5] << 8) |
                                         ((DWORD)res[6] << 16) | ((DWORD)res[7] << 24);
                        }
                        if (outVal) {
                            *outVal = (DWORD)res[8] | ((DWORD)res[9] << 8) |
                                      ((DWORD)res[10] << 16) | ((DWORD)res[11] << 24);
                        }
                        if (outLba) {
                            *outLba = (DWORD)res[12] | ((DWORD)res[13] << 8) |
                                      ((DWORD)res[14] << 16) | ((DWORD)res[15] << 24);
                        }
                        found = TRUE;
                    }
                }
            }
        }
    }
    FreeLibrary(hAspi);
    return found;
}

static BOOL QueryNvmeScratchOpViaAspi(BYTE subCmd, DWORD *outStatus, DWORD *outVal, DWORD *outLba) {
    return QueryNvmeScratchOpViaAspiEx(subCmd, 0u, outStatus, outVal, outLba);
}

static void FillCanaryRand1M(BYTE *buf, DWORD seed) {
    static const BYTE kSig[16] = {
        'N','V','9','8','C','A','N','A','R','Y','_','H','E','A','D','!'
    };
    DWORD *dw = (DWORD *)(void *)buf;
    DWORD s = seed ? seed : 0x52454231u;
    DWORD i;
    for (i = 0u; i < (1048576u / 4u); i++) {
        s = s * 1664525u + 1013904223u;
        dw[i] = s ^ (s >> 11);
    }
    memcpy(buf, kSig, 16u);
}

static DWORD MeasureSeqRead16M(HANDLE hFile, BYTE *buf) {
    LARGE_INTEGER freq, t0, t1;
    DWORD freqLo, freqHi, dtLo, dtHi, freqKhz, us100, i;
    BOOL hasQpc;

    if (SetFilePointer(hFile, 0, NULL, FILE_BEGIN) == 0xFFFFFFFFu) {
        return 0u;
    }
    freq.QuadPart = 0;
    t0.QuadPart = 0;
    t1.QuadPart = 0;
    hasQpc = QueryPerformanceFrequency(&freq) && (freq.LowPart != 0u || freq.HighPart != 0);
    if (hasQpc) {
        QueryPerformanceCounter(&t0);
    } else {
        t0.LowPart = GetTickCount();
    }

    for (i = 0u; i < 16u; i++) {
        DWORD got = 0u;
        if (!ReadFile(hFile, buf, 1048576u, &got, NULL) || got != 1048576u) {
            return 0u;
        }
    }

    if (hasQpc) {
        DWORD b0, b1;
        QueryPerformanceCounter(&t1);
        freqLo = freq.LowPart;
        freqHi = (DWORD)freq.HighPart;
        b0 = t0.LowPart;
        b1 = t1.LowPart;
        dtLo = b1 - b0;
        dtHi = (DWORD)t1.HighPart - (DWORD)t0.HighPart - ((b1 < b0) ? 1u : 0u);
        while (freqHi != 0u || freqLo > 4000000u) {
            freqLo = (freqLo >> 1) | (freqHi << 31);
            freqHi >>= 1;
            dtLo = (dtLo >> 1) | (dtHi << 31);
            dtHi >>= 1;
        }
        freqKhz = freqLo / 1000u;
        if (freqKhz == 0u) freqKhz = 1u;
        if (dtHi != 0u || dtLo > 400000000u) return 1u;
        us100 = (dtLo * 10u) / freqKhz;
    } else {
        DWORD ms = GetTickCount() - t0.LowPart;
        us100 = ms * 10u;
    }
    if (us100 == 0u) us100 = 1u;
    /* 16 MiB = 16,777,216 B; 167,772 / (0.1 ms units) = decimal MB/s */
    return 167772u / us100;
}

static BOOL WriteSeq16M(HANDLE hFile, const BYTE *buf) {
    DWORD i;
    if (SetFilePointer(hFile, 0, NULL, FILE_BEGIN) == 0xFFFFFFFFu) {
        return FALSE;
    }
    for (i = 0u; i < 16u; i++) {
        DWORD wr = 0u;
        if (!WriteFile(hFile, buf, 1048576u, &wr, NULL) || wr != 1048576u) {
            return FALSE;
        }
    }
    (void)FlushFileBuffers(hFile);
    return TRUE;
}

static void AppendSeqReadMatrix(char *out, size_t cap) {
    BYTE *buf = (BYTE *)VirtualAlloc(NULL, 1048576u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    HANDLE hA = INVALID_HANDLE_VALUE, hB = INVALID_HANDLE_VALUE;
    DWORD mbsUninit = 0u, mbsOverwr = 0u, mbsFresh = 0u, mbsTrimmed = 0u, mbsZeros = 0u;
    DWORD freshSt = 0u, freshRawTsc = 0u, freshLba = 0u;
    DWORD trimSt = 0u, trimVal = 0u, trimRawTsc = 0u;

    s_cat(out, cap, "\r\n[SEQ16M_MATRIX]\r\n");
    if (!buf) {
        s_cat(out, cap, "matrix_err=VirtualAlloc\r\n");
        return;
    }

    /* 1. Grab old 32 MiB freed benchmark clusters without initializing them */
    hA = CreateFileA("C:\\nvme98_a.tmp", GENERIC_READ | GENERIC_WRITE, 0u, NULL,
                     CREATE_ALWAYS,
                     FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING | FILE_FLAG_SEQUENTIAL_SCAN,
                     NULL);
    if (hA != INVALID_HANDLE_VALUE) {
        typedef BOOL (WINAPI *PFN_SET_EOF)(HANDLE);
        HMODULE hK32 = GetModuleHandleA("KERNEL32.DLL");
        FARPROC fpEof = hK32 ? GetProcAddress(hK32, "SetEndOfFile") : NULL;
        PFN_SET_EOF pSetEof = NULL;
        if (fpEof) {
            memcpy(&pSetEof, &fpEof, sizeof(pSetEof));
        }
        if (pSetEof &&
            SetFilePointer(hA, 33554432, NULL, FILE_BEGIN) != 0xFFFFFFFFu &&
            pSetEof(hA)) {
            mbsUninit = MeasureSeqRead16M(hA, buf);
            FillCanaryRand1M(buf, 0x13579BDFu);
            if (WriteSeq16M(hA, buf)) {
                mbsOverwr = MeasureSeqRead16M(hA, buf);
            }
        }
    }

    /* 2. While hA holds old clusters, allocate fresh 16 MiB clusters in hB */
    hB = CreateFileA("C:\\nvme98_b.tmp", GENERIC_READ | GENERIC_WRITE, 0u, NULL,
                     CREATE_ALWAYS,
                     FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING | FILE_FLAG_SEQUENTIAL_SCAN,
                     NULL);
    if (hB != INVALID_HANDLE_VALUE) {
        FillCanaryRand1M(buf, 0x2468ACE1u);
        if (WriteSeq16M(hB, buf)) {
            (void)QueryNvmeScratchOpViaAspi(0x54u, &freshSt, &freshRawTsc, &freshLba);
            mbsFresh = MeasureSeqRead16M(hB, buf);

            /* 3. Canary-verified NVMe DSM Deallocate (TRIM) on hB, rewrite random, re-measure */
            if (QueryNvmeScratchOpViaAspi(0x53u, &trimSt, &trimVal, NULL) && trimSt == 1u) {
                FillCanaryRand1M(buf, 0x9E3779B9u);
                if (WriteSeq16M(hB, buf)) {
                    (void)QueryNvmeScratchOpViaAspi(0x54u, NULL, &trimRawTsc, NULL);
                    mbsTrimmed = MeasureSeqRead16M(hB, buf);
                }
            }

            /* 4. Zero-filled 16 MiB sequential write + read */
            memset(buf, 0, 1048576u);
            if (WriteSeq16M(hB, buf)) {
                mbsZeros = MeasureSeqRead16M(hB, buf);
            }
        }
        CloseHandle(hB);
        (void)DeleteFileA("C:\\nvme98_b.tmp");
    }

    if (hA != INVALID_HANDLE_VALUE) {
        CloseHandle(hA);
        (void)DeleteFileA("C:\\nvme98_a.tmp");
    }
    VirtualFree(buf, 0u, MEM_RELEASE);

    AppendProfKV(out, cap, "seq16m_uninit_mbs=", mbsUninit);
    AppendProfKV(out, cap, "seq16m_overwr_mbs=", mbsOverwr);
    AppendProfKV(out, cap, "seq16m_fresh_mbs=", mbsFresh);
    AppendProfKV(out, cap, "seq16m_trimmed_mbs=", mbsTrimmed);
    AppendProfKV(out, cap, "seq16m_zeros_mbs=", mbsZeros);
    AppendProfKV(out, cap, "fresh_probe_status=", freshSt);
    AppendProfKV(out, cap, "fresh_probe_lba=", freshLba);
    AppendProfKV(out, cap, "raw_fresh_qd_tsc_k=", freshRawTsc);
    AppendProfKV(out, cap, "trim_op_status=", trimSt);
    AppendProfKV(out, cap, "raw_trimmed_qd_tsc_k=", trimRawTsc);
}

static BOOL WriteWholeFile(const char *path, const unsigned char *data, DWORD size, DWORD *outErr);
static BOOL FileMatchesPayload(const char *path, const unsigned char *data, DWORD size, BOOL *pExisted);
static BOOL QueryNvmeProfViaMbox(nvme98_prof_t *outProf);

static BOOL RunDumpNvmeProf(void) {
    static char s_rep[6144];
    static char s_msg[640];
    nvme98_prof_t prof;
    const char *srcLabel = "none";
    const char *primaryPath = g_NvmeProfPath[0] ? g_NvmeProfPath : "C:\\nvme98_prof.txt";
    BOOL ok = FALSE;
    BOOL wrotePrimary = FALSE;
    BOOL wroteCwd = FALSE;
    HANDLE hf;
    DWORD wr = 0u, err = 0u, cwdErr = 0u, i;
    DWORD repLen;

    memset(&prof, 0, sizeof(prof));

    /* 1. Try live ASPI INQUIRY 0xDF/0x52 straight into nvme98.mpd */
    if (QueryNvmeProfViaAspi(&prof)) {
        srcLabel = "ASPI_LIVE";
        ok = TRUE;
    }

    /* 1b. Windows Me / ASPI-less fallback: direct Ring-0 NV98MBOX file mailbox */
    if (!ok && QueryNvmeProfViaMbox(&prof)) {
        srcLabel = "MBOX_LIVE";
        ok = TRUE;
    }

    /* 2. Fallback: trigger FlushFileBuffers -> SRB_FUNCTION_FLUSH -> HKLM\Software\ReBIOS\NVMe98\Prof */
    if (!ok) {
        HKEY hk = NULL;
        DWORD disp = 0u, tp = 0u, cb = (DWORD)sizeof(prof);
        (void)RegCreateKeyExA(HKEY_LOCAL_MACHINE, "Software\\ReBIOS\\NVMe98",
                              0u, NULL, 0u, KEY_READ | KEY_WRITE, NULL, &hk, &disp);
        if (hk) {
            RegCloseKey(hk);
            hk = NULL;
        }
        hf = CreateFileA("C:\\nvme98_flush.tmp", GENERIC_WRITE, 0u, NULL,
                         CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (hf != INVALID_HANDLE_VALUE) {
            static const BYTE kTag[4] = { 'N', 'V', '9', '8' };
            (void)WriteFile(hf, kTag, 4u, &wr, NULL);
            (void)FlushFileBuffers(hf);
            CloseHandle(hf);
            (void)DeleteFileA("C:\\nvme98_flush.tmp");
        }
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "Software\\ReBIOS\\NVMe98",
                          0u, KEY_READ, &hk) == ERROR_SUCCESS) {
            if (RegQueryValueExA(hk, "Prof", NULL, &tp, (LPBYTE)&prof, &cb) == ERROR_SUCCESS &&
                cb >= 236u && prof.magic == NVME98_PROF_MAGIC) {
                srcLabel = "REG_FLUSH";
                ok = TRUE;
            }
            RegCloseKey(hk);
        }
    }

    memset(s_rep, 0, sizeof(s_rep));
    s_copy(s_rep, sizeof(s_rep), "=== nvme98.mpd Telemetry Snapshot ===\r\nsource=");
    s_cat(s_rep, sizeof(s_rep), srcLabel);
    s_cat(s_rep, sizeof(s_rep), "\r\n");
    if (!ok) {
        s_cat(s_rep, sizeof(s_rep), "ERROR: No live nvme98.mpd telemetry found (reboot into new nvme98.mpd first).\r\n");
    } else {
        char mdl[13];
        memcpy(mdl, prof.model, 12u);
        mdl[12] = '\0';
        AppendProfKV(s_rep, sizeof(s_rep), "prof_version=", prof.version);
        AppendProfKV(s_rep, sizeof(s_rep), "prefetch_pages=", prof.prefetch_pages);
        AppendProfKV(s_rep, sizeof(s_rep), "alloc_source=", prof.alloc_source);
        AppendProfKV(s_rep, sizeof(s_rep), "fast_map_ok=", prof.fast_map_ok);
        AppendProfKV(s_rep, sizeof(s_rep), "fast_map_step=", prof.fast_map_step);
        AppendProfKV(s_rep, sizeof(s_rep), "max_xfer_bytes=", prof.max_xfer_bytes);
        AppendProfKV(s_rep, sizeof(s_rep), "lba_shift=", prof.lba_shift);
        if (prof.version >= 2u) {
            s_cat(s_rep, sizeof(s_rep), "model=");
            s_cat(s_rep, sizeof(s_rep), mdl[0] ? mdl : "(unknown)");
            s_cat(s_rep, sizeof(s_rep), "\r\n");
            AppendProfHex16(s_rep, sizeof(s_rep), "nvme_vid=", prof.nvme_vid);
            AppendProfHex16(s_rep, sizeof(s_rep), "nvme_did=", prof.nvme_did);
            AppendProfHex16(s_rep, sizeof(s_rep), "pcie_lnksta=", prof.pcie_lnksta);
            AppendProfKV(s_rep, sizeof(s_rep), "pcie_gen=", (DWORD)(prof.pcie_lnksta & 0x0Fu));
            AppendProfKV(s_rep, sizeof(s_rep), "pcie_width=", (DWORD)((prof.pcie_lnksta >> 4) & 0x3Fu));
            AppendProfHex16(s_rep, sizeof(s_rep), "pcie_devctl=", prof.pcie_devctl);
            AppendProfKV(s_rep, sizeof(s_rep), "pcie_mps_bytes=", 128u << ((prof.pcie_devctl >> 5) & 7u));
            AppendProfKV(s_rep, sizeof(s_rep), "pcie_mrrs_bytes=", 128u << ((prof.pcie_devctl >> 12) & 7u));
            if (prof.version >= 3u) {
                AppendProfHex16(s_rep, sizeof(s_rep), "rp_did=", prof.rp_info & 0xFFFFu);
                AppendProfHex16(s_rep, sizeof(s_rep), "rp_devctl=", (prof.rp_info >> 16) & 0xFFFFu);
            }
            AppendProfKV(s_rep, sizeof(s_rep), "nvme_ps=", prof.nvme_power_info & 0xFFu);
            AppendProfKV(s_rep, sizeof(s_rep), "nvme_npss=", (prof.nvme_power_info >> 8) & 0xFFu);
            AppendProfKV(s_rep, sizeof(s_rep), "nvme_apsta=", (prof.nvme_power_info >> 16) & 1u);
            AppendProfKV(s_rep, sizeof(s_rep), "nvme_vwc=", (prof.nvme_power_info >> 17) & 1u);
            AppendProfKV(s_rep, sizeof(s_rep), "nvme_dsm=", (prof.nvme_power_info >> 18) & 1u);
            AppendProfKV(s_rep, sizeof(s_rep), "nvme_hmpre_mib=", (prof.nvme_power_info >> 20) & 0xFFFu);
            AppendProfKV(s_rep, sizeof(s_rep), "iocq_wb=", prof.iocq_wb);
            if (prof.version >= 5u && prof.smart_valid) {
                DWORD tempC = (prof.smart_temp_k >= 273u) ? ((DWORD)prof.smart_temp_k - 273u) : 0u;
                AppendProfKV(s_rep, sizeof(s_rep), "smart_temp_c=", tempC);
                AppendProfKV(s_rep, sizeof(s_rep), "smart_temp_k=", prof.smart_temp_k);
                AppendProfHex16(s_rep, sizeof(s_rep), "smart_warn=", prof.smart_warn);
                AppendProfKV(s_rep, sizeof(s_rep), "smart_avail_spare=", prof.smart_avail_spare);
                AppendProfKV(s_rep, sizeof(s_rep), "smart_pct_used=", prof.smart_pct_used);
                AppendProfKV(s_rep, sizeof(s_rep), "smart_written_gib=", prof.smart_written_gib);
            }
        }
        AppendProfKV(s_rep, sizeof(s_rep), "flush_count=", prof.flush_count);
        if (prof.version >= 3u) {
            s_cat(s_rep, sizeof(s_rep), "\r\n[RAW_16MB_PROBE]\r\n");
            if (prof.version >= 4u) {
                AppendProfKV(s_rep, sizeof(s_rep), "raw_probe_lba=", prof.raw_probe_lba);
                AppendProfKV(s_rep, sizeof(s_rep), "raw_unmap_qd16_tsc_k=", prof.raw_unmap_qd16_tsc_k);
            }
            AppendProfKV(s_rep, sizeof(s_rep), "raw_qd1_tsc_k=", prof.raw_qd1_tsc_k);
            AppendProfKV(s_rep, sizeof(s_rep), "raw_qd4_tsc_k=", prof.raw_qd4_tsc_k);
            AppendProfKV(s_rep, sizeof(s_rep), "raw_qd16_tsc_k=", prof.raw_qd16_tsc_k);
        }
        s_cat(s_rep, sizeof(s_rep), "\r\n[READ]\r\n");
        AppendProfKV(s_rep, sizeof(s_rep), "read_srbs=", prof.read_srbs);
        AppendProfKV(s_rep, sizeof(s_rep), "read_sectors=", prof.read_sectors);
        AppendProfKV(s_rep, sizeof(s_rep), "read_min_blks=", prof.read_min_blks);
        AppendProfKV(s_rep, sizeof(s_rep), "read_max_blks=", prof.read_max_blks);
        AppendProfKV(s_rep, sizeof(s_rep), "read_pf_hits=", prof.read_pf_hits);
        AppendProfKV(s_rep, sizeof(s_rep), "read_pf_partial=", prof.read_pf_partial);
        AppendProfKV(s_rep, sizeof(s_rep), "read_pf_refills=", prof.read_pf_refills);
        AppendProfKV(s_rep, sizeof(s_rep), "read_async_launches=", prof.read_async_launches);
        AppendProfKV(s_rep, sizeof(s_rep), "read_async_ready=", prof.read_async_ready);
        AppendProfKV(s_rep, sizeof(s_rep), "read_zero_copy=", prof.read_zero_copy);
        AppendProfKV(s_rep, sizeof(s_rep), "read_bounce=", prof.read_bounce);
        AppendProfKV(s_rep, sizeof(s_rep), "read_fast_copy=", prof.read_fast_copy);
        AppendProfKV(s_rep, sizeof(s_rep), "read_slow_copy=", prof.read_slow_copy);
        AppendProfKV(s_rep, sizeof(s_rep), "tsc_read_total_k=", prof.tsc_read_total_k);
        AppendProfKV(s_rep, sizeof(s_rep), "tsc_read_pf_io_k=", prof.tsc_read_pf_io_k);
        AppendProfKV(s_rep, sizeof(s_rep), "tsc_read_zc_io_k=", prof.tsc_read_zc_io_k);
        AppendProfKV(s_rep, sizeof(s_rep), "tsc_read_copy_k=", prof.tsc_read_copy_k);
        AppendProfKV(s_rep, sizeof(s_rep), "hist_read_4k=", prof.hist_read[0]);
        AppendProfKV(s_rep, sizeof(s_rep), "hist_read_8k=", prof.hist_read[1]);
        AppendProfKV(s_rep, sizeof(s_rep), "hist_read_16k=", prof.hist_read[2]);
        AppendProfKV(s_rep, sizeof(s_rep), "hist_read_32k=", prof.hist_read[3]);
        AppendProfKV(s_rep, sizeof(s_rep), "hist_read_64k=", prof.hist_read[4]);
        AppendProfKV(s_rep, sizeof(s_rep), "hist_read_gt64k=", prof.hist_read[5]);
        s_cat(s_rep, sizeof(s_rep), "\r\n[WRITE]\r\n");
        AppendProfKV(s_rep, sizeof(s_rep), "write_srbs=", prof.write_srbs);
        AppendProfKV(s_rep, sizeof(s_rep), "write_sectors=", prof.write_sectors);
        AppendProfKV(s_rep, sizeof(s_rep), "write_min_blks=", prof.write_min_blks);
        AppendProfKV(s_rep, sizeof(s_rep), "write_max_blks=", prof.write_max_blks);
        AppendProfKV(s_rep, sizeof(s_rep), "write_zero_copy=", prof.write_zero_copy);
        AppendProfKV(s_rep, sizeof(s_rep), "write_bounce=", prof.write_bounce);
        AppendProfKV(s_rep, sizeof(s_rep), "tsc_write_total_k=", prof.tsc_write_total_k);
        AppendProfKV(s_rep, sizeof(s_rep), "hist_write_4k=", prof.hist_write[0]);
        AppendProfKV(s_rep, sizeof(s_rep), "hist_write_8k=", prof.hist_write[1]);
        AppendProfKV(s_rep, sizeof(s_rep), "hist_write_16k=", prof.hist_write[2]);
        AppendProfKV(s_rep, sizeof(s_rep), "hist_write_32k=", prof.hist_write[3]);
        AppendProfKV(s_rep, sizeof(s_rep), "hist_write_64k=", prof.hist_write[4]);
        AppendProfKV(s_rep, sizeof(s_rep), "hist_write_gt64k=", prof.hist_write[5]);
        s_cat(s_rep, sizeof(s_rep), "\r\n[TRACE]\r\n");
        AppendProfKV(s_rep, sizeof(s_rep), "trace_idx=", prof.trace_idx);
        for (i = 0u; i < NVME98_PROF_TRACE_LEN; i++) {
            char num[16];
            s_cat(s_rep, sizeof(s_rep), "t");
            u32_to_dec(i, num, sizeof(num));
            s_cat(s_rep, sizeof(s_rep), num);
            s_cat(s_rep, sizeof(s_rep), ": lba=");
            u32_to_dec(prof.trace_lba[i], num, sizeof(num));
            s_cat(s_rep, sizeof(s_rep), num);
            s_cat(s_rep, sizeof(s_rep), " blks=");
            u32_to_dec(prof.trace_blks[i], num, sizeof(num));
            s_cat(s_rep, sizeof(s_rep), num);
            s_cat(s_rep, sizeof(s_rep), " kind=");
            u32_to_dec(prof.trace_kind[i], num, sizeof(num));
            s_cat(s_rep, sizeof(s_rep), num);
            s_cat(s_rep, sizeof(s_rep), "\r\n");
        }
        AppendSeqReadMatrix(s_rep, sizeof(s_rep));
    }

    repLen = (DWORD)s_len(s_rep);
    wrotePrimary = WriteWholeFile(primaryPath, (const unsigned char *)s_rep, repLen, &err);
    /* Also write nvme98_prof.txt into the current working directory (e.g. if
     * launched from a USB drive or network share D:\) so it's right next to x2l.exe. */
    if (g_NvmeProfPath[0] == '\0') {
        wroteCwd = WriteWholeFile("nvme98_prof.txt", (const unsigned char *)s_rep, repLen, &cwdErr);
    }

    if (!g_bSilent) {
        memset(s_msg, 0, sizeof(s_msg));
        if (wrotePrimary || wroteCwd) {
            s_copy(s_msg, sizeof(s_msg),
                   ok ? "Saved live nvme98.mpd telemetry to:\n  "
                      : "Wrote nvme98_prof.txt (no live telemetry found yet; reboot after updating drivers):\n  ");
            s_cat(s_msg, sizeof(s_msg), wrotePrimary ? primaryPath : ".\\nvme98_prof.txt");
            if (wrotePrimary && wroteCwd) {
                s_cat(s_msg, sizeof(s_msg), "\n  (and .\\nvme98_prof.txt in current directory)");
            }
            MessageBoxA(NULL, s_msg, BOARD_SHORT_NAME,
                        ok ? (MB_OK | MB_ICONINFORMATION) : (MB_OK | MB_ICONWARNING));
        } else {
            char num[16];
            u32_to_dec(err, num, sizeof(num));
            s_copy(s_msg, sizeof(s_msg), "Failed writing ");
            s_cat(s_msg, sizeof(s_msg), primaryPath);
            s_cat(s_msg, sizeof(s_msg), " (Win32 error ");
            s_cat(s_msg, sizeof(s_msg), num);
            s_cat(s_msg, sizeof(s_msg), ").");
            MessageBoxA(NULL, s_msg, BOARD_SHORT_NAME, MB_OK | MB_ICONERROR);
        }
    }
    return (ok && (wrotePrimary || wroteCwd)) ? TRUE : FALSE;
}

/* ---- Zero-Write VWIN32 + NV98MBOX Full-Volume FAT16/FAT32 NVMe TRIM ----- */

#define VWIN32_DIOC_DOS_IOCTL     1u
#define VWIN32_DIOC_DOS_INT25     2u
#define VWIN32_DIOC_DOS_DRIVEINFO 6u

typedef struct _VWIN32_DIOC_REGS {
    DWORD reg_EBX;
    DWORD reg_EDX;
    DWORD reg_ECX;
    DWORD reg_EAX;
    DWORD reg_EDI;
    DWORD reg_ESI;
    DWORD reg_Flags;
} VWIN32_DIOC_REGS;

#pragma pack(push, 1)
typedef struct _DOS_DISKIO_PKT {
    DWORD dwStartSector;
    WORD  wSectors;
    DWORD dwBuffer;
} DOS_DISKIO_PKT;
#pragma pack(pop)

typedef struct _FAT_EXTENT_COLLECTOR {
    nvme98_dsm_range_wire_t *ranges;
    DWORD                    cap;
    DWORD                    count;
    BOOL                     overflowed;
    uint64_t                 highWaterSlba;
    BYTE                     spcLbaShift; /* log2(lbas_per_clus) */
} FAT_EXTENT_COLLECTOR;

static void MboxWriteLe32(BYTE *p, DWORD v) {
    p[0] = (BYTE)(v & 0xFFu);
    p[1] = (BYTE)((v >> 8) & 0xFFu);
    p[2] = (BYTE)((v >> 16) & 0xFFu);
    p[3] = (BYTE)((v >> 24) & 0xFFu);
}

static HANDLE Vwin32Open(void) {
    HANDLE h = CreateFileA("\\\\.\\vwin32", 0u, 0u, NULL, 0u, FILE_FLAG_DELETE_ON_CLOSE, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        h = CreateFileA("\\\\.\\vwin32", 0u, 0u, NULL, OPEN_EXISTING, 0u, NULL);
    }
    return h;
}

static BOOL Vwin32TryLockLevel(HANDLE hVwin32, BYTE driveNum, BYTE catCode, BYTE level, WORD perm) {
    VWIN32_DIOC_REGS regs;
    DWORD cb = 0u;

    memset(&regs, 0, sizeof(regs));
    regs.reg_EAX   = 0x440Du;
    regs.reg_EBX   = ((DWORD)level << 8) | (DWORD)driveNum;
    regs.reg_ECX   = ((DWORD)catCode << 8) | 0x4Au; /* Lock Logical Volume */
    regs.reg_EDX   = (DWORD)perm;
    regs.reg_Flags = 0x0001u;

    if (!DeviceIoControl(hVwin32, VWIN32_DIOC_DOS_IOCTL,
                         &regs, sizeof(regs), &regs, sizeof(regs), &cb, NULL)) {
        return FALSE;
    }
    return ((regs.reg_Flags & 0x0001u) == 0u) ? TRUE : FALSE;
}

static void Vwin32UnlockLevel(HANDLE hVwin32, BYTE driveNum, BYTE catCode) {
    VWIN32_DIOC_REGS regs;
    DWORD cb = 0u;

    memset(&regs, 0, sizeof(regs));
    regs.reg_EAX   = 0x440Du;
    regs.reg_EBX   = (DWORD)driveNum;
    regs.reg_ECX   = ((DWORD)catCode << 8) | 0x6Au; /* Unlock Logical Volume */
    regs.reg_Flags = 0x0001u;
    (void)DeviceIoControl(hVwin32, VWIN32_DIOC_DOS_IOCTL,
                          &regs, sizeof(regs), &regs, sizeof(regs), &cb, NULL);
}

static void Vwin32ReleaseAllLocks(HANDLE hVwin32, BYTE driveNum, BYTE catCode, DWORD *ioDepth) {
    if (hVwin32 != INVALID_HANDLE_VALUE) {
        while (*ioDepth > 0u) {
            Vwin32UnlockLevel(hVwin32, driveNum, catCode);
            (*ioDepth)--;
        }
    }
}

static BOOL Vwin32AcquireVolumeLock(
    HANDLE hVwin32,
    BYTE driveNum,
    BYTE *outCat,
    DWORD *outLockDepth)
{
    static const BYTE kCats[2] = { 0x48u, 0x08u };
    static const WORD kPerms[3] = { 0x0000u, 0x0002u, 0x0001u };
    UINT c, p;

    *outCat = 0u;
    *outLockDepth = 0u;
    for (c = 0u; c < 2u; c++) {
        for (p = 0u; p < 3u; p++) {
            if (Vwin32TryLockLevel(hVwin32, driveNum, kCats[c], 1u, kPerms[p])) {
                *outCat = kCats[c];
                *outLockDepth = 1u;
                if (Vwin32TryLockLevel(hVwin32, driveNum, kCats[c], 2u, 0x0000u)) {
                    *outLockDepth = 2u;
                }
                return TRUE;
            }
        }
    }
    return FALSE;
}

static BOOL Vwin32ReadVolumeSectors(
    HANDLE hVwin32,
    BYTE driveNum,
    DWORD startSector,
    WORD numSectors,
    BYTE *outBuf)
{
    VWIN32_DIOC_REGS regs;
    DOS_DISKIO_PKT pkt;
    DWORD cb = 0u;

    pkt.dwStartSector = startSector;
    pkt.wSectors      = numSectors;
    pkt.dwBuffer      = (DWORD)(ULONG_PTR)outBuf;

    memset(&regs, 0, sizeof(regs));
    regs.reg_EAX   = 0x7305u; /* Ext_ABSDiskReadWrite */
    regs.reg_EBX   = (DWORD)(ULONG_PTR)&pkt;
    regs.reg_ECX   = 0xFFFFFFFFu;
    regs.reg_EDX   = (DWORD)driveNum; /* 1-based: 1=A:, 3=C: */
    regs.reg_ESI   = 0x0000u;         /* bit 0 = 0 -> Read */
    regs.reg_Flags = 0x0001u;

    if (DeviceIoControl(hVwin32, VWIN32_DIOC_DOS_DRIVEINFO,
                        &regs, sizeof(regs), &regs, sizeof(regs), &cb, NULL) &&
        (regs.reg_Flags & 0x0001u) == 0u) {
        return TRUE;
    }

    /* Fallback to INT 25h extended packet for legacy FAT16 setups */
    if (driveNum >= 1u) {
        memset(&regs, 0, sizeof(regs));
        regs.reg_EAX   = (DWORD)(driveNum - 1u); /* 0-based: 0=A:, 2=C: */
        regs.reg_EBX   = (DWORD)(ULONG_PTR)&pkt;
        regs.reg_ECX   = 0xFFFFu;
        regs.reg_Flags = 0x0001u;
        if (DeviceIoControl(hVwin32, VWIN32_DIOC_DOS_INT25,
                            &regs, sizeof(regs), &regs, sizeof(regs), &cb, NULL) &&
            (regs.reg_Flags & 0x0001u) == 0u) {
            return TRUE;
        }
    }
    return FALSE;
}

static BOOL FindAnchorClusterInRootDir(
    HANDLE hVwin32,
    BYTE driveNum,
    const fat_bpb_info_t *bpb,
    BYTE *ioBuf,
    DWORD ioBufCap,
    uint32_t *outCluster,
    uint32_t *outDirVolSec)
{
    static const uint8_t kAnchorShortName[11] = {
        'N','V','T','R','M','_','I','D','T','M','P'
    };
    uint32_t activeFatStartSec = bpb->rsvd_sec_cnt + (uint32_t)bpb->active_fat * bpb->fat_sz_secs;

    if (outDirVolSec) *outDirVolSec = 0u;

    if (!bpb->is_fat32) {
        uint32_t rootStart = bpb->rsvd_sec_cnt + (uint32_t)bpb->num_fats * bpb->fat_sz_secs;
        uint32_t remSecs = bpb->root_dir_secs;
        uint32_t maxChunkSecs = ioBufCap >> bpb->bps_shift;
        uint32_t curSec = rootStart;

        if (maxChunkSecs == 0u) return FALSE;
        while (remSecs > 0u) {
            uint32_t take = (remSecs > maxChunkSecs) ? maxChunkSecs : remSecs;
            uint32_t entryOff = 0u;
            int endReached = 0;
            if (!Vwin32ReadVolumeSectors(hVwin32, driveNum, curSec, (WORD)take, ioBuf)) {
                return FALSE;
            }
            if (fat_trim_find_short_entry_ex(ioBuf, take << bpb->bps_shift, kAnchorShortName,
                                             4096u, 0, outCluster, &entryOff, &endReached)) {
                if (outDirVolSec) {
                    *outDirVolSec = curSec + (entryOff >> bpb->bps_shift);
                }
                return TRUE;
            }
            if (endReached) break;
            curSec += take;
            remSecs -= take;
        }
        return FALSE;
    }

    /* FAT32: walk the root directory cluster chain (up to 128 clusters) */
    {
        uint32_t clus = bpb->root_clus;
        uint32_t clusBytes = (uint32_t)bpb->sec_per_clus << bpb->bps_shift;
        uint32_t hops;

        if (clusBytes == 0u || clusBytes > ioBufCap) return FALSE;
        for (hops = 0u; hops < 128u; hops++) {
            uint64_t volSec64;
            uint32_t fatByteOff, fatSec, fatOffInSec, nextClus;
            int endReached = 0;

            if (clus < 2u || clus >= bpb->cluster_count + 2u) break;
            volSec64 = fat_trim_cluster_to_vol_sec(bpb, clus);
            if (volSec64 > 0xFFFFFFFFULL) break;
            if (!Vwin32ReadVolumeSectors(hVwin32, driveNum, (DWORD)volSec64,
                                         bpb->sec_per_clus, ioBuf)) {
                return FALSE;
            }
            if (fat_trim_find_short_entry_ex(ioBuf, clusBytes, kAnchorShortName,
                                             4096u, 1, outCluster, NULL, &endReached)) {
                if (outDirVolSec) {
                    *outDirVolSec = (uint32_t)volSec64;
                }
                return TRUE;
            }
            if (endReached) break;

            fatByteOff = clus << 2;
            fatSec = activeFatStartSec + (fatByteOff >> bpb->bps_shift);
            fatOffInSec = fatByteOff & ((uint32_t)bpb->bytes_per_sec - 1u);
            if (!Vwin32ReadVolumeSectors(hVwin32, driveNum, fatSec, 1u, ioBuf)) {
                return FALSE;
            }
            nextClus = fat_trim_rd32(ioBuf + fatOffInSec) & 0x0FFFFFFFu;
            if (fat_trim_is_eof_or_bad(bpb, nextClus) || nextClus == clus) break;
            clus = nextClus;
        }
    }
    return FALSE;
}

static BOOL VerifyAnchorAllocatedInFat(
    HANDLE hVwin32,
    BYTE driveNum,
    const fat_bpb_info_t *bpb,
    uint32_t anchorCluster,
    WORD secsPer4K,
    BYTE *secBuf)
{
    uint32_t activeFatStart = bpb->rsvd_sec_cnt + (uint32_t)bpb->active_fat * bpb->fat_sz_secs;
    uint32_t needClusters = ((uint32_t)secsPer4K + (uint32_t)bpb->sec_per_clus - 1u) /
                            (uint32_t)bpb->sec_per_clus;
    uint32_t c;

    if (needClusters == 0u) needClusters = 1u;
    for (c = 0u; c < needClusters; c++) {
        uint32_t clus = anchorCluster + c;
        uint32_t byteOff = bpb->is_fat32 ? (clus << 2) : (clus << 1);
        uint32_t fatSec = activeFatStart + (byteOff >> bpb->bps_shift);
        uint32_t offInSec = byteOff & ((uint32_t)bpb->bytes_per_sec - 1u);
        uint32_t val;

        if (clus < 2u || clus >= bpb->cluster_count + 2u) return FALSE;
        if (!Vwin32ReadVolumeSectors(hVwin32, driveNum, fatSec, 1u, secBuf)) return FALSE;
        val = bpb->is_fat32
              ? (fat_trim_rd32(secBuf + offInSec) & 0x0FFFFFFFu)
              : (uint32_t)fat_trim_rd16(secBuf + offInSec);
        if (val == 0u) return FALSE;
        if (c + 1u < needClusters && val != clus + 1u) return FALSE;
    }
    return TRUE;
}

static void SweepStaleNvmeTrimFiles(char drvLetter) {
    char pat[32];
    char full[64];
    HANDLE hf;

    pat[0] = drvLetter; pat[1] = ':'; pat[2] = '\\'; pat[3] = '\0';
    s_cat(pat, sizeof(pat), "NVTRM*.TMP");
    hf = FindFirstFileA(pat, &g_FindData);
    if (hf == INVALID_HANDLE_VALUE) return;
    do {
        if ((g_FindData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
            full[0] = drvLetter; full[1] = ':'; full[2] = '\\'; full[3] = '\0';
            s_cat(full, sizeof(full), g_FindData.cFileName);
            SetFileAttributesA(full, FILE_ATTRIBUTE_NORMAL);
            (void)DeleteFileA(full);
        }
    } while (FindNextFileA(hf, &g_FindData));
    FindClose(hf);
}

/*
 * Zero-VMM / Zero-VCACHE Win98 & WinMe Ring-0 Mailbox Session (v3):
 * Win9x/Me `VFAT.VXD` routes both `ReadFile` and `INT 21h AX=7305h` reads through
 * `VCACHE.VXD`, while VMM `_RegOpenKey` / `_RegSetValueEx` are pageable app-time
 * services that cannot run inside `IOS` `HwStartIo`.
 * Instead:
 *   - User-mode -> Ring-0: writes 4 KiB (`FILE_FLAG_WRITE_THROUGH` + `FlushFileBuffers`
 *     / `VFAT` volume-lock flush) to `<drv>:\NVTRM_ID.TMP`.
 *   - Ring-0 -> User-mode: `inst98.exe` allocates a 4 KiB response page in Win9x/Me's
 *     global shared arena (`0x80000000..0xBFFFFFFF`), stamps a 24-byte session canary,
 *     and passes its linear address in the arming write; `nvme98.mpd` walks `CR3 ->
 *     PDE -> PTE` in pure x86 hardware (`FastMapPte`), verifies the canary, and writes
 *     the 264-byte `"NMR3"` response directly to physical RAM.
 */
typedef struct _NV98_MBOX_SESSION {
    HANDLE          hAnchor;
    HANDLE          hVwin32;
    HANDLE          hRespMap;
    volatile BYTE  *respPage;
    BOOL            respFromMap;
    BYTE           *page4k;
    char            anchorPath[24];
    BYTE            driveNum;
    BYTE            flushMode;   /* 0=write-through, 1=FlushFileBuffers, 2=VFAT lock flush */
    WORD            secsPer4K;
    WORD            cmdSeq;
    DWORD           anchorVolSec;
    uint32_t        anchorCluster;
    uint32_t        anchorDirVolSec;
    uint32_t        vbrCrc32;
    fat_bpb_info_t  bpb;
    BOOL            handshook;
    DWORD           armStatus;
    DWORD           anchorNonce;
    uint64_t        anchorPhysLba;
    BYTE            lbaShift;
    DWORD           writeGen;
    const char     *failStep;
} NV98_MBOX_SESSION;

static BOOL MboxAllocRespPage(NV98_MBOX_SESSION *s) {
    typedef HANDLE (WINAPI *PFN_CREATE_FILE_MAPPING_A)(
        HANDLE, LPSECURITY_ATTRIBUTES, DWORD, DWORD, DWORD, LPCSTR);
    typedef LPVOID (WINAPI *PFN_MAP_VIEW_OF_FILE)(
        HANDLE, DWORD, DWORD, DWORD, SIZE_T);
    typedef BOOL (WINAPI *PFN_VIRTUAL_LOCK)(LPVOID, SIZE_T);
    HMODULE hK32 = GetModuleHandleA("kernel32.dll");
    PFN_CREATE_FILE_MAPPING_A pCreateMap = NULL;
    PFN_MAP_VIEW_OF_FILE pMapView = NULL;
    PFN_VIRTUAL_LOCK pVirtLock = NULL;
    VOID *view = NULL;

    if (hK32) {
        FARPROC fp1 = GetProcAddress(hK32, "CreateFileMappingA");
        FARPROC fp2 = GetProcAddress(hK32, "MapViewOfFile");
        FARPROC fp3 = GetProcAddress(hK32, "VirtualLock");
        memcpy(&pCreateMap, &fp1, sizeof(pCreateMap));
        memcpy(&pMapView, &fp2, sizeof(pMapView));
        memcpy(&pVirtLock, &fp3, sizeof(pVirtLock));
    }

    if (pCreateMap && pMapView) {
        s->hRespMap = pCreateMap(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0u, 4096u, NULL);
        if (s->hRespMap != NULL) {
            /* Use FILE_MAP_WRITE (0x0002) first: Win9x/Me MapViewOfFile can reject
             * NT SECTION_ALL_ACCESS (0x000F001F), whereas FILE_MAP_WRITE always
             * maps read+write in the 0x80000000..0xBFFFFFFF global shared arena. */
            view = pMapView(s->hRespMap, 0x00000002u /* FILE_MAP_WRITE */, 0u, 0u, 4096u);
            if (!view) {
                view = pMapView(s->hRespMap, 0x000F001Fu, 0u, 0u, 4096u);
            }
            if (view && (((ULONG_PTR)view) & 0xFFFu) == 0u) {
                s->respPage = (volatile BYTE *)view;
                s->respFromMap = TRUE;
            } else {
                CloseHandle(s->hRespMap);
                s->hRespMap = NULL;
            }
        }
    }

    if (!s->respPage) {
        view = VirtualAlloc(NULL, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!view || (((ULONG_PTR)view) & 0xFFFu) != 0u) {
            if (view) VirtualFree(view, 0u, MEM_RELEASE);
            return FALSE;
        }
        s->respPage = (volatile BYTE *)view;
        s->respFromMap = FALSE;
    }

    memset((VOID *)(ULONG_PTR)s->respPage, 0, 4096u);
    if (pVirtLock) {
        (void)pVirtLock((LPVOID)(ULONG_PTR)s->respPage, 4096u);
    }
    return TRUE;
}

static void MboxFreeRespPage(NV98_MBOX_SESSION *s) {
    if (!s || !s->respPage) return;
    if (s->respFromMap) {
        typedef BOOL (WINAPI *PFN_UNMAP_VIEW_OF_FILE)(LPCVOID);
        HMODULE hK32 = GetModuleHandleA("kernel32.dll");
        PFN_UNMAP_VIEW_OF_FILE pUnmap = NULL;
        if (hK32) {
            FARPROC fp = GetProcAddress(hK32, "UnmapViewOfFile");
            memcpy(&pUnmap, &fp, sizeof(pUnmap));
        }
        if (pUnmap) {
            (void)pUnmap((LPCVOID)(ULONG_PTR)s->respPage);
        }
        if (s->hRespMap) {
            CloseHandle(s->hRespMap);
            s->hRespMap = NULL;
        }
    } else {
        VirtualFree((LPVOID)(ULONG_PTR)s->respPage, 0u, MEM_RELEASE);
    }
    s->respPage = NULL;
    s->respFromMap = FALSE;
}

static void MboxPrimeRespCanary(NV98_MBOX_SESSION *s, DWORD expectedTag) {
    static const BYTE kCanary[16] = {
        'N','V','9','8','R','E','S','P','_','C','A','N','A','R','Y','!'
    };
    BYTE hdr[24];
    UINT i;

    memcpy(hdr, kCanary, 16u);
    MboxWriteLe32(hdr + 16u, expectedTag);
    MboxWriteLe32(hdr + 20u, expectedTag ^ 0xA55A5AA5u);
    for (i = 0u; i < 24u; i++) {
        s->respPage[i] = hdr[i];
    }
    for (i = 24u; i < 264u; i++) {
        s->respPage[i] = 0u;
    }
    __asm__ __volatile__("" ::: "memory");
}

static BOOL MboxReadRespPage(NV98_MBOX_SESSION *s, DWORD expectedTag, BYTE *outResp256) {
    BYTE snap[264];
    UINT i;

    if (!s || !s->respPage) return FALSE;
    __asm__ __volatile__("" ::: "memory");
    for (i = 0u; i < 264u; i++) {
        snap[i] = s->respPage[i];
    }
    if (fat_trim_rd32(snap + 0u) != 0x33524D4Eu || /* "NMR3" */
        fat_trim_rd32(snap + 4u) != expectedTag) {
        return FALSE;
    }
    if (outResp256) {
        memcpy(outResp256, snap + 8u, 256u);
    }
    return TRUE;
}

static void MboxForceVfatVolumeFlush(NV98_MBOX_SESSION *s) {
    BYTE lockCat = 0u;
    DWORD lockDepth = 0u;
    if (s && s->hVwin32 != INVALID_HANDLE_VALUE) {
        if (Vwin32AcquireVolumeLock(s->hVwin32, s->driveNum, &lockCat, &lockDepth)) {
            Vwin32ReleaseAllLocks(s->hVwin32, s->driveNum, lockCat, &lockDepth);
        }
    }
}

static BOOL MboxDeliverWrite(
    NV98_MBOX_SESSION *s,
    DWORD expectedTag,
    BYTE *outResp256)
{
    DWORD wr = 0u;

    if (!s || s->hAnchor == INVALID_HANDLE_VALUE || !s->respPage || !s->page4k) {
        return FALSE;
    }

    MboxPrimeRespCanary(s, expectedTag);

    if (SetFilePointer(s->hAnchor, 0, NULL, FILE_BEGIN) == 0xFFFFFFFFu ||
        !WriteFile(s->hAnchor, s->page4k, 4096u, &wr, NULL) || wr != 4096u) {
        return FALSE;
    }

    if (s->flushMode >= 1u) {
        (void)FlushFileBuffers(s->hAnchor);
    }
    if (s->flushMode >= 2u) {
        MboxForceVfatVolumeFlush(s);
    }
    if (MboxReadRespPage(s, expectedTag, outResp256)) {
        return TRUE;
    }

    if (s->flushMode < 1u) {
        (void)FlushFileBuffers(s->hAnchor);
        if (MboxReadRespPage(s, expectedTag, outResp256)) {
            s->flushMode = 1u;
            return TRUE;
        }
    }

    if (s->flushMode < 2u) {
        MboxForceVfatVolumeFlush(s);
        if (MboxReadRespPage(s, expectedTag, outResp256)) {
            s->flushMode = 2u;
            return TRUE;
        }
    }

    return FALSE;
}

static BOOL MboxSendCmd(
    NV98_MBOX_SESSION *s,
    BYTE op,
    BYTE subOp,
    const VOID *payload,
    DWORD payLen,
    BYTE *outResp256)
{
    static const BYTE kCmdSig[12] = {
        'N','V','9','8','M','B','O','X','_','C','M','D'
    };
    BYTE resp[256];
    DWORD expectedTag;
    WORD seq;

    if (!s || s->hAnchor == INVALID_HANDLE_VALUE || !s->respPage ||
        !s->page4k || payLen > 4080u) {
        return FALSE;
    }

    seq = ++s->cmdSeq;
    if (seq == 0u) seq = ++s->cmdSeq;
    expectedTag = 0x4D520000u | (DWORD)seq;

    memset(s->page4k, 0, 4096u);
    memcpy(s->page4k, kCmdSig, 12u);
    s->page4k[12] = op;
    s->page4k[13] = subOp;
    s->page4k[14] = (BYTE)(seq & 0xFFu);
    s->page4k[15] = (BYTE)((seq >> 8) & 0xFFu);
    if (payload && payLen > 0u) {
        memcpy(s->page4k + 16u, payload, payLen);
    }

    memset(resp, 0, sizeof(resp));
    if (!MboxDeliverWrite(s, expectedTag, resp)) {
        return FALSE;
    }

    if (outResp256) {
        memcpy(outResp256, resp, 256u);
    }
    return TRUE;
}

static BOOL MboxTrimCtrl(
    NV98_MBOX_SESSION *s,
    BYTE subOp,
    DWORD *outSt,
    DWORD *outVal,
    DWORD *outAux)
{
    BYTE resp[256];
    if (outSt)  *outSt  = 0u;
    if (outVal) *outVal = 0u;
    if (outAux) *outAux = 0u;
    if (!MboxSendCmd(s, 0x55u, subOp, NULL, 0u, resp) ||
        fat_trim_rd32(resp + 0u) != NVME98_PROF_MAGIC) {
        return FALSE;
    }
    if (outSt)  *outSt  = fat_trim_rd32(resp + 4u);
    if (outVal) *outVal = fat_trim_rd32(resp + 8u);
    if (outAux) *outAux = fat_trim_rd32(resp + 12u);
    return TRUE;
}

static BOOL MboxWriteBuffer(
    NV98_MBOX_SESSION *s,
    BYTE subCmd,
    const VOID *payload,
    DWORD payLen,
    DWORD *outSt,
    DWORD *outVal,
    DWORD *outAux)
{
    BYTE resp[256];
    if (outSt)  *outSt  = 0u;
    if (outVal) *outVal = 0u;
    if (outAux) *outAux = 0u;
    if (!MboxSendCmd(s, 0x3Bu, subCmd, payload, payLen, resp) ||
        fat_trim_rd32(resp + 0u) != NVME98_PROF_MAGIC) {
        return FALSE;
    }
    if (outSt)  *outSt  = fat_trim_rd32(resp + 4u);
    if (outVal) *outVal = fat_trim_rd32(resp + 8u);
    if (outAux) *outAux = fat_trim_rd32(resp + 12u);
    return TRUE;
}

static void MboxCloseSession(NV98_MBOX_SESSION *s) {
    if (!s) return;
    if (s->handshook && s->hAnchor != INVALID_HANDLE_VALUE &&
        s->respPage != NULL && s->page4k != NULL) {
        (void)MboxTrimCtrl(s, 0x00u, NULL, NULL, NULL);
    }
    s->handshook = FALSE;
    MboxFreeRespPage(s);
    if (s->hVwin32 != INVALID_HANDLE_VALUE) {
        CloseHandle(s->hVwin32);
        s->hVwin32 = INVALID_HANDLE_VALUE;
    }
    if (s->hAnchor != INVALID_HANDLE_VALUE) {
        CloseHandle(s->hAnchor);
        s->hAnchor = INVALID_HANDLE_VALUE;
    }
    if (s->anchorPath[0] != '\0') {
        SetFileAttributesA(s->anchorPath, FILE_ATTRIBUTE_NORMAL);
        (void)DeleteFileA(s->anchorPath);
        s->anchorPath[0] = '\0';
    }
}

static BOOL MboxOpenSession(
    NV98_MBOX_SESSION *s,
    char drv,
    BYTE *page4k,
    BYTE *ioBuf64k)
{
    static const BYTE kArmSig[16] = {
        'N','V','9','8','M','B','O','X','_','A','R','M','_','V','1','!'
    };
    BYTE armResp[256];
    BYTE lockCat = 0u;
    DWORD lockDepth = 0u, cookie, respLin, st, shift;
    uint64_t volSec64;

    memset(s, 0, sizeof(*s));
    s->hAnchor  = INVALID_HANDLE_VALUE;
    s->hVwin32  = INVALID_HANDLE_VALUE;
    s->page4k   = page4k;
    s->driveNum = (BYTE)((drv - 'A') + 1);
    s->lbaShift = 9u;

    SweepStaleNvmeTrimFiles(drv);

    /* 1. Allocate 4 KiB Ring-0 response page in Win9x/Me global shared arena */
    if (!MboxAllocRespPage(s)) {
        s->failStep = "Failed allocating 4 KiB shared Ring-0 mailbox response page.";
        return FALSE;
    }

    s->hVwin32 = Vwin32Open();
    if (s->hVwin32 == INVALID_HANDLE_VALUE) {
        s->failStep = "Failed opening \\\\.\\vwin32 for logical volume access.";
        return FALSE;
    }

    /* 2. Read VBR / BPB under VWIN32 logical volume lock */
    if (!Vwin32AcquireVolumeLock(s->hVwin32, s->driveNum, &lockCat, &lockDepth)) {
        s->failStep = "Could not acquire Win9x VFAT logical volume lock on target drive.";
        return FALSE;
    }
    memset(ioBuf64k, 0, 4096u);
    if (!Vwin32ReadVolumeSectors(s->hVwin32, s->driveNum, 0u, 1u, ioBuf64k) ||
        !fat_trim_parse_bpb(ioBuf64k, 512u, &s->bpb) ||
        s->bpb.bytes_per_sec == 0u || s->bpb.bytes_per_sec > 4096u) {
        Vwin32ReleaseAllLocks(s->hVwin32, s->driveNum, lockCat, &lockDepth);
        s->failStep = "Target volume does not have a supported FAT16 or FAT32 boot sector.";
        return FALSE;
    }
    Vwin32ReleaseAllLocks(s->hVwin32, s->driveNum, lockCat, &lockDepth);

    s->vbrCrc32  = fat_trim_crc32(ioBuf64k, 512u);
    s->secsPer4K = (WORD)(4096u >> s->bpb.bps_shift);
    if (s->secsPer4K == 0u) s->secsPer4K = 1u;

    /* 3. Create 4 KiB <drv>:\NVTRM_ID.TMP with FILE_FLAG_WRITE_THROUGH and write arming block */
    s->anchorPath[0] = drv;
    s->anchorPath[1] = ':';
    s->anchorPath[2] = '\\';
    s->anchorPath[3] = '\0';
    s_cat(s->anchorPath, sizeof(s->anchorPath), "NVTRM_ID.TMP");

    s->hAnchor = CreateFileA(s->anchorPath, GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ, NULL, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_WRITE_THROUGH,
                             NULL);
    if (s->hAnchor == INVALID_HANDLE_VALUE) {
        s->failStep = "Unable to create 4 KiB NVMe anchor verification file on target drive.";
        return FALSE;
    }

    cookie  = (GetTickCount() ^ 0x52454231u) | 0x80000001u;
    respLin = (DWORD)(ULONG_PTR)s->respPage;
    memset(page4k, 0, 4096u);
    memcpy(page4k, kArmSig, 16u);
    MboxWriteLe32(page4k + 16u, cookie);
    MboxWriteLe32(page4k + 20u, respLin);
    MboxWriteLe32(page4k + 24u, cookie ^ respLin ^ 0x52454233u);

    /* 4. Flush arming block to nvme98.mpd and read direct physical-RAM NMR3 response */
    memset(armResp, 0, sizeof(armResp));
    if (!MboxDeliverWrite(s, cookie, armResp) ||
        fat_trim_rd32(armResp + 0u) != NVME98_PROF_MAGIC ||
        fat_trim_rd32(armResp + 28u) != cookie) {
        return FALSE;
    }

    /* 5. Cross-verify NVTRM_ID.TMP's logical cluster in root dir + FAT */
    if (!Vwin32AcquireVolumeLock(s->hVwin32, s->driveNum, &lockCat, &lockDepth)) {
        s->failStep = "Could not acquire Win9x VFAT volume lock to inspect anchor cluster.";
        return FALSE;
    }
    if (!FindAnchorClusterInRootDir(s->hVwin32, s->driveNum, &s->bpb,
                                    ioBuf64k, 65536u, &s->anchorCluster, &s->anchorDirVolSec) ||
        !VerifyAnchorAllocatedInFat(s->hVwin32, s->driveNum, &s->bpb,
                                    s->anchorCluster, s->secsPer4K, ioBuf64k)) {
        Vwin32ReleaseAllLocks(s->hVwin32, s->driveNum, lockCat, &lockDepth);
        s->failStep = "Failed cross-verifying NVTRM_ID.TMP cluster in root directory and FAT.";
        return FALSE;
    }
    Vwin32ReleaseAllLocks(s->hVwin32, s->driveNum, lockCat, &lockDepth);

    /* Initial file creation required a directory/FAT flush; for subsequent in-place
     * 4 KiB mailbox overwrites, try FlushFileBuffers first (avoiding a full VFAT
     * volume lock/unlock on every DSM batch unless VCACHE actually needs it). */
    if (s->flushMode > 1u) {
        s->flushMode = 1u;
    }

    volSec64 = fat_trim_cluster_to_vol_sec(&s->bpb, s->anchorCluster);
    if (volSec64 > 0xFFFFFFFFULL) {
        s->failStep = "Anchor logical sector exceeds 32-bit FAT volume limit.";
        return FALSE;
    }
    s->anchorVolSec = (DWORD)volSec64;

    s->handshook        = TRUE;
    st                  = fat_trim_rd32(armResp + 4u);
    shift               = fat_trim_rd32(armResp + 20u);
    s->armStatus        = st;
    s->anchorNonce      = fat_trim_rd32(armResp + 8u);
    s->anchorPhysLba    = (uint64_t)fat_trim_rd32(armResp + 12u) |
                          ((uint64_t)fat_trim_rd32(armResp + 16u) << 32);
    s->lbaShift         = (shift >= 9u && shift <= 12u) ? (BYTE)shift : 9u;
    s->writeGen         = fat_trim_rd32(armResp + 24u);
    return (st == NVME98_TRIM_ST_OK) ? TRUE : FALSE;
}

static BOOL QueryNvmeProfViaMbox(nvme98_prof_t *outProf) {
    BYTE *work = (BYTE *)VirtualAlloc(NULL, 4096u + 65536u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    NV98_MBOX_SESSION mbox;
    BYTE resp[256];
    BOOL ok = FALSE;
    char drv;

    if (!work) return FALSE;
    if (GetWindowsDirectoryA(g_WinDir, sizeof(g_WinDir)) == 0u) {
        s_copy(g_WinDir, sizeof(g_WinDir), "C:\\WINDOWS");
    }
    drv = ((g_WinDir[0] >= 'A' && g_WinDir[0] <= 'Z') ||
           (g_WinDir[0] >= 'a' && g_WinDir[0] <= 'z'))
          ? to_upper_ch(g_WinDir[0]) : 'C';

    (void)MboxOpenSession(&mbox, drv, work, work + 4096u);
    if (mbox.handshook) {
        memset(resp, 0, sizeof(resp));
        if (MboxSendCmd(&mbox, 0x52u, 0x00u, NULL, 0u, resp)) {
            nvme98_prof_t tmp;
            memcpy(&tmp, resp, sizeof(tmp));
            if (tmp.magic == NVME98_PROF_MAGIC) {
                *outProf = tmp;
                ok = TRUE;
            }
        }
    }
    MboxCloseSession(&mbox);
    VirtualFree(work, 0u, MEM_RELEASE);
    return ok;
}

static int CollectFatExtentCb(void *opaque, uint64_t slba, uint32_t nlb) {
    FAT_EXTENT_COLLECTOR *col = (FAT_EXTENT_COLLECTOR *)opaque;

    if (nlb == 0u) return 0;
    if (slba < col->highWaterSlba) {
        uint64_t endLba = slba + (uint64_t)nlb;
        if (endLba <= col->highWaterSlba) return 0;
        nlb = (uint32_t)(endLba - col->highWaterSlba);
        slba = col->highWaterSlba;
    }
    if (col->count >= col->cap) {
        col->overflowed = TRUE;
        return 1; /* Pause scan, flush collected extents, then resume from highWaterSlba */
    }
    col->ranges[col->count].cattr = 0u;
    col->ranges[col->count].nlb   = nlb;
    col->ranges[col->count].slba  = slba;
    col->count++;
    return 0;
}

static void u32_to_hex8(DWORD v, char *out) {
    static const char kHex[16] = {
        '0','1','2','3','4','5','6','7','8','9','A','B','C','D','E','F'
    };
    int k;
    out[0] = '0';
    out[1] = 'x';
    for (k = 0; k < 8; k++) {
        out[9 - k] = kHex[v & 0xFu];
        v >>= 4;
    }
    out[10] = '\0';
}

static BOOL QueryLiveNvmePortDriver(char *outDrv, size_t cap) {
    HKEY hBus = NULL;
    DWORD devIdx;

    if (outDrv && cap > 0u) outDrv[0] = '\0';
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "Enum\\PCI", 0, KEY_READ, &hBus) != ERROR_SUCCESS) {
        return FALSE;
    }
    for (devIdx = 0u; ; devIdx++) {
        HKEY hDev = NULL;
        DWORD devLen = sizeof(g_DevKey), instIdx;
        if (RegEnumKeyExA(hBus, devIdx, g_DevKey, &devLen, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) {
            break;
        }
        if (RegOpenKeyExA(hBus, g_DevKey, 0, KEY_READ, &hDev) != ERROR_SUCCESS) {
            continue;
        }
        for (instIdx = 0u; ; instIdx++) {
            HKEY hInst = NULL;
            DWORD instLen = sizeof(g_InstKey), tp = 0u, cb;
            BOOL isNvme = FALSE;
            if (RegEnumKeyExA(hDev, instIdx, g_InstKey, &instLen, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) {
                break;
            }
            if (RegOpenKeyExA(hDev, g_InstKey, 0, KEY_READ, &hInst) != ERROR_SUCCESS) {
                continue;
            }
            memset(g_HwBuf, 0, sizeof(g_HwBuf));
            cb = sizeof(g_HwBuf) - 1u;
            if (RegQueryValueExA(hInst, "HardwareID", NULL, &tp, (LPBYTE)g_HwBuf, &cb) == ERROR_SUCCESS &&
                tp == REG_SZ &&
                (s_contains_ci(g_HwBuf, "VEN_8086&DEV_F1A5") || s_contains_ci(g_HwBuf, "CC_010802"))) {
                isNvme = TRUE;
            }
            if (!isNvme) {
                memset(g_CompBuf, 0, sizeof(g_CompBuf));
                cb = sizeof(g_CompBuf) - 1u;
                if (RegQueryValueExA(hInst, "CompatibleIDs", NULL, &tp, (LPBYTE)g_CompBuf, &cb) == ERROR_SUCCESS &&
                    tp == REG_SZ && s_contains_ci(g_CompBuf, "CC_010802")) {
                    isNvme = TRUE;
                }
            }
            if (isNvme) {
                char drvSub[128];
                memset(drvSub, 0, sizeof(drvSub));
                cb = sizeof(drvSub) - 1u;
                if (RegQueryValueExA(hInst, "Driver", NULL, &tp, (LPBYTE)drvSub, &cb) == ERROR_SUCCESS &&
                    tp == REG_SZ && drvSub[0] != '\0') {
                    HKEY hClass = NULL;
                    char clsPath[256];
                    s_copy(clsPath, sizeof(clsPath), "System\\CurrentControlSet\\Services\\Class\\");
                    s_cat(clsPath, sizeof(clsPath), drvSub);
                    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, clsPath, 0, KEY_READ, &hClass) == ERROR_SUCCESS) {
                        char portDrv[64];
                        memset(portDrv, 0, sizeof(portDrv));
                        cb = sizeof(portDrv) - 1u;
                        if (RegQueryValueExA(hClass, "PortDriver", NULL, &tp, (LPBYTE)portDrv, &cb) != ERROR_SUCCESS) {
                            cb = sizeof(portDrv) - 1u;
                            tp = 0u;
                            if (RegQueryValueExA(hClass, "NTMPDriver", NULL, &tp, (LPBYTE)portDrv, &cb) != ERROR_SUCCESS) {
                                portDrv[0] = '\0';
                            }
                        }
                        if (tp == REG_SZ && portDrv[0] != '\0') {
                            s_copy(outDrv, cap, portDrv);
                            RegCloseKey(hClass);
                            RegCloseKey(hInst);
                            RegCloseKey(hDev);
                            RegCloseKey(hBus);
                            return TRUE;
                        }
                        RegCloseKey(hClass);
                    }
                }
            }
            RegCloseKey(hInst);
        }
        RegCloseKey(hDev);
    }
    RegCloseKey(hBus);
    return FALSE;
}

static const char *DiagnoseInactiveNvme98Trim(const NV98_MBOX_SESSION *s) {
    static char s_diagMsg[448];
    char mpdPath[MAX_PATH];
    char shadowPath[MAX_PATH];
    char boundDrv[64];
    UINT i;

    if (s && s->failStep) {
        return s->failStep;
    }
    if (QueryLiveNvmePortDriver(boundDrv, sizeof(boundDrv)) &&
        lstrcmpiA(boundDrv, "nvme98.mpd") != 0) {
        s_copy(s_diagMsg, sizeof(s_diagMsg),
               "The NVMe controller is currently bound to '");
        s_cat(s_diagMsg, sizeof(s_diagMsg), boundDrv);
        s_cat(s_diagMsg, sizeof(s_diagMsg),
              "' instead of nvme98.mpd.\n\n"
              "Click Install Drivers once, restart Windows once to switch to nvme98.mpd, then run TRIM.");
        return s_diagMsg;
    }
    if (GetWindowsDirectoryA(g_WinDir, sizeof(g_WinDir)) == 0u) {
        s_copy(g_WinDir, sizeof(g_WinDir), "C:\\WINDOWS");
    }
    s_join_path(mpdPath, sizeof(mpdPath), g_WinDir, "SYSTEM\\IOSUBSYS\\nvme98.mpd");

    for (i = 0u; i < PAYLOAD_COUNT; i++) {
        if (lstrcmpiA(g_PayloadEntries[i].name, "nvme98.mpd") == 0) {
            BOOL existed = FALSE;
            BOOL shadowExisted = FALSE;
            s_join_path(shadowPath, sizeof(shadowPath), g_WinDir, "SYSTEM\\VMM32\\nvme98.mpd");
            if (FileExists(shadowPath) &&
                !FileMatchesPayload(shadowPath, g_PayloadEntries[i].data,
                                    g_PayloadEntries[i].size, &shadowExisted)) {
                return "A stale shadow copy of nvme98.mpd exists in WINDOWS\\SYSTEM\\VMM32.\n\n"
                       "Click Install Drivers, restart Windows once, then run TRIM.";
            }
            s_join_path(shadowPath, sizeof(shadowPath), g_WinDir, "SYSTEM\\nvme98.mpd");
            if (FileExists(shadowPath) &&
                !FileMatchesPayload(shadowPath, g_PayloadEntries[i].data,
                                    g_PayloadEntries[i].size, &shadowExisted)) {
                return "A stale shadow copy of nvme98.mpd exists in WINDOWS\\SYSTEM.\n\n"
                       "Click Install Drivers, restart Windows once, then run TRIM.";
            }
            if (FileMatchesPayload(mpdPath, g_PayloadEntries[i].data,
                                   g_PayloadEntries[i].size, &existed)) {
                s_copy(s_diagMsg, sizeof(s_diagMsg),
                       "Updated nvme98.mpd (v4 SGD mailbox) is staged on disk, but the previous driver build is still in RAM.\n\n"
                       "Click Install Drivers once, restart Windows once, then run TRIM.");
                if (s && s->respPage) {
                    char hexBuf[16];
                    DWORD tag0 = (DWORD)s->respPage[0] | ((DWORD)s->respPage[1] << 8) |
                                 ((DWORD)s->respPage[2] << 16) | ((DWORD)s->respPage[3] << 24);
                    s_cat(s_diagMsg, sizeof(s_diagMsg), "\n[diag: resp=");
                    u32_to_hex8((DWORD)(ULONG_PTR)s->respPage, hexBuf);
                    s_cat(s_diagMsg, sizeof(s_diagMsg), hexBuf);
                    s_cat(s_diagMsg, sizeof(s_diagMsg), " tag0=");
                    u32_to_hex8(tag0, hexBuf);
                    s_cat(s_diagMsg, sizeof(s_diagMsg), hexBuf);
                    s_cat(s_diagMsg, sizeof(s_diagMsg), "]");
                }
                return s_diagMsg;
            }
            if (existed) {
                return "WINDOWS\\SYSTEM\\IOSUBSYS\\nvme98.mpd on disk is from an older build.\n\n"
                       "Click Install Drivers first, restart Windows once, then run TRIM.";
            }
            break;
        }
    }
    return "nvme98.mpd is not installed in WINDOWS\\SYSTEM\\IOSUBSYS.\n\n"
           "Click Install Drivers, restart Windows once, then run TRIM.";
}

static BOOL MboxMeasureCmdWriteGenStep(
    NV98_MBOX_SESSION *s,
    DWORD *outWriteGen,
    DWORD *outStep)
{
    DWORD st1 = 0u, st2 = 0u, st3 = 0u;
    DWORD g1 = 0u, g2 = 0u, g3 = 0u, d1, d2;

    if (!MboxTrimCtrl(s, 0x05u, &st1, NULL, &g1) || st1 != NVME98_TRIM_ST_OK ||
        !MboxTrimCtrl(s, 0x05u, &st2, NULL, &g2) || st2 != NVME98_TRIM_ST_OK ||
        !MboxTrimCtrl(s, 0x05u, &st3, NULL, &g3) || st3 != NVME98_TRIM_ST_OK) {
        return FALSE;
    }
    d1 = g2 - g1;
    d2 = g3 - g2;
    if (d2 == 0u) {
        *outStep = 0u;
    } else if (d1 == d2 && d2 <= 4u) {
        *outStep = d2;
    } else {
        DWORD st4 = 0u, g4 = 0u, d3;
        if (!MboxTrimCtrl(s, 0x05u, &st4, NULL, &g4) || st4 != NVME98_TRIM_ST_OK) {
            return FALSE;
        }
        d3 = g4 - g3;
        g3 = g4;
        *outStep = (d3 <= 4u && (d3 == 0u || d3 == d2)) ? d3 : 0u;
    }
    *outWriteGen = g3;
    return TRUE;
}

static BOOL RunNvmeFreeSpaceTrim(DWORD requestedMib, BOOL fromGui) {
    static char s_msg[512];
    NV98_MBOX_SESSION mbox;
    nvme98_dsm_session_init_t sessInit;
    BYTE  *workMem = NULL;
    BYTE  *mboxPage = NULL;
    BYTE  *fat1Buf = NULL;
    BYTE  *fat2Buf = NULL;
    nvme98_dsm_batch_t *batchPkt = NULL;
    nvme98_dsm_range_wire_t *extBuf = NULL;
    DWORD  extCap = 0u;
    char   rootDir[4];
    char   drv;
    BYTE   lockCat = 0u, lbaShift = 9u;
    DWORD  lockDepth = 0u;
    DWORD  initSt = 0u, sessNonce = 0u, writeGen = 0u, cmdWriteGenStep = 0u;
    DWORD  trimmedMib = 0u, freeClusTotal = 0u, totalBatches = 0u, totalRanges = 0u;
    uint64_t anchorVolLba, firstDataLbaOff, totalVolLbas;
    uint64_t partBaseLba = 0ULL, dataStartLba = 0ULL, limitLbas;
    uint64_t highWaterSlba = 0ULL, totalTrimmedLbas = 0ULL;
    const char *failReason = NULL;
    BOOL ok = FALSE;

    memset(&mbox, 0, sizeof(mbox));
    mbox.hAnchor = INVALID_HANDLE_VALUE;
    mbox.hVwin32 = INVALID_HANDLE_VALUE;

    if (fromGui) {
        g_bBusy = TRUE;
        if (g_hMainWnd) {
            EnableWindow(GetDlgItem(g_hMainWnd, ID_BTN_INSTALL), FALSE);
            EnableWindow(GetDlgItem(g_hMainWnd, ID_BTN_TRIM), FALSE);
            EnableWindow(GetDlgItem(g_hMainWnd, ID_BTN_EXTRACT), FALSE);
        }
        LogLine("");
        LogLine("=== NVMe Full Free-Space TRIM (Zero-Write FAT16/FAT32 Scan) ===");
        SetStatusText("Checking NVMe DSM / TRIM capability...");
    }

    if (GetWindowsDirectoryA(g_WinDir, sizeof(g_WinDir)) == 0u) {
        s_copy(g_WinDir, sizeof(g_WinDir), "C:\\WINDOWS");
    }
    if (g_NvmeTrimDrive >= 'A' && g_NvmeTrimDrive <= 'Z') {
        drv = g_NvmeTrimDrive;
    } else {
        drv = ((g_WinDir[0] >= 'A' && g_WinDir[0] <= 'Z') ||
               (g_WinDir[0] >= 'a' && g_WinDir[0] <= 'z'))
              ? to_upper_ch(g_WinDir[0]) : 'C';
    }
    rootDir[0] = drv; rootDir[1] = ':'; rootDir[2] = '\\'; rootDir[3] = '\0';

    /* Allocate 4K mailbox page + 4K batch struct + 64K FAT1 + 64K FAT2 (140 KiB) */
    workMem = (BYTE *)VirtualAlloc(NULL, 4096u + 4096u + 65536u + 65536u,
                                   MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    extCap = 131072u; /* 2 MiB = 131,072 free extents per lock window */
    extBuf = (nvme98_dsm_range_wire_t *)VirtualAlloc(
        NULL, extCap * (DWORD)sizeof(nvme98_dsm_range_wire_t),
        MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!extBuf) {
        extCap = 32768u; /* 512 KiB low-memory fallback */
        extBuf = (nvme98_dsm_range_wire_t *)VirtualAlloc(
            NULL, extCap * (DWORD)sizeof(nvme98_dsm_range_wire_t),
            MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    }
    if (!workMem || !extBuf) {
        failReason = "Out of virtual memory allocating FAT TRIM buffers.";
        goto cleanup;
    }
    mboxPage = workMem;
    batchPkt = (nvme98_dsm_batch_t *)(VOID *)(workMem + 4096u);
    fat1Buf  = workMem + 8192u;
    fat2Buf  = workMem + 8192u + 65536u;

    /* 1. Open VCACHE-immune VWIN32 + NV98MBOX Ring-0 session on <drv>: */
    if (!MboxOpenSession(&mbox, drv, mboxPage, fat1Buf)) {
        if (mbox.handshook && mbox.armStatus == NVME98_TRIM_ST_NO_DSM) {
            failReason = "Active NVMe SSD reports Dataset Management (TRIM) is not supported.";
        } else {
            failReason = DiagnoseInactiveNvme98Trim(&mbox);
        }
        goto cleanup;
    }
    lbaShift = mbox.lbaShift;

    anchorVolLba = fat_trim_vol_sec_to_nvme_lba(
        fat_trim_cluster_to_vol_sec(&mbox.bpb, mbox.anchorCluster), mbox.bpb.bps_shift, lbaShift);
    firstDataLbaOff = fat_trim_vol_sec_to_nvme_lba(
        (uint64_t)mbox.bpb.first_data_sec, mbox.bpb.bps_shift, lbaShift);
    totalVolLbas = fat_trim_vol_sec_to_nvme_lba(
        (uint64_t)mbox.bpb.total_secs, mbox.bpb.bps_shift, lbaShift);
    if (mbox.anchorPhysLba <= anchorVolLba || firstDataLbaOff == 0ULL || totalVolLbas <= firstDataLbaOff) {
        failReason = "Partition LBA geometry sanity check failed.";
        goto cleanup;
    }

    partBaseLba  = mbox.anchorPhysLba - anchorVolLba;
    dataStartLba = partBaseLba + firstDataLbaOff;

    memset(&sessInit, 0, sizeof(sessInit));
    sessInit.magic              = NVME98_DSM_INIT_MAGIC;
    sessInit.anchor_nonce       = mbox.anchorNonce;
    sessInit.vbr_crc32          = mbox.vbrCrc32;
    sessInit.anchor_dir_vol_sec = mbox.anchorDirVolSec;
    sessInit.part_base_lba      = partBaseLba;
    sessInit.data_start_lba     = dataStartLba;
    sessInit.part_end_lba       = partBaseLba + totalVolLbas;

    if (!MboxWriteBuffer(&mbox, 0x55u, &sessInit, (DWORD)sizeof(sessInit),
                         &initSt, &sessNonce, &writeGen) ||
        initSt != NVME98_TRIM_ST_OK || sessNonce == 0u) {
        failReason = "Ring-0 physical VBR CRC-32 / partition bounds verification rejected TRIM session.";
        goto cleanup;
    }
    highWaterSlba = dataStartLba;

    if (!MboxMeasureCmdWriteGenStep(&mbox, &writeGen, &cmdWriteGenStep)) {
        failReason = "Lost Ring-0 NVMe TRIM session while calibrating write generation.";
        goto cleanup;
    }

    /* 2. Windowed Lock-Scan / Unlock-Deallocate loop (512 KiB FAT slices):
     *    - Never calls USER32/GDI32 (SetStatusText / PumpMessages) while holding
     *      the VWIN32 VFAT volume lock, preventing Win16Mutex <-> VFAT deadlocks.
     *    - Holds the volume lock for < 10 ms per 512 KiB FAT window, unlocks,
     *      pumps GUI messages, and streams 253-range NVMe DSM Deallocate batches.
     *    - Resumes monotonically from `resumeFatSecOff` / `highWaterSlba` on
     *      fragment overflow or 2-second timestamp write races (never resets to 0%). */
    limitLbas = (requestedMib == 0u)
                ? 0ULL
                : ((uint64_t)requestedMib << (20u - lbaShift));
    {
        uint32_t fat1StartSec    = mbox.bpb.rsvd_sec_cnt +
                                   (uint32_t)mbox.bpb.active_fat * mbox.bpb.fat_sz_secs;
        uint32_t mirrorIdx       = (mbox.bpb.active_fat == 0u) ? 1u : 0u;
        uint32_t fat2StartSec    = mbox.bpb.rsvd_sec_cnt + mirrorIdx * mbox.bpb.fat_sz_secs;
        uint32_t entryShift      = mbox.bpb.is_fat32 ? 2u : 1u;
        uint32_t winSecs         = 65536u >> mbox.bpb.bps_shift;
        uint32_t chunkMaxSecs    = 524288u >> mbox.bpb.bps_shift; /* 512 KiB FAT/lock */
        uint32_t needFatBytes    = (mbox.bpb.cluster_count + 2u) << entryShift;
        uint32_t needFatSecs     = (needFatBytes + (uint32_t)mbox.bpb.bytes_per_sec - 1u) >>
                                   mbox.bpb.bps_shift;
        uint8_t  spcLbaShift     = (uint8_t)((mbox.bpb.bps_shift + mbox.bpb.spc_shift) - lbaShift);
        uint32_t resumeFatSecOff = 0u;
        uint32_t retries         = 0u;

        if (needFatSecs > mbox.bpb.fat_sz_secs) needFatSecs = mbox.bpb.fat_sz_secs;
        if (winSecs == 0u) winSecs = 1u;
        if (chunkMaxSecs < winSecs) chunkMaxSecs = winSecs;

        while (resumeFatSecOff < needFatSecs) {
            FAT_EXTENT_COLLECTOR col;
            fat_trim_scanner_t sc;
            uint32_t secOff = resumeFatSecOff;
            uint32_t sliceEndSec = needFatSecs;
            uint32_t idx = 0u;
            uint64_t remLimitLbas = 0ULL;
            DWORD genSt = 0u;
            int scanRc = 0;
            BOOL raceHit = FALSE;
            BOOL madeProgress = FALSE;

            if (limitLbas != 0ULL) {
                if (totalTrimmedLbas >= limitLbas) break;
                remLimitLbas = limitLbas - totalTrimmedLbas;
            }
            if (sliceEndSec - resumeFatSecOff > chunkMaxSecs) {
                sliceEndSec = resumeFatSecOff + chunkMaxSecs;
            }

            /* Update GUI status & pump messages ONLY while volume is unlocked! */
            if (fromGui) {
                char stBuf[112], pctStr[16], mibStr[16];
                DWORD pct = (needFatSecs > 0u) ? ((resumeFatSecOff * 100u) / needFatSecs) : 100u;
                DWORD curMib = (DWORD)(totalTrimmedLbas >> (20u - lbaShift));
                if (pct > 99u) pct = 99u;
                u32_to_dec(pct, pctStr, sizeof(pctStr));
                u32_to_dec(curMib, mibStr, sizeof(mibStr));
                s_copy(stBuf, sizeof(stBuf), "Trimming free space (");
                s_cat(stBuf, sizeof(stBuf), pctStr);
                s_cat(stBuf, sizeof(stBuf), "% - ");
                s_cat(stBuf, sizeof(stBuf), mibStr);
                s_cat(stBuf, sizeof(stBuf), " MiB)...");
                SetStatusText(stBuf);
                PumpMessages();
            }

            if (!Vwin32AcquireVolumeLock(mbox.hVwin32, mbox.driveNum, &lockCat, &lockDepth)) {
                failReason = "Could not re-acquire Win9x VFAT logical volume lock.";
                goto cleanup;
            }

            memset(&col, 0, sizeof(col));
            col.ranges        = extBuf;
            col.cap           = extCap;
            col.highWaterSlba = highWaterSlba;
            col.spcLbaShift   = spcLbaShift;

            if (!fat_trim_scanner_init(&sc, &mbox.bpb, partBaseLba, lbaShift,
                                       mbox.anchorCluster, remLimitLbas)) {
                failReason = "Failed initializing FAT free-cluster scanner.";
                goto cleanup;
            }

            while (secOff < sliceEndSec) {
                uint32_t takeSecs = (sliceEndSec - secOff > winSecs) ? winSecs : (sliceEndSec - secOff);
                uint32_t takeBytes = takeSecs << mbox.bpb.bps_shift;
                uint32_t firstClus = (secOff << mbox.bpb.bps_shift) >> entryShift;

                if (!Vwin32ReadVolumeSectors(mbox.hVwin32, mbox.driveNum, fat1StartSec + secOff,
                                             (WORD)takeSecs, fat1Buf)) {
                    failReason = "Error reading primary FAT sectors via VWIN32.";
                    goto cleanup;
                }
                if (mbox.bpb.mirror_fats) {
                    if (!Vwin32ReadVolumeSectors(mbox.hVwin32, mbox.driveNum, fat2StartSec + secOff,
                                                 (WORD)takeSecs, fat2Buf)) {
                        failReason = "Error reading mirror FAT sectors via VWIN32.";
                        goto cleanup;
                    }
                }

                scanRc = fat_trim_scanner_feed_window(
                    &sc, &mbox.bpb, firstClus, fat1Buf,
                    mbox.bpb.mirror_fats ? fat2Buf : NULL,
                    takeBytes, CollectFatExtentCb, &col);
                if (scanRc != 0) break;
                secOff += takeSecs;
                if (remLimitLbas != 0ULL && sc.queued_lbas >= remLimitLbas) break;
            }
            if (scanRc == 0) {
                (void)fat_trim_scanner_finish(&sc, CollectFatExtentCb, &col);
            }
            Vwin32ReleaseAllLocks(mbox.hVwin32, mbox.driveNum, lockCat, &lockDepth);

            if (col.count == 0u && !col.overflowed) {
                resumeFatSecOff = secOff;
                retries = 0u;
                continue;
            }

            /* Snapshot Ring-0 TrimWriteGen AFTER volume lock flush so any dirty
             * system buffers flushed during Vwin32AcquireVolumeLock are accounted for. */
            if (!MboxTrimCtrl(&mbox, 0x05u, &genSt, NULL, &writeGen) ||
                genSt != NVME98_TRIM_ST_OK) {
                failReason = "Lost Ring-0 NVMe TRIM session while snapshotting write generation.";
                goto cleanup;
            }

            while (idx < col.count) {
                DWORD take = (col.count - idx > NVME98_DSM_BATCH_MAX_RANGES)
                             ? NVME98_DSM_BATCH_MAX_RANGES
                             : (col.count - idx);
                DWORD payLen = 32u + take * 16u;
                DWORD bSt = 0u, bVal = 0u, bAux = 0u, r;
                uint64_t batchLbas = 0ULL;
                uint64_t lastEnd;

                if (fromGui && ((totalBatches & 15u) == 0u)) {
                    PumpMessages();
                }

                memset(batchPkt, 0, 32u);
                batchPkt->magic              = NVME98_DSM_BATCH_MAGIC;
                batchPkt->session_nonce      = sessNonce;
                batchPkt->expected_write_gen = writeGen + cmdWriteGenStep;
                batchPkt->range_count        = take;
                batchPkt->part_base_lba      = partBaseLba;
                batchPkt->data_start_lba     = dataStartLba;
                for (r = 0u; r < take; r++) {
                    batchPkt->ranges[r] = col.ranges[idx + r];
                    batchLbas += (uint64_t)col.ranges[idx + r].nlb;
                }

                if (!MboxWriteBuffer(&mbox, 0x56u, batchPkt, payLen,
                                     &bSt, &bVal, &bAux)) {
                    failReason = "Failed sending NVMe DSM Deallocate batch to nvme98.mpd.";
                    goto cleanup;
                }
                if (bSt == NVME98_TRIM_ST_WRITE_RACE) {
                    raceHit = TRUE;
                    break;
                }
                if (bSt != NVME98_TRIM_ST_OK) {
                    failReason = "Ring-0 NVMe DSM Deallocate command reported an error.";
                    goto cleanup;
                }

                lastEnd = col.ranges[idx + take - 1u].slba +
                          (uint64_t)col.ranges[idx + take - 1u].nlb;
                if (lastEnd > highWaterSlba) {
                    highWaterSlba = lastEnd;
                }
                madeProgress = TRUE;
                totalTrimmedLbas += (uint64_t)bVal;
                freeClusTotal += (DWORD)(batchLbas >> spcLbaShift);
                totalRanges += take;
                totalBatches++;
                writeGen = bAux;
                idx += take;
            }

            if (raceHit || col.overflowed) {
                /* Advance resumeFatSecOff up to highWaterSlba so already-trimmed
                 * clusters in this window are never re-scanned. */
                if (highWaterSlba > dataStartLba) {
                    uint64_t doneDataLbas = highWaterSlba - dataStartLba;
                    uint64_t doneClus64   = doneDataLbas >> spcLbaShift;
                    if (doneClus64 < (uint64_t)mbox.bpb.cluster_count) {
                        uint32_t hwClus = 2u + (uint32_t)doneClus64;
                        uint32_t hwSec  = (hwClus << entryShift) >> mbox.bpb.bps_shift;
                        if (hwSec > resumeFatSecOff) {
                            resumeFatSecOff = hwSec;
                        }
                    }
                }
                if (raceHit) {
                    if (madeProgress) {
                        retries = 0u;
                    } else if (retries >= 32u) {
                        failReason = "Aborted NVMe TRIM due to heavy concurrent background disk writes.";
                        goto cleanup;
                    } else {
                        retries++;
                        Sleep(25u);
                        (void)MboxMeasureCmdWriteGenStep(&mbox, &writeGen, &cmdWriteGenStep);
                    }
                } else {
                    retries = 0u;
                }
                continue;
            }

            retries = 0u;
            resumeFatSecOff = secOff;
        }
    }

    trimmedMib = (DWORD)(totalTrimmedLbas >> (20u - lbaShift));
    ok = TRUE;

cleanup:
    if (mbox.hVwin32 != INVALID_HANDLE_VALUE) {
        Vwin32ReleaseAllLocks(mbox.hVwin32, mbox.driveNum, lockCat, &lockDepth);
    }
    MboxCloseSession(&mbox);
    if (extBuf) {
        VirtualFree(extBuf, 0u, MEM_RELEASE);
    }
    if (workMem) {
        VirtualFree(workMem, 0u, MEM_RELEASE);
    }

    if (ok) {
        char mibStr[16], clusStr[16], rngStr[16], cmdStr[16];
        const char *fsName = mbox.bpb.is_fat32 ? "FAT32" : "FAT16";
        u32_to_dec(trimmedMib, mibStr, sizeof(mibStr));
        u32_to_dec(freeClusTotal, clusStr, sizeof(clusStr));
        u32_to_dec(totalRanges, rngStr, sizeof(rngStr));
        u32_to_dec(totalBatches, cmdStr, sizeof(cmdStr));

        s_copy(s_msg, sizeof(s_msg), "NVMe Free-Space TRIM complete on ");
        s_cat(s_msg, sizeof(s_msg), rootDir);
        s_cat(s_msg, sizeof(s_msg), " (");
        s_cat(s_msg, sizeof(s_msg), fsName);
        s_cat(s_msg, sizeof(s_msg), ")\n\nDeallocated: ");
        s_cat(s_msg, sizeof(s_msg), mibStr);
        s_cat(s_msg, sizeof(s_msg), " MiB across ");
        s_cat(s_msg, sizeof(s_msg), clusStr);
        s_cat(s_msg, sizeof(s_msg), " unused clusters\n(");
        s_cat(s_msg, sizeof(s_msg), rngStr);
        s_cat(s_msg, sizeof(s_msg), " extents in ");
        s_cat(s_msg, sizeof(s_msg), cmdStr);
        s_cat(s_msg, sizeof(s_msg), " NVMe DSM commands, 0 bulk writes).");

        if (fromGui) {
            LogAppendRaw("  [OK]   Deallocated ");
            LogAppendRaw(mibStr);
            LogAppendRaw(" MiB (");
            LogAppendRaw(clusStr);
            LogAppendRaw(" free ");
            LogAppendRaw(fsName);
            LogAppendRaw( " clusters, ");
            LogAppendRaw(rngStr);
            LogAppendRaw(" extents, ");
            LogAppendRaw(cmdStr);
            LogLine(" NVMe DSM commands).");
            SetStatusText("NVMe full free-space TRIM complete.");
        }
        if (!g_bSilent) {
            MessageBoxA(g_hMainWnd, s_msg, BOARD_SHORT_NAME, MB_OK | MB_ICONINFORMATION);
        }
    } else if (failReason) {
        if (fromGui) {
            LogKV("  [WARN] ", failReason);
            SetStatusText("NVMe TRIM did not complete (see log).");
        }
        if (!g_bSilent) {
            MessageBoxA(g_hMainWnd, failReason, BOARD_SHORT_NAME, MB_OK | MB_ICONWARNING);
        }
    }

    if (fromGui) {
        g_bBusy = FALSE;
        if (g_hMainWnd) {
            EnableWindow(GetDlgItem(g_hMainWnd, ID_BTN_INSTALL), TRUE);
            EnableWindow(GetDlgItem(g_hMainWnd, ID_BTN_TRIM), TRUE);
            EnableWindow(GetDlgItem(g_hMainWnd, ID_BTN_EXTRACT), TRUE);
        }
    }
    return ok;
}

static void EnsureSystemIniDriverEntry(const char *prefix, const char *drvName) {
    static const char *const kWaveKeys[10] = {
        "wave", "wave1", "wave2", "wave3", "wave4", "wave5", "wave6", "wave7", "wave8", "wave9"
    };
    static const char *const kMixerKeys[10] = {
        "mixer", "mixer1", "mixer2", "mixer3", "mixer4", "mixer5", "mixer6", "mixer7", "mixer8", "mixer9"
    };
    const char *const *keys = (lstrcmpiA(prefix, "wave") == 0) ? kWaveKeys : kMixerKeys;
    const char *firstEmpty = NULL;
    UINT i;

    for (i = 0; i < 10; i++) {
        memset(g_IniDrvBuf, 0, sizeof(g_IniDrvBuf));
        GetPrivateProfileStringA("drivers", keys[i], "", g_IniDrvBuf, sizeof(g_IniDrvBuf), "SYSTEM.INI");
        if (g_IniDrvBuf[0] == '\0') {
            if (!firstEmpty) firstEmpty = keys[i];
        } else if (lstrcmpiA(g_IniDrvBuf, drvName) == 0) {
            return;
        }
    }
    if (firstEmpty) {
        WritePrivateProfileStringA("drivers", firstEmpty, drvName, "SYSTEM.INI");
        WritePrivateProfileStringA(NULL, NULL, NULL, "SYSTEM.INI");
    }
}

static void EnsureWdmAudioRegistered(const char *sysDir, const char *sysDriversDir, BOOL *pRebootRequired) {
    HKEY hKey = NULL;
    HKEY hRunOnce = NULL;

    if (!HasCoreWdmAudioFiles(sysDir, sysDriversDir)) {
        return;
    }

    EnsureRegStringIfMissing(HKEY_LOCAL_MACHINE,
                             "System\\CurrentControlSet\\Services\\wdmaud",
                             "ImagePath",
                             "\\SystemRoot\\system32\\drivers\\wdmaud.sys");
    EnsureRegStringIfMissing(HKEY_LOCAL_MACHINE,
                             "System\\CurrentControlSet\\Services\\redbook",
                             "ImagePath",
                             "\\SystemRoot\\system32\\drivers\\redbook.sys");

    if (RegCreateKeyExA(HKEY_LOCAL_MACHINE,
                        "System\\CurrentControlSet\\Control\\MediaCategories",
                        0, NULL, 0, KEY_READ | KEY_WRITE, NULL, &hKey, NULL) == ERROR_SUCCESS) {
        RegCloseKey(hKey);
    }

    EnsureSystemIniDriverEntry("wave", "wdmaud.drv");
    EnsureSystemIniDriverEntry("mixer", "wdmaud.drv");

    s_join_path(g_WdmInfPath, sizeof(g_WdmInfPath), g_WinDir, "INF\\WDMAUDIO.inf");
    if (FileExists(g_WdmInfPath)) {
        BOOL needSysAudio = TRUE;
        BOOL needKmixer = TRUE;

        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                          "Enum\\SW\\{A7C7A5B0-5AF3-11D1-9CED-00A024BF0407}",
                          0, KEY_READ, &hKey) == ERROR_SUCCESS) {
            RegCloseKey(hKey);
            needSysAudio = FALSE;
        }
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                          "Enum\\SW\\{B7EAFDC0-A680-11D0-96D8-00AA0051E51D}",
                          0, KEY_READ, &hKey) == ERROR_SUCCESS) {
            RegCloseKey(hKey);
            needKmixer = FALSE;
        }

        if ((needSysAudio || needKmixer) &&
            RegCreateKeyExA(HKEY_LOCAL_MACHINE,
                            "Software\\Microsoft\\Windows\\CurrentVersion\\RunOnce",
                            0, NULL, 0, KEY_READ | KEY_WRITE, NULL, &hRunOnce, NULL) == ERROR_SUCCESS) {
            if (needSysAudio) {
                s_copy(g_ExtractCmd, sizeof(g_ExtractCmd),
                       "rundll32.exe /N streamci.dll,StreamingDeviceSetup {A7C7A5B0-5AF3-11D1-9CED-00A024BF0407},{9B365890-165F-11D0-A195-0020AFD156E4},{A7C7A5B1-5AF3-11D1-9CED-00A024BF0407},");
                s_cat(g_ExtractCmd, sizeof(g_ExtractCmd), g_WdmInfPath);
                s_cat(g_ExtractCmd, sizeof(g_ExtractCmd), ",WDM_SYSAUDIO.Interface.Install");
                RegSetValueExA(hRunOnce, "WDM_SYSAUDIO", 0, REG_SZ,
                               (const BYTE *)g_ExtractCmd, (DWORD)(s_len(g_ExtractCmd) + 1));
                if (pRebootRequired) *pRebootRequired = TRUE;
            }
            if (needKmixer) {
                s_copy(g_ExtractCmd, sizeof(g_ExtractCmd),
                       "rundll32.exe /N streamci.dll,StreamingDeviceSetup {B7EAFDC0-A680-11D0-96D8-00AA0051E51D},{9B365890-165F-11D0-A195-0020AFD156E4},{AD809C00-7B88-11D0-A5D6-28DB04C10000},");
                s_cat(g_ExtractCmd, sizeof(g_ExtractCmd), g_WdmInfPath);
                s_cat(g_ExtractCmd, sizeof(g_ExtractCmd), ",WDM_KMIXER.Interface.Install");
                RegSetValueExA(hRunOnce, "WDM_KMIXER0", 0, REG_SZ,
                               (const BYTE *)g_ExtractCmd, (DWORD)(s_len(g_ExtractCmd) + 1));

                s_copy(g_ExtractCmd, sizeof(g_ExtractCmd),
                       "rundll32.exe /N streamci.dll,StreamingDeviceSetup {B7EAFDC0-A680-11D0-96D8-00AA0051E51D},{9B365890-165F-11D0-A195-0020AFD156E4},{6994AD04-93EF-11D0-A3CC-00A0C9223196},");
                s_cat(g_ExtractCmd, sizeof(g_ExtractCmd), g_WdmInfPath);
                s_cat(g_ExtractCmd, sizeof(g_ExtractCmd), ",WDM_KMIXER.Interface.Install");
                RegSetValueExA(hRunOnce, "WDM_KMIXER1", 0, REG_SZ,
                               (const BYTE *)g_ExtractCmd, (DWORD)(s_len(g_ExtractCmd) + 1));
                if (pRebootRequired) *pRebootRequired = TRUE;
            }
            RegCloseKey(hRunOnce);
        }
    }
}

static BOOL WriteWholeFile(const char *path, const unsigned char *data, DWORD size, DWORD *outErr) {
    HANDLE hFile;
    DWORD written = 0;
    SetFileAttributesA(path, FILE_ATTRIBUTE_NORMAL);
    hFile = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) {
        if (outErr) *outErr = GetLastError();
        return FALSE;
    }
    if (size > 0 && (!WriteFile(hFile, data, size, &written, NULL) || written != size)) {
        if (outErr) *outErr = GetLastError();
        CloseHandle(hFile);
        return FALSE;
    }
    CloseHandle(hFile);
    if (outErr) *outErr = 0;
    return TRUE;
}

static void BuildShortRenamePath(const char *dirPath, const char *shortName, char *out, size_t cap) {
    char shortDir[MAX_PATH];
    size_t i;
    DWORD rc = GetShortPathNameA(dirPath, shortDir, sizeof(shortDir));
    if (rc == 0 || rc >= sizeof(shortDir)) {
        s_copy(shortDir, sizeof(shortDir), dirPath);
    }
    s_join_path(out, cap, shortDir, shortName);
    for (i = 0; out[i] != '\0'; i++) {
        out[i] = to_upper_ch(out[i]);
    }
}

static char g_BakPath[MAX_PATH];
static char g_NewPath[MAX_PATH];
static unsigned char g_CmpBuf[4096];

static BOOL IsResidentDriverBinary(const char *fileName) {
    const char *dot = NULL;
    const char *p;
    if (!fileName) return FALSE;
    for (p = fileName; *p != '\0'; p++) {
        if (*p == '.') dot = p;
    }
    if (!dot) return FALSE;
    return (lstrcmpiA(dot, ".vxd") == 0 ||
            lstrcmpiA(dot, ".drv") == 0 ||
            lstrcmpiA(dot, ".mpd") == 0 ||
            lstrcmpiA(dot, ".pdr") == 0 ||
            lstrcmpiA(dot, ".sys") == 0 ||
            lstrcmpiA(dot, ".pci") == 0) ? TRUE : FALSE;
}

static BOOL FileMatchesPayload(const char *path, const unsigned char *data, DWORD size, BOOL *pExisted) {
    HANDLE h;
    DWORD sz;
    DWORD off = 0;

    if (pExisted) *pExisted = FALSE;
    h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
            if (pExisted) *pExisted = TRUE;
        }
        return FALSE;
    }
    if (pExisted) *pExisted = TRUE;
    sz = GetFileSize(h, NULL);
    if (sz != size) {
        CloseHandle(h);
        return FALSE;
    }
    while (off < size) {
        DWORD chunk = size - off;
        DWORD got = 0;
        if (chunk > (DWORD)sizeof(g_CmpBuf)) {
            chunk = (DWORD)sizeof(g_CmpBuf);
        }
        if (!ReadFile(h, g_CmpBuf, chunk, &got, NULL) || got != chunk ||
            memcmp(g_CmpBuf, data + off, chunk) != 0) {
            CloseHandle(h);
            return FALSE;
        }
        off += chunk;
    }
    CloseHandle(h);
    return TRUE;
}

/* Replace a live driver file without ever leaving a truncated copy behind:
 * back up the old one, write + verify <dest>.LPN, then swap. If the file is
 * locked the caller falls back to WININIT.INI [Rename]. */
static BOOL WriteFileSafely(const char *dest, const char *fileName,
                            const unsigned char *data, DWORD size,
                            BOOL *pExisted, BOOL *pChanged, DWORD *pErr)
{
    HANDLE h;
    DWORD sz;
    char bakDir[MAX_PATH];
    BOOL existed = FALSE;

    if (pExisted) *pExisted = FALSE;
    if (pChanged) *pChanged = FALSE;

    if (FileMatchesPayload(dest, data, size, &existed)) {
        if (pExisted) *pExisted = TRUE;
        if (pErr) *pErr = 0;
        return TRUE;
    }
    if (pExisted) *pExisted = existed;

    s_join_path(bakDir, sizeof(bakDir), g_StageDir, "BAK");
    EnsureDirTree(bakDir);
    s_join_path(g_BakPath, sizeof(g_BakPath), bakDir, fileName);

    SetFileAttributesA(dest, FILE_ATTRIBUTE_NORMAL);
    if (!CopyFileA(dest, g_BakPath, FALSE)) {
        /* Nothing to replace (fresh install): a plain write cannot corrupt anything. */
        if (WriteWholeFile(dest, data, size, pErr)) {
            if (pChanged) *pChanged = TRUE;
            return TRUE;
        }
        return FALSE;
    }
    if (pExisted) *pExisted = TRUE;

    s_copy(g_NewPath, sizeof(g_NewPath), dest);
    s_cat(g_NewPath, sizeof(g_NewPath), ".LPN");
    if (!WriteWholeFile(g_NewPath, data, size, pErr)) {
        DeleteFileA(g_NewPath);
        return FALSE;
    }
    h = CreateFileA(g_NewPath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    sz = (h != INVALID_HANDLE_VALUE) ? GetFileSize(h, NULL) : 0xFFFFFFFFu;
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (sz != size) {
        DeleteFileA(g_NewPath);
        if (pErr) *pErr = ERROR_WRITE_FAULT;
        return FALSE;
    }
    if (!DeleteFileA(dest)) {
        if (pErr) *pErr = GetLastError();
        DeleteFileA(g_NewPath);
        return FALSE;
    }
    if (!MoveFileA(g_NewPath, dest)) {
        if (pErr) *pErr = GetLastError();
        CopyFileA(g_BakPath, dest, FALSE); /* restore the previous driver */
        DeleteFileA(g_NewPath);
        return FALSE;
    }
    if (pChanged) *pChanged = TRUE;
    if (pErr) *pErr = 0;
    return TRUE;
}

static BOOL DeployWithWinInitFallback(
    const char *destDir,
    const char *fileName,
    const unsigned char *data,
    DWORD size,
    BOOL *pRebootRequired)
{
    DWORD err = 0;
    BOOL existed = FALSE;
    BOOL changed = FALSE;
    char newName[MAX_PATH];
    char shortBase[16];
    const char *dot;
    size_t stemLen;

    s_join_path(g_TmpPath, sizeof(g_TmpPath), destDir, fileName);
    if (WriteFileSafely(g_TmpPath, fileName, data, size, &existed, &changed, &err)) {
        if (existed && changed && IsResidentDriverBinary(fileName)) {
            /* Win98 closes file handles to preloaded 16-bit .DRV and Ring-0 .VXD/.MPD
             * modules after boot, allowing VFAT replacement on disk while the old
             * binary remains active in RAM until Windows restarts. */
            if (pRebootRequired) *pRebootRequired = TRUE;
            LogKV("  [UPDATE -> REBOOT] ", g_TmpPath);
        } else {
            LogKV("  [OK]   ", g_TmpPath);
        }
        return TRUE;
    }

    if (err == ERROR_SHARING_VIOLATION || err == ERROR_ACCESS_DENIED || err == ERROR_LOCK_VIOLATION) {
        /* Destination driver/VxD is currently locked in memory; queue WININIT.INI rename */
        char ext0;
        char newExt[5];
        s_copy(shortBase, sizeof(shortBase), fileName);
        dot = shortBase;
        while (*dot && *dot != '.') dot++;
        ext0 = (*dot == '.' && dot[1] != '\0') ? to_upper_ch(dot[1]) : 'N';
        stemLen = (size_t)(dot - shortBase);
        if (stemLen > 8) stemLen = 8;
        s_copy(newName, sizeof(newName), "");
        if (stemLen > 0) {
            memcpy(newName, shortBase, stemLen);
            newName[stemLen] = '\0';
        }
        newExt[0] = '.';
        newExt[1] = ext0;
        newExt[2] = 'N';
        newExt[3] = 'W';
        newExt[4] = '\0';
        s_cat(newName, sizeof(newName), newExt);

        s_join_path(g_TmpPath2, sizeof(g_TmpPath2), destDir, newName);
        if (WriteWholeFile(g_TmpPath2, data, size, &err)) {
            s_join_path(g_WinInit, sizeof(g_WinInit), g_WinDir, "WININIT.INI");
            BuildShortRenamePath(destDir, fileName, g_ShortDest, sizeof(g_ShortDest));
            BuildShortRenamePath(destDir, newName, g_ShortNew, sizeof(g_ShortNew));
            if (WritePrivateProfileStringA("Rename", g_ShortDest, g_ShortNew, g_WinInit)) {
                /* Flush Win98 INI cache so WININIT.INI is committed to disk before reboot */
                WritePrivateProfileStringA(NULL, NULL, NULL, g_WinInit);
                if (pRebootRequired) *pRebootRequired = TRUE;
                LogKV("  [LOCKED -> WININIT.INI] ", g_TmpPath);
                return TRUE;
            }
            err = GetLastError();
            DeleteFileA(g_TmpPath2);
        }
    }

    {
        char num[16];
        u32_to_dec(err, num, sizeof(num));
        LogAppendRaw("  [FAIL] ");
        LogAppendRaw(g_TmpPath);
        LogAppendRaw(" (Win32 error ");
        LogAppendRaw(num);
        LogLine(")");
    }
    return FALSE;
}

/* ---- Registry helpers --------------------------------------------------- */

static BOOL AppendRegPathList(
    HKEY hRoot,
    const char *subKey,
    const char *valName,
    const char *dirToAdd,
    const char *defaultBase,
    BOOL *pChanged)
{
    HKEY hKey = NULL;
    DWORD type = 0;
    DWORD cb = sizeof(g_RegBuf) - 1;
    LONG rc;

    if (pChanged) *pChanged = FALSE;
    rc = RegCreateKeyExA(hRoot, subKey, 0, NULL, 0, KEY_READ | KEY_WRITE, NULL, &hKey, NULL);
    if (rc != ERROR_SUCCESS) {
        return FALSE;
    }

    memset(g_RegBuf, 0, sizeof(g_RegBuf));
    rc = RegQueryValueExA(hKey, valName, NULL, &type, (LPBYTE)g_RegBuf, &cb);
    if (rc == ERROR_SUCCESS && type != REG_SZ && type != REG_EXPAND_SZ) {
        /* Unknown value type: never overwrite something we cannot round-trip. */
        RegCloseKey(hKey);
        return FALSE;
    }
    if (rc != ERROR_SUCCESS && rc != ERROR_FILE_NOT_FOUND) {
        /* ERROR_MORE_DATA / access errors: do NOT replace the user's search path
         * with just the default, that silently drops their other directories. */
        RegCloseKey(hKey);
        return FALSE;
    }
    if (rc != ERROR_SUCCESS) {
        type = REG_SZ; /* value does not exist yet */
    }
    if (rc != ERROR_SUCCESS || g_RegBuf[0] == '\0') {
        if (defaultBase && defaultBase[0]) {
            s_copy(g_RegBuf, sizeof(g_RegBuf), defaultBase);
        } else {
            g_RegBuf[0] = '\0';
        }
    } else {
        g_RegBuf[sizeof(g_RegBuf) - 1] = '\0';
    }

    if (!s_contains_ci_token(g_RegBuf, ';', dirToAdd)) {
        if (g_RegBuf[0] != '\0') {
            size_t cur = s_len(g_RegBuf);
            if (g_RegBuf[cur - 1] != ';') {
                s_cat(g_RegBuf, sizeof(g_RegBuf), ";");
            }
        }
        s_cat(g_RegBuf, sizeof(g_RegBuf), dirToAdd);
        rc = RegSetValueExA(hKey, valName, 0, type, (const BYTE *)g_RegBuf, (DWORD)(s_len(g_RegBuf) + 1));
        RegCloseKey(hKey);
        if (rc == ERROR_SUCCESS && pChanged) *pChanged = TRUE;
        return (rc == ERROR_SUCCESS);
    }

    RegCloseKey(hKey);
    return TRUE;
}

static BOOL IsOtherInfReferenced(const char *shortName) {
    HKEY hCls = NULL;
    DWORD ci;
    char clsName[128];
    char subName[128];
    char val[MAX_PATH];
    BOOL found = FALSE;

    if (!shortName || !shortName[0]) return FALSE;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "System\\CurrentControlSet\\Services\\Class",
                      0, KEY_READ, &hCls) != ERROR_SUCCESS) {
        return FALSE;
    }
    for (ci = 0; !found; ci++) {
        HKEY hClass = NULL;
        DWORD si;
        DWORD n = sizeof(clsName);
        if (RegEnumKeyExA(hCls, ci, clsName, &n, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
        if (RegOpenKeyExA(hCls, clsName, 0, KEY_READ, &hClass) != ERROR_SUCCESS) continue;
        for (si = 0; !found; si++) {
            HKEY hSub = NULL;
            DWORD type = 0, cb = sizeof(val) - 1;
            n = sizeof(subName);
            if (RegEnumKeyExA(hClass, si, subName, &n, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
            if (RegOpenKeyExA(hClass, subName, 0, KEY_READ, &hSub) != ERROR_SUCCESS) continue;
            memset(val, 0, sizeof(val));
            if (RegQueryValueExA(hSub, "InfPath", NULL, &type, (LPBYTE)val, &cb) == ERROR_SUCCESS &&
                type == REG_SZ && lstrcmpiA(s_basename(val), shortName) == 0) {
                found = TRUE;
            }
            RegCloseKey(hSub);
        }
        RegCloseKey(hClass);
    }
    RegCloseKey(hCls);
    return found;
}

static BOOL IsOurInfProvider(const char *prov) {
    return (s_contains_ci(prov, "ReBIOS Retro") ||
            s_contains_ci(prov, "Radxa X2L") ||
            s_contains_ci(prov, "LattePanda Iota")) ? TRUE : FALSE;
}

static BOOL RemoveStaleOtherInfsPattern(const char *infOtherDir, const char *globName, UINT groupMask) {
    WIN32_FIND_DATAA fd;
    HANDLE hFind;
    char pattern[MAX_PATH];
    BOOL changed = FALSE;

    s_join_path(pattern, sizeof(pattern), infOtherDir, globName);

    hFind = FindFirstFileA(pattern, &fd);
    if (hFind == INVALID_HANDLE_VALUE) {
        return FALSE;
    }
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            s_join_path(g_TmpPath, sizeof(g_TmpPath), infOtherDir, fd.cFileName);
            if (IsOtherInfReferenced(fd.cFileName) ||
                (fd.cAlternateFileName[0] && IsOtherInfReferenced(fd.cAlternateFileName))) {
                if ((groupMask & GRP_AUDIO) && s_contains_ci(fd.cFileName, "HDA98")) {
                    HANDLE hStaged;
                    DWORD szStaged = 0u;
                    s_join_path(g_TmpPath2, sizeof(g_TmpPath2), g_StageDir, "HDA98.INF");
                    hStaged = CreateFileA(g_TmpPath2, GENERIC_READ, FILE_SHARE_READ, NULL,
                                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
                    if (hStaged != INVALID_HANDLE_VALUE) {
                        szStaged = GetFileSize(hStaged, NULL);
                        if (szStaged != 0xFFFFFFFFu && szStaged <= sizeof(g_InfBuf)) {
                            DWORD rd = 0u;
                            BOOL existed = FALSE;
                            if (ReadFile(hStaged, g_InfBuf, szStaged, &rd, NULL) && rd == szStaged &&
                                FileMatchesPayload(g_TmpPath, g_InfBuf, szStaged, &existed)) {
                                CloseHandle(hStaged);
                                LogKV("  [KEEP]  OEM INF already up to date: ", fd.cFileName);
                                continue;
                            }
                        }
                        CloseHandle(hStaged);
                    }
                    SetFileAttributesA(g_TmpPath, FILE_ATTRIBUTE_NORMAL);
                    if (CopyFileA(g_TmpPath2, g_TmpPath, FALSE)) {
                        changed = TRUE;
                        LogKV("  [SYNC] Updated cached OEM INF from staged HDA98.INF: ", fd.cFileName);
                        continue;
                    }
                }
                /* A bound device still points at this OEM INF copy; deleting it
                 * would leave a dangling Class\...\InfPath. */
                LogKV("  [KEEP]  OEM INF still referenced by a bound device: ", fd.cFileName);
                continue;
            }
            if (DeleteFileA(g_TmpPath)) {
                changed = TRUE;
                LogKV("  [CLEAN] Removed stale OEM INF: ", fd.cFileName);
            }
        }
    } while (FindNextFileA(hFind, &fd));
    FindClose(hFind);
    return changed;
}

static BOOL RemoveStaleOtherInfs(UINT groupMask) {
    static const char * const kPatterns[] = {
        "ReBIOS Retro*.inf",
        "Radxa X2L*.inf",
        "LattePanda Iota*.inf"
    };
    char infOtherDir[MAX_PATH];
    BOOL changed = FALSE;
    UINT i;

    s_join_path(infOtherDir, sizeof(infOtherDir), g_WinDir, "INF\\OTHER");
    for (i = 0; i < (sizeof(kPatterns) / sizeof(kPatterns[0])); i++) {
        if (RemoveStaleOtherInfsPattern(infOtherDir, kPatterns[i], groupMask)) {
            changed = TRUE;
        }
    }
    return changed;
}

static void DeleteIfExists(const char *path, const char *label) {
    SetFileAttributesA(path, FILE_ATTRIBUTE_NORMAL);
    if (DeleteFileA(path)) {
        LogKV("  [CLEAN] Cleared PnP cache: ", label);
    }
}

/* ---- Enum scanner & DevNode re-enumeration ------------------------------ */

static const HWID_ENTRY *FindMatchingHwid(const char *tokenList, UINT groupMask) {
    const char *p = tokenList;
    while (*p) {
        const char *start;
        size_t tlen;
        UINT i;
        while (*p == ',' || *p == ' ' || *p == '\t') p++;
        if (!*p) break;
        start = p;
        while (*p && *p != ',') p++;
        tlen = (size_t)(p - start);
        while (tlen > 0 && (start[tlen - 1] == ' ' || start[tlen - 1] == '\t')) {
            tlen--;
        }
        if (tlen > 0) {
            for (i = 0; i < HWID_COUNT; i++) {
                const HWID_ENTRY *e = &g_HwidEntries[i];
                size_t elen;
                if (!(e->group_bit & groupMask)) continue;
                elen = s_len(e->hwid);
                if (elen == tlen) {
                    size_t k;
                    BOOL eq = TRUE;
                    for (k = 0; k < tlen; k++) {
                        if (to_upper_ch(start[k]) != to_upper_ch(e->hwid[k])) {
                            eq = FALSE;
                            break;
                        }
                    }
                    if (eq) return e;
                }
            }
        }
    }
    return NULL;
}

static BOOL s_ends_with_ci(const char *str, const char *suffix) {
    size_t slen = s_len(str);
    size_t xlen = s_len(suffix);
    if (xlen == 0u || slen < xlen) return FALSE;
    return (lstrcmpiA(str + (slen - xlen), suffix) == 0) ? TRUE : FALSE;
}

static const char *ExpectedBinaryForInf(const char *infName, const char **outRegVal) {
    static const struct {
        const char *inf;
        const char *regVal;
        const char *bin;
    } kMap[] = {
        { "nvme98.inf",      "PortDriver", "nvme98.mpd"    },
        { "ahci98.inf",      "PortDriver", "ahci98.mpd"    },
        { "emmc98.inf",      "PortDriver", "emmc98.mpd"    },
        { "xhci98.inf",      "NTMPDriver", "xhci98.sys"    },
        { "usbstor98.inf",   "NTMPDriver", "usbsto98.sys"  },
        { "hda98.inf",       "NTMPDriver", "hda98.sys"     },
        { "r8168_98.inf",    "DeviceVxDs", "r8168_98.sys"  },
        { "rp2040cdc98.inf", "NTMPDriver", "rpcdc98.sys"   },
        { "i2cdw98.inf",     "NTMPDriver", "i2cdw98.sys"   },
        { "uartdw98.inf",    "NTMPDriver", "uartdw98.sys"  },
        { "spipxa98.inf",    "NTMPDriver", "spipxa98.sys"  },
        { "spiint98.inf",    "NTMPDriver", "spiint98.sys"  },
        { "i801smb98.inf",   "NTMPDriver", "i801sm98.sys"  },
        { "mei98.inf",       "NTMPDriver", "mei98.sys"     },
        { "intelpmt98.inf",  "NTMPDriver", "intelpmt98.sys"},
        { "hwp98.inf",       "NTMPDriver", "hwp98.sys"     },
        { "gpio98.inf",      "NTMPDriver", "gpio98.sys"    }
    };
    UINT i;
    for (i = 0u; i < (sizeof(kMap) / sizeof(kMap[0])); i++) {
        if (lstrcmpiA(infName, kMap[i].inf) == 0) {
            if (outRegVal) *outRegVal = kMap[i].regVal;
            return kMap[i].bin;
        }
    }
    if (outRegVal) *outRegVal = NULL;
    return NULL;
}

static BOOL IsStubOrInboxCompatibleHwid(const HWID_ENTRY *match) {
    if (!match || !match->inf_name) return FALSE;
    if (lstrcmpiA(match->inf_name, "rebios_chipset.inf") == 0 ||
        lstrcmpiA(match->inf_name, "rebios_acpi.inf") == 0 ||
        lstrcmpiA(match->inf_name, "rebios_ports.inf") == 0) {
        return TRUE;
    }
    if (lstrcmpiA(match->inf_name, "rebios_usb_periph.inf") == 0 &&
        lstrcmpiA(match->hwid, "USB\\VID_090C&PID_1000") != 0 &&
        lstrcmpiA(match->hwid, "USB\\VID_05E3&PID_0761") != 0) {
        /* USB hubs & Type-C Billboard stub: keep healthy inbox USB.INF binding */
        return TRUE;
    }
    return FALSE;
}

static BOOL UpgradeHostBridgeHwpInPlace(const char *driverVal, BOOL *pRebootRequired) {
    static const char kNtKern[] = "*NTKERN";
    static const char kHwpSys[] = "hwp98.sys";
    static const char kProv[]   = "ReBIOS Retro Drivers (Intel HWP/Turbo)";
    static const char kDesc[]   = "Intel Gemini Lake Host Bridge / HWP Turbo Enabler";
    HKEY hClass = NULL;
    DWORD type = 0, cb;
    char cur[64];
    BOOL changed = FALSE;

    if (!driverVal || !driverVal[0]) return FALSE;
    s_copy(g_ClassSub, sizeof(g_ClassSub), "System\\CurrentControlSet\\Services\\Class\\");
    s_cat(g_ClassSub, sizeof(g_ClassSub), driverVal);
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, g_ClassSub, 0, KEY_READ | KEY_WRITE, &hClass) != ERROR_SUCCESS) {
        return FALSE;
    }

    memset(cur, 0, sizeof(cur));
    cb = sizeof(cur) - 1u;
    if (RegQueryValueExA(hClass, "DevLoader", NULL, &type, (LPBYTE)cur, &cb) != ERROR_SUCCESS ||
        type != REG_SZ || lstrcmpiA(cur, kNtKern) != 0) {
        if (RegSetValueExA(hClass, "DevLoader", 0, REG_SZ, (const BYTE *)kNtKern, sizeof(kNtKern)) == ERROR_SUCCESS) {
            changed = TRUE;
        }
    }
    memset(cur, 0, sizeof(cur));
    cb = sizeof(cur) - 1u;
    if (RegQueryValueExA(hClass, "NTMPDriver", NULL, &type, (LPBYTE)cur, &cb) != ERROR_SUCCESS ||
        type != REG_SZ || lstrcmpiA(cur, kHwpSys) != 0) {
        if (RegSetValueExA(hClass, "NTMPDriver", 0, REG_SZ, (const BYTE *)kHwpSys, sizeof(kHwpSys)) == ERROR_SUCCESS) {
            changed = TRUE;
        }
    }
    if (changed) {
        (void)RegSetValueExA(hClass, "ProviderName", 0, REG_SZ, (const BYTE *)kProv, sizeof(kProv));
        (void)RegSetValueExA(hClass, "DriverDesc", 0, REG_SZ, (const BYTE *)kDesc, sizeof(kDesc));
        if (pRebootRequired) *pRebootRequired = TRUE;
    }
    RegCloseKey(hClass);
    return TRUE;
}

static BOOL IsEnumInstanceLiveInConfigMgr(const char *relEnumKey) {
    HKEY hCm = NULL;
    DWORD idx, seenValid = 0u;
    char nodeKey[64];
    char hwKey[256];

    if (!relEnumKey || !relEnumKey[0]) return TRUE;
    if (RegOpenKeyExA(HKEY_DYN_DATA, "Config Manager\\Enum", 0, KEY_READ, &hCm) != ERROR_SUCCESS) {
        return TRUE;
    }
    for (idx = 0u; ; idx++) {
        HKEY hNode = NULL;
        DWORD nLen = sizeof(nodeKey), tp = 0u, cb = sizeof(hwKey) - 1u;
        if (RegEnumKeyExA(hCm, idx, nodeKey, &nLen, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) {
            break;
        }
        if (RegOpenKeyExA(hCm, nodeKey, 0, KEY_READ, &hNode) != ERROR_SUCCESS) {
            continue;
        }
        memset(hwKey, 0, sizeof(hwKey));
        if (RegQueryValueExA(hNode, "HardWareKey", NULL, &tp, (LPBYTE)hwKey, &cb) == ERROR_SUCCESS &&
            tp == REG_SZ && hwKey[0] != '\0') {
            seenValid++;
            if (lstrcmpiA(hwKey, relEnumKey) == 0) {
                RegCloseKey(hNode);
                RegCloseKey(hCm);
                return TRUE;
            }
        }
        RegCloseKey(hNode);
    }
    RegCloseKey(hCm);
    return (seenValid == 0u) ? TRUE : FALSE;
}

static BOOL UpgradeScsiMiniportInPlace(
    HKEY hInst,
    DWORD cfgFlags,
    const char *driverVal,
    const char *infName,
    const char *devHwid,
    BOOL *pRebootRequired)
{
    static const char kIos[]      = "*ios";
    static const char kScsiPort[] = "SCSIPORT.PDR";
    static const BYTE kOne        = 1u;
    const char *mpdName = NULL;
    const char *infSec  = NULL;
    const char *prov    = NULL;
    const char *desc    = NULL;
    HKEY hClass = NULL;
    DWORD type = 0u, cb;
    char cur[128];
    BYTE curByte = 0u;
    BOOL changed = FALSE;

    if (!driverVal || !driverVal[0] || !infName) return FALSE;
    if (lstrcmpiA(infName, "nvme98.inf") == 0) {
        mpdName = "nvme98.mpd";
        infSec  = "Nvme.Install";
        prov    = "ReBIOS Retro Drivers (NVMe)";
        desc    = s_contains_ci(devHwid, "VEN_8086&DEV_F1A5")
                  ? "Intel SSD 600p NVMe Controller (Win98 IOS MPD)"
                  : "Standard NVM Express Controller (Win98 IOS MPD)";
    } else if (lstrcmpiA(infName, "ahci98.inf") == 0) {
        mpdName = "ahci98.mpd";
        infSec  = "Ahci.Install";
        prov    = "ReBIOS Retro Drivers (SATA AHCI)";
        desc    = s_contains_ci(devHwid, "VEN_8086&DEV_31E3")
                  ? "Intel Gemini Lake SATA AHCI Controller (Win98 IOS MPD)"
                  : "Standard SATA AHCI 1.0 Controller (Win98 IOS MPD)";
    } else if (lstrcmpiA(infName, "emmc98.inf") == 0) {
        mpdName = "emmc98.mpd";
        infSec  = "Emmc.Install";
        prov    = "ReBIOS Retro Drivers (Intel eMMC/SD)";
        desc    = s_contains_ci(devHwid, "DEV_54C4")
                  ? "Intel Alder Lake-N eMMC SDHCI Controller (Win98 IOS MPD)"
                  : (s_contains_ci(devHwid, "DEV_31CA")
                     ? "Intel Gemini Lake SD Card SDHCI Controller (Win98 IOS MPD)"
                     : "Intel Gemini Lake eMMC SDHCI Controller (Win98 IOS MPD)");
    } else {
        return FALSE;
    }

    s_copy(g_ClassSub, sizeof(g_ClassSub), "System\\CurrentControlSet\\Services\\Class\\");
    s_cat(g_ClassSub, sizeof(g_ClassSub), driverVal);
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, g_ClassSub, 0, KEY_READ | KEY_WRITE, &hClass) != ERROR_SUCCESS) {
        return FALSE;
    }

    memset(cur, 0, sizeof(cur));
    cb = sizeof(cur) - 1u;
    if (RegQueryValueExA(hClass, "DevLoader", NULL, &type, (LPBYTE)cur, &cb) != ERROR_SUCCESS ||
        type != REG_SZ || lstrcmpiA(cur, kIos) != 0) {
        if (RegSetValueExA(hClass, "DevLoader", 0, REG_SZ, (const BYTE *)kIos, sizeof(kIos)) == ERROR_SUCCESS) {
            changed = TRUE;
        }
    }

    memset(cur, 0, sizeof(cur));
    cb = sizeof(cur) - 1u;
    if (RegQueryValueExA(hClass, "PortDriver", NULL, &type, (LPBYTE)cur, &cb) != ERROR_SUCCESS ||
        type != REG_SZ || lstrcmpiA(cur, mpdName) != 0) {
        if (RegSetValueExA(hClass, "PortDriver", 0, REG_SZ, (const BYTE *)mpdName, (DWORD)(s_len(mpdName) + 1u)) == ERROR_SUCCESS) {
            changed = TRUE;
        }
    }

    memset(cur, 0, sizeof(cur));
    cb = sizeof(cur) - 1u;
    if (RegQueryValueExA(hClass, "SCSIPORT", NULL, &type, (LPBYTE)cur, &cb) != ERROR_SUCCESS ||
        type != REG_SZ || lstrcmpiA(cur, kScsiPort) != 0) {
        if (RegSetValueExA(hClass, "SCSIPORT", 0, REG_SZ, (const BYTE *)kScsiPort, sizeof(kScsiPort)) == ERROR_SUCCESS) {
            changed = TRUE;
        }
    }

    cb = sizeof(curByte);
    if (RegQueryValueExA(hClass, "DontStopOnRemove", NULL, &type, &curByte, &cb) != ERROR_SUCCESS ||
        cb < 1u || curByte != 1u) {
        (void)RegSetValueExA(hClass, "DontStopOnRemove", 0, REG_BINARY, &kOne, 1u);
    }

    if (RegDeleteValueA(hClass, "NTMPDriver") == ERROR_SUCCESS) changed = TRUE;
    if (RegDeleteValueA(hClass, "DeviceVxDs") == ERROR_SUCCESS) changed = TRUE;

    (void)RegSetValueExA(hClass, "ProviderName", 0, REG_SZ, (const BYTE *)prov, (DWORD)(s_len(prov) + 1u));
    (void)RegSetValueExA(hClass, "DriverDesc", 0, REG_SZ, (const BYTE *)desc, (DWORD)(s_len(desc) + 1u));
    (void)RegSetValueExA(hClass, "InfPath", 0, REG_SZ, (const BYTE *)infName, (DWORD)(s_len(infName) + 1u));
    (void)RegSetValueExA(hClass, "InfSection", 0, REG_SZ, (const BYTE *)infSec, (DWORD)(s_len(infSec) + 1u));
    RegCloseKey(hClass);

    if (hInst) {
        (void)RegSetValueExA(hInst, "DeviceDesc", 0, REG_SZ, (const BYTE *)desc, (DWORD)(s_len(desc) + 1u));
        (void)RegSetValueExA(hInst, "Mfg", 0, REG_SZ, (const BYTE *)prov, (DWORD)(s_len(prov) + 1u));
        if ((cfgFlags & (CONFIGFLAG_REINSTALL | CONFIGFLAG_FAILEDINSTALL)) != 0u) {
            DWORD cleanFlags = cfgFlags & ~(CONFIGFLAG_REINSTALL | CONFIGFLAG_FAILEDINSTALL);
            (void)RegSetValueExA(hInst, "ConfigFlags", 0, REG_BINARY,
                                 (const BYTE *)&cleanFlags, sizeof(cleanFlags));
        }
    }

    if (changed && pRebootRequired) {
        *pRebootRequired = TRUE;
    }
    return TRUE;
}

static BOOL IsBoundToExpectedInf(const char *driverVal, const char *expectedInf) {
    HKEY hClass = NULL;
    DWORD type = 0, cb = sizeof(g_InfPathVal) - 1;
    LONG rc;
    const char *base;
    const char *expRegVal = NULL;
    const char *expBin = NULL;
    char prov[128];

    if (!driverVal || !driverVal[0]) return FALSE;
    s_copy(g_ClassSub, sizeof(g_ClassSub), "System\\CurrentControlSet\\Services\\Class\\");
    s_cat(g_ClassSub, sizeof(g_ClassSub), driverVal);

    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, g_ClassSub, 0, KEY_READ, &hClass) != ERROR_SUCCESS) {
        return FALSE;
    }

    expBin = ExpectedBinaryForInf(expectedInf, &expRegVal);

    /* 1. Check actual bound driver binary first (100% ground truth against
     *    pre-installed third-party drivers like MeLite NVME.INF / AHCI.INF). */
    if (lstrcmpiA(expectedInf, "igfx98.inf") == 0) {
        HKEY hDef = NULL;
        if (RegOpenKeyExA(hClass, "DEFAULT", 0, KEY_READ, &hDef) == ERROR_SUCCESS) {
            memset(prov, 0, sizeof(prov));
            cb = sizeof(prov) - 1;
            rc = RegQueryValueExA(hDef, "drv", NULL, &type, (LPBYTE)prov, &cb);
            RegCloseKey(hDef);
            RegCloseKey(hClass);
            return (rc == ERROR_SUCCESS && type == REG_SZ && lstrcmpiA(prov, "igfx98.drv") == 0) ? TRUE : FALSE;
        }
        RegCloseKey(hClass);
        return FALSE;
    }
    if (lstrcmpiA(expectedInf, "r8168_98.inf") == 0) {
        BOOL hasVxd = FALSE, hasNtmp = FALSE;
        memset(prov, 0, sizeof(prov));
        cb = sizeof(prov) - 1;
        if (RegQueryValueExA(hClass, "DeviceVxDs", NULL, &type, (LPBYTE)prov, &cb) == ERROR_SUCCESS &&
            type == REG_SZ && lstrcmpiA(prov, "r8168_98.sys") == 0) {
            hasVxd = TRUE;
        }
        memset(prov, 0, sizeof(prov));
        cb = sizeof(prov) - 1;
        if (RegQueryValueExA(hClass, "NTMPDriver", NULL, &type, (LPBYTE)prov, &cb) == ERROR_SUCCESS &&
            type == REG_SZ && lstrcmpiA(prov, "r8168_98.sys") == 0) {
            hasNtmp = TRUE;
        }
        RegCloseKey(hClass);
        return (hasVxd || hasNtmp) ? TRUE : FALSE;
    }
    if (lstrcmpiA(expectedInf, "rebios_usb_periph.inf") == 0) {
        memset(prov, 0, sizeof(prov));
        cb = sizeof(prov) - 1;
        rc = RegQueryValueExA(hClass, "NTMPDriver", NULL, &type, (LPBYTE)prov, &cb);
        if (rc == ERROR_SUCCESS && type == REG_SZ && lstrcmpiA(prov, "usbsto98.sys") == 0) {
            RegCloseKey(hClass);
            return TRUE;
        }
    } else if (expBin && expRegVal) {
        memset(prov, 0, sizeof(prov));
        cb = sizeof(prov) - 1;
        rc = RegQueryValueExA(hClass, expRegVal, NULL, &type, (LPBYTE)prov, &cb);
        RegCloseKey(hClass);
        return (rc == ERROR_SUCCESS && type == REG_SZ && lstrcmpiA(prov, expBin) == 0) ? TRUE : FALSE;
    }

    /* 2. For binary-less stub INFs, check InfPath (including INF\OTHER 8.3 names) or ProviderName */
    memset(g_InfPathVal, 0, sizeof(g_InfPathVal));
    cb = sizeof(g_InfPathVal) - 1;
    rc = RegQueryValueExA(hClass, "InfPath", NULL, &type, (LPBYTE)g_InfPathVal, &cb);
    if (rc == ERROR_SUCCESS && type == REG_SZ && g_InfPathVal[0]) {
        WIN32_FIND_DATAA fd;
        HANDLE hf;
        char otherPath[MAX_PATH];
        g_InfPathVal[sizeof(g_InfPathVal) - 1] = '\0';
        base = s_basename(g_InfPathVal);
        if (lstrcmpiA(base, expectedInf) == 0) {
            RegCloseKey(hClass);
            return TRUE;
        }
        s_join_path(otherPath, sizeof(otherPath), g_WinDir, "INF\\OTHER");
        s_join_path(otherPath, sizeof(otherPath), otherPath, base);
        hf = FindFirstFileA(otherPath, &fd);
        if (hf != INVALID_HANDLE_VALUE) {
            FindClose(hf);
            if (s_ends_with_ci(fd.cFileName, expectedInf)) {
                RegCloseKey(hClass);
                return TRUE;
            }
        }
    }

    memset(prov, 0, sizeof(prov));
    cb = sizeof(prov) - 1;
    rc = RegQueryValueExA(hClass, "ProviderName", NULL, &type, (LPBYTE)prov, &cb);
    RegCloseKey(hClass);
    return (rc == ERROR_SUCCESS && type == REG_SZ && IsOurInfProvider(prov)) ? TRUE : FALSE;
}

static void ScanBusAndMarkReinstall(
    const char *busName,
    UINT groupMask,
    DWORD *pMatched,
    DWORD *pMarked,
    BOOL *pRebootRequired)
{
    HKEY hBus = NULL;
    DWORD devIdx = 0;

    s_copy(g_BusSub, sizeof(g_BusSub), "Enum\\");
    s_cat(g_BusSub, sizeof(g_BusSub), busName);

    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, g_BusSub, 0, KEY_READ, &hBus) != ERROR_SUCCESS) {
        return;
    }

    for (devIdx = 0; ; devIdx++) {
        HKEY hDev = NULL;
        DWORD devLen = sizeof(g_DevKey);
        DWORD instIdx = 0;
        if (RegEnumKeyExA(hBus, devIdx, g_DevKey, &devLen, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) {
            break;
        }
        s_copy(g_DevSub, sizeof(g_DevSub), g_BusSub);
        s_cat(g_DevSub, sizeof(g_DevSub), "\\");
        s_cat(g_DevSub, sizeof(g_DevSub), g_DevKey);
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, g_DevSub, 0, KEY_READ, &hDev) != ERROR_SUCCESS) {
            continue;
        }

        for (instIdx = 0; ; instIdx++) {
            HKEY hInst = NULL;
            DWORD instLen = sizeof(g_InstKey);
            DWORD type = 0, cb;
            const HWID_ENTRY *match = NULL;

            if (RegEnumKeyExA(hDev, instIdx, g_InstKey, &instLen, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) {
                break;
            }
            s_copy(g_EnumSub, sizeof(g_EnumSub), g_DevSub);
            s_cat(g_EnumSub, sizeof(g_EnumSub), "\\");
            s_cat(g_EnumSub, sizeof(g_EnumSub), g_InstKey);

            if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, g_EnumSub, 0, KEY_READ | KEY_WRITE, &hInst) != ERROR_SUCCESS) {
                continue;
            }

            memset(g_HwBuf, 0, sizeof(g_HwBuf));
            cb = sizeof(g_HwBuf) - 1;
            if (RegQueryValueExA(hInst, "HardwareID", NULL, &type, (LPBYTE)g_HwBuf, &cb) == ERROR_SUCCESS &&
                type == REG_SZ) {
                match = FindMatchingHwid(g_HwBuf, groupMask);
            }

            if (!match) {
                memset(g_CompBuf, 0, sizeof(g_CompBuf));
                cb = sizeof(g_CompBuf) - 1;
                if (RegQueryValueExA(hInst, "CompatibleIDs", NULL, &type, (LPBYTE)g_CompBuf, &cb) == ERROR_SUCCESS &&
                    type == REG_SZ) {
                    match = FindMatchingHwid(g_CompBuf, groupMask);
                }
            }

            if (match) {
                DWORD cfgFlags = 0;
                DWORD cfgType = 0, cfgCb = sizeof(cfgFlags);
                DWORD drvType = 0, drvCb = sizeof(g_DrvVal) - 1;
                BOOL hasDriver;

                (*pMatched)++;

                if (RegQueryValueExA(hInst, "ConfigFlags", NULL, &cfgType, (LPBYTE)&cfgFlags, &cfgCb) != ERROR_SUCCESS ||
                    cfgCb < sizeof(DWORD)) {
                    cfgFlags = 0;
                }

                memset(g_DrvVal, 0, sizeof(g_DrvVal));
                hasDriver = (RegQueryValueExA(hInst, "Driver", NULL, &drvType, (LPBYTE)g_DrvVal, &drvCb) == ERROR_SUCCESS &&
                             drvType == REG_SZ && g_DrvVal[0] != '\0');

                if ((cfgFlags & CONFIGFLAG_DISABLED) != 0u) {
                    if ((cfgFlags & CONFIGFLAG_REINSTALL) != 0u) {
                        DWORD cleanFlags = cfgFlags & ~CONFIGFLAG_REINSTALL;
                        (void)RegSetValueExA(hInst, "ConfigFlags", 0, REG_BINARY,
                                             (const BYTE *)&cleanFlags, sizeof(cleanFlags));
                    }
                    LogAppendRaw("  [SKIP]   ");
                    LogAppendRaw(busName);
                    LogAppendRaw("\\");
                    LogAppendRaw(g_DevKey);
                    LogLine(" (disabled in Device Manager)");
                } else if (!IsEnumInstanceLiveInConfigMgr(g_EnumSub + 5)) {
                    if ((cfgFlags & CONFIGFLAG_REINSTALL) != 0u) {
                        DWORD cleanFlags = cfgFlags & ~CONFIGFLAG_REINSTALL;
                        (void)RegSetValueExA(hInst, "ConfigFlags", 0, REG_BINARY,
                                             (const BYTE *)&cleanFlags, sizeof(cleanFlags));
                    }
                    LogAppendRaw("  [SKIP]   ");
                    LogAppendRaw(busName);
                    LogAppendRaw("\\");
                    LogAppendRaw(g_DevKey);
                    LogLine(" (historical Enum entry not present on bus)");
                } else if (hasDriver &&
                    !(cfgFlags & CONFIGFLAG_FAILEDINSTALL) &&
                    ((IsBoundToExpectedInf(g_DrvVal, match->inf_name) &&
                      (!g_bForceReinstall || (match->group_bit & (GRP_EMMC | GRP_CHIPSET | GRP_NET)))) ||
                     (!g_bForceReinstall && IsStubOrInboxCompatibleHwid(match)))) {
                    if ((cfgFlags & CONFIGFLAG_REINSTALL) != 0u) {
                        DWORD cleanFlags = cfgFlags & ~CONFIGFLAG_REINSTALL;
                        (void)RegSetValueExA(hInst, "ConfigFlags", 0, REG_BINARY,
                                             (const BYTE *)&cleanFlags, sizeof(cleanFlags));
                    }
                    LogAppendRaw("  [OK]     ");
                    LogAppendRaw(busName);
                    LogAppendRaw("\\");
                    LogAppendRaw(g_DevKey);
                    LogAppendRaw(" -> already bound (");
                    LogAppendRaw(match->inf_name);
                    LogLine(")");
                } else if (hasDriver &&
                           !g_bForceReinstall &&
                           (lstrcmpiA(match->inf_name, "nvme98.inf") == 0 ||
                            lstrcmpiA(match->inf_name, "ahci98.inf") == 0 ||
                            lstrcmpiA(match->inf_name, "emmc98.inf") == 0) &&
                           UpgradeScsiMiniportInPlace(hInst, cfgFlags, g_DrvVal, match->inf_name,
                                                      g_DevKey, pRebootRequired)) {
                    LogAppendRaw("  [REG]    ");
                    LogAppendRaw(busName);
                    LogAppendRaw("\\");
                    LogAppendRaw(g_DevKey);
                    LogAppendRaw(" -> switched storage miniport in-place (");
                    LogAppendRaw(match->inf_name);
                    LogLine(")");
                } else if (hasDriver &&
                           !(cfgFlags & CONFIGFLAG_FAILEDINSTALL) &&
                           !g_bForceReinstall &&
                           lstrcmpiA(match->inf_name, "hwp98.inf") == 0 &&
                           UpgradeHostBridgeHwpInPlace(g_DrvVal, pRebootRequired)) {
                    LogAppendRaw("  [REG]    ");
                    LogAppendRaw(busName);
                    LogAppendRaw("\\");
                    LogAppendRaw(g_DevKey);
                    LogLine(" -> bound hwp98.sys in-place on Host Bridge");
                } else {
                    DWORD newFlags = (cfgFlags & ~CONFIGFLAG_FAILEDINSTALL) | CONFIGFLAG_REINSTALL;
                    if (RegSetValueExA(hInst, "ConfigFlags", 0, REG_BINARY, (const BYTE *)&newFlags, sizeof(newFlags)) == ERROR_SUCCESS) {
                        (*pMarked)++;
                        *pRebootRequired = TRUE;
                        LogAppendRaw("  [MARKED] ");
                        LogAppendRaw(busName);
                        LogAppendRaw("\\");
                        LogAppendRaw(g_DevKey);
                        LogAppendRaw(" -> ");
                        LogAppendRaw(match->inf_name);
                        LogLine(" (queued for PnP install)");
                    }
                }
            }

            RegCloseKey(hInst);
        }
        RegCloseKey(hDev);
    }
    RegCloseKey(hBus);
}

/* ---- Core Actions: Extract Only & Full Install -------------------------- */

static BOOL StartsWithCIBuf(const unsigned char *buf, DWORD avail, const char *kw) {
    DWORD k = 0;
    while (kw[k]) {
        if (k >= avail || to_upper_ch((char)buf[k]) != kw[k]) {
            return FALSE;
        }
        k++;
    }
    return TRUE;
}

static BOOL WriteStagedFileIfChanged(
    const char *path,
    const unsigned char *buf,
    DWORD len,
    BOOL *pChanged,
    DWORD *pErr)
{
    BOOL existed = FALSE;
    if (pChanged) *pChanged = FALSE;
    if (FileMatchesPayload(path, buf, len, &existed)) {
        if (pErr) *pErr = 0u;
        return TRUE;
    }
    if (!WriteWholeFile(path, buf, len, pErr)) {
        return FALSE;
    }
    if (pChanged) *pChanged = TRUE;
    return TRUE;
}

static BOOL WriteStagedInf(
    const char *path,
    const unsigned char *data,
    DWORD size,
    BOOL stripCopyFiles,
    BOOL enableXhciTakeover,
    BOOL stripWdmInclude,
    BOOL *pChanged,
    DWORD *pErr)
{
    DWORD i = 0;
    DWORD outLen = 0;
    BOOL inSkipSection = FALSE;
    if ((!stripCopyFiles && !enableXhciTakeover && !stripWdmInclude) || size >= sizeof(g_InfBuf) - 256) {
        return WriteStagedFileIfChanged(path, data, size, pChanged, pErr);
    }
    while (i < size) {
        DWORD lineStart = i;
        DWORD lineEnd;
        DWORD p;
        DWORD rem;
        BOOL commentOut = FALSE;
        BOOL rewriteTakeover = FALSE;
        while (i < size && data[i] != '\n') {
            i++;
        }
        lineEnd = (i < size) ? (i + 1) : i;
        p = lineStart;
        while (p < lineEnd && (data[p] == ' ' || data[p] == '\t')) {
            p++;
        }
        rem = lineEnd - p;
        if (stripCopyFiles) {
            if (rem > 0 && data[p] == '[') {
                inSkipSection = (StartsWithCIBuf(data + p, rem, "[SOURCEDISKSNAMES]") ||
                                 StartsWithCIBuf(data + p, rem, "[SOURCEDISKSFILES]"));
                commentOut = inSkipSection;
            } else if (inSkipSection) {
                commentOut = (p < lineEnd && data[p] != '\r' && data[p] != '\n' && data[p] != ';');
            } else if (rem > 9 && StartsWithCIBuf(data + p, rem, "COPYFILES") &&
                       (data[p + 9] == '=' || data[p + 9] == ' ' || data[p + 9] == '\t')) {
                commentOut = TRUE;
            }
        }
        if (stripWdmInclude && !commentOut) {
            if ((rem > 7 && StartsWithCIBuf(data + p, rem, "INCLUDE") &&
                 (data[p + 7] == '=' || data[p + 7] == ' ' || data[p + 7] == '\t')) ||
                (rem > 5 && StartsWithCIBuf(data + p, rem, "NEEDS") &&
                 (data[p + 5] == '=' || data[p + 5] == ' ' || data[p + 5] == '\t')) ||
                (stripCopyFiles && rem > 10 && StartsWithCIBuf(data + p, rem, "LAYOUTFILE") &&
                 (data[p + 10] == '=' || data[p + 10] == ' ' || data[p + 10] == '\t'))) {
                commentOut = TRUE;
            }
        }
        if (enableXhciTakeover && !commentOut &&
            rem >= 28 && StartsWithCIBuf(data + p, rem, "HKR,,ENABLEXHCITAKEOVER,1,00")) {
            rewriteTakeover = TRUE;
        }
        if (commentOut) {
            if (outLen + 1 >= sizeof(g_InfBuf)) {
                return WriteStagedFileIfChanged(path, data, size, pChanged, pErr);
            }
            g_InfBuf[outLen++] = ';';
        }
        if (outLen + (lineEnd - lineStart) > sizeof(g_InfBuf)) {
            return WriteStagedFileIfChanged(path, data, size, pChanged, pErr);
        }
        memcpy(g_InfBuf + outLen, data + lineStart, lineEnd - lineStart);
        if (rewriteTakeover) {
            memcpy(g_InfBuf + outLen + (p - lineStart), "HKR,,EnableXhciTakeover,1,01", 28);
        }
        outLen += (lineEnd - lineStart);
        i = lineEnd;
    }
    return WriteStagedFileIfChanged(path, g_InfBuf, outLen, pChanged, pErr);
}

static BOOL RunExtractOnly(const char *targetDir, UINT groupMask) {
    UINT i;
    DWORD err = 0;
    DWORD count = 0;
    char num[16];
    BOOL ok = TRUE;

    if (groupMask == 0) {
        if (!g_bSilent) {
            MessageBoxA(g_hMainWnd, "Please select at least one driver group.", BOARD_SHORT_NAME, MB_ICONWARNING | MB_OK);
        }
        return FALSE;
    }

    g_bBusy = TRUE;
    if (g_hMainWnd) {
        EnableWindow(GetDlgItem(g_hMainWnd, ID_BTN_INSTALL), FALSE);
        EnableWindow(GetDlgItem(g_hMainWnd, ID_BTN_EXTRACT), FALSE);
    }

    EnsureDirTree(targetDir);

    LogKV("Extracting files to: ", targetDir);
    for (i = 0; i < PAYLOAD_COUNT; i++) {
        const PAYLOAD_ENTRY *e = &g_PayloadEntries[i];
        if (!(e->group_mask & groupMask)) continue;
        s_join_path(g_TmpPath, sizeof(g_TmpPath), targetDir, e->name);
        if (!WriteWholeFile(g_TmpPath, e->data, e->size, &err)) {
            u32_to_dec(err, num, sizeof(num));
            LogAppendRaw("  [FAIL] ");
            LogAppendRaw(g_TmpPath);
            LogAppendRaw(" (err=");
            LogAppendRaw(num);
            LogLine(")");
            SetStatusText("Extraction failed. Check log.");
            ok = FALSE;
            break;
        }
        LogKV("  [EXT]  ", g_TmpPath);
        count++;
    }

    if (ok) {
        u32_to_dec(count, num, sizeof(num));
        LogKV("Extraction complete, files written: ", num);
        SetStatusText("Extraction complete.");
    }

    g_bBusy = FALSE;
    if (g_hMainWnd) {
        EnableWindow(GetDlgItem(g_hMainWnd, ID_BTN_INSTALL), TRUE);
        if (GetDlgItem(g_hMainWnd, ID_BTN_TRIM)) {
            EnableWindow(GetDlgItem(g_hMainWnd, ID_BTN_TRIM), TRUE);
        }
        EnableWindow(GetDlgItem(g_hMainWnd, ID_BTN_EXTRACT), TRUE);
    }
    return ok;
}

static void UpdateInstalledXhciTakeover(BOOL enableTakeover, BOOL *pRebootRequired) {
    HKEY hUsb = NULL;
    DWORD idx = 0;

    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                      "System\\CurrentControlSet\\Services\\Class\\USB",
                      0, KEY_READ, &hUsb) != ERROR_SUCCESS) {
        return;
    }

    for (idx = 0; ; idx++) {
        HKEY hSub = NULL;
        DWORD keyLen = sizeof(g_DevKey);
        DWORD type = 0, cb;
        BOOL matched = FALSE;
        BYTE curBuf[8];

        if (RegEnumKeyExA(hUsb, idx, g_DevKey, &keyLen, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) {
            break;
        }
        if (RegOpenKeyExA(hUsb, g_DevKey, 0, KEY_READ | KEY_WRITE, &hSub) != ERROR_SUCCESS) {
            continue;
        }

        memset(g_DrvVal, 0, sizeof(g_DrvVal));
        cb = sizeof(g_DrvVal) - 1;
        if (RegQueryValueExA(hSub, "NTMPDriver", NULL, &type, (LPBYTE)g_DrvVal, &cb) == ERROR_SUCCESS &&
            type == REG_SZ && lstrcmpiA(g_DrvVal, "xhci98.sys") == 0) {
            matched = TRUE;
        }

        if (!matched) {
            memset(g_InfPathVal, 0, sizeof(g_InfPathVal));
            cb = sizeof(g_InfPathVal) - 1;
            if (RegQueryValueExA(hSub, "InfPath", NULL, &type, (LPBYTE)g_InfPathVal, &cb) == ERROR_SUCCESS &&
                type == REG_SZ && lstrcmpiA(s_basename(g_InfPathVal), "xhci98.inf") == 0) {
                matched = TRUE;
            }
        }

        if (!matched) {
            cb = sizeof(curBuf);
            if (RegQueryValueExA(hSub, "EnableXhciTakeover", NULL, &type, curBuf, &cb) == ERROR_SUCCESS) {
                matched = TRUE;
            }
        }

        if (matched) {
            BYTE flagVal = enableTakeover ? 1u : 0u;
            BYTE oldVal = 0xFFu;
            cb = sizeof(curBuf);
            if (RegQueryValueExA(hSub, "EnableXhciTakeover", NULL, &type, curBuf, &cb) == ERROR_SUCCESS &&
                cb >= 1u) {
                oldVal = curBuf[0] ? 1u : 0u;
            }
            if (oldVal != flagVal) {
                if (RegSetValueExA(hSub, "EnableXhciTakeover", 0, REG_BINARY, &flagVal, 1) == ERROR_SUCCESS) {
                    *pRebootRequired = TRUE;
                    LogAppendRaw("  [REG]    Class\\USB\\");
                    LogAppendRaw(g_DevKey);
                    LogAppendRaw(" EnableXhciTakeover=");
                    LogLine(enableTakeover ? "01 (full xHCI takeover)" : "00 (passive / USB-boot safe)");
                }
            }
        }

        RegCloseKey(hSub);
    }

    RegCloseKey(hUsb);
}

static void RepairInstalledPciBridge(BOOL *pRebootRequired) {
    HKEY hSys = NULL;
    DWORD idx = 0;

    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                      "System\\CurrentControlSet\\Services\\Class\\System",
                      0, KEY_READ, &hSys) != ERROR_SUCCESS) {
        return;
    }

    for (idx = 0; ; idx++) {
        HKEY hSub = NULL;
        DWORD keyLen = sizeof(g_DevKey);
        DWORD type = 0, cb;
        BOOL matched = FALSE;

        if (RegEnumKeyExA(hSys, idx, g_DevKey, &keyLen, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) {
            break;
        }
        if (RegOpenKeyExA(hSys, g_DevKey, 0, KEY_READ | KEY_WRITE, &hSub) != ERROR_SUCCESS) {
            continue;
        }

        memset(g_DrvVal, 0, sizeof(g_DrvVal));
        cb = sizeof(g_DrvVal) - 1;
        if (RegQueryValueExA(hSub, "MatchingDeviceId", NULL, &type, (LPBYTE)g_DrvVal, &cb) == ERROR_SUCCESS &&
            type == REG_SZ) {
            UINT bi;
            for (bi = 0; bi < PCI_BRIDGE_HWID_COUNT; bi++) {
                if (s_contains_ci(g_DrvVal, g_PciBridgeHwids[bi])) {
                    matched = TRUE;
                    break;
                }
            }
        }

        if (!matched) {
            memset(g_DrvVal, 0, sizeof(g_DrvVal));
            cb = sizeof(g_DrvVal) - 1;
            memset(g_InfPathVal, 0, sizeof(g_InfPathVal));
            if (RegQueryValueExA(hSub, "InfSection", NULL, &type, (LPBYTE)g_DrvVal, &cb) == ERROR_SUCCESS &&
                type == REG_SZ && lstrcmpiA(g_DrvVal, "PCI_BRIDGE_DRV") == 0) {
                cb = sizeof(g_InfPathVal) - 1;
                if (RegQueryValueExA(hSub, "ProviderName", NULL, &type, (LPBYTE)g_InfPathVal, &cb) == ERROR_SUCCESS &&
                    type == REG_SZ && IsOurInfProvider(g_InfPathVal)) {
                    matched = TRUE;
                }
            }
        }

        if (matched) {
            BOOL delDev = (RegDeleteValueA(hSub, "DevLoader") == ERROR_SUCCESS);
            BOOL delEnum = (RegDeleteValueA(hSub, "Enumerator") == ERROR_SUCCESS);
            if (delDev || delEnum) {
                *pRebootRequired = TRUE;
                LogAppendRaw("  [REG]    Class\\System\\");
                LogAppendRaw(g_DevKey);
                LogLine(" cleared broken PCI bridge DevLoader/Enumerator");
            }
        }

        RegCloseKey(hSub);
    }

    RegCloseKey(hSys);
}

static void RepairInstalledR8168Net(BOOL *pRebootRequired) {
    HKEY hNet = NULL;
    DWORD idx = 0;
    static const char kDevLoaderVxd[] = "*ndis";
    static const char kDevLoaderWdm[] = "*ndis,*ntkern,*ndis";
    static const char kDevVxd[] = "r8168_98.sys";

    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                      "System\\CurrentControlSet\\Services\\Class\\Net",
                      0, KEY_READ, &hNet) != ERROR_SUCCESS) {
        return;
    }

    for (idx = 0; ; idx++) {
        HKEY hSub = NULL;
        DWORD keyLen = sizeof(g_DevKey);
        DWORD type = 0, cb;
        BOOL matched = FALSE;

        if (RegEnumKeyExA(hNet, idx, g_DevKey, &keyLen, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) {
            break;
        }
        if (RegOpenKeyExA(hNet, g_DevKey, 0, KEY_READ | KEY_WRITE, &hSub) != ERROR_SUCCESS) {
            continue;
        }

        memset(g_DrvVal, 0, sizeof(g_DrvVal));
        cb = sizeof(g_DrvVal) - 1;
        if (RegQueryValueExA(hSub, "DeviceVxDs", NULL, &type, (LPBYTE)g_DrvVal, &cb) == ERROR_SUCCESS &&
            type == REG_SZ && lstrcmpiA(g_DrvVal, "r8168_98.sys") == 0) {
            matched = TRUE;
        }

        if (!matched) {
            memset(g_DrvVal, 0, sizeof(g_DrvVal));
            cb = sizeof(g_DrvVal) - 1;
            if (RegQueryValueExA(hSub, "NTMPDriver", NULL, &type, (LPBYTE)g_DrvVal, &cb) == ERROR_SUCCESS &&
                type == REG_SZ && lstrcmpiA(g_DrvVal, "r8168_98.sys") == 0) {
                matched = TRUE;
            }
        }

        if (!matched) {
            memset(g_InfPathVal, 0, sizeof(g_InfPathVal));
            cb = sizeof(g_InfPathVal) - 1;
            if (RegQueryValueExA(hSub, "InfPath", NULL, &type, (LPBYTE)g_InfPathVal, &cb) == ERROR_SUCCESS &&
                type == REG_SZ && lstrcmpiA(s_basename(g_InfPathVal), "r8168_98.inf") == 0) {
                matched = TRUE;
            }
        }

        if (!matched) {
            memset(g_DrvVal, 0, sizeof(g_DrvVal));
            cb = sizeof(g_DrvVal) - 1;
            if (RegQueryValueExA(hSub, "MatchingDeviceId", NULL, &type, (LPBYTE)g_DrvVal, &cb) == ERROR_SUCCESS &&
                type == REG_SZ && s_contains_ci(g_DrvVal, "VEN_10EC&DEV_8168")) {
                matched = TRUE;
            }
        }

        if (matched) {
            /*
             * Preserve NETDI.DLL's active loader mode without clobbering it:
             *   - Win98 Gold (ndis3/4): DevLoader="*ndis", DeviceVxDs="r8168_98.sys".
             *   - Win98 SE / WinMe (ndis5): NETDI.DLL sets DevLoader="*ndis,*ntkern,*ndis"
             *     and REQUIRES NTMPDriver="r8168_98.sys" for *ntkern to load the miniport!
             *     Deleting NTMPDriver while *ntkern is in DevLoader (or overwriting
             *     *ndis,*ntkern,*ndis back to *ndis on WinMe) breaks networking on reboot.
             */
            char devLdr[64];
            BOOL hasNdis, usesNtkern;
            BOOL changed = FALSE;

            memset(devLdr, 0, sizeof(devLdr));
            cb = sizeof(devLdr) - 1;
            if (RegQueryValueExA(hSub, "DevLoader", NULL, &type, (LPBYTE)devLdr, &cb) != ERROR_SUCCESS ||
                type != REG_SZ) {
                devLdr[0] = '\0';
            }
            hasNdis    = s_contains_ci(devLdr, "*ndis");
            usesNtkern = s_contains_ci(devLdr, "*ntkern");

            if (!hasNdis) {
                if (g_bIsWinMe || usesNtkern) {
                    if (RegSetValueExA(hSub, "DevLoader", 0, REG_SZ,
                                       (const BYTE *)kDevLoaderWdm, sizeof(kDevLoaderWdm)) == ERROR_SUCCESS) {
                        usesNtkern = TRUE;
                        changed = TRUE;
                    }
                } else {
                    if (RegSetValueExA(hSub, "DevLoader", 0, REG_SZ,
                                       (const BYTE *)kDevLoaderVxd, sizeof(kDevLoaderVxd)) == ERROR_SUCCESS) {
                        usesNtkern = FALSE;
                        changed = TRUE;
                    }
                }
            }

            memset(g_DrvVal, 0, sizeof(g_DrvVal));
            cb = sizeof(g_DrvVal) - 1;
            if (RegQueryValueExA(hSub, "DeviceVxDs", NULL, &type, (LPBYTE)g_DrvVal, &cb) != ERROR_SUCCESS ||
                type != REG_SZ || lstrcmpiA(g_DrvVal, kDevVxd) != 0) {
                if (RegSetValueExA(hSub, "DeviceVxDs", 0, REG_SZ,
                                   (const BYTE *)kDevVxd, sizeof(kDevVxd)) == ERROR_SUCCESS) {
                    changed = TRUE;
                }
            }

            if (usesNtkern) {
                memset(g_DrvVal, 0, sizeof(g_DrvVal));
                cb = sizeof(g_DrvVal) - 1;
                if (RegQueryValueExA(hSub, "NTMPDriver", NULL, &type, (LPBYTE)g_DrvVal, &cb) != ERROR_SUCCESS ||
                    type != REG_SZ || lstrcmpiA(g_DrvVal, kDevVxd) != 0) {
                    if (RegSetValueExA(hSub, "NTMPDriver", 0, REG_SZ,
                                       (const BYTE *)kDevVxd, sizeof(kDevVxd)) == ERROR_SUCCESS) {
                        changed = TRUE;
                    }
                }
            }

            if (changed) {
                *pRebootRequired = TRUE;
                LogAppendRaw("  [REG]    Class\\Net\\");
                LogAppendRaw(g_DevKey);
                LogLine(usesNtkern
                        ? " verified WDM-NDIS loader (*ndis,*ntkern,*ndis + NTMPDriver=r8168_98.sys)"
                        : " verified NDIS loader (*ndis + DeviceVxDs=r8168_98.sys)");
            }
        }

        RegCloseKey(hSub);
    }

    RegCloseKey(hNet);
}

#ifdef BOARD_IRQ_MINIPORT_KEY
static void RegisterPciIrqMiniport(BOOL *pRebootRequired) {
    HKEY hKey = NULL;
    DWORD disp = 0;
    static const char kMiniportKey[] =
        "System\\CurrentControlSet\\Services\\VxD\\PCI\\IRQMiniports\\" BOARD_IRQ_MINIPORT_KEY;
    static const char kPciKey[] =
        "System\\CurrentControlSet\\Services\\VxD\\PCI";
    static const char kPath[] = BOARD_IRQ_MINIPORT_FILE;
    static const char kName[] = BOARD_IRQ_MINIPORT_NAME;
    static const BYTE kInst[4] = { 0, 0, 0, 0 };

    if (RegCreateKeyExA(HKEY_LOCAL_MACHINE, kMiniportKey, 0, NULL, 0,
                        KEY_READ | KEY_WRITE, NULL, &hKey, &disp) == ERROR_SUCCESS) {
        BOOL changed = (disp == REG_CREATED_NEW_KEY);
        DWORD type = 0, cb;
        BYTE curInst[4];

        memset(g_DrvVal, 0, sizeof(g_DrvVal));
        cb = sizeof(g_DrvVal) - 1;
        if (RegQueryValueExA(hKey, "Path", NULL, &type, (LPBYTE)g_DrvVal, &cb) != ERROR_SUCCESS ||
            type != REG_SZ || lstrcmpiA(g_DrvVal, kPath) != 0) {
            if (RegSetValueExA(hKey, "Path", 0, REG_SZ, (const BYTE *)kPath, sizeof(kPath)) == ERROR_SUCCESS) {
                changed = TRUE;
            }
        }
        cb = sizeof(curInst);
        if (RegQueryValueExA(hKey, "Instance", NULL, &type, curInst, &cb) != ERROR_SUCCESS ||
            cb != 4 || curInst[0] != 0 || curInst[1] != 0 || curInst[2] != 0 || curInst[3] != 0) {
            if (RegSetValueExA(hKey, "Instance", 0, REG_BINARY, kInst, sizeof(kInst)) == ERROR_SUCCESS) {
                changed = TRUE;
            }
        }
        memset(g_DrvVal, 0, sizeof(g_DrvVal));
        cb = sizeof(g_DrvVal) - 1;
        if (RegQueryValueExA(hKey, "Name", NULL, &type, (LPBYTE)g_DrvVal, &cb) != ERROR_SUCCESS ||
            type != REG_SZ || lstrcmpiA(g_DrvVal, kName) != 0) {
            (void)RegSetValueExA(hKey, "Name", 0, REG_SZ, (const BYTE *)kName, sizeof(kName));
        }
        RegCloseKey(hKey);

        if (changed) {
            *pRebootRequired = TRUE;
            LogLine("  [REG]    VxD\\PCI\\IRQMiniports\\" BOARD_IRQ_MINIPORT_KEY " -> " BOARD_IRQ_MINIPORT_FILE " (PCI IRQ Steering enabled)");
        } else {
            LogLine("  [OK]     VxD\\PCI\\IRQMiniports\\" BOARD_IRQ_MINIPORT_KEY " -> " BOARD_IRQ_MINIPORT_FILE);
        }
    } else {
        LogLine("  [WARN]   Failed registering VxD\\PCI\\IRQMiniports\\" BOARD_IRQ_MINIPORT_KEY);
    }

    /* Ensure PCI.VXD IRQ Steering (bit 1 = 0x02) is enabled and MS $PIR table
     * scan (bit 8 = 0x100 disable flag) is clear. Stored as 4-byte REG_BINARY. */
    hKey = NULL;
    if (RegCreateKeyExA(HKEY_LOCAL_MACHINE, kPciKey, 0, NULL, 0,
                        KEY_READ | KEY_WRITE, NULL, &hKey, &disp) == ERROR_SUCCESS) {
        DWORD opts = 0;
        DWORD newOpts;
        DWORD type = 0, cb = sizeof(opts);
        BOOL hasOpts = (RegQueryValueExA(hKey, "Options", NULL, &type, (LPBYTE)&opts, &cb) == ERROR_SUCCESS &&
                        cb == sizeof(opts));
        newOpts = (opts | 0x00000002u) & ~0x00000100u;
        if (!hasOpts || newOpts != opts) {
            if (RegSetValueExA(hKey, "Options", 0, REG_BINARY, (const BYTE *)&newOpts, sizeof(newOpts)) == ERROR_SUCCESS) {
                *pRebootRequired = TRUE;
                LogLine("  [REG]    VxD\\PCI\\Options -> enabled PCI IRQ Steering + MS $PIR table");
            }
        }
        RegCloseKey(hKey);
    }
}
#endif

static void RegisterWin98OpenGlIcd(BOOL *pRebootRequired) {
    HKEY hKey = NULL;
    DWORD disp = 0;
    static const char kOglKey[] = "Software\\Microsoft\\Windows\\CurrentVersion\\OpenGLdrivers";
    static const char kDrvKey[] = "Software\\vmdisp9x\\driver";
    static const char kVesaKey[] = "Software\\vmdisp9x\\vesa";
    static const char kDll[] = "igfxgl98.dll";
    static const char kZero[] = "0";
    static const char kOne[] = "1";

    if (RegCreateKeyExA(HKEY_LOCAL_MACHINE, kOglKey, 0, NULL, 0,
                        KEY_READ | KEY_WRITE, NULL, &hKey, &disp) == ERROR_SUCCESS) {
        (void)RegSetValueExA(hKey, "IGFXGL98", 0, REG_SZ, (const BYTE *)kDll, sizeof(kDll));
        RegCloseKey(hKey);
        LogLine("  [OK]   OpenGLdrivers\\IGFXGL98 -> igfxgl98.dll");
    }
    hKey = NULL;
    if (RegCreateKeyExA(HKEY_LOCAL_MACHINE, kDrvKey, 0, NULL, 0,
                        KEY_READ | KEY_WRITE, NULL, &hKey, &disp) == ERROR_SUCCESS) {
        DWORD type = 0, cb = sizeof(g_DrvVal) - 1;
        memset(g_DrvVal, 0, sizeof(g_DrvVal));
        if (RegQueryValueExA(hKey, "FORCE_SOFTWARE", NULL, &type, (LPBYTE)g_DrvVal, &cb) != ERROR_SUCCESS) {
            (void)RegSetValueExA(hKey, "FORCE_SOFTWARE", 0, REG_SZ, (const BYTE *)kZero, sizeof(kZero));
        }
        RegCloseKey(hKey);
    }
    hKey = NULL;
    if (RegCreateKeyExA(HKEY_LOCAL_MACHINE, kVesaKey, 0, NULL, 0,
                        KEY_READ | KEY_WRITE, NULL, &hKey, &disp) == ERROR_SUCCESS) {
        DWORD type = 0, cb = sizeof(g_DrvVal) - 1;
        memset(g_DrvVal, 0, sizeof(g_DrvVal));
        if (RegQueryValueExA(hKey, "MTRR", NULL, &type, (LPBYTE)g_DrvVal, &cb) != ERROR_SUCCESS) {
            if (RegSetValueExA(hKey, "MTRR", 0, REG_SZ, (const BYTE *)kOne, sizeof(kOne)) == ERROR_SUCCESS) {
                if (pRebootRequired) *pRebootRequired = TRUE;
            }
        }
        RegCloseKey(hKey);
    }
}

static char g_SysIniBuf[65536];
static char g_SysIniOut[65664];

static void RemoveStaleSystemIniVxdLine(const char *vxdName)
{
    char sysIniPath[MAX_PATH];
    HANDLE hf;
    DWORD rd = 0u, wr = 0u, i = 0u, outLen = 0u;
    int in386Enh = 0, removed = 0;

    s_join_path(sysIniPath, sizeof(sysIniPath), g_WinDir, "SYSTEM.INI");
    /* Flush Win98 PrivateProfile cache to disk before inspecting SYSTEM.INI */
    WritePrivateProfileStringA(NULL, NULL, NULL, sysIniPath);

    hf = CreateFileA(sysIniPath, GENERIC_READ, FILE_SHARE_READ, NULL,
                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        return;
    }
    if (!ReadFile(hf, g_SysIniBuf, sizeof(g_SysIniBuf) - 2u, &rd, NULL)) {
        CloseHandle(hf);
        return;
    }
    CloseHandle(hf);
    g_SysIniBuf[rd] = '\0';

    while (i < rd) {
        DWORD lineStart = i, le = i, nextLine;
        int dropLine = 0;
        while (le < rd && g_SysIniBuf[le] != '\r' && g_SysIniBuf[le] != '\n') le++;
        nextLine = le;
        if (nextLine < rd && g_SysIniBuf[nextLine] == '\r') nextLine++;
        if (nextLine < rd && g_SysIniBuf[nextLine] == '\n') nextLine++;
        i = nextLine;

        {
            DWORD ls = lineStart;
            while (ls < le && (g_SysIniBuf[ls] == ' ' || g_SysIniBuf[ls] == '\t')) ls++;
            if (ls < le && g_SysIniBuf[ls] == '[') {
                DWORD se = ls + 1u;
                while (se < le && g_SysIniBuf[se] != ']') se++;
                if (se - (ls + 1u) == 6u &&
                    g_SysIniBuf[ls + 1u] == '3' && g_SysIniBuf[ls + 2u] == '8' && g_SysIniBuf[ls + 3u] == '6' &&
                    (g_SysIniBuf[ls + 4u] == 'E' || g_SysIniBuf[ls + 4u] == 'e') &&
                    (g_SysIniBuf[ls + 5u] == 'n' || g_SysIniBuf[ls + 5u] == 'N') &&
                    (g_SysIniBuf[ls + 6u] == 'h' || g_SysIniBuf[ls + 6u] == 'H')) {
                    in386Enh = 1;
                } else {
                    in386Enh = 0;
                }
            } else if (in386Enh && ls < le && g_SysIniBuf[ls] != ';') {
                DWORD p = ls;
                if (le - p >= 6u &&
                    (g_SysIniBuf[p + 0u] == 'd' || g_SysIniBuf[p + 0u] == 'D') &&
                    (g_SysIniBuf[p + 1u] == 'e' || g_SysIniBuf[p + 1u] == 'E') &&
                    (g_SysIniBuf[p + 2u] == 'v' || g_SysIniBuf[p + 2u] == 'V') &&
                    (g_SysIniBuf[p + 3u] == 'i' || g_SysIniBuf[p + 3u] == 'I') &&
                    (g_SysIniBuf[p + 4u] == 'c' || g_SysIniBuf[p + 4u] == 'C') &&
                    (g_SysIniBuf[p + 5u] == 'e' || g_SysIniBuf[p + 5u] == 'E')) {
                    p += 6u;
                    while (p < le && (g_SysIniBuf[p] == ' ' || g_SysIniBuf[p] == '\t')) p++;
                    if (p < le && g_SysIniBuf[p] == '=') {
                        char rhs[64];
                        DWORD ri = 0u, ve = le;
                        p++;
                        while (p < ve && (g_SysIniBuf[p] == ' ' || g_SysIniBuf[p] == '\t')) p++;
                        while (ve > p && (g_SysIniBuf[ve - 1u] == ' ' || g_SysIniBuf[ve - 1u] == '\t')) ve--;
                        while (p < ve && ri + 1u < sizeof(rhs)) rhs[ri++] = g_SysIniBuf[p++];
                        rhs[ri] = '\0';
                        if (lstrcmpiA(rhs, vxdName) == 0) {
                            dropLine = 1;
                            removed = 1;
                        }
                    }
                }
            }
        }
        if (!dropLine) {
            DWORD chunk = nextLine - lineStart;
            if (outLen + chunk < sizeof(g_SysIniOut)) {
                memcpy(g_SysIniOut + outLen, g_SysIniBuf + lineStart, chunk);
                outLen += chunk;
            }
        }
    }

    if (removed) {
        SetFileAttributesA(sysIniPath, FILE_ATTRIBUTE_NORMAL);
        hf = CreateFileA(sysIniPath, GENERIC_WRITE, 0u, NULL,
                         CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (hf != INVALID_HANDLE_VALUE) {
            (void)WriteFile(hf, g_SysIniOut, outLen, &wr, NULL);
            CloseHandle(hf);
            /* Invalidate PrivateProfile cache so subsequent INI calls see the cleaned file */
            WritePrivateProfileStringA(NULL, NULL, NULL, sysIniPath);
            LogKV("  [CLEAN] Removed stale SYSTEM.INI [386Enh] device=", vxdName);
        }
    }
}

static void RegisterWinSimdStaticVxd(BOOL *pRebootRequired)
{
    static const char kVxdKey[] = "System\\CurrentControlSet\\Services\\VxD\\WINSIMD";
    static const char kVxdFile[] = "winsimd.vxd";
    static const BYTE kStart0 = 0u;
    HKEY hKey = NULL;
    DWORD disp = 0u;

    RemoveStaleSystemIniVxdLine("winsimd.vxd");

    if (RegCreateKeyExA(HKEY_LOCAL_MACHINE, kVxdKey, 0u, NULL, 0u,
                        KEY_READ | KEY_WRITE, NULL, &hKey, &disp) == ERROR_SUCCESS) {
        char curFile[32];
        BYTE curStart = 0xFFu;
        DWORD tp = 0u, cbFile = sizeof(curFile) - 1u, cbStart = sizeof(curStart);
        BOOL needWrite = FALSE;

        memset(curFile, 0, sizeof(curFile));
        if (RegQueryValueExA(hKey, "StaticVxD", NULL, &tp, (LPBYTE)curFile, &cbFile) != ERROR_SUCCESS ||
            tp != REG_SZ || lstrcmpiA(curFile, kVxdFile) != 0) {
            needWrite = TRUE;
        }
        tp = 0u;
        if (RegQueryValueExA(hKey, "Start", NULL, &tp, &curStart, &cbStart) != ERROR_SUCCESS ||
            cbStart != 1u || curStart != 0u) {
            needWrite = TRUE;
        }

        if (needWrite) {
            (void)RegSetValueExA(hKey, "StaticVxD", 0u, REG_SZ,
                                 (const BYTE *)kVxdFile, (DWORD)sizeof(kVxdFile));
            (void)RegSetValueExA(hKey, "Start", 0u, REG_BINARY, &kStart0, 1u);
            (void)RegFlushKey(hKey);
            if (pRebootRequired) *pRebootRequired = TRUE;
            LogLine("  [SET]  HKLM\\...\\Services\\VxD\\WINSIMD -> StaticVxD=winsimd.vxd (Start=0)");
        } else {
            LogLine("  [OK]   HKLM\\...\\Services\\VxD\\WINSIMD -> StaticVxD=winsimd.vxd");
        }
        RegCloseKey(hKey);
    } else {
        LogLine("  [WARN] Failed opening HKLM\\...\\Services\\VxD\\WINSIMD");
    }
}

static void EnsureSystemIniRamSetting(
    const char *section, const char *key, const char *val, const char *desc, BOOL *pRebootRequired)
{
    memset(g_MaxPhysBuf, 0, sizeof(g_MaxPhysBuf));
    GetPrivateProfileStringA(section, key, "", g_MaxPhysBuf, sizeof(g_MaxPhysBuf), "SYSTEM.INI");
    if (g_MaxPhysBuf[0] != '\0') {
        s_copy(g_TmpPath, sizeof(g_TmpPath), "  [OK]   SYSTEM.INI [");
        s_cat(g_TmpPath, sizeof(g_TmpPath), section);
        s_cat(g_TmpPath, sizeof(g_TmpPath), "] ");
        s_cat(g_TmpPath, sizeof(g_TmpPath), key);
        s_cat(g_TmpPath, sizeof(g_TmpPath), "=");
        s_cat(g_TmpPath, sizeof(g_TmpPath), g_MaxPhysBuf);
        LogLine(g_TmpPath);
        return;
    }
    if (!g_bRamLimit) {
        s_copy(g_TmpPath, sizeof(g_TmpPath), "  [SKIP] SYSTEM.INI [");
        s_cat(g_TmpPath, sizeof(g_TmpPath), section);
        s_cat(g_TmpPath, sizeof(g_TmpPath), "] ");
        s_cat(g_TmpPath, sizeof(g_TmpPath), key);
        s_cat(g_TmpPath, sizeof(g_TmpPath), " not set (RAM safety limit disabled).");
        LogLine(g_TmpPath);
        return;
    }
    if (WritePrivateProfileStringA(section, key, val, "SYSTEM.INI")) {
        WritePrivateProfileStringA(NULL, NULL, NULL, "SYSTEM.INI");
        if (pRebootRequired) *pRebootRequired = TRUE;
        s_copy(g_TmpPath, sizeof(g_TmpPath), "  [SET]  SYSTEM.INI [");
        s_cat(g_TmpPath, sizeof(g_TmpPath), section);
        s_cat(g_TmpPath, sizeof(g_TmpPath), "] ");
        s_cat(g_TmpPath, sizeof(g_TmpPath), key);
        s_cat(g_TmpPath, sizeof(g_TmpPath), "=");
        s_cat(g_TmpPath, sizeof(g_TmpPath), val);
        s_cat(g_TmpPath, sizeof(g_TmpPath), desc);
        LogLine(g_TmpPath);
    } else {
        s_copy(g_TmpPath, sizeof(g_TmpPath), "  [WARN] Failed to write SYSTEM.INI [");
        s_cat(g_TmpPath, sizeof(g_TmpPath), section);
        s_cat(g_TmpPath, sizeof(g_TmpPath), "] ");
        s_cat(g_TmpPath, sizeof(g_TmpPath), key);
        s_cat(g_TmpPath, sizeof(g_TmpPath), "=");
        s_cat(g_TmpPath, sizeof(g_TmpPath), val);
        LogLine(g_TmpPath);
    }
}

/*
 * Enable Windows 98's standard "Read-ahead optimization: Full" (64 KB) under
 * HKLM\System\CurrentControlSet\Control\FileSystem\ReadAheadThreshold so VFAT
 * issues 64 KB sequential read-ahead requests instead of tiny 4-8 KB cluster reads.
 */
static void EnsureWin98VfatReadAhead(BOOL *pRebootRequired) {
    static const BYTE kFull64K[4] = { 0x00, 0x00, 0x01, 0x00 }; /* 0x00010000 LE = 64 KB */
    HKEY hKey = NULL;
    DWORD disp = 0u;

    if (RegCreateKeyExA(HKEY_LOCAL_MACHINE,
                        "System\\CurrentControlSet\\Control\\FileSystem",
                        0u, NULL, 0u, KEY_READ | KEY_WRITE, NULL,
                        &hKey, &disp) != ERROR_SUCCESS) {
        LogLine("  [WARN] Failed opening HKLM\\...\\Control\\FileSystem");
        return;
    }

    {
        BYTE cur[8];
        DWORD tp = 0u;
        DWORD cb = (DWORD)sizeof(cur);
        DWORD curVal = 0u;
        BOOL alreadyFull = FALSE;

        memset(cur, 0, sizeof(cur));
        if (RegQueryValueExA(hKey, "ReadAheadThreshold", NULL, &tp, cur, &cb) == ERROR_SUCCESS &&
            cb == 4u && (tp == REG_BINARY || tp == REG_DWORD)) {
            curVal = (DWORD)cur[0] | ((DWORD)cur[1] << 8) |
                     ((DWORD)cur[2] << 16) | ((DWORD)cur[3] << 24);
            if (curVal >= 0x00010000u) {
                alreadyFull = TRUE;
            }
        }

        if (alreadyFull) {
            LogLine("  [OK]   HKLM\\...\\Control\\FileSystem -> ReadAheadThreshold = 64 KB");
        } else if (RegSetValueExA(hKey, "ReadAheadThreshold", 0u, REG_BINARY,
                                  kFull64K, (DWORD)sizeof(kFull64K)) == ERROR_SUCCESS) {
            (void)RegFlushKey(hKey);
            if (pRebootRequired) *pRebootRequired = TRUE;
            LogLine("  [SET]  HKLM\\...\\Control\\FileSystem -> ReadAheadThreshold = 64 KB (Full VFAT read-ahead)");
        } else {
            LogLine("  [WARN] Failed setting Control\\FileSystem ReadAheadThreshold");
        }
    }

    RegCloseKey(hKey);
}

static BOOL RunInstall(UINT groupMask) {
    UINT i;
    DWORD err = 0;
    DWORD stagedCount = 0;
    DWORD matchedCount = 0;
    DWORD markedCount = 0;
    BOOL rebootRequired = FALSE;
    BOOL deployOk = TRUE;
    BOOL allOk = TRUE;

    char num[16];

    if (groupMask == 0) {
        if (!g_bSilent) {
            MessageBoxA(g_hMainWnd, "Please select at least one driver group.", BOARD_SHORT_NAME, MB_ICONWARNING | MB_OK);
        }
        return FALSE;
    }

    g_bBusy = TRUE;
    if (g_hMainWnd) {
        EnableWindow(GetDlgItem(g_hMainWnd, ID_BTN_INSTALL), FALSE);
        EnableWindow(GetDlgItem(g_hMainWnd, ID_BTN_EXTRACT), FALSE);
    }

    if (GetWindowsDirectoryA(g_WinDir, sizeof(g_WinDir)) == 0) {
        s_copy(g_WinDir, sizeof(g_WinDir), "C:\\WINDOWS");
    }

    s_join_path(g_StageDir, sizeof(g_StageDir), g_WinDir, BOARD_STAGE_DIR);
    s_join_path(g_SysDir, sizeof(g_SysDir), g_WinDir, "SYSTEM");
    s_join_path(g_SysDriversDir, sizeof(g_SysDriversDir), g_WinDir, "SYSTEM32\\DRIVERS");
    s_join_path(g_IoSubsysDir, sizeof(g_IoSubsysDir), g_WinDir, "SYSTEM\\IOSUBSYS");
    s_join_path(g_InfDir, sizeof(g_InfDir), g_WinDir, "INF");

    EnsureDirTree(g_StageDir);
    EnsureDirTree(g_SysDir);
    EnsureDirTree(g_SysDriversDir);
    EnsureDirTree(g_IoSubsysDir);

    /* Open INSTALL.LOG in %WINDIR%\X2L98\INSTALL.LOG */
    s_join_path(g_TmpPath, sizeof(g_TmpPath), g_StageDir, "INSTALL.LOG");
    g_hLogFile = CreateFileA(g_TmpPath, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);

    g_LogLen = 0;
    g_LogBuf[0] = '\0';
    if (g_hEditLog) SetWindowTextA(g_hEditLog, "");

    LogLine(BOARD_BANNER);
    LogKV("Detected OS       : ", g_bIsWinMe ? "Windows Millennium Edition (4.90)" : "Windows 98 / 98SE (4.x)");
    LogKV("Windows directory : ", g_WinDir);
    LogKV("Staging directory : ", g_StageDir);
    if (groupMask & GRP_USB) {
        LogKV("xHCI USB mode     : ", g_bXhciTakeover ? "Full takeover (internal eMMC boot)" : "Passive (USB-boot safe)");
    }

    /* Stage 1: Pre-deploy driver binaries to SYSTEM32\DRIVERS, IOSUBSYS, SYSTEM */
    SetStatusText("Stage 1/5: Deploying kernel/display binaries...");
    LogLine("");
    LogLine("[Stage 1/5] Pre-deploying driver binaries to Windows system folders...");
    for (i = 0; i < PAYLOAD_COUNT; i++) {
        const PAYLOAD_ENTRY *e = &g_PayloadEntries[i];
        const char *targetDir = NULL;
        if (!(e->group_mask & groupMask)) continue;
        if (e->dest_kind == DEST_SYS_DRIVERS) {
            targetDir = g_SysDriversDir;
        } else if (e->dest_kind == DEST_IOSUBSYS) {
            targetDir = g_IoSubsysDir;
        } else if (e->dest_kind == DEST_SYSTEM) {
            targetDir = g_SysDir;
        } else {
            continue;
        }
        if (!DeployWithWinInitFallback(targetDir, e->name, e->data, e->size, &rebootRequired)) {
            deployOk = FALSE;
            allOk = FALSE;
        }
        /* Keep r8168_98.sys in sync in BOTH WINDOWS\SYSTEM (NDIS.VXD DeviceVxDs) and
         * WINDOWS\SYSTEM32\DRIVERS (Win98SE/WinMe NTKERN.VXD WDM-NDIS NTMPDriver). */
        if (lstrcmpiA(e->name, "r8168_98.sys") == 0 && e->dest_kind == DEST_SYSTEM) {
            (void)DeployWithWinInitFallback(g_SysDriversDir, e->name, e->data, e->size, &rebootRequired);
        }
        /* Win9x/Me VXDLDR searches SYSTEM\VMM32 and SYSTEM ahead of SYSTEM\IOSUBSYS:
         * sync any stale shadow copy of an IOSUBSYS .mpd/.pdr in those folders too. */
        if (e->dest_kind == DEST_IOSUBSYS) {
            char vmm32Dir[MAX_PATH];
            char probePath[MAX_PATH];
            s_join_path(vmm32Dir, sizeof(vmm32Dir), g_WinDir, "SYSTEM\\VMM32");
            s_join_path(probePath, sizeof(probePath), vmm32Dir, e->name);
            if (FileExists(probePath)) {
                (void)DeployWithWinInitFallback(vmm32Dir, e->name, e->data, e->size, &rebootRequired);
            }
            s_join_path(probePath, sizeof(probePath), g_SysDir, e->name);
            if (FileExists(probePath)) {
                (void)DeployWithWinInitFallback(g_SysDir, e->name, e->data, e->size, &rebootRequired);
            }
            s_join_path(probePath, sizeof(probePath), g_SysDriversDir, e->name);
            if (FileExists(probePath)) {
                (void)DeployWithWinInitFallback(g_SysDriversDir, e->name, e->data, e->size, &rebootRequired);
            }
        }
    }

    /* Stage 2: Extract selected files to %WINDIR%\X2L98\ (stripping
     * CopyFiles= from staged default INFs once binaries are pre-deployed so
     * Win98 SETUPX does not prompt Insert Disk looking in SourcePath). */
    SetStatusText("Stage 2/5: Staging INF and driver pack...");
    LogLine("");
    LogLine("[Stage 2/5] Staging INF and driver binaries...");
    {
        BOOL infFilesChanged = FALSE;
        BOOL otherInfsChanged = FALSE;
        BOOL devPathChanged = FALSE;
        BOOL otherDevPathChanged = FALSE;
        BOOL hasWin98Cabs = (groupMask & GRP_AUDIO) ? EnsureWin98SourcePath() : FALSE;
        BOOL wdmAudioReady = (groupMask & GRP_AUDIO) ? IsWdmAudioInstalled(g_SysDir, g_SysDriversDir) : FALSE;
        if ((groupMask & GRP_AUDIO) && !wdmAudioReady && hasWin98Cabs) {
            PreExtractWdmAudioFromCabs(g_SrcPathBuf, g_SysDir, g_SysDriversDir);
            EnsureWdmAudioRegistered(g_SysDir, g_SysDriversDir, &rebootRequired);
            wdmAudioReady = IsWdmAudioInstalled(g_SysDir, g_SysDriversDir);
        }
        for (i = 0; i < PAYLOAD_COUNT; i++) {
            const PAYLOAD_ENTRY *e = &g_PayloadEntries[i];
            BOOL stripCopy;
            BOOL xhciTakeoverInf;
            BOOL stripWdmInclude;
            BOOL fileChanged = FALSE;
            if (!(e->group_mask & groupMask)) continue;
            stripCopy = (e->dest_kind == DEST_INF && deployOk);
            xhciTakeoverInf = (e->dest_kind == DEST_INF && g_bXhciTakeover &&
                               lstrcmpiA(e->name, "xhci98.inf") == 0);
            stripWdmInclude = (e->dest_kind == DEST_INF && deployOk && wdmAudioReady &&
                               lstrcmpiA(e->name, "hda98.inf") == 0);
            s_join_path(g_TmpPath, sizeof(g_TmpPath), g_StageDir, e->name);
            if (!WriteStagedInf(g_TmpPath, e->data, e->size, stripCopy, xhciTakeoverInf, stripWdmInclude, &fileChanged, &err)) {
                u32_to_dec(err, num, sizeof(num));
                LogAppendRaw("  [FAIL] ");
                LogAppendRaw(g_TmpPath);
                LogAppendRaw(" (err=");
                LogAppendRaw(num);
                LogLine(")");
                allOk = FALSE;
            } else {
                if (fileChanged && e->dest_kind == DEST_INF) {
                    infFilesChanged = TRUE;
                }
                stagedCount++;
            }
        }
        if (groupMask & GRP_AUDIO) {
            if (wdmAudioReady) {
                LogLine("  [OK]   Win9x/Me WDM audio ready (omitted ks.inf/wdmaudio.inf/LayoutFile prompts in staged hda98.inf).");
            } else {
                LogLine("  [WARN] Win9x/Me WDM audio core files are still incomplete; if Windows asks for ks.cat / ksclockf.ax / ksdata.ax / ksproxy.ax on reboot, click Skip File (never Cancel).");
            }
        }
        u32_to_dec(stagedCount, num, sizeof(num));
        LogKV("  [OK]   Staged files: ", num);

        /* Stage 3: Register %WINDIR%\X2L98 with Win98 PnP */
        SetStatusText("Stage 3/5: Registering INF paths with Win98 PnP...");
        LogLine("");
        LogLine("[Stage 3/5] Registering DevicePath with Win9x/Me PnP...");
        otherInfsChanged = RemoveStaleOtherInfs(groupMask);

        s_copy(g_DefDevPath, sizeof(g_DefDevPath), g_InfDir);
        if (AppendRegPathList(HKEY_LOCAL_MACHINE,
                              "Software\\Microsoft\\Windows\\CurrentVersion",
                              "DevicePath",
                              g_StageDir,
                              g_DefDevPath,
                              &devPathChanged)) {
            LogKV("  [OK]   DevicePath includes ", g_StageDir);
        } else {
            LogLine("  [WARN] Failed updating HKLM\\...\\CurrentVersion\\DevicePath");
            allOk = FALSE;
        }

        if (AppendRegPathList(HKEY_LOCAL_MACHINE,
                              "Software\\Microsoft\\Windows\\CurrentVersion\\Setup",
                              "OtherDevicePath",
                              g_StageDir,
                              "",
                              &otherDevPathChanged)) {
            LogKV("  [OK]   OtherDevicePath includes ", g_StageDir);
        } else {
            LogLine("  [WARN] Failed updating HKLM\\...\\Setup\\OtherDevicePath");
        }

        /* Stage 4: Scan HKLM\Enum (PCI, USB, ACPI) */
        SetStatusText("Stage 4/5: Scanning hardware devices in HKLM\\Enum...");
        LogLine("");
        LogLine("[Stage 4/5] Scanning HKLM\\Enum (PCI, USB, ACPI)...");
        ScanBusAndMarkReinstall("PCI", groupMask, &matchedCount, &markedCount, &rebootRequired);
        ScanBusAndMarkReinstall("USB", groupMask, &matchedCount, &markedCount, &rebootRequired);
        ScanBusAndMarkReinstall("ACPI", groupMask, &matchedCount, &markedCount, &rebootRequired);

        /* Only invalidate DRVIDX.BIN / DRVDATA.BIN when a newly queued PnP device
         * actually needs SETUPX to re-index new/modified INFs. Keeping the cache
         * intact avoids "Windows is building a driver information database..."
         * and prevents needless PnP second-reboot prompts on driver updates! */
        if (markedCount > 0u &&
            (devPathChanged || otherDevPathChanged || infFilesChanged ||
             otherInfsChanged || g_bForceReinstall)) {
            s_join_path(g_TmpPath, sizeof(g_TmpPath), g_InfDir, "DRVIDX.BIN");
            DeleteIfExists(g_TmpPath, "DRVIDX.BIN");
            s_join_path(g_TmpPath, sizeof(g_TmpPath), g_InfDir, "DRVDATA.BIN");
            DeleteIfExists(g_TmpPath, "DRVDATA.BIN");
        } else {
            LogLine("  [OK]   Preserved DRVIDX.BIN / DRVDATA.BIN PnP database cache.");
        }
    }
    if (groupMask & GRP_CHIPSET) {
        RepairInstalledPciBridge(&rebootRequired);
#ifdef BOARD_IRQ_MINIPORT_KEY
        RegisterPciIrqMiniport(&rebootRequired);
#endif
    }
    if (groupMask & GRP_USB) {
        UpdateInstalledXhciTakeover(g_bXhciTakeover, &rebootRequired);
    }
    if (groupMask & GRP_DISPLAY) {
        RegisterWin98OpenGlIcd(&rebootRequired);
    }
    if (groupMask & GRP_NET) {
        RepairInstalledR8168Net(&rebootRequired);
    }

    /* Stage 5: Check system configuration & finalize (Win98 PnP binds queued
     * drivers cleanly in Chipset -> Bridge -> Storage -> Audio -> Display order
     * during startup; live root CM_Reenumerate_DevNode resets active VGA CRTC). */
    SetStatusText("Stage 5/5: Checking system configuration & finalizing...");
    LogLine("");
    LogLine("[Stage 5/5] Checking system configuration & finalizing...");
    u32_to_dec(matchedCount, num, sizeof(num));
    LogKV("  Summary - matching devices found: ", num);
    u32_to_dec(markedCount, num, sizeof(num));
    LogKV("  Summary - devices queued for PnP install: ", num);
    LogLine("  [OK]   Windows 98 PnP will install queued drivers on next startup.");

    if (groupMask & GRP_CHIPSET) {
        RegisterWinSimdStaticVxd(&rebootRequired);
    }
    EnsureWin98VfatReadAhead(&rebootRequired);
    EnsureSystemIniRamSetting("386Enh", "MaxPhysPage", "20000", " (512 MB Win98 safety limit)", &rebootRequired);
    EnsureSystemIniRamSetting("vcache", "MaxFileCache", "65536", " (64 MB VCACHE cap)", &rebootRequired);

    LogLine("");
    if (allOk) {
        LogLine(rebootRequired
            ? "=== DONE (restart recommended to complete hardware/display activation) ==="
            : "=== DONE (all selected components staged and verified) ===");
        SetStatusText(rebootRequired ? "Complete. Restart recommended." : "Installation complete.");
    } else {
        LogLine("=== FINISHED WITH WARNINGS/ERRORS (see INSTALL.LOG) ===");
        SetStatusText("Finished with errors. Check log.");
    }

    if (g_hLogFile != INVALID_HANDLE_VALUE) {
        CloseHandle(g_hLogFile);
        g_hLogFile = INVALID_HANDLE_VALUE;
    }

    g_bBusy = FALSE;
    if (g_hMainWnd) {
        EnableWindow(GetDlgItem(g_hMainWnd, ID_BTN_INSTALL), TRUE);
        if (GetDlgItem(g_hMainWnd, ID_BTN_TRIM)) {
            EnableWindow(GetDlgItem(g_hMainWnd, ID_BTN_TRIM), TRUE);
        }
        EnableWindow(GetDlgItem(g_hMainWnd, ID_BTN_EXTRACT), TRUE);
    }

    if (allOk && rebootRequired && !g_bSilent && !g_bNoReboot) {
        if (MessageBoxA(
                g_hMainWnd,
                "Driver installation is complete.\n\nRestart Windows now to finish activating all drivers?",
                BOARD_SHORT_NAME,
                MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES) {
            ExitWindowsEx(EWX_REBOOT, 0);
        }
    }

    return allOk;
}

/* ---- GUI Window Procedure ----------------------------------------------- */

static UINT ReadGroupCheckboxes(HWND hWnd) {
    UINT mask = 0;
    int i;
    for (i = 0; i < NUM_GROUPS; i++) {
        if (SendMessageA(GetDlgItem(hWnd, ID_CHK_BASE + i), BM_GETCHECK, 0, 0) == BST_CHECKED) {
            mask |= (1u << i);
        }
    }
    return mask;
}

static LRESULT CALLBACK MainWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE: {
        HFONT hFont = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
        HWND hCtl;
        HWND hBtnInstall;
        int y = 10;
        int i;

        hCtl = CreateWindowExA(
            0, "STATIC",
            BOARD_INTRO,
            WS_CHILD | WS_VISIBLE | SS_LEFT,
            12, y, 508, 30, hWnd, NULL, NULL, NULL);
        SendMessageA(hCtl, WM_SETFONT, (WPARAM)hFont, FALSE);
        y += 34;

        for (i = 0; i < NUM_GROUPS; i++) {
            BOOL checked = TRUE;
            if (g_bNoIgfx && ((1u << i) == GRP_DISPLAY)) {
                checked = FALSE;
            }
            hCtl = CreateWindowExA(
                0, "BUTTON", g_GroupLabels[i],
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                16, y, 500, 18, hWnd, (HMENU)(UINT_PTR)(ID_CHK_BASE + i), NULL, NULL);
            SendMessageA(hCtl, WM_SETFONT, (WPARAM)hFont, FALSE);
            SendMessageA(hCtl, BM_SETCHECK, checked ? BST_CHECKED : BST_UNCHECKED, 0);
            y += 20;

            if (i == 2) {
                hCtl = CreateWindowExA(
                    0, "BUTTON",
                    BOARD_XHCI_LABEL,
                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                    32, y, 484, 18, hWnd, (HMENU)(UINT_PTR)ID_CHK_XHCI_TAKEOVER, NULL, NULL);
                SendMessageA(hCtl, WM_SETFONT, (WPARAM)hFont, FALSE);
                SendMessageA(hCtl, BM_SETCHECK, g_bXhciTakeover ? BST_CHECKED : BST_UNCHECKED, 0);
                y += 20;
            }
        }

        hCtl = CreateWindowExA(
            0, "BUTTON",
            "Apply 512 MB RAM safety limits to SYSTEM.INI (MaxPhysPage=20000, MaxFileCache=65536)",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
            16, y, 500, 18, hWnd, (HMENU)(UINT_PTR)ID_CHK_RAM_LIMIT, NULL, NULL);
        SendMessageA(hCtl, WM_SETFONT, (WPARAM)hFont, FALSE);
        SendMessageA(hCtl, BM_SETCHECK, g_bRamLimit ? BST_CHECKED : BST_UNCHECKED, 0);
        y += 20;

        y += 6;
        g_hEditLog = CreateWindowExA(
            WS_EX_CLIENTEDGE, "EDIT", "",
            WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_TABSTOP | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
            12, y, 508, 140, hWnd, (HMENU)ID_EDIT_LOG, NULL, NULL);
        SendMessageA(g_hEditLog, WM_SETFONT, (WPARAM)hFont, FALSE);
        y += 148;

        g_hLblStatus = CreateWindowExA(
            0, "STATIC", "Ready. Click Install Drivers to begin.",
            WS_CHILD | WS_VISIBLE | SS_LEFT,
            12, y + 4, 174, 22, hWnd, (HMENU)ID_LBL_STATUS, NULL, NULL);
        SendMessageA(g_hLblStatus, WM_SETFONT, (WPARAM)hFont, FALSE);

        hBtnInstall = CreateWindowExA(
            0, "BUTTON", "&Install Drivers",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
            190, y, 92, 24, hWnd, (HMENU)ID_BTN_INSTALL, NULL, NULL);
        SendMessageA(hBtnInstall, WM_SETFONT, (WPARAM)hFont, FALSE);

        hCtl = CreateWindowExA(
            0, "BUTTON", "&TRIM SSD",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
            286, y, 76, 24, hWnd, (HMENU)ID_BTN_TRIM, NULL, NULL);
        SendMessageA(hCtl, WM_SETFONT, (WPARAM)hFont, FALSE);

        hCtl = CreateWindowExA(
            0, "BUTTON", "&Extract Only",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
            366, y, 82, 24, hWnd, (HMENU)ID_BTN_EXTRACT, NULL, NULL);
        SendMessageA(hCtl, WM_SETFONT, (WPARAM)hFont, FALSE);

        hCtl = CreateWindowExA(
            0, "BUTTON", "Close",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
            452, y, 68, 24, hWnd, (HMENU)ID_BTN_CLOSE, NULL, NULL);
        SendMessageA(hCtl, WM_SETFONT, (WPARAM)hFont, FALSE);

        SetFocus(hBtnInstall);

        LogLine(g_bIsWinMe
                ? (BOARD_NAME " Windows ME (4.90) Driver Pack Ready.")
                : (BOARD_NAME " Windows 98 / 98SE / Me Driver Pack Ready."));
        LogLine(BOARD_PACK_SUMMARY);
        return 0;
    }

    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HDC hdc = (HDC)wParam;
        SetBkMode(hdc, TRANSPARENT);
        SetBkColor(hdc, GetSysColor(COLOR_BTNFACE));
        return (LRESULT)GetSysColorBrush(COLOR_BTNFACE);
    }

    case WM_COMMAND:
        if (g_bBusy) return 0;
        switch (LOWORD(wParam)) {
        case ID_CHK_USB: {
            BOOL usbChecked = (SendMessageA(GetDlgItem(hWnd, ID_CHK_USB), BM_GETCHECK, 0, 0) == BST_CHECKED);
            HWND hSub = GetDlgItem(hWnd, ID_CHK_XHCI_TAKEOVER);
            EnableWindow(hSub, usbChecked);
            if (!usbChecked) {
                SendMessageA(hSub, BM_SETCHECK, BST_UNCHECKED, 0);
            }
            return 0;
        }
        case ID_BTN_INSTALL: {
            UINT mask = ReadGroupCheckboxes(hWnd);
            g_bXhciTakeover = ((mask & GRP_USB) != 0) &&
                              (SendMessageA(GetDlgItem(hWnd, ID_CHK_XHCI_TAKEOVER), BM_GETCHECK, 0, 0) == BST_CHECKED);
            g_bRamLimit = (SendMessageA(GetDlgItem(hWnd, ID_CHK_RAM_LIMIT), BM_GETCHECK, 0, 0) == BST_CHECKED);
            RunInstall(mask);
            return 0;
        }
        case ID_BTN_TRIM:
            (void)RunNvmeFreeSpaceTrim(0u, TRUE);
            return 0;
        case ID_BTN_EXTRACT: {
            char extDir[MAX_PATH];
            g_LogLen = 0;
            g_LogBuf[0] = '\0';
            if (g_hEditLog) SetWindowTextA(g_hEditLog, "");
            if (GetWindowsDirectoryA(g_WinDir, sizeof(g_WinDir)) == 0) {
                s_copy(g_WinDir, sizeof(g_WinDir), "C:\\WINDOWS");
            }
            s_join_path(extDir, sizeof(extDir), g_WinDir, BOARD_STAGE_DIR);
            RunExtractOnly(extDir, ReadGroupCheckboxes(hWnd));
            return 0;
        }
        case ID_BTN_CLOSE:
            DestroyWindow(hWnd);
            return 0;
        }
        break;

    case WM_CLOSE:
        if (!g_bBusy) {
            DestroyWindow(hWnd);
        }
        return 0;

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hWnd, msg, wParam, lParam);
}

/* ---- Command-line parser ------------------------------------------------ */

static int ParseCommandLineFlags(const char *cmdLine) {
    const char *p = cli_skip_argv0(cmdLine);
    char tok[MAX_PATH];
    BOOL expectExtractDir = FALSE;

    g_ExtractArg[0] = '\0';
    g_NvmeProfPath[0] = '\0';

    while (cli_next_token(&p, tok, sizeof(tok))) {
        const char *rest = NULL;

        if (cli_match_switch(tok, "S") || cli_match_switch(tok, "SILENT")) {
            g_bSilent = TRUE;
            expectExtractDir = FALSE;
        } else if (cli_match_switch(tok, "NOREBOOT")) {
            g_bNoReboot = TRUE;
            expectExtractDir = FALSE;
        } else if (cli_match_switch(tok, "NOIGFX")) {
            g_bNoIgfx = TRUE;
            expectExtractDir = FALSE;
        } else if (cli_match_switch(tok, "XHCITAKEOVER")) {
            g_bXhciTakeover = TRUE;
            expectExtractDir = FALSE;
        } else if (cli_match_switch(tok, "NORAMLIMIT")) {
            g_bRamLimit = FALSE;
            expectExtractDir = FALSE;
        } else if (cli_match_switch(tok, "REINSTALL")) {
            g_bForceReinstall = TRUE;
            expectExtractDir = FALSE;
        } else if (cli_match_switch(tok, "TRIM") || cli_match_switch(tok, "NVMETRIM")) {
            g_bRunNvmeTrim = TRUE;
            g_NvmeTrimMib = 0u;
            expectExtractDir = FALSE;
        } else if (cli_match_switch_val(tok, "TRIM", &rest) ||
                   cli_match_switch_val(tok, "NVMETRIM", &rest)) {
            g_bRunNvmeTrim = TRUE;
            g_NvmeTrimMib = 0u;
            if (rest &&
                ((rest[0] >= 'A' && rest[0] <= 'Z') || (rest[0] >= 'a' && rest[0] <= 'z')) &&
                (rest[1] == '\0' || (rest[1] == ':' && rest[2] == '\0'))) {
                g_NvmeTrimDrive = to_upper_ch(rest[0]);
            } else if (rest && rest[0] >= '0' && rest[0] <= '9') {
                DWORD v = 0u;
                const char *q = rest;
                while (*q >= '0' && *q <= '9') {
                    v = v * 10u + (DWORD)(*q - '0');
                    if (v > 2097152u) v = 2097152u;
                    q++;
                }
                g_NvmeTrimMib = v;
            }
            expectExtractDir = FALSE;
        } else if (cli_match_switch(tok, "NVMEPROF") || cli_match_switch(tok, "PROF")) {
            g_bDumpNvmeProf = TRUE;
            expectExtractDir = FALSE;
        } else if (cli_match_switch_val(tok, "NVMEPROF", &rest) ||
                   cli_match_switch_val(tok, "PROF", &rest)) {
            g_bDumpNvmeProf = TRUE;
            if (rest && rest[0]) {
                s_copy(g_NvmeProfPath, sizeof(g_NvmeProfPath), rest);
            }
            expectExtractDir = FALSE;
        } else if (cli_match_switch(tok, "?") ||
                   cli_match_switch(tok, "H") ||
                   cli_match_switch(tok, "HELP")) {
            MessageBoxA(
                NULL,
                BOARD_TITLE "\n\n"
                "Usage: " BOARD_EXE_NAME " [options]  (switches are case-insensitive)\n\n"
                "  (no args)         Open interactive GUI installer\n"
                "  /S, /SILENT       Unattended install (writes %WINDIR%\\" BOARD_STAGE_DIR "\\INSTALL.LOG)\n"
                "  /NOREBOOT         Suppress restart prompt after install\n"
                "  /NOIGFX           Skip igfx98 display driver\n"
                "  /XHCITAKEOVER     " BOARD_XHCI_HELP "\n"
                "  /NORAMLIMIT       Skip writing SYSTEM.INI MaxPhysPage/MaxFileCache limits\n"
                "  /REINSTALL        Re-queue already bound devices (never storage/chipset)\n"
                "  /TRIM[:<ALL|MiB>] Deallocate all unused FAT16/FAT32 NVMe blocks (0 bulk writes)\n"
                "  /NVMEPROF         Save live NVMe telemetry to C:\\nvme98_prof.txt\n"
                "  /EXTRACT:<dir>    Extract all driver/INF files to <dir> only\n"
                "  /?, /H, /HELP     Show this help message",
                BOARD_EXE_NAME,
                MB_OK | MB_ICONINFORMATION);
            return 1;
        } else if (cli_match_switch_val(tok, "EXTRACT", &rest) ||
                   cli_match_switch_val(tok, "UNPACK", &rest)) {
            if (rest && rest[0]) {
                s_copy(g_ExtractArg, sizeof(g_ExtractArg), rest);
                expectExtractDir = FALSE;
            } else {
                expectExtractDir = TRUE;
            }
        } else if (cli_match_switch(tok, "EXTRACT") || cli_match_switch(tok, "UNPACK")) {
            expectExtractDir = TRUE;
        } else if (expectExtractDir && cli_strip_switch_prefix(tok) == NULL && g_ExtractArg[0] == '\0') {
            s_copy(g_ExtractArg, sizeof(g_ExtractArg), tok);
            expectExtractDir = FALSE;
        }
    }
    return 0;
}

/* ---- Freestanding Win32 Entry Point ------------------------------------- */

void __stdcall WinMainCRTStartup(void) {
    HINSTANCE hInst = GetModuleHandleA(NULL);
    const char *cmdLine = GetCommandLineA();
    DWORD ver = GetVersion();
    UINT groupMask;
    WNDCLASSA wc;
    MSG msg;
    int scrW, scrH, winW = 538, winH = 438;

    if (ParseCommandLineFlags(cmdLine) != 0) {
        ExitProcess(0);
    }

    groupMask = g_bNoIgfx ? (GRP_ALL & ~GRP_DISPLAY) : GRP_ALL;

    if (g_ExtractArg[0] != '\0') {
        BOOL ok = RunExtractOnly(g_ExtractArg, groupMask);
        ExitProcess(ok ? 0u : 1u);
    }

    /* Strict OS gate: refuse to start on Windows NT / 2000 / XP before opening GUI or touching disk */
    if ((ver & 0x80000000u) == 0u || (ver & 0xFFu) != 4u) {
        if (!g_bSilent) {
            MessageBoxA(
                NULL,
                "This installer (" BOARD_EXE_NAME ") is for Windows 98 / 98SE / Me only.\n\n"
                "On Windows NT 4.0, run " BOARD_NT4_EXE_NAME ".\n"
                "On Windows 2000 / XP (32-bit), run " BOARD_WIN2K_EXE_NAME ".\n"
                "On Windows XP x64 Edition, run " BOARD_WINXP64_EXE_NAME ".",
                BOARD_SHORT_NAME,
                MB_OK | MB_ICONERROR);
        }
        ExitProcess(1u);
    }
    g_bIsWinMe = ((((ver >> 8) & 0xFFu) >= 90u) ? TRUE : FALSE);

    if (g_bDumpNvmeProf) {
        BOOL ok = RunDumpNvmeProf();
        ExitProcess(ok ? 0u : 1u);
    }

    if (g_bRunNvmeTrim) {
        BOOL ok = RunNvmeFreeSpaceTrim(g_NvmeTrimMib, FALSE);
        ExitProcess(ok ? 0u : 1u);
    }

    if (g_bSilent) {
        BOOL ok = RunInstall(groupMask);
        ExitProcess(ok ? 0u : 1u);
    }

    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc   = MainWndProc;
    wc.hInstance     = hInst;
    wc.hIcon         = LoadIconA(NULL, IDI_APPLICATION);
    wc.hCursor       = LoadCursorA(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = BOARD_CLASS_NAME;

    if (!RegisterClassA(&wc)) {
        ExitProcess(1);
    }

    scrW = GetSystemMetrics(SM_CXSCREEN);
    scrH = GetSystemMetrics(SM_CYSCREEN);

    g_hMainWnd = CreateWindowExA(
        WS_EX_DLGMODALFRAME,
        wc.lpszClassName,
        BOARD_TITLE,
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        (scrW > winW) ? (scrW - winW) / 2 : 0,
        (scrH > winH) ? (scrH - winH) / 2 : 0,
        winW, winH,
        NULL, NULL, hInst, NULL);

    if (!g_hMainWnd) {
        ExitProcess(1);
    }

    ShowWindow(g_hMainWnd, SW_SHOW);
    UpdateWindow(g_hMainWnd);
    SetFocus(GetDlgItem(g_hMainWnd, ID_BTN_INSTALL));

    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        if (!IsDialogMessageA(g_hMainWnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
    }

    ExitProcess((UINT)msg.wParam);
}
