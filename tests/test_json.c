/* test_json.c — JSON Lines formatting and the non-blocking output queue.
 *
 * Build: gcc -O2 -Iinclude -o tests/test_json tests/test_json.c src/json_out.c \
 *        src/dec406.c src/dec406_v1g.c src/dec406_v2g.c src/display_utils.c \
 *        -lm -lpthread
 * Run from the repository root: ./tests/test_json [file]
 * With a file argument, the formatted events are also written there, one per
 * line, for an external JSON validity check. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "dec406.h"
#include "json_out.h"

static int g_pass = 0, g_fail = 0;

static void check(const char *name, int ok) {
    if (ok) { g_pass++; fprintf(stderr, "  [PASS] %s\n", name); }
    else { g_fail++; fprintf(stderr, "  [FAIL] %s\n", name); }
}

static void hex_to_bits(const char *hex, int skip, uint8_t *bits, int n) {
    for (int i = 0; i < n; i++) {
        int j = i + skip;
        char c = hex[j / 4];
        int v = (c >= 'A') ? c - 'A' + 10 : c - '0';
        bits[i] = (v >> (3 - j % 4)) & 1;
    }
}

static void reception(dec406_reception_t *rx, double f) {
    memset(rx, 0, sizeof *rx);
    rx->burst_id = 42;
    rx->frequency_hz = f;
    rx->snr_db = 12.5;
    rx->received_at = (struct timespec){ 1797590000, 123000000 };
    rx->decoded_at = (struct timespec){ 1797590001, 456000000 };
}

int main(int argc, char **argv) {
    FILE *dump = argc > 1 ? fopen(argv[1], "w") : NULL;
    int saved = dup(STDOUT_FILENO);
    if (!freopen("/dev/null", "w", stdout)) return 2;
    char line[4096];
    dec406_reception_t rx;
    uint8_t bits[250];

    fprintf(stderr, "FGB frame event\n");
    reception(&rx, 406028000.0);
    hex_to_bits("FFFE2F8E3200000030004524F6B5840108C0", 0, bits, 144);
    decode_1g_ex(bits, 144, &rx.result);
    int n = json_format_reception(line, sizeof line, &rx, "eligible", "F4MLV-01", "abcd", 7);
    check("formatted", n > 0);
    check("event frame", strstr(line, "\"event\":\"frame\"") != NULL);
    check("schema_version", strncmp(line, "{\"schema_version\":1,", 20) == 0);
    check("station_id", strstr(line, "\"station_id\":\"F4MLV-01\"") != NULL);
    check("sequence", strstr(line, "\"sequence\":7") != NULL);
    check("received_at UTC ms", strstr(line, "\"received_at\":\"2026-12-18T") && strstr(line, ".123Z\""));
    check("generation FGB", strstr(line, "\"generation\":\"FGB\"") != NULL);
    check("position composite + base", strstr(line, "\"lat\":48.01667") && strstr(line, "\"base_lat\":48.00000"));
    check("received_hex", strstr(line, "\"received_hex\":\"FFFE2F8E3200000030004524F6B5840108C0\"") != NULL);
    check("bch_valid true", strstr(line, "\"bch_valid\":true") != NULL);
    if (dump) fprintf(dump, "%s\n", line);

    fprintf(stderr, "FGB rejected event\n");
    reception(&rx, 406028000.0);
    bits[50] ^= 1;
    decode_1g_ex(bits, 144, &rx.result);
    n = json_format_reception(line, sizeof line, &rx, NULL, "", "abcd", 8);
    check("event rejected", strstr(line, "\"event\":\"rejected\"") != NULL);
    check("reject bch1", strstr(line, "\"reject\":\"bch1\"") != NULL);
    check("bch_valid false", strstr(line, "\"bch_valid\":false") != NULL);
    check("no hex_id on rejection", strstr(line, "\"hex_id\"") == NULL);
    check("empty station is null", strstr(line, "\"station_id\":null") != NULL);
    if (dump) fprintf(dump, "%s\n", line);

    fprintf(stderr, "SGB frame event\n");
    reception(&rx, 406050000.0);
    rx.dsss.status = DEC406_DSSS_VALIDATED;
    rx.dsss.z_score = 74.6f;
    hex_to_bits("3FFFE1A738C95C7BE00BD8BE00000000001FFFF0FFFF7FFFEF0470400A448FD", 2, bits, 250);
    decode_2g_set_frame_mode(0);
    decode_2g_ex(bits, &rx.result);
    n = json_format_reception(line, sizeof line, &rx, "test protocol", "F4MLV-01", "abcd", 9);
    check("generation SGB", strstr(line, "\"generation\":\"SGB\"") != NULL);
    check("hex_id 23", strstr(line, "\"hex_id\":\"9C77FFFE1A7F00000000000\"") != NULL);
    check("tac", strstr(line, "\"tac\":65535") != NULL);
    check("demodulation status", strstr(line, "\"status\":\"validated\"") != NULL);
    check("alert_exclusion", strstr(line, "\"alert_exclusion\":\"test protocol\"") != NULL);
    check("received_hex T.018 form", strstr(line, "\"received_hex\":\"3FFFE1A738C95C7B") != NULL);
    if (dump) fprintf(dump, "%s\n", line);

    fprintf(stderr, "String escaping\n");
    reception(&rx, 406028000.0);
    hex_to_bits("FFFE2F8E3200000030004524F6B5840108C0", 0, bits, 144);
    decode_1g_ex(bits, 144, &rx.result);
    n = json_format_reception(line, sizeof line, &rx, "a\"b\\c\nd", "", "abcd", 10);
    check("quote, backslash, newline escaped", strstr(line, "\"a\\\"b\\\\c\\u000ad\"") != NULL);
    if (dump) fprintf(dump, "%s\n", line);

    fprintf(stderr, "Output queue does not block when nobody reads\n");
    int p[2];
    if (pipe(p) == 0) {
        dup2(p[1], STDOUT_FILENO);          /* json_out_open("-") takes fd 1 */
        close(p[1]);
        if (json_out_open("-", "T") == 0) {
            struct timespec t0, t1;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            for (int i = 0; i < 20000; i++) json_out_error("x");
            clock_gettime(CLOCK_MONOTONIC, &t1);
            double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
            check("20000 events queued in under 1 s", ms < 1000.0);
            check("events dropped while the pipe is full", json_out_dropped() > 0);
            close(p[0]);                    /* reader gone: writer must not hang */
            json_out_close();
            check("close returns with a closed reader", 1);
        } else {
            check("json_out_open", 0);
        }
    }
    dup2(saved, STDOUT_FILENO);

    if (dump) fclose(dump);
    fprintf(stderr, "\n===== RESULTS: %d passed, %d failed =====\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
