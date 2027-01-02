/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * cli_parse.h - Freestanding ASCII Case-Insensitive CLI Switch Parser
 *
 * Shared by inst_universal.c, inst98.c, inst2k.c, and instnt4.c.
 * Zero Win32/CRT imports (host-testable under GCC/Clang + ASan/UBSan).
 *
 * Features:
 *   - 100% ASCII case-insensitive switch matching (/s, /S, -silent, --SILENT)
 *   - Accepts '/', '-', and '--' switch prefixes interchangeably
 *   - Accepts both ':' and '=' value separators (/extract:C:\d, --extract=C:\d)
 *   - Handles DOS COMMAND.COM / CMD.EXE unspaced switches attached to argv[0]
 *     (e.g. "x2l/nvmeprof", "x2l.exe/s", "\"C:\\My Dir\\x2l.exe\"/nvmeprof")
 *     and chained unspaced switches ("/s/noreboot") without breaking Unix or
 *     forward-slash paths ("./x2l.exe /s", "/tmp/x2l.exe /s", "/extract:C:/d")
 */
#ifndef REBIOS_INSTALLER_CLI_PARSE_H
#define REBIOS_INSTALLER_CLI_PARSE_H

#include <stddef.h>

static inline char cli_to_upper(char c) {
    if (c >= 'a' && c <= 'z') return (char)(c - ('a' - 'A'));
    return c;
}

static inline int cli_icmp(const char *a, const char *b) {
    if (!a) a = "";
    if (!b) b = "";
    while (*a && *b) {
        char ca = cli_to_upper(*a++);
        char cb = cli_to_upper(*b++);
        if (ca != cb) return (int)(unsigned char)ca - (int)(unsigned char)cb;
    }
    return (int)(unsigned char)cli_to_upper(*a) - (int)(unsigned char)cli_to_upper(*b);
}

static inline int cli_range_has_exe_or_bslash(const char *s, const char *end) {
    const char *p;
    for (p = s; p < end; p++) {
        if (*p == '\\') return 1;
        if (*p == '.' && (end - p) >= 4) {
            char c1 = cli_to_upper(p[1]);
            char c2 = cli_to_upper(p[2]);
            char c3 = cli_to_upper(p[3]);
            if (((c1 == 'E' && c2 == 'X' && c3 == 'E') ||
                 (c1 == 'C' && c2 == 'O' && c3 == 'M')) &&
                (p + 4 == end || p[4] == '/' || p[4] == '\\' ||
                 p[4] == ' ' || p[4] == '\t' || p[4] == '"')) {
                return 1;
            }
        }
    }
    return 0;
}

/*
 * Advance past argv[0] in a raw Win32 GetCommandLineA() string, stopping at
 * whitespace OR an unspaced DOS switch slash (e.g. "x2l/nvmeprof" or
 * "C:\\dir\\x2l.exe/s" or "\"C:\\My Dir\\x2l.exe\"/s").
 */
static inline const char *cli_skip_argv0(const char *cmdLine) {
    const char *p = cmdLine ? cmdLine : "";
    const char *start;
    const char *wordEnd;

    while (*p == ' ' || *p == '\t') p++;
    if (*p == '"') {
        p++;
        while (*p && *p != '"') p++;
        if (*p == '"') p++;
    } else {
        start = p;
        wordEnd = p;
        while (*wordEnd && *wordEnd != ' ' && *wordEnd != '\t') wordEnd++;

        while (*p && *p != ' ' && *p != '\t') {
            if (*p == '/' && p > start) {
                /* If .exe/.com already appeared before this '/', this '/' is
                 * definitely an unspaced DOS switch (e.g. x2l.exe/nvmeprof). */
                if (cli_range_has_exe_or_bslash(start, p) &&
                    !cli_range_has_exe_or_bslash(p + 1, wordEnd)) {
                    break;
                }
                /* If argv[0] did not start with Unix '/' or './', and nothing
                 * after this '/' looks like an executable path, treat as DOS
                 * switch (e.g. COMMAND.COM "x2l/nvmeprof"). */
                if (start[0] != '/' &&
                    !(start[0] == '.' && p == start + 1) &&
                    !cli_range_has_exe_or_bslash(p + 1, wordEnd)) {
                    break;
                }
            }
            p++;
        }
    }
    while (*p == ' ' || *p == '\t') p++;
    return p;
}

/*
 * Extract the next argument token from *ioCursor (which MUST already point
 * past argv[0] via cli_skip_argv0). Strips surrounding quotes and splits
 * chained unspaced DOS switches like "/s/noreboot" while preserving paths in
 * "/extract:C:/dir/sub". Returns 1 if a token was read, 0 at end of line.
 */
static inline int cli_next_token(const char **ioCursor, char *outTok, size_t cap) {
    const char *p;
    size_t len = 0u;
    int inQuotes = 0;
    int sawSep = 0;

    if (!ioCursor || !*ioCursor || !outTok || cap == 0u) return 0;
    p = *ioCursor;
    while (*p == ' ' || *p == '\t') p++;
    if (!*p) {
        outTok[0] = '\0';
        *ioCursor = p;
        return 0;
    }

    while (*p) {
        if (*p == '"') {
            inQuotes = !inQuotes;
            p++;
            continue;
        }
        if (!inQuotes) {
            if (*p == ' ' || *p == '\t') {
                break;
            }
            /* Split chained DOS switches like "/s/noreboot" when no ':' or '='
             * value separator has been seen in the current '/' switch token. */
            if (*p == '/' && len > 0u && outTok[0] == '/' && !sawSep) {
                break;
            }
            if (*p == ':' || *p == '=') {
                sawSep = 1;
            }
        }
        if (len + 1u < cap) {
            outTok[len++] = *p;
        }
        p++;
    }
    outTok[len] = '\0';
    *ioCursor = p;
    return 1;
}

static inline const char *cli_strip_switch_prefix(const char *tok) {
    if (!tok) return NULL;
    if (tok[0] == '-' && tok[1] == '-') return tok + 2;
    if (tok[0] == '/' || tok[0] == '-') return tok + 1;
    return NULL;
}

/* Case-insensitively match a boolean switch (/name, -name, --name). */
static inline int cli_match_switch(const char *tok, const char *name) {
    const char *body = cli_strip_switch_prefix(tok);
    if (!body || !body[0] || !name) return 0;
    return (cli_icmp(body, name) == 0) ? 1 : 0;
}

/* Case-insensitively match a key:val or key=val switch (/name:val, --name=val). */
static inline int cli_match_switch_val(const char *tok, const char *name, const char **outVal) {
    const char *body = cli_strip_switch_prefix(tok);
    size_t i = 0u;
    if (!body || !name) return 0;
    while (name[i]) {
        if (cli_to_upper(body[i]) != cli_to_upper(name[i])) return 0;
        i++;
    }
    if (body[i] != ':' && body[i] != '=') return 0;
    if (outVal) *outVal = body + i + 1u;
    return 1;
}

#endif /* REBIOS_INSTALLER_CLI_PARSE_H */
