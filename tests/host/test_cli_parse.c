/* SPDX-License-Identifier: GPL-2.0-only */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../../installer/cli_parse.h"

static void test_case_insensitivity(void) {
    assert(cli_match_switch("/nvmeprof", "NVMEPROF") == 1);
    assert(cli_match_switch("/NVMEPROF", "NVMEPROF") == 1);
    assert(cli_match_switch("/NvMePrOf", "NVMEPROF") == 1);
    assert(cli_match_switch("-nvmeprof", "NVMEPROF") == 1);
    assert(cli_match_switch("--nvmeprof", "NVMEPROF") == 1);
    assert(cli_match_switch("--NVMEPROF", "NVMEPROF") == 1);
    assert(cli_match_switch("/s", "S") == 1);
    assert(cli_match_switch("/S", "S") == 1);
    assert(cli_match_switch("-silent", "SILENT") == 1);
    assert(cli_match_switch("--SiLeNt", "SILENT") == 1);
    assert(cli_match_switch("/prepareboot", "PREPAREBOOT") == 1);
    assert(cli_match_switch("-PrepareBoot", "PREPAREBOOT") == 1);
    assert(cli_match_switch("/noigfx", "NOIGFX") == 1);
    assert(cli_match_switch("/xhcitakeover", "XHCITAKEOVER") == 1);
    assert(cli_match_switch("/noramlimit", "NORAMLIMIT") == 1);
    assert(cli_match_switch("/reinstall", "REINSTALL") == 1);
    assert(cli_match_switch("/noreboot", "NOREBOOT") == 1);
    assert(cli_match_switch("/?", "?") == 1);
    assert(cli_match_switch("/h", "H") == 1);
    assert(cli_match_switch("/help", "HELP") == 1);
    assert(cli_match_switch("--help", "HELP") == 1);
    assert(cli_match_switch("nvmeprof", "NVMEPROF") == 0);
}

static void test_argv0_and_dos_unspaced_switches(void) {
    const char *p;
    char tok[256];

    /* Unspaced COMMAND.COM syntax: x2l/nvmeprof and x2l.exe/nvmeprof */
    p = cli_skip_argv0("x2l/nvmeprof");
    assert(strcmp(p, "/nvmeprof") == 0);
    assert(cli_next_token(&p, tok, sizeof(tok)) == 1);
    assert(cli_match_switch(tok, "NVMEPROF") == 1);
    assert(cli_next_token(&p, tok, sizeof(tok)) == 0);

    p = cli_skip_argv0("C:\\TEMP\\X2L.EXE/nvmeprof");
    assert(strcmp(p, "/nvmeprof") == 0);

    p = cli_skip_argv0("\"C:\\My Files\\x2l.exe\"/NvMePrOf");
    assert(strcmp(p, "/NvMePrOf") == 0);

    p = cli_skip_argv0("C:/temp/x2l.exe/s/noreboot");
    assert(strcmp(p, "/s/noreboot") == 0);
    assert(cli_next_token(&p, tok, sizeof(tok)) == 1);
    assert(cli_match_switch(tok, "S") == 1);
    assert(cli_next_token(&p, tok, sizeof(tok)) == 1);
    assert(cli_match_switch(tok, "NOREBOOT") == 1);
    assert(cli_next_token(&p, tok, sizeof(tok)) == 0);

    /* Unix / Wine forward-slash executable paths must NOT split inside argv[0] */
    p = cli_skip_argv0("/tmp/x2l.exe /nvmeprof");
    assert(strcmp(p, "/nvmeprof") == 0);

    p = cli_skip_argv0("./x2l.exe -s --noigfx");
    assert(cli_next_token(&p, tok, sizeof(tok)) == 1);
    assert(cli_match_switch(tok, "S") == 1);
    assert(cli_next_token(&p, tok, sizeof(tok)) == 1);
    assert(cli_match_switch(tok, "NOIGFX") == 1);
    assert(cli_next_token(&p, tok, sizeof(tok)) == 0);
}

static void test_value_switches(void) {
    const char *p = cli_skip_argv0("x2l.exe /extract:C:/temp/drv --nvmeprof=\"D:\\My Logs\\prof.txt\"");
    const char *val = NULL;
    char tok[256];

    assert(cli_next_token(&p, tok, sizeof(tok)) == 1);
    assert(cli_match_switch_val(tok, "EXTRACT", &val) == 1);
    assert(strcmp(val, "C:/temp/drv") == 0);

    assert(cli_next_token(&p, tok, sizeof(tok)) == 1);
    assert(cli_match_switch_val(tok, "NVMEPROF", &val) == 1);
    assert(strcmp(val, "D:\\My Logs\\prof.txt") == 0);
    assert(cli_next_token(&p, tok, sizeof(tok)) == 0);
}

int main(void) {
    test_case_insensitivity();
    test_argv0_and_dos_unspaced_switches();
    test_value_switches();
    printf("test_cli_parse: PASS\n");
    return 0;
}
