/*
 * inst2k.c - Unified Self-Contained Windows 2000 SP4 / Windows XP (32-bit & x64)
 *            Driver Pack Installer for ReBIOS Retro Drivers
 *
 * Board metadata, payload manifest, boot-start services, and CriticalDeviceDatabase
 * bindings are generated per board into payload_data.h / payload_data.c from
 * boards/<board>.json.
 *
 * Toolchain: i686-w64-mingw32-gcc / x86_64-w64-mingw32-gcc -nostdlib (freestanding).
 * Target OS: Windows 2000 SP4 (NT 5.0+), Windows XP (NT 5.1), Windows XP x64 (NT 5.2 AMD64).
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>
#include <newdev.h>
#include <stddef.h>
#include "payload_data.h"
#include "cli_parse.h"
#include "nt_trim.h"

#ifndef INSTALLFLAG_FORCE
#define INSTALLFLAG_FORCE 0x00000001u
#endif
#ifndef SPOST_PATH
#define SPOST_PATH 1
#endif
#ifndef SPDRP_HARDWAREID
#define SPDRP_HARDWAREID 0x00000001u
#endif
#ifndef SPDRP_COMPATIBLEIDS
#define SPDRP_COMPATIBLEIDS 0x00000002u
#endif
#ifndef DIGCF_PRESENT
#define DIGCF_PRESENT 0x00000002u
#endif
#ifndef DIGCF_ALLCLASSES
#define DIGCF_ALLCLASSES 0x00000004u
#endif

/* Control IDs */
#define ID_CHK_BASE          100
#define ID_CHK_XHCI_TAKEOVER (ID_CHK_BASE + NUM_GROUPS)
#define ID_CHK_PREPARE_BOOT  (ID_CHK_BASE + NUM_GROUPS + 1)
#define ID_EDIT_LOG          200
#define ID_BTN_INSTALL       IDOK
#define ID_BTN_EXTRACT       201
#define ID_BTN_CLOSE         IDCANCEL
#define ID_LBL_STATUS        202
#define ID_BTN_TRIM          203

#define NUM_GROUPS           7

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
static HWND   g_hMainWnd      = NULL;
static HWND   g_hEditLog      = NULL;
static HWND   g_hLblStatus    = NULL;
static HANDLE g_hLogFile      = INVALID_HANDLE_VALUE;
static BOOL   g_bBusy         = FALSE;
static BOOL   g_bSilent       = FALSE;
static BOOL   g_bNoReboot     = FALSE;
static BOOL   g_bNoIgfx       = FALSE;
static BOOL   g_bXhciTakeover = FALSE;
static BOOL   g_bUsbBootMode  = FALSE;
static BOOL   g_bPrepareBoot  = FALSE;
static BOOL   g_bIsWinXP      = FALSE;
static BOOL   g_bRunTrim      = FALSE;
static char   g_TrimDrive     = '\0';
static uint32_t g_TrimMib     = 0u;
static char   g_ExtractArg[MAX_PATH];

static char   g_WinDir[MAX_PATH];
static char   g_StageDir[MAX_PATH];
static char   g_LogBuf[32768];
static DWORD  g_LogLen = 0;
static char   g_TmpPath[MAX_PATH];
static char   g_KeyBuf[256];
static char   g_SubKeyBuf[256];
static char   g_ImgPathBuf[256];
static char   g_IdBuf[2048];
static char   g_LineBuf[512];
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

static int s_cmp_ci(const char *a, const char *b) {
    while (*a && *b) {
        char ca = to_upper_ch(*a++);
        char cb = to_upper_ch(*b++);
        if (ca != cb) return (int)(unsigned char)ca - (int)(unsigned char)cb;
    }
    return (int)(unsigned char)to_upper_ch(*a) - (int)(unsigned char)to_upper_ch(*b);
}

static void u32_to_hex(DWORD v, char *out) {
    static const char hex[] = "0123456789ABCDEF";
    int i;
    out[0] = '0'; out[1] = 'x';
    for (i = 0; i < 8; i++) {
        out[2 + i] = hex[(v >> (28 - i * 4)) & 0xFu];
    }
    out[10] = '\0';
}

static void pump_messages(void) {
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
}

static void log_line(const char *text) {
    DWORD written = 0;
    size_t n = s_len(text);
    if (g_hLogFile != INVALID_HANDLE_VALUE) {
        WriteFile(g_hLogFile, text, (DWORD)n, &written, NULL);
        WriteFile(g_hLogFile, "\r\n", 2, &written, NULL);
    }
    if (g_LogLen + n + 3 < sizeof(g_LogBuf)) {
        lstrcpyA(g_LogBuf + g_LogLen, text);
        g_LogLen += (DWORD)n;
        g_LogBuf[g_LogLen++] = '\r';
        g_LogBuf[g_LogLen++] = '\n';
        g_LogBuf[g_LogLen] = '\0';
    }
    if (g_hEditLog) {
        SetWindowTextA(g_hEditLog, g_LogBuf);
        SendMessageA(g_hEditLog, EM_LINESCROLL, 0, 9999);
        pump_messages();
    }
}

static void set_status(const char *text) {
    if (g_hLblStatus) {
        SetWindowTextA(g_hLblStatus, text);
        pump_messages();
    }
}

static BOOL run_nvme_trim(BOOL showModal) {
    nt_trim_callbacks_t cb;
    cb.hWnd       = g_hMainWnd;
    cb.silent     = g_bSilent;
    cb.title      = BOARD_SHORT_NAME;
    cb.winDir     = g_WinDir;
    cb.drvSysName = "nvme2k.sys";
    cb.logLine    = log_line;
    cb.setStatus  = set_status;
    cb.pumpMsgs   = pump_messages;
    return nt_trim_run(&cb, g_TrimDrive, g_TrimMib, showModal);
}

static BOOL ensure_dir(const char *path) {
    if (CreateDirectoryA(path, NULL)) return TRUE;
    return (GetLastError() == ERROR_ALREADY_EXISTS);
}

static BOOL write_file_bytes(const char *path, const unsigned char *data, DWORD size) {
    HANDLE h;
    DWORD written = 0;
    SetFileAttributesA(path, FILE_ATTRIBUTE_NORMAL);
    h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    if (size > 0 && (!WriteFile(h, data, size, &written, NULL) || written != size)) {
        CloseHandle(h);
        return FALSE;
    }
    CloseHandle(h);
    return TRUE;
}

static BOOL service_is_boot_start(const char *subkey) {
    HKEY hKey = NULL;
    DWORD val = 0xFFFFFFFFu, sz = sizeof(val), typ = 0;
    BOOL isBoot = FALSE;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, subkey, 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        if (RegQueryValueExA(hKey, "Start", NULL, &typ, (LPBYTE)&val, &sz) == ERROR_SUCCESS &&
            typ == REG_DWORD && val == 0u) {
            isBoot = TRUE;
        }
        RegCloseKey(hKey);
    }
    return isBoot;
}

static BOOL detect_usb_boot_mode(void) {
    return service_is_boot_start("SYSTEM\\CurrentControlSet\\Services\\xhci2k") ||
           service_is_boot_start("SYSTEM\\CurrentControlSet\\Services\\usbsto2k");
}

static BOOL replace_once_inf(DWORD *pLen, DWORD cap, const char *oldStr, const char *newStr) {
    DWORD len = *pLen;
    DWORD olen = (DWORD)s_len(oldStr);
    DWORD nlen = (DWORD)s_len(newStr);
    DWORD i;

    if (olen == 0 || len < olen || len - olen + nlen >= cap) {
        return FALSE;
    }
    for (i = 0; i + olen <= len; i++) {
        DWORD k;
        BOOL match = TRUE;
        for (k = 0; k < olen; k++) {
            if (g_InfBuf[i + k] != (unsigned char)oldStr[k]) {
                match = FALSE;
                break;
            }
        }
        if (match) {
            if (nlen > olen) {
                DWORD shift = nlen - olen;
                DWORD j;
                for (j = len + shift; j >= i + nlen; j--) {
                    g_InfBuf[j] = g_InfBuf[j - shift];
                    if (j == 0) break;
                }
            } else if (olen > nlen) {
                DWORD shift = olen - nlen;
                DWORD j;
                for (j = i + nlen; j <= len - shift; j++) {
                    g_InfBuf[j] = g_InfBuf[j + shift];
                }
            }
            for (k = 0; k < nlen; k++) {
                g_InfBuf[i + k] = (unsigned char)newStr[k];
            }
            *pLen = len - olen + nlen;
            g_InfBuf[*pLen] = '\0';
            return TRUE;
        }
    }
    return FALSE;
}

static void patch_xhci_takeover_inf(const char *path) {
    HANDLE h;
    DWORD rd = 0;
    BOOL changed = FALSE;

    h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    if (!ReadFile(h, g_InfBuf, sizeof(g_InfBuf) - 1, &rd, NULL)) {
        CloseHandle(h);
        return;
    }
    CloseHandle(h);
    g_InfBuf[rd] = '\0';

    if (replace_once_inf(&rd, sizeof(g_InfBuf),
                         "EnableXhciTakeover,0x00010001,0",
                         g_bUsbBootMode
                           ? "EnableXhciTakeover,0x00010001,1\r\nHKR,,BootUsbStorage,0x00010001,1"
                           : "EnableXhciTakeover,0x00010001,1")) {
        changed = TRUE;
    }
    if (g_bUsbBootMode) {
        if (replace_once_inf(&rd, sizeof(g_InfBuf), "StartType=3", "StartType=0")) {
            changed = TRUE;
        }
        if (replace_once_inf(&rd, sizeof(g_InfBuf),
                             "LoadOrderGroup=Base",
                             "LoadOrderGroup=Boot Bus Extender")) {
            changed = TRUE;
        }
    }
    if (changed) {
        write_file_bytes(path, g_InfBuf, rd);
        log_line(g_bUsbBootMode
                   ? "Preserved USB-boot settings (StartType=0, Takeover=1, BootUsbStorage=1) in xhci2k.inf"
                   : "Enabled EnableXhciTakeover=1 in staged xhci2k.inf");
    }
}

/* ---- Extraction & Installation ------------------------------------------ */

static BOOL extract_payload(const char *destDir, unsigned int groupMask, BOOL patchTakeover, BOOL bootOnly) {
    unsigned int i;
    BOOL ok = TRUE;
    ensure_dir(destDir);
    for (i = 0; i < PAYLOAD_COUNT; i++) {
        const PAYLOAD_ENTRY *e = &g_PayloadEntries[i];
        if ((e->group_mask & groupMask) == 0u) continue;
        if (bootOnly && !(e->flags & PAYLOAD_FLAG_BOOT_STORAGE)) continue;
        s_join_path(g_TmpPath, sizeof(g_TmpPath), destDir, e->name);
        if (!write_file_bytes(g_TmpPath, e->data, e->size)) {
            s_copy(g_LineBuf, sizeof(g_LineBuf), "ERROR: failed to write ");
            s_cat(g_LineBuf, sizeof(g_LineBuf), g_TmpPath);
            log_line(g_LineBuf);
            ok = FALSE;
            continue;
        }
        if ((patchTakeover || g_bUsbBootMode) && s_cmp_ci(e->name, "xhci2k.inf") == 0) {
            patch_xhci_takeover_inf(g_TmpPath);
        }
    }
    return ok;
}

static BOOL hwid_matches_inf(const char *devId, const char *entryHwid) {
    size_t elen = s_len(entryHwid);
    size_t dlen = s_len(devId);
    size_t i;
    if (dlen < elen) return FALSE;
    for (i = 0; i < elen; i++) {
        if (to_upper_ch(devId[i]) != to_upper_ch(entryHwid[i])) return FALSE;
    }
    return (dlen == elen || devId[elen] == '&' || devId[elen] == '\0');
}

static BOOL install_pass(unsigned int passMask, BOOL *pNeedReboot) {
    HDEVINFO hSet;
    SP_DEVINFO_DATA devData;
    DWORD idx;
    BOOL anyErr = FALSE;
    unsigned char hwidDone[HWID_COUNT];
    unsigned int hi;

    for (hi = 0; hi < HWID_COUNT; hi++) {
        hwidDone[hi] = 0;
    }

    hSet = SetupDiGetClassDevsA(NULL, NULL, NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (hSet == INVALID_HANDLE_VALUE) {
        log_line("ERROR: SetupDiGetClassDevsA failed");
        return FALSE;
    }

    for (idx = 0; ; idx++) {
        DWORD prop;
        BOOL matched = FALSE;
        devData.cbSize = sizeof(devData);
        if (!SetupDiEnumDeviceInfo(hSet, idx, &devData)) break;

        for (prop = 0; prop < 2 && !matched; prop++) {
            DWORD regType = 0, need = 0;
            DWORD propId = (prop == 0) ? SPDRP_HARDWAREID : SPDRP_COMPATIBLEIDS;
            const char *cur;

            g_IdBuf[0] = '\0'; g_IdBuf[1] = '\0';
            if (!SetupDiGetDeviceRegistryPropertyA(hSet, &devData, propId, &regType,
                                                   (PBYTE)g_IdBuf, sizeof(g_IdBuf) - 2, &need)) {
                continue;
            }
            for (cur = g_IdBuf; *cur && !matched; cur += s_len(cur) + 1) {
                unsigned int h;
                for (h = 0; h < HWID_COUNT; h++) {
                    const HWID_ENTRY *he = &g_HwidEntries[h];
                    BOOL reboot = FALSE;
                    if ((he->group_bit & passMask) == 0u) continue;
                    if (!hwid_matches_inf(cur, he->hwid)) continue;
                    if (g_bIsWinXP &&
                        (s_cmp_ci(he->hwid, "ACPI\\PNP0C0C") == 0 ||
                         s_cmp_ci(he->hwid, "ACPI\\PNP0C0E") == 0)) {
                        matched = TRUE;
                        break;
                    }
                    if (hwidDone[h]) {
                        matched = TRUE;
                        break;
                    }
                    hwidDone[h] = 1;

                    s_join_path(g_TmpPath, sizeof(g_TmpPath), g_StageDir, he->inf_name);
                    s_copy(g_LineBuf, sizeof(g_LineBuf), "Updating ");
                    s_cat(g_LineBuf, sizeof(g_LineBuf), he->hwid);
                    s_cat(g_LineBuf, sizeof(g_LineBuf), " -> ");
                    s_cat(g_LineBuf, sizeof(g_LineBuf), he->inf_name);
                    log_line(g_LineBuf);

                    if (UpdateDriverForPlugAndPlayDevicesA(g_hMainWnd, he->hwid, g_TmpPath,
                                                           INSTALLFLAG_FORCE, &reboot)) {
                        if (reboot) *pNeedReboot = TRUE;
                        log_line("  OK");
                    } else {
                        DWORD err = GetLastError();
                        char hexBuf[16];
                        u32_to_hex(err, hexBuf);
                        s_copy(g_LineBuf, sizeof(g_LineBuf), "  WARN: UpdateDriver error ");
                        s_cat(g_LineBuf, sizeof(g_LineBuf), hexBuf);
                        log_line(g_LineBuf);
                        if (err != 0xE000020Bu) { /* ERROR_NO_SUCH_DEVINST */
                            anyErr = TRUE;
                        }
                    }
                    matched = TRUE;
                    break;
                }
            }
        }
    }

    SetupDiDestroyDeviceInfoList(hSet);
    return !anyErr;
}

static void request_reboot_if_needed(BOOL needReboot) {
    HANDLE hTok = NULL;
    TOKEN_PRIVILEGES tkp;

    if (!needReboot || g_bNoReboot) return;
    if (!g_bSilent) {
        if (MessageBoxA(g_hMainWnd,
                        "Drivers installed. Restart Windows now to complete installation?",
                        BOARD_SHORT_NAME,
                        MB_YESNO | MB_ICONQUESTION) != IDYES) {
            return;
        }
    }
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hTok)) {
        LookupPrivilegeValueA(NULL, "SeShutdownPrivilege", &tkp.Privileges[0].Luid);
        tkp.PrivilegeCount = 1;
        tkp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        AdjustTokenPrivileges(hTok, FALSE, &tkp, 0, NULL, NULL);
        CloseHandle(hTok);
    }
    ExitWindowsEx(EWX_REBOOT, 0);
}

static BOOL reg_write_dword(HKEY root, const char *subkey, const char *valName, DWORD val) {
    HKEY hKey = NULL;
    LONG rc = RegCreateKeyExA(root, subkey, 0, NULL, REG_OPTION_NON_VOLATILE,
                              KEY_WRITE, NULL, &hKey, NULL);
    if (rc != ERROR_SUCCESS) return FALSE;
    rc = RegSetValueExA(hKey, valName, 0, REG_DWORD, (const BYTE *)&val, sizeof(val));
    RegCloseKey(hKey);
    return (rc == ERROR_SUCCESS);
}

static BOOL reg_write_str(HKEY root, const char *subkey, const char *valName,
                          DWORD regType, const char *str) {
    HKEY hKey = NULL;
    LONG rc = RegCreateKeyExA(root, subkey, 0, NULL, REG_OPTION_NON_VOLATILE,
                              KEY_WRITE, NULL, &hKey, NULL);
    if (rc != ERROR_SUCCESS) return FALSE;
    rc = RegSetValueExA(hKey, valName, 0, regType, (const BYTE *)str, (DWORD)(s_len(str) + 1));
    RegCloseKey(hKey);
    return (rc == ERROR_SUCCESS);
}

static BOOL file_matches_payload(const char *path, const unsigned char *data, DWORD size, BOOL *outExisted) {
    HANDLE h;
    DWORD diskSize, off = 0u;

    if (outExisted) *outExisted = FALSE;
    h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return FALSE;
    }
    if (outExisted) *outExisted = TRUE;
    diskSize = GetFileSize(h, NULL);
    if (diskSize != size) {
        CloseHandle(h);
        return FALSE;
    }
    while (off < size) {
        unsigned char chunk[4096];
        DWORD want = (size - off > sizeof(chunk)) ? (DWORD)sizeof(chunk) : (size - off);
        DWORD rd = 0u, k;
        if (!ReadFile(h, chunk, want, &rd, NULL) || rd != want) {
            CloseHandle(h);
            return FALSE;
        }
        for (k = 0u; k < want; k++) {
            if (chunk[k] != data[off + k]) {
                CloseHandle(h);
                return FALSE;
            }
        }
        off += want;
    }
    CloseHandle(h);
    return TRUE;
}

static BOOL deploy_staged_binary(const char *fileName, const char *dstSubDir) {
    char dstDir[MAX_PATH], dstPath[MAX_PATH], tmpNew[MAX_PATH];
    s_join_path(g_TmpPath, sizeof(g_TmpPath), g_StageDir, fileName);
    s_join_path(dstDir, sizeof(dstDir), g_WinDir, dstSubDir);
    s_join_path(dstPath, sizeof(dstPath), dstDir, fileName);
    SetFileAttributesA(dstPath, FILE_ATTRIBUTE_NORMAL);
    if (CopyFileA(g_TmpPath, dstPath, FALSE)) {
        s_copy(g_LineBuf, sizeof(g_LineBuf), "  Copied ");
        s_cat(g_LineBuf, sizeof(g_LineBuf), fileName);
        s_cat(g_LineBuf, sizeof(g_LineBuf), " -> ");
        s_cat(g_LineBuf, sizeof(g_LineBuf), dstSubDir);
        log_line(g_LineBuf);
        return TRUE;
    }
    /* If already loaded/locked in memory, queue atomic reboot replacement */
    s_copy(tmpNew, sizeof(tmpNew), dstPath);
    s_cat(tmpNew, sizeof(tmpNew), ".new");
    SetFileAttributesA(tmpNew, FILE_ATTRIBUTE_NORMAL);
    if (CopyFileA(g_TmpPath, tmpNew, FALSE) &&
        MoveFileExA(tmpNew, dstPath, MOVEFILE_DELAY_UNTIL_REBOOT | MOVEFILE_REPLACE_EXISTING)) {
        s_copy(g_LineBuf, sizeof(g_LineBuf), "  Queued reboot update for ");
        s_cat(g_LineBuf, sizeof(g_LineBuf), fileName);
        log_line(g_LineBuf);
        return TRUE;
    } else {
        char hexBuf[16];
        u32_to_hex(GetLastError(), hexBuf);
        s_copy(g_LineBuf, sizeof(g_LineBuf), "  ERROR: CopyFileA failed for ");
        s_cat(g_LineBuf, sizeof(g_LineBuf), fileName);
        s_cat(g_LineBuf, sizeof(g_LineBuf), " err=");
        s_cat(g_LineBuf, sizeof(g_LineBuf), hexBuf);
        log_line(g_LineBuf);
        return FALSE;
    }
}

static BOOL copy_sys_to_drivers(const char *fileName) {
    return deploy_staged_binary(fileName, "SYSTEM32\\DRIVERS");
}

static void sync_installed_driver_binaries(unsigned int groupMask, BOOL *pNeedReboot) {
    unsigned int i;
    for (i = 0u; i < PAYLOAD_COUNT; i++) {
        const PAYLOAD_ENTRY *e = &g_PayloadEntries[i];
        const char *dstSub = NULL;
        char dstDir[MAX_PATH], dstPath[MAX_PATH];
        BOOL existed = FALSE;

        if ((e->group_mask & groupMask) == 0u) continue;
        if (e->dest_kind == DEST_SYS_DRIVERS) {
            dstSub = "SYSTEM32\\DRIVERS";
        } else if (e->dest_kind == DEST_SYSTEM) {
            dstSub = "SYSTEM32";
        } else {
            continue;
        }
        s_join_path(dstDir, sizeof(dstDir), g_WinDir, dstSub);
        s_join_path(dstPath, sizeof(dstPath), dstDir, e->name);
        if (!file_matches_payload(dstPath, e->data, e->size, &existed) && existed) {
            if (deploy_staged_binary(e->name, dstSub) && pNeedReboot) {
                *pNeedReboot = TRUE;
            }
        }
    }
}

static void install_winsimd_service(BOOL *pNeedReboot) {
    static const char kSvcKey[] = "SYSTEM\\CurrentControlSet\\Services\\winsimd";
    unsigned int i;
    BOOL hasWinsimd = FALSE;

    for (i = 0; i < PAYLOAD_COUNT; i++) {
        if (s_cmp_ci(g_PayloadEntries[i].name, "winsimd2k.sys") == 0) {
            hasWinsimd = TRUE;
            break;
        }
    }
    if (!hasWinsimd) return;

    log_line("--- Installing CPU SIMD Enabler & Context Guard (winsimd2k.sys) ---");
    if (!copy_sys_to_drivers("winsimd2k.sys")) {
        return;
    }
    if (reg_write_dword(HKEY_LOCAL_MACHINE, kSvcKey, "Type", 1u) &&
        reg_write_dword(HKEY_LOCAL_MACHINE, kSvcKey, "Start", 1u) &&
        reg_write_dword(HKEY_LOCAL_MACHINE, kSvcKey, "ErrorControl", 1u) &&
        reg_write_str(HKEY_LOCAL_MACHINE, kSvcKey, "Group", REG_SZ, "Base") &&
        reg_write_str(HKEY_LOCAL_MACHINE, kSvcKey, "ImagePath", REG_EXPAND_SZ,
                      "system32\\drivers\\winsimd2k.sys")) {
        if (pNeedReboot) *pNeedReboot = TRUE;
        log_line("  OK: Services\\winsimd (Start=1, Base); winsinfo.exe staged");
    } else {
        log_line("  WARN: failed registering Services\\winsimd");
    }
}

static BOOL register_safeboot_storage(void) {
    BOOL ok = TRUE;
    unsigned int i;
    for (i = 0; i < BOOT_SVC_COUNT; i++) {
        const BOOT_SERVICE_ENTRY *svc = &g_BootServices[i];
        s_copy(g_KeyBuf, sizeof(g_KeyBuf), "SYSTEM\\CurrentControlSet\\Control\\SafeBoot\\Minimal\\");
        s_cat(g_KeyBuf, sizeof(g_KeyBuf), svc->sys_file);
        if (!reg_write_str(HKEY_LOCAL_MACHINE, g_KeyBuf, NULL, REG_SZ, "Driver")) {
            ok = FALSE;
        }
        s_copy(g_KeyBuf, sizeof(g_KeyBuf), "SYSTEM\\CurrentControlSet\\Control\\SafeBoot\\Network\\");
        s_cat(g_KeyBuf, sizeof(g_KeyBuf), svc->sys_file);
        if (!reg_write_str(HKEY_LOCAL_MACHINE, g_KeyBuf, NULL, REG_SZ, "Driver")) {
            ok = FALSE;
        }
    }
    log_line(ok ? "  OK: SafeBoot\\Minimal + Network entries registered for boot storage drivers"
                : "  WARN: failed writing one or more SafeBoot entries for storage drivers");
    return ok;
}

static BOOL prepare_boot_storage(void) {
    BOOL ok = TRUE;
    unsigned int i;

    set_status("Preparing boot-start storage drivers...");
    log_line("--- Preparing boot-start storage drivers ---");

    for (i = 0; i < BOOT_SVC_COUNT; i++) {
        const BOOT_SERVICE_ENTRY *svc = &g_BootServices[i];
        BOOL svcOk;

        if (!copy_sys_to_drivers(svc->sys_file)) {
            ok = FALSE;
        }

        s_copy(g_KeyBuf, sizeof(g_KeyBuf), "SYSTEM\\CurrentControlSet\\Services\\");
        s_cat(g_KeyBuf, sizeof(g_KeyBuf), svc->service_name);
        s_copy(g_ImgPathBuf, sizeof(g_ImgPathBuf), "system32\\drivers\\");
        s_cat(g_ImgPathBuf, sizeof(g_ImgPathBuf), svc->sys_file);

        svcOk = reg_write_dword(HKEY_LOCAL_MACHINE, g_KeyBuf, "Type", 1u) &&
                reg_write_dword(HKEY_LOCAL_MACHINE, g_KeyBuf, "Start", 0u) &&
                reg_write_dword(HKEY_LOCAL_MACHINE, g_KeyBuf, "ErrorControl", 1u) &&
                reg_write_str(HKEY_LOCAL_MACHINE, g_KeyBuf, "Group", REG_SZ, svc->load_group) &&
                reg_write_str(HKEY_LOCAL_MACHINE, g_KeyBuf, "ImagePath", REG_EXPAND_SZ, g_ImgPathBuf);

        if (svcOk) {
            if (svc->kind == BOOT_SVC_KIND_SCSI_PNP) {
                s_copy(g_SubKeyBuf, sizeof(g_SubKeyBuf), g_KeyBuf);
                s_cat(g_SubKeyBuf, sizeof(g_SubKeyBuf), "\\Parameters\\PnpInterface");
                svcOk = reg_write_dword(HKEY_LOCAL_MACHINE, g_SubKeyBuf, "5", 1u);
            } else if (svc->kind == BOOT_SVC_KIND_XHCI_BOOT) {
                s_copy(g_SubKeyBuf, sizeof(g_SubKeyBuf), g_KeyBuf);
                s_cat(g_SubKeyBuf, sizeof(g_SubKeyBuf), "\\Parameters");
                svcOk = reg_write_dword(HKEY_LOCAL_MACHINE, g_SubKeyBuf, "EnableXhciTakeover", 1u) &&
                        reg_write_dword(HKEY_LOCAL_MACHINE, g_SubKeyBuf, "BootUsbStorage", 1u);
            } else if (svc->kind == BOOT_SVC_KIND_USBSTO_BOOT) {
                s_copy(g_SubKeyBuf, sizeof(g_SubKeyBuf), g_KeyBuf);
                s_cat(g_SubKeyBuf, sizeof(g_SubKeyBuf), "\\Parameters");
                svcOk = reg_write_dword(HKEY_LOCAL_MACHINE, g_SubKeyBuf, "BootFixedDisk", 1u);
            }
        }

        if (svcOk) {
            s_copy(g_LineBuf, sizeof(g_LineBuf), "  OK: Services\\");
            s_cat(g_LineBuf, sizeof(g_LineBuf), svc->service_name);
            s_cat(g_LineBuf, sizeof(g_LineBuf), " (Start=0, ");
            s_cat(g_LineBuf, sizeof(g_LineBuf), svc->load_group);
            s_cat(g_LineBuf, sizeof(g_LineBuf), ")");
            log_line(g_LineBuf);
        } else {
            s_copy(g_LineBuf, sizeof(g_LineBuf), "  ERROR: failed writing Services\\");
            s_cat(g_LineBuf, sizeof(g_LineBuf), svc->service_name);
            log_line(g_LineBuf);
            ok = FALSE;
        }
    }

    for (i = 0; i < CRITICAL_DB_COUNT; i++) {
        const CRITICAL_DB_ENTRY *ce = &g_CriticalDbEntries[i];
        s_copy(g_KeyBuf, sizeof(g_KeyBuf), "SYSTEM\\CurrentControlSet\\Control\\CriticalDeviceDatabase\\");
        s_cat(g_KeyBuf, sizeof(g_KeyBuf), ce->cddb_key);
        if (reg_write_str(HKEY_LOCAL_MACHINE, g_KeyBuf, "Service", REG_SZ, ce->service_name) &&
            reg_write_str(HKEY_LOCAL_MACHINE, g_KeyBuf, "ClassGUID", REG_SZ, ce->class_guid)) {
            s_copy(g_LineBuf, sizeof(g_LineBuf), "  OK: CriticalDeviceDatabase\\");
            s_cat(g_LineBuf, sizeof(g_LineBuf), ce->cddb_key);
            s_cat(g_LineBuf, sizeof(g_LineBuf), " -> ");
            s_cat(g_LineBuf, sizeof(g_LineBuf), ce->service_name);
            log_line(g_LineBuf);
        } else {
            s_copy(g_LineBuf, sizeof(g_LineBuf), "  ERROR: failed writing CDDB entry for ");
            s_cat(g_LineBuf, sizeof(g_LineBuf), ce->cddb_key);
            log_line(g_LineBuf);
            ok = FALSE;
        }
    }

    if (!register_safeboot_storage()) {
        ok = FALSE;
    }

    log_line(ok ? "--- Boot-start prep complete: safe to shut down and boot on " BOARD_NAME " ---"
                : "--- WARNING: one or more boot-start prep steps failed ---");
    return ok;
}

static BOOL run_install(unsigned int groupMask, BOOL xhciTakeover, BOOL prepareBoot) {
    unsigned int i;
    BOOL needReboot = FALSE;
    unsigned int stageMask = groupMask;

    if (prepareBoot) {
        g_bUsbBootMode = TRUE;
        xhciTakeover = TRUE;
        stageMask = (GRP_USB | GRP_EMMC);
    }

    set_status(prepareBoot ? "Staging boot-storage drivers..." : "Staging files...");
    log_line(BOARD_BANNER);
#ifdef WINXP64
    log_line("Detected OS: Windows XP Professional x64 Edition (NT 5.2 AMD64)");
#else
    log_line(g_bIsWinXP ? "Detected OS: Windows XP (32-bit)" : "Detected OS: Windows 2000");
#endif
    s_copy(g_LineBuf, sizeof(g_LineBuf), "Staging directory: ");
    s_cat(g_LineBuf, sizeof(g_LineBuf), g_StageDir);
    log_line(g_LineBuf);

    if (!extract_payload(g_StageDir, stageMask, xhciTakeover, prepareBoot)) {
        log_line("WARNING: one or more files failed to stage.");
    }

    set_status(prepareBoot ? "Registering boot-storage OEM INFs..." : "Registering OEM INFs...");
    for (i = 0; i < PAYLOAD_COUNT; i++) {
        const PAYLOAD_ENTRY *e = &g_PayloadEntries[i];
        if (e->dest_kind != DEST_INF || (e->group_mask & stageMask) == 0u) continue;
        if (prepareBoot && !(e->flags & PAYLOAD_FLAG_BOOT_STORAGE)) continue;
        s_join_path(g_TmpPath, sizeof(g_TmpPath), g_StageDir, e->name);
        if (SetupCopyOEMInfA(g_TmpPath, g_StageDir, SPOST_PATH, 0, NULL, 0, NULL, NULL)) {
            s_copy(g_LineBuf, sizeof(g_LineBuf), "Registered INF: ");
            s_cat(g_LineBuf, sizeof(g_LineBuf), e->name);
            log_line(g_LineBuf);
        } else {
            char hexBuf[16];
            u32_to_hex(GetLastError(), hexBuf);
            s_copy(g_LineBuf, sizeof(g_LineBuf), "WARN: SetupCopyOEMInfA failed for ");
            s_cat(g_LineBuf, sizeof(g_LineBuf), e->name);
            s_cat(g_LineBuf, sizeof(g_LineBuf), " err=");
            s_cat(g_LineBuf, sizeof(g_LineBuf), hexBuf);
            log_line(g_LineBuf);
        }
    }

    if (prepareBoot) {
        prepare_boot_storage();
        set_status("Boot prep complete. Shut down VM and boot on " BOARD_NAME ".");
        log_line("=== Boot-only prep complete (run installer again on " BOARD_NAME " desktop) ===");
        return TRUE;
    } else if (g_bUsbBootMode) {
        register_safeboot_storage();
    }

    /* Pass 1: Chipset, CPU SIMD & PCIe Root Ports (so secondary PCI buses enumerate first) */
    if (groupMask & GRP_CHIPSET) {
        set_status("Installing chipset, CPU SIMD & PCIe bridges...");
        install_winsimd_service(&needReboot);
        install_pass(GRP_CHIPSET, &needReboot);
    }

    /* Pass 2: All remaining selected groups */
    if (groupMask & (GRP_ALL & ~GRP_CHIPSET)) {
        set_status("Installing device drivers...");
        install_pass(groupMask & (GRP_ALL & ~GRP_CHIPSET), &needReboot);
    }

    /* Ensure any already-installed versionless (.sys/.dll) binaries that SetupAPI
     * skipped due to unchanged DriverVer / 0.0.0.0 file version are updated on disk
     * and trigger a reboot prompt so the new driver actually loads into RAM. */
    sync_installed_driver_binaries(groupMask, &needReboot);

    set_status(needReboot ? "Done. Reboot required." : "Done.");
    log_line("=== Installation complete ===");
    request_reboot_if_needed(needReboot);
    return TRUE;
}

/* ---- GUI & Entry Point -------------------------------------------------- */

static unsigned int read_gui_group_mask(HWND hWnd) {
    unsigned int mask = 0;
    int i;
    for (i = 0; i < NUM_GROUPS; i++) {
        if (SendDlgItemMessageA(hWnd, ID_CHK_BASE + i, BM_GETCHECK, 0, 0) == BST_CHECKED) {
            mask |= (1u << i);
        }
    }
    return mask;
}

static void sync_prepare_boot_ui(HWND hWnd, BOOL prep) {
    int i;
    for (i = 0; i < NUM_GROUPS; i++) {
        HWND chk = GetDlgItem(hWnd, ID_CHK_BASE + i);
        unsigned int bit = (1u << i);
        BOOL checked = prep
            ? ((bit == GRP_EMMC || bit == GRP_USB) ? TRUE : FALSE)
            : (!(g_bNoIgfx && bit == GRP_DISPLAY));
        SendMessageA(chk, BM_SETCHECK, checked ? BST_CHECKED : BST_UNCHECKED, 0);
        EnableWindow(chk, !prep);
    }
    {
        HWND chkT = GetDlgItem(hWnd, ID_CHK_XHCI_TAKEOVER);
        SendMessageA(chkT, BM_SETCHECK, (prep || g_bXhciTakeover) ? BST_CHECKED : BST_UNCHECKED, 0);
        EnableWindow(chkT, !prep);
    }
    SetWindowTextA(GetDlgItem(hWnd, ID_BTN_INSTALL), prep ? "Prepare Boot" : "Install");
    set_status(prep ? BOARD_PREP_STATUS : "Ready.");
}

static LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE: {
        int i, y = 14;
        for (i = 0; i < NUM_GROUPS; i++) {
            CreateWindowA("BUTTON", g_GroupLabels[i],
                          WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                          16, y, 540, 20, hWnd, (HMENU)(UINT_PTR)(ID_CHK_BASE + i),
                          NULL, NULL);
            y += 22;
        }
        {
            CreateWindowA("BUTTON",
                          BOARD_XHCI_LABEL,
                          WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                          16, y + 4, 540, 20, hWnd, (HMENU)(UINT_PTR)ID_CHK_XHCI_TAKEOVER,
                          NULL, NULL);
            y += 24;
        }
        {
            HWND chkP = CreateWindowA("BUTTON",
                                      BOARD_PREP_LABEL,
                                      WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                      16, y + 2, 540, 20, hWnd, (HMENU)(UINT_PTR)ID_CHK_PREPARE_BOOT,
                                      NULL, NULL);
            if (g_bPrepareBoot) {
                SendMessageA(chkP, BM_SETCHECK, BST_CHECKED, 0);
            }
            y += 28;
        }
        g_hLblStatus = CreateWindowA("STATIC", "Ready.", WS_CHILD | WS_VISIBLE,
                                     16, y, 540, 18, hWnd, (HMENU)(UINT_PTR)ID_LBL_STATUS, NULL, NULL);
        y += 22;
        g_hEditLog = CreateWindowA("EDIT", "",
                                   WS_CHILD | WS_VISIBLE | WS_BORDER | WS_VSCROLL |
                                   ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
                                   16, y, 540, 150, hWnd, (HMENU)(UINT_PTR)ID_EDIT_LOG, NULL, NULL);
        y += 160;
        CreateWindowA("BUTTON", "Install", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                      160, y, 104, 26, hWnd, (HMENU)(UINT_PTR)ID_BTN_INSTALL, NULL, NULL);
        CreateWindowA("BUTTON", "&TRIM SSD", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                      272, y, 92, 26, hWnd, (HMENU)(UINT_PTR)ID_BTN_TRIM, NULL, NULL);
        CreateWindowA("BUTTON", "Extract...", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                      372, y, 88, 26, hWnd, (HMENU)(UINT_PTR)ID_BTN_EXTRACT, NULL, NULL);
        CreateWindowA("BUTTON", "Close", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                      468, y, 88, 26, hWnd, (HMENU)(UINT_PTR)ID_BTN_CLOSE, NULL, NULL);
        sync_prepare_boot_ui(hWnd, g_bPrepareBoot);
        return 0;
    }

    case WM_COMMAND: {
        WORD id = LOWORD(wParam);
        if (g_bBusy) return 0;
        if (id == ID_CHK_PREPARE_BOOT) {
            BOOL prep = (SendDlgItemMessageA(hWnd, ID_CHK_PREPARE_BOOT, BM_GETCHECK, 0, 0) == BST_CHECKED);
            sync_prepare_boot_ui(hWnd, prep);
            return 0;
        }
        if (id == ID_BTN_INSTALL) {
            unsigned int mask = read_gui_group_mask(hWnd);
            BOOL take = (SendDlgItemMessageA(hWnd, ID_CHK_XHCI_TAKEOVER, BM_GETCHECK, 0, 0) == BST_CHECKED);
            BOOL prep = (SendDlgItemMessageA(hWnd, ID_CHK_PREPARE_BOOT, BM_GETCHECK, 0, 0) == BST_CHECKED);
            if (mask == 0 && !prep) {
                MessageBoxA(hWnd, "Select at least one driver group.", BOARD_SHORT_NAME, MB_ICONWARNING);
                return 0;
            }
            g_bBusy = TRUE;
            EnableWindow(GetDlgItem(hWnd, ID_BTN_INSTALL), FALSE);
            EnableWindow(GetDlgItem(hWnd, ID_BTN_TRIM), FALSE);
            run_install(mask, take, prep);
            EnableWindow(GetDlgItem(hWnd, ID_BTN_INSTALL), TRUE);
            EnableWindow(GetDlgItem(hWnd, ID_BTN_TRIM), TRUE);
            g_bBusy = FALSE;
            return 0;
        }
        if (id == ID_BTN_TRIM) {
            g_bBusy = TRUE;
            EnableWindow(GetDlgItem(hWnd, ID_BTN_INSTALL), FALSE);
            EnableWindow(GetDlgItem(hWnd, ID_BTN_TRIM), FALSE);
            (void)run_nvme_trim(TRUE);
            EnableWindow(GetDlgItem(hWnd, ID_BTN_INSTALL), TRUE);
            EnableWindow(GetDlgItem(hWnd, ID_BTN_TRIM), TRUE);
            g_bBusy = FALSE;
            return 0;
        }
        if (id == ID_BTN_EXTRACT) {
            char dir[MAX_PATH];
            s_join_path(dir, sizeof(dir), g_StageDir, "EXTRACTED");
            if (extract_payload(dir, read_gui_group_mask(hWnd), FALSE, FALSE)) {
                s_copy(g_LineBuf, sizeof(g_LineBuf), "Extracted files to ");
                s_cat(g_LineBuf, sizeof(g_LineBuf), dir);
                log_line(g_LineBuf);
                set_status("Extraction complete.");
            }
            return 0;
        }
        if (id == ID_BTN_CLOSE) {
            DestroyWindow(hWnd);
            return 0;
        }
        break;
    }

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hWnd, msg, wParam, lParam);
}

static void parse_cmdline(const char *cmd) {
    const char *p = cli_skip_argv0(cmd);
    char tok[MAX_PATH];
    BOOL expectExtractDir = FALSE;

    while (cli_next_token(&p, tok, sizeof(tok))) {
        const char *val = NULL;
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
        } else if (cli_match_switch(tok, "PREPAREBOOT")) {
            g_bPrepareBoot = TRUE;
            g_bXhciTakeover = TRUE;
            expectExtractDir = FALSE;
        } else if (nt_trim_parse_switch(tok, &g_bRunTrim, &g_TrimDrive, &g_TrimMib)) {
            expectExtractDir = FALSE;
        } else if (cli_match_switch_val(tok, "EXTRACT", &val) ||
                   cli_match_switch_val(tok, "UNPACK", &val)) {
            if (val && val[0]) {
                s_copy(g_ExtractArg, sizeof(g_ExtractArg), val);
                expectExtractDir = FALSE;
            } else {
                expectExtractDir = TRUE;
            }
        } else if (cli_match_switch(tok, "EXTRACT") || cli_match_switch(tok, "UNPACK")) {
            expectExtractDir = TRUE;
        } else if (cli_match_switch(tok, "?") ||
                   cli_match_switch(tok, "H") ||
                   cli_match_switch(tok, "HELP")) {
            MessageBoxA(NULL,
                        BOARD_EXE_NAME " - " BOARD_TITLE "\n\n"
                        "/S, /SILENT            Unattended install\n"
                        "/NOREBOOT              Skip reboot prompt\n"
                        "/NOIGFX                Skip Display driver (igfx2k.sys + igfx2kd.dll)\n"
                        "/XHCITAKEOVER          " BOARD_XHCI_HELP "\n"
                        "/PREPAREBOOT           " BOARD_PREP_HELP "\n"
                        "/TRIM[:<ALL|Drv:|MiB>] Deallocate unused NTFS/FAT16/FAT32 NVMe blocks (0 bulk writes)\n"
                        "/EXTRACT:<dir>         Extract embedded drivers & INFs only\n"
                        "/?, /H, /HELP          Show this help (all switches are case-insensitive)",
                        "Usage", MB_ICONINFORMATION);
            ExitProcess(0);
        } else if (expectExtractDir && cli_strip_switch_prefix(tok) == NULL && g_ExtractArg[0] == '\0') {
            s_copy(g_ExtractArg, sizeof(g_ExtractArg), tok);
            expectExtractDir = FALSE;
        }
    }
}

void __stdcall WinMainCRTStartup(void) {
    OSVERSIONINFOA osv;
    WNDCLASSA wc;
    MSG msg;
    char logPath[MAX_PATH];

    parse_cmdline(GetCommandLineA());
    if (g_ExtractArg[0]) {
        BOOL ok = extract_payload(g_ExtractArg, GRP_ALL, g_bXhciTakeover, FALSE);
        ExitProcess(ok ? 0 : 1);
    }

    osv.dwOSVersionInfoSize = sizeof(osv);
#ifdef WINXP64
    if (!GetVersionExA(&osv) || osv.dwPlatformId != VER_PLATFORM_WIN32_NT ||
        !(osv.dwMajorVersion > 5 || (osv.dwMajorVersion == 5 && osv.dwMinorVersion >= 2))) {
        if (!g_bSilent) {
            MessageBoxA(NULL,
                        "This installer (" BOARD_EXE_NAME ") is for Windows XP Professional x64 Edition (NT 5.2+ AMD64).\n\n"
                        "On 32-bit Windows 2000 / XP, run " BOARD_WIN2K_EXE_NAME ".\n"
                        "On Windows NT 4.0, run " BOARD_NT4_EXE_NAME ".\n"
                        "On Windows 98 / 98SE / Me, run " BOARD_WIN98_EXE_NAME ".",
                        BOARD_SHORT_NAME, MB_ICONERROR);
        }
        ExitProcess(1);
    }
    g_bIsWinXP = TRUE;
#else
    if (!GetVersionExA(&osv) || osv.dwPlatformId != VER_PLATFORM_WIN32_NT || osv.dwMajorVersion < 5) {
        if (!g_bSilent) {
            MessageBoxA(NULL,
                        "This installer (" BOARD_EXE_NAME ") is for Windows 2000 SP4 / Windows XP (32-bit, NT 5.0+).\n\n"
                        "On Windows NT 4.0, please run " BOARD_NT4_EXE_NAME " instead.\n"
                        "On Windows 98 / 98SE / Me, please run " BOARD_WIN98_EXE_NAME " instead.",
                        BOARD_SHORT_NAME, MB_ICONERROR);
        }
        ExitProcess(1);
    }
    {
        typedef BOOL (WINAPI *PFN_ISWOW64PROCESS)(HANDLE, PBOOL);
        HMODULE hK32 = GetModuleHandleA("kernel32.dll");
        PFN_ISWOW64PROCESS pIsWow64 = hK32
            ? (PFN_ISWOW64PROCESS)(void *)GetProcAddress(hK32, "IsWow64Process")
            : NULL;
        BOOL isWow64 = FALSE;
        if (pIsWow64 && pIsWow64(GetCurrentProcess(), &isWow64) && isWow64) {
            if (!g_bSilent) {
                MessageBoxA(NULL,
                            "This installer (" BOARD_EXE_NAME ") is for 32-bit Windows 2000 / XP only.\n\n"
                            "You are running 64-bit Windows XP x64 Edition. Please run " BOARD_WINXP64_EXE_NAME " instead.",
                            BOARD_SHORT_NAME, MB_ICONERROR);
            }
            ExitProcess(1);
        }
    }
    if (osv.dwMajorVersion > 5 || (osv.dwMajorVersion == 5 && osv.dwMinorVersion >= 1)) {
        g_bIsWinXP = TRUE;
    }
#endif

    if (detect_usb_boot_mode()) {
        g_bUsbBootMode = TRUE;
        g_bXhciTakeover = TRUE;
    }

    GetWindowsDirectoryA(g_WinDir, sizeof(g_WinDir));
    s_join_path(g_StageDir, sizeof(g_StageDir), g_WinDir, BOARD_STAGE_DIR);
    ensure_dir(g_StageDir);

    s_join_path(logPath, sizeof(logPath), g_StageDir, "INSTALL.LOG");
    g_hLogFile = CreateFileA(logPath, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);

    if (g_bRunTrim) {
        BOOL ok = run_nvme_trim(!g_bSilent);
        if (g_hLogFile != INVALID_HANDLE_VALUE) CloseHandle(g_hLogFile);
        ExitProcess(ok ? 0u : 1u);
    }

    if (g_bSilent) {
        unsigned int mask = GRP_ALL;
        if (g_bNoIgfx) mask &= ~GRP_DISPLAY;
        run_install(mask, g_bXhciTakeover, g_bPrepareBoot);
        if (g_hLogFile != INVALID_HANDLE_VALUE) CloseHandle(g_hLogFile);
        ExitProcess(0);
    }

    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = BOARD_CLASS_NAME;
    RegisterClassA(&wc);

    g_hMainWnd = CreateWindowA(BOARD_CLASS_NAME,
                               BOARD_TITLE,
                               WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                               CW_USEDEFAULT, CW_USEDEFAULT, 582, 460,
                               NULL, NULL, wc.hInstance, NULL);
    ShowWindow(g_hMainWnd, SW_SHOW);
    UpdateWindow(g_hMainWnd);

    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    if (g_hLogFile != INVALID_HANDLE_VALUE) CloseHandle(g_hLogFile);
    ExitProcess(0);
}
