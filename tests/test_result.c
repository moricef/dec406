/* test_result.c — structured results of decode_1g_ex / decode_2g_ex.
 *
 * Build: gcc -O2 -Iinclude -o tests/test_result tests/test_result.c \
 *        src/dec406.c src/dec406_v1g.c src/dec406_v2g.c src/display_utils.c -lm
 * Run from the repository root: ./tests/test_result */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "compat.h"
#include "dec406.h"
#include "uin_checksum.h"

static int g_pass = 0, g_fail = 0;

static void check_int(const char *name, long got, long expected) {
    if (got == expected) { g_pass++; fprintf(stderr, "  [PASS] %s\n", name); }
    else { g_fail++; fprintf(stderr, "  [FAIL] %s: got %ld, expected %ld\n", name, got, expected); }
}

static void check_str(const char *name, const char *got, const char *expected) {
    if (got && strcmp(got, expected) == 0) { g_pass++; fprintf(stderr, "  [PASS] %s\n", name); }
    else { g_fail++; fprintf(stderr, "  [FAIL] %s: got \"%s\", expected \"%s\"\n", name, got ? got : "(null)", expected); }
}

static void check_near(const char *name, double got, double expected) {
    check_int(name, fabs(got - expected) < 1e-4, 1);
}

/* skip: leading pad bits to drop (2 for the 63-digit SGB form) */
static void hex_to_bits(const char *hex, int skip, uint8_t *bits, int n) {
    for (int i = 0; i < n; i++) {
        int j = i + skip;
        char c = hex[j / 4];
        int v = (c >= 'A') ? c - 'A' + 10 : c - '0';
        bits[i] = (v >> (3 - j % 4)) & 1;
    }
}

static void decode_fgb(const char *hex, int flip, dec406_result_t *r) {
    uint8_t bits[144];
    int n = (int)strlen(hex) * 4;
    hex_to_bits(hex, 0, bits, n);
    if (flip >= 0) bits[flip] ^= 1;
    decode_1g_ex(bits, n, r);
}

static void decode_sgb(const char *hex, int nflip, int self_test, dec406_result_t *r) {
    uint8_t bits[250];
    hex_to_bits(hex, 2, bits, 250);
    for (int i = 0; i < nflip; i++) bits[20 + 7 * i] ^= 1;
    decode_2g_set_frame_mode(self_test);
    decode_beacon_ex(bits, 250, r);
}

int main(void) {
    /* The decoders print their usual text: keep it out of the report. */
    if (!freopen(COMPAT_DEVNULL, "w", stdout)) return 2;
    dec406_result_t r;

    fprintf(stderr, "FGB orbitography, self-test frame sync\n");
    decode_fgb("FFFED0CE410D3A4975280088A54E5A1EC5B3", -1, &r);
    check_int("valid", r.valid, 1);
    check_int("bch_valid", r.bch_valid, 1);
    check_int("reject", r.reject, DEC406_REJECT_NONE);
    check_int("generation", r.generation, DEC406_GEN_FGB);
    check_str("hex_id", r.hex_id, "9C821A7492EA500");
    check_str("checksum", r.checksum, "2628A");
    check_int("country", r.country, 228);
    check_int("protocol (user code 000)", r.protocol, 0);
    check_int("orbitography", r.orbitography, 1);
    check_int("self_test", r.self_test, 1);
    check_int("test_protocol", r.test_protocol, 0);
    check_int("no BCH-2", r.bch2_corrected, -1);
    check_str("corrected_hex", r.corrected_hex, "FFFED0CE410D3A4975280088A54E5A1EC5B3");

    fprintf(stderr, "FGB orbitography, normal frame sync\n");
    decode_fgb("FFFE2FCE3000000000000DBD0E4032053130", -1, &r);
    check_str("hex_id", r.hex_id, "9C6000000000001");
    check_int("country", r.country, 227);
    check_int("self_test", r.self_test, 0);
    check_int("orbitography", r.orbitography, 1);

    fprintf(stderr, "FGB user test protocol with position\n");
    decode_fgb("FFFED0CE2E0004900001309197C020000582", -1, &r);
    check_int("valid", r.valid, 1);
    check_str("hex_id", r.hex_id, "9C5C00092000026");
    check_int("country", r.country, 226);
    check_str("identification", r.identification, "Test User");
    check_int("test_protocol", r.test_protocol, 1);
    check_int("self_test", r.self_test, 1);
    check_int("has_position", r.has_position, 1);
    check_near("base_lat", r.base_lat, 1.0);
    check_near("base_lon", r.base_lon, 0.0);
    check_int("BCH-2 present", r.bch2_corrected, 0);

    fprintf(stderr, "FGB frame-sync bit 16 wrong: self-test still seen (1-bit tolerance)\n");
    decode_fgb("2DFFD0CE2E0004900001309197C020000582", -1, &r);
    check_int("valid", r.valid, 1);
    check_int("self_test", r.self_test, 1);
    check_int("frame_sync", r.frame_sync, 0x1D0);
    check_int("sync_dist_self_test", r.sync_dist_self_test, 1);
    check_int("sync_dist_normal", r.sync_dist_normal, 9);
    check_int("test_protocol", r.test_protocol, 1);

    fprintf(stderr, "FGB ELT-DT ID type 01 (operator + serial), all-zero test coding\n");
    decode_fgb("FFFE2F8E394000000C00216023C000000000", -1, &r);
    check_int("valid", r.valid, 1);
    check_int("id_not_available", r.id_not_available, 0);
    check_int("identification", strncmp(r.identification, "Operator/serial ID", 18), 0);
    check_int("test_protocol", r.test_protocol, 1);
    check_int("protocol", r.protocol, 9);

    fprintf(stderr, "FGB ELT-DT with invalid coordinates\n");
    decode_fgb("FFFE2F8E390000005FEFF8E9C74040000B04", -1, &r);
    check_int("valid", r.valid, 1);
    check_int("has_position", r.has_position, 0);

    fprintf(stderr, "FGB standard location: PDF-1 base and composite kept apart\n");
    decode_fgb("FFFE2F8E3200000030004524F6B5840108C0", -1, &r);
    check_int("has_position", r.has_position, 1);
    check_near("base_lat", r.base_lat, 48.0);
    check_near("base_lon", r.base_lon, 2.0);
    check_near("lat", r.lat, 48.016667);
    check_near("lon", r.lon, 1.983333);

    fprintf(stderr, "FGB short frames: 3-bit user code whatever bit 40\n");
    decode_fgb("FFFE2F4E3600000040002C72E3C0", -1, &r);
    check_int("011/0 protocol", r.protocol, 3);
    check_int("011/0 test_protocol", r.test_protocol, 0);
    decode_fgb("FFFE2F4E3700000040002AF1BEC0", -1, &r);
    check_int("011/1 n_bits", r.n_bits, 112);
    check_int("011/1 protocol", r.protocol, 3);
    check_int("011/1 test_protocol", r.test_protocol, 0);
    decode_fgb("FFFE2F4E3E00000040002DDD1940", -1, &r);
    check_int("111/0 protocol", r.protocol, 7);
    check_int("111/0 test_protocol", r.test_protocol, 1);
    check_str("111/0 identification", r.identification, "Test User");
    decode_fgb("FFFE2F4E3F00000040002B5E4440", -1, &r);
    check_int("111/1 protocol", r.protocol, 7);
    check_int("111/1 test_protocol", r.test_protocol, 1);
    check_str("111/1 identification", r.identification, "Test User");

    fprintf(stderr, "FGB standard location: invalid base not rescued by the offset\n");
    decode_fgb("FFFE2F8E320000005A40331A4FB448000FE1", -1, &r);
    check_int("has_position", r.has_position, 0);

    fprintf(stderr, "FGB RLS with out-of-range coordinates\n");
    decode_fgb("FFFE2F8E3D0000005FCFFC154F0040000B04", -1, &r);
    check_int("valid", r.valid, 1);
    check_int("has_position", r.has_position, 0);

    fprintf(stderr, "Result reset on a call that decodes nothing\n");
    {
        uint8_t bits[144];
        hex_to_bits("FFFED0CE410D3A4975280088A54E5A1EC5B3", 0, bits, 144);
        decode_beacon_ex(bits, 144, &r);
        check_int("first frame valid", r.valid, 1);
        decode_beacon_ex(bits, 111, &r);
        check_int("bad length: valid", r.valid, 0);
        check_str("bad length: hex_id", r.hex_id, "");
        check_str("bad length: checksum", r.checksum, "");
        check_int("bad length: reason", r.reject, DEC406_REJECT_NOT_EVALUATED);
        check_int("bad length: bch_valid", r.bch_valid, DEC406_BCH_NOT_EVALUATED);
        check_int("bad length: n_bits", r.n_bits, 0);
        decode_beacon_ex(bits, 144, &r);
        decode_beacon_ex(NULL, 144, &r);
        check_int("NULL bits: valid", r.valid, 0);
        check_int("NULL bits: n_received", r.n_received, 0);
        decode_1g_ex(NULL, 144, &r);
        check_int("decode_1g_ex NULL: n_received", r.n_received, 0);
        decode_beacon_ex(bits, 144, &r);
        decode_2g_ex(NULL, &r);
        check_int("decode_2g_ex NULL: valid", r.valid, 0);
        check_str("decode_2g_ex NULL: hex_id", r.hex_id, "");
    }

    fprintf(stderr, "FGB rejections\n");
    decode_fgb("FFFED0CE2E0004900001309197C020000582", 50, &r);
    check_int("BCH-1 error: valid", r.valid, 0);
    check_int("BCH-1 error: reason", r.reject, DEC406_REJECT_BCH1);
    check_int("BCH-1 error: bch_valid", r.bch_valid, 0);
    decode_fgb("FFFED0CE2E0004900001309197C020000582", 110, &r);
    check_int("BCH-2 error: valid", r.valid, 0);
    check_int("BCH-2 error: reason", r.reject, DEC406_REJECT_BCH2);

    const char *sgb = "3FFFE1A738C95C7BE00BD8BE00000000001FFFF0FFFF7FFFEF0470400A448FD";
    fprintf(stderr, "SGB system beacon, no repair\n");
    decode_sgb(sgb, 0, 0, &r);
    check_int("valid", r.valid, 1);
    check_int("generation", r.generation, DEC406_GEN_SGB);
    check_str("hex_id", r.hex_id, "9C77FFFE1A7F00000000000");
    check_str("checksum", r.checksum, "42C1C");
    check_str("identification", r.identification, "Reserved for system testing (00000000000)");
    check_int("tac", r.tac, 65535);
    check_int("serial", r.serial, 8615);
    check_int("country", r.country, 227);
    check_str("beacon_type_name", r.beacon_type_name, "System Beacon");
    check_int("test_protocol", r.test_protocol, 1);
    check_int("self_test", r.self_test, 0);
    check_int("corrected_bits", r.corrected_bits, 0);
    check_int("confidence", r.confidence, DEC406_CONF_CLEAN);
    check_int("has_position", r.has_position, 1);
    check_near("lat", r.lat, 43.56049);
    check_near("lon", r.lon, 1.48080);
    check_str("corrected_hex", r.corrected_hex, sgb);

    fprintf(stderr, "SGB self-test PRN\n");
    decode_sgb(sgb, 0, 1, &r);
    check_int("self_test", r.self_test, 1);

    fprintf(stderr, "SGB with 3 bit errors\n");
    decode_sgb(sgb, 3, 0, &r);
    check_int("valid", r.valid, 1);
    check_int("corrected_bits", r.corrected_bits, 3);
    check_int("confidence", r.confidence, DEC406_CONF_CLEAN);
    check_str("hex_id", r.hex_id, "9C77FFFE1A7F00000000000");

    fprintf(stderr, "SGB wrong frame 6 bits from a codeword (OnAir 2026-11-16)\n");
    decode_sgb("3FFFE1A738C95C7BE00BD8BE40410AFDFFE0000F0000800010FB8FBFF5BB702", 0, 0, &r);
    check_int("valid", r.valid, 1);
    check_int("corrected_bits", r.corrected_bits, 6);
    check_int("confidence", r.confidence, DEC406_CONF_DOUBTFUL);
    check_str("hex_id", r.hex_id, "9C77FFFF127F2028857EFFF");

    fprintf(stderr, "SGB rejections\n");
    decode_sgb(sgb, 10, 0, &r);
    check_int("BCH error: valid", r.valid, 0);
    check_int("BCH error: reason", r.reject, DEC406_REJECT_BCH);
    check_int("BCH error: bch_valid", r.bch_valid, 0);
    decode_sgb("000000000000000000000000000000000000000000000000000000000000000", 0, 0, &r);
    check_int("all zero: valid", r.valid, 0);
    check_int("all zero: reason", r.reject, DEC406_REJECT_DEGENERATE);
    check_int("all zero: bch_valid", r.bch_valid, DEC406_BCH_NOT_EVALUATED);
    {
        uint8_t bits[250] = {0};
        bits[33] = bits[100] = bits[190] = 1;
        decode_2g_set_frame_mode(0);
        decode_2g_ex(bits, &r);
        check_int("corrects to zero: reason", r.reject, DEC406_REJECT_DEGENERATE);
        check_int("corrects to zero: bch_valid", r.bch_valid, 1);
        check_int("corrects to zero: corrected_bits", r.corrected_bits, 3);
    }

    fprintf(stderr, "UIN checksum, C/S G.005 Annex D Table D.3\n");
    {
        static const char *v[][2] = {
            {"2DCC3FB834FFBFF", "885BC"},
            {"2DCC3FB858FFBFF", "AE919"},
            {"ADCE089F7C4106D", "D31F8"},
            {"ADCE08AA044006D", "B3066"},
            {"ADCE08ABE84106D", "56B73"},
            {"ADCE08BC004086D", "97A1D"},
            {"ADCE08BC744006D", "96637"},
            {"2DCC44328EFFBFF", "93F7C"},
            {"ADCE08958C4046D", "3B7A0"},
            {"ADCE0895A04046D", "58C78"},
            {"2DC8555076FFBFF", "A8163"},
            {"ADCE08969C4046D", "0D618"},
            {"ADCE089A1C4006D", "EA65B"},
            {"ADCE08B69C4106D", "33ADA"},
            {"ADCE08BB484106D", "71DCF"},
            {"2DCE4E1FE0FFBFF", "9ADD3"},
            {"2DCE4E17B8FFBFF", "2DBC4"},
            {"ADCC07FC0440401", "F95BB"},
            {"ADCC07FCB440401", "F093A"},
            {"ADCC07FCB840401", "B539B"},
            {"ADCE0884984046D", "BA05E"},
            {"2DCC3FC806FFBFF", "AA605"},
            {"2DCC445744FFBFF", "3DA69"},
            {"ADCD02355542801", "2D88A"},
            {"ADCD02354542801", "7CC0C"},
            {"ADF7DA6D7090000000F9129", "2C019"},
            {"9EF7DA6D709000000000000", "BC494"},
            {"ADF7DA6D7092E33BA475940", "E1A38"},
            {"A037DA6D7092937D7175940", "25A20"},
            {"B5F46E783F23924E9D65028", "5052C"},
            {"9977DA6D709000000000000", "A3BEC"},
            {"ADF587AA62B157AE36DC552", "6E036"},
            {"A2F669AB2D930E18709B40C", "47E37"},
            {"ADF68E50F4B47C5D5700000", "6AAD4"},
            {"99B49C6B4E9444914B00000", "620B8"},
            {"A794B4C00872E33B9D64A04", "1A5E4"},
            {"CF559BC97704D7B87B00000", "428B0"},
            {"9E15CA4E9DA396A62CB83D0", "CC69C"},
            {"AF54F301DC75A77F98D3FFF", "73526"},
            {"A2D7691BC1714264B696523", "C1D43"},
            {"D8D7FFFC001F00000000001", "C50F1"},   /* official online decoder */
        };
        int ok = 1;
        for (size_t i = 0; i < sizeof v / sizeof v[0]; i++) {
            char cs[6];
            if (dec406_uin_checksum(v[i][0], cs) != 0 || strcmp(cs, v[i][1]) != 0) {
                fprintf(stderr, "    %s: got %s, expected %s\n", v[i][0], cs, v[i][1]);
                ok = 0;
            }
        }
        check_int("41 checksum vectors", ok, 1);
        char cs[6];
        check_int("lowercase accepted", dec406_uin_checksum("2dcc3fb834ffbff", cs) == 0 && strcmp(cs, "885BC") == 0, 1);
        check_int("bad length rejected", dec406_uin_checksum("2DCC3FB834FFBF", cs), -1);
        check_int("non-hex rejected", dec406_uin_checksum("SYS-ORBIT000000", cs), -1);
        check_str("rejected: empty", cs, "");
    }

    fprintf(stderr, "\n===== RESULTS: %d passed, %d failed =====\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
