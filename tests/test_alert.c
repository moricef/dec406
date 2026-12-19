/* test_alert.c — alert decisions on structured results (scan_alert_decide).
 *
 * Build: gcc -O2 -Iinclude -o tests/test_alert tests/test_alert.c \
 *        src/dec406.c src/dec406_v1g.c src/dec406_v2g.c src/display_utils.c \
 *        src/scan_alert.c -lm
 * Run from the repository root: ./tests/test_alert */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compat.h"
#include "dec406.h"
#include "scan_alert.h"

static int g_pass = 0, g_fail = 0;

static void check_int(const char *name, long got, long expected) {
    if (got == expected) { g_pass++; fprintf(stderr, "  [PASS] %s\n", name); }
    else { g_fail++; fprintf(stderr, "  [FAIL] %s: got %ld, expected %ld\n", name, got, expected); }
}

static void hex_to_bits(const char *hex, int skip, uint8_t *bits, int n) {
    for (int i = 0; i < n; i++) {
        int j = i + skip;
        char c = hex[j / 4];
        int v = (c >= 'A') ? c - 'A' + 10 : c - '0';
        bits[i] = (v >> (3 - j % 4)) & 1;
    }
}

static void fgb(const char *hex, dec406_result_t *r) {
    uint8_t bits[144];
    int n = (int)strlen(hex) * 4;
    hex_to_bits(hex, 0, bits, n);
    decode_1g_ex(bits, n, r);
}

static void sgb(const char *hex, int self_test, dec406_result_t *r) {
    uint8_t bits[250];
    hex_to_bits(hex, 2, bits, 250);
    decode_2g_set_frame_mode(self_test);
    decode_2g_ex(bits, r);
}

/* Two receptions on a distress channel: the second is the one that may alert. */
static int alerts_on_second(const char *hex) {
    dec406_result_t r;
    fgb(hex, &r);
    scan_alert_decide(&r, 406.028, 0);
    return scan_alert_decide(&r, 406.028, 0);
}

int main(void) {
    if (!freopen(COMPAT_DEVNULL, "w", stdout)) return 2;
    unsetenv("DEC406_ALERT_MODE");
    dec406_result_t r;

    fprintf(stderr, "FGB exclusions (Codex review 2026-12-18)\n");
    struct { const char *hex, *name; int reason, alerts; } v[] = {
        { "FFFE2FCE2E0004900001309197C020000582", "Test User, normal sync", SCAN_ALERT_TEST_PROTOCOL, 0 },
        { "FFFED0CE2E0004900001309197C020000582", "Test User, self-test sync", SCAN_ALERT_SELF_TEST, 0 },
        { "2DFFD0CE2E0004900001309197C020000582", "Test User, sync 1 bit off self-test", SCAN_ALERT_SELF_TEST, 0 },
        { "FFFE2F8E3E000000400000B6700000000000", "Standard Test", SCAN_ALERT_TEST_PROTOCOL, 0 },
        { "FFFE2F8E3F000000400006352D0000000000", "National Test", SCAN_ALERT_TEST_PROTOCOL, 0 },
        { "FFFE2F8E3DC000000C0022F6700000000000", "RLS test coding", SCAN_ALERT_TEST_PROTOCOL, 0 },
        { "FFFE2F8E393FFFFFCC002027C84000000000", "ELT-DT aircraft FFFFFF", SCAN_ALERT_TEST_PROTOCOL, 0 },
        { "FFFE2F8E390000000C0020C0F48000000000", "ELT-DT aircraft 000000 (bench)", SCAN_ALERT_TEST_PROTOCOL, 0 },
        { "FFFFD08E390000004C002049668000000000", "ELT-DT 000001, sync 1 bit off self-test", SCAN_ALERT_SELF_TEST, 0 },
        { "FFFED0CE410D3A4975280088A54E5A1EC5B3", "orbitography", SCAN_ALERT_SELF_TEST, 0 },
        { "FFFE2FCE3000000000000DBD0E4032053130", "orbitography, normal sync", SCAN_ALERT_ORBITOGRAPHY, 0 },
        { "FFFE2F8E394000000C00216023C000000000", "ELT-DT ID type 01, all-zero test coding", SCAN_ALERT_TEST_PROTOCOL, 0 },
        { "FFFE2F8E390000004C002049668000000000", "ELT-DT 000001, normal sync", SCAN_ALERT_ELIGIBLE, 1 },
    };
    for (size_t i = 0; i < sizeof v / sizeof v[0]; i++) {
        char name[128];
        fgb(v[i].hex, &r);
        snprintf(name, sizeof name, "%s: reason", v[i].name);
        check_int(name, scan_alert_exclusion(&r), v[i].reason);
        snprintf(name, sizeof name, "%s: alert on 2nd reception", v[i].name);
        check_int(name, alerts_on_second(v[i].hex), v[i].alerts);
    }

    fprintf(stderr, "Self-test then one normal burst of the same Hex ID\n");
    {
        dec406_result_t st, nrm;
        fgb("FFFED08E390000004C002049668000000000", &st);
        fgb("FFFE2F8E390000004C002049668000000000", &nrm);
        nrm.hex_id[0]++;          /* a Hex ID not used above */
        strcpy(st.hex_id, nrm.hex_id);
        check_int("self-test: no alert", scan_alert_decide(&st, 406.031, 0), 0);
        check_int("first normal burst: no alert", scan_alert_decide(&nrm, 406.031, 0), 0);
        check_int("second normal burst: alert", scan_alert_decide(&nrm, 406.031, 0), 1);
    }

    fprintf(stderr, "Off-channel or out-of-zone bursts are no sightings\n");
    fgb("FFFE2F8E390000004C002049668000000000", &r);
    strcpy(r.hex_id, "OFF-CHANNEL-FIRST");
    check_int("off channel: no alert", scan_alert_decide(&r, 406.044, 0), 0);
    check_int("then on channel: no alert yet", scan_alert_decide(&r, 406.028, 0), 0);
    check_int("second on channel: alert", scan_alert_decide(&r, 406.028, 0), 1);

    fprintf(stderr, "Channel filter\n");
    fgb("FFFE2F8E390000004C002049668000000000", &r);
    strcpy(r.hex_id, "CHANNEL-TEST-ID");
    scan_alert_decide(&r, 406.044, 0);
    check_int("off-channel 406.044: no alert", scan_alert_decide(&r, 406.044, 0), 0);
    check_int("DEC406_ALERT_TEST bypass", scan_alert_decide(&r, 406.044, 1), 1);

    fprintf(stderr, "SGB\n");
    const char *cnes = "3FFFE1A738C95C7BE00BD8BE00000000001FFFF0FFFF7FFFEF0470400A448FD";
    sgb(cnes, 0, &r);
    check_int("CNES system beacon (test bit set): reason", scan_alert_exclusion(&r), SCAN_ALERT_TEST_PROTOCOL);
    sgb(cnes, 1, &r);
    check_int("self-test PRN: reason", scan_alert_exclusion(&r), SCAN_ALERT_SELF_TEST);

    fprintf(stderr, "Downlink zone filter on the structured position\n");
    setenv("DEC406_ALERT_MODE", "downlink", 1);
    setenv("DEC406_ALERT_RADIUS_KM", "150", 1);
    fgb("FFFE2F8E3200000030004524F6B5840108C0", &r);  /* composite 48.0167 N 1.9833 E */
    setenv("DEC406_ALERT_CENTER", "48.0,2.0", 1);
    check_int("position inside zone", scan_alert_result_allows(1544.1, &r), 1);
    setenv("DEC406_ALERT_CENTER", "43.6,1.44", 1);
    check_int("position outside zone", scan_alert_result_allows(1544.1, &r), 0);
    fgb("FFFE2F8E390000005FEFF8E9C74040000B04", &r);  /* invalid ELT-DT position */
    setenv("DEC406_ALERT_CENTER", "0.0,0.0", 1);
    check_int("invalid position near 0,0", scan_alert_result_allows(1544.1, &r), 0);
    fgb("FFFE2F8E3200000030004524F6B5840108C0", &r);
    setenv("DEC406_ALERT_CENTER", "nan,2.0", 1);
    check_int("NaN centre: refused", scan_alert_result_allows(1544.1, &r), 0);
    setenv("DEC406_ALERT_CENTER", "48.0,2.0", 1);
    setenv("DEC406_ALERT_RADIUS_KM", "inf", 1);
    check_int("infinite radius: refused", scan_alert_result_allows(1544.1, &r), 0);

    fprintf(stderr, "\n===== RESULTS: %d passed, %d failed =====\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
