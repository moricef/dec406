/* test_json.c — JSON Lines formatting and the non-blocking output queue.
 *
 * Build: gcc -O2 -Iinclude -o tests/test_json tests/test_json.c src/json_out.c \
 *        src/dec406.c src/dec406_v1g.c src/dec406_v2g.c src/display_utils.c \
 *        -lm -lpthread
 * Run from the repository root: ./tests/test_json [file]
 * With a file argument, the formatted events are also written there, one per
 * line, for an external JSON validity check. */
#include <pthread.h>
#include <stdatomic.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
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

static void *burst_writer(void *arg) {
    (void)arg;
    for (int i = 0; i < 500; i++) json_out_error("concurrent");
    return NULL;
}

static int udp_rx_fd;
static atomic_int udp_rx_count, udp_rx_stop;

static void *udp_reader(void *arg) {
    (void)arg;
    char d[4096];
    while (!udp_rx_stop || recv(udp_rx_fd, d, sizeof d, MSG_DONTWAIT) > 0) {
        if (udp_rx_stop) { udp_rx_count++; continue; }
        struct timeval tv = { 0, 100000 };
        setsockopt(udp_rx_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        if (recv(udp_rx_fd, d, sizeof d, 0) > 0) udp_rx_count++;
    }
    return NULL;
}

static double ms_since(const struct timespec *t0) {
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    return (t1.tv_sec - t0->tv_sec) * 1e3 + (t1.tv_nsec - t0->tv_nsec) / 1e6;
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
    if (!freopen("/dev/null", "w", stdout)) return 2;

    fprintf(stderr, "Sequence numbers follow the output order with 4 writers\n");
    {
        const char *f = "test_json_seq.jsonl";
        unlink(f);
        /* a 4-byte character cut by the 64-byte station limit */
        char station[80];
        memset(station, 'A', 62);
        memcpy(station + 62, "\xF0\x9F\x93\xA1", 5);
        if (json_out_open(f, station) == 0) {
            pthread_t th[4];
            for (int i = 0; i < 4; i++) pthread_create(&th[i], NULL, burst_writer, NULL);
            for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
            json_out_close();
            FILE *in = fopen(f, "r");
            char l[4096];
            unsigned long prev = 0, n = 0, inversions = 0, gaps = 0;
            int station_ok = 1;
            while (in && fgets(l, sizeof l, in)) {
                char *s = strstr(l, "\"sequence\":");
                unsigned long q = s ? strtoul(s + 11, NULL, 10) : 0;
                if (q <= prev) inversions++;
                else gaps += q - prev - 1;
                prev = q;
                n++;
                char *st = strstr(l, "\"station_id\":\"");
                if (!st || strstr(st, "\xF0") || !strstr(st, "AAAA\"")) station_ok = 0;
            }
            if (in) fclose(in);
            unsigned long dropped = json_out_dropped();
            check("all events written or counted", n + dropped == 2000);
            check("no sequence inversion in file order", inversions == 0 && n > 0);
            check("gaps plus missing tail equal the dropped count",
                  gaps + (2000 - prev) == dropped);
            check("long station cut on a character boundary", station_ok);
            unlink(f);
        } else {
            check("json_out_open file", 0);
        }
    }

    fprintf(stderr, "Invalid UTF-8 in the station id\n");
    {
        const char *f = "test_json_utf8.jsonl";
        unlink(f);
        /* overlong '/', surrogate, above U+10FFFF, valid e-acute */
        if (json_out_open(f, "\xC0\xAF|\xED\xA0\x80|\xF4\x90\x80\x80|\xC3\xA9") == 0) {
            json_out_error("utf8");
            json_out_close();
            FILE *in = fopen(f, "r");
            char l[4096] = "";
            if (in) { if (!fgets(l, sizeof l, in)) l[0] = 0; fclose(in); }
            check("invalid sequences replaced, valid kept",
                  strstr(l, "\"station_id\":\"??|???|????|\xC3\xA9\"") != NULL);
            unlink(f);
        }
    }

    fprintf(stderr, "UDP and file outputs together\n");
    {
        int rx4 = socket(AF_INET, SOCK_DGRAM, 0);
        struct sockaddr_in a4 = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
        bind(rx4, (struct sockaddr *)&a4, sizeof a4);
        socklen_t al = sizeof a4;
        getsockname(rx4, (struct sockaddr *)&a4, &al);
        int rx6 = socket(AF_INET6, SOCK_DGRAM, 0);
        struct sockaddr_in6 a6 = { .sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT };
        int have6 = rx6 >= 0 && bind(rx6, (struct sockaddr *)&a6, sizeof a6) == 0;
        al = sizeof a6;
        if (have6) getsockname(rx6, (struct sockaddr *)&a6, &al);
        char u4[64], u6[64];
        snprintf(u4, sizeof u4, "udp://127.0.0.1:%u", ntohs(a4.sin_port));
        snprintf(u6, sizeof u6, "udp://[::1]:%u", ntohs(a6.sin6_port));
        const char *f = "test_json_multi.jsonl";
        unlink(f);
        int ok = json_out_add(u4) == 0 && json_out_add(f) == 0 &&
                 (!have6 || json_out_add(u6) == 0) && json_out_start("U") == 0;
        check("three outputs opened", ok);
        for (int i = 0; i < 50; i++) json_out_error("multi");
        json_out_close();
        fcntl(rx4, F_SETFL, O_NONBLOCK);
        char d[4096];
        int n4 = 0, whole = 1;
        ssize_t k;
        while ((k = recv(rx4, d, sizeof d, 0)) > 0) {
            n4++;
            if (d[k - 1] != '\n' || d[0] != '{') whole = 0;
        }
        check("50 datagrams over IPv4", n4 == 50);
        check("one whole event per datagram", whole);
        if (have6) {
            fcntl(rx6, F_SETFL, O_NONBLOCK);
            int n6 = 0;
            while (recv(rx6, d, sizeof d, 0) > 0) n6++;
            check("50 datagrams over IPv6", n6 == 50);
        }
        FILE *in = fopen(f, "r");
        int nf = 0;
        while (in && fgets(d, sizeof d, in)) nf++;
        if (in) fclose(in);
        check("50 lines in the file as well", nf == 50);
        unlink(f);
        close(rx4);
        if (rx6 >= 0) close(rx6);
    }

    fprintf(stderr, "UDP with nobody listening, file still complete\n");
    {
        int tmp = socket(AF_INET, SOCK_DGRAM, 0);
        struct sockaddr_in a4 = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
        bind(tmp, (struct sockaddr *)&a4, sizeof a4);
        socklen_t al = sizeof a4;
        getsockname(tmp, (struct sockaddr *)&a4, &al);
        close(tmp);                     /* port now free: ICMP port unreachable */
        char u4[64];
        snprintf(u4, sizeof u4, "udp://127.0.0.1:%u", ntohs(a4.sin_port));
        const char *f = "test_json_mute.jsonl";
        unlink(f);
        json_out_add(u4);
        json_out_add(f);
        json_out_start("M");
        for (int i = 0; i < 100; i++) { json_out_error("mute"); usleep(200); }
        struct timespec t0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        json_out_close();
        check("close is immediate", ms_since(&t0) < 500.0);
        FILE *in = fopen(f, "r");
        char d[4096];
        int nf = 0;
        while (in && fgets(d, sizeof d, in)) nf++;
        if (in) fclose(in);
        check("file got all 100 events", nf == 100);
        unlink(f);
    }

    fprintf(stderr, "Full disk on one output does not stop the others\n");
    {
        const char *f = "test_json_full.jsonl";
        unlink(f);
        int ok = json_out_add("/dev/full") == 0 && json_out_add(f) == 0 && json_out_start("F") == 0;
        for (int i = 0; i < 20; i++) json_out_error("full");
        json_out_close();
        FILE *in = fopen(f, "r");
        char d[4096];
        int nf = 0;
        while (in && fgets(d, sizeof d, in)) nf++;
        if (in) fclose(in);
        check("other file got all 20 events", ok && nf == 20);
        check("every failed write counted", json_out_dropped() == 20);
        unlink(f);
    }

    fprintf(stderr, "A stalled stdout reader does not hold back the file and UDP\n");
    {
        int rx4 = socket(AF_INET, SOCK_DGRAM, 0);
        struct sockaddr_in a4 = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
        bind(rx4, (struct sockaddr *)&a4, sizeof a4);
        socklen_t al = sizeof a4;
        getsockname(rx4, (struct sockaddr *)&a4, &al);
        int rcv = 1 << 20;
        setsockopt(rx4, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof rcv);
        char u4[64];
        snprintf(u4, sizeof u4, "udp://127.0.0.1:%u", ntohs(a4.sin_port));
        const char *f = "test_json_stall.jsonl";
        unlink(f);
        int p4[2];
        if (pipe(p4) == 0) {
            int keep = dup(STDOUT_FILENO);
            dup2(p4[1], STDOUT_FILENO);
            close(p4[1]);
            int ok = json_out_add("-") == 0 && json_out_add(f) == 0 &&
                     json_out_add(u4) == 0 && json_out_start("S") == 0;
            pthread_t rt;
            udp_rx_fd = rx4;
            udp_rx_count = udp_rx_stop = 0;
            pthread_create(&rt, NULL, udp_reader, NULL);
            for (int i = 0; i < 700; i++) { json_out_error("stall-others"); usleep(300); }
            json_out_close();
            udp_rx_stop = 1;
            pthread_join(rt, NULL);
            close(p4[0]);
            dup2(keep, STDOUT_FILENO);
            close(keep);
            FILE *in = fopen(f, "r");
            char d[4096];
            int nf = 0, nu = 0;
            while (in && fgets(d, sizeof d, in)) nf++;
            if (in) fclose(in);
            nu = udp_rx_count;
            check("file got all 700 events", ok && nf == 700);
            check("UDP got all 700 events", nu == 700);
        }
        unlink(f);
        close(rx4);
    }

    fprintf(stderr, "Invalid UDP destinations\n");
    check("missing port refused", json_out_add("udp://localhost") != 0);
    check("empty host refused", json_out_add("udp://:4060") != 0);
    check("unknown host refused", json_out_add("udp://no-such-host.invalid:4060") != 0);
    check("port above 65535 refused", json_out_add("udp://127.0.0.1:69596") != 0);
    check("port 0 refused", json_out_add("udp://127.0.0.1:0") != 0);
    check("named port refused", json_out_add("udp://127.0.0.1:http") != 0);

    fprintf(stderr, "Shutdown with a slow but active reader\n");
    {
        int p3[2];
        if (pipe(p3) == 0) {
            int keep = dup(STDOUT_FILENO);
            dup2(p3[1], STDOUT_FILENO);
            close(p3[1]);
            if (json_out_open("-", "T") == 0) {
                for (int i = 0; i < 5000; i++) json_out_error("slow");
                pid_t child = fork();
                if (child == 0) {           /* drains 512 bytes every 50 ms */
                    char b[512];
                    for (;;) { if (read(p3[0], b, sizeof b) <= 0) _exit(0); usleep(50000); }
                }
                struct timespec t0;
                clock_gettime(CLOCK_MONOTONIC, &t0);
                json_out_close();
                double ms = ms_since(&t0);
                check("close returns within 3 s with a slow reader", ms < 3000.0);
                if (child > 0) {
                    kill(child, SIGKILL);
                    waitpid(child, NULL, 0);
                }
            }
            close(p3[0]);
            dup2(keep, STDOUT_FILENO);
            close(keep);
        }
    }

    fprintf(stderr, "Shutdown with a reader that keeps the pipe open without reading\n");
    {
        int p2[2];
        if (pipe(p2) == 0) {
            int keep = dup(STDOUT_FILENO);
            dup2(p2[1], STDOUT_FILENO);
            close(p2[1]);
            if (json_out_open("-", "T") == 0) {
                for (int i = 0; i < 5000; i++) json_out_error("stall");
                struct timespec t0;
                clock_gettime(CLOCK_MONOTONIC, &t0);
                json_out_close();
                double ms = ms_since(&t0);
                check("close returns within 3 s", ms < 3000.0);
                check("unwritten events counted as dropped", json_out_dropped() > 0);
            } else {
                check("json_out_open pipe", 0);
            }
            close(p2[0]);
            dup2(keep, STDOUT_FILENO);
            close(keep);
        }
    }
    dup2(saved, STDOUT_FILENO);

    if (dump) fclose(dump);
    fprintf(stderr, "\n===== RESULTS: %d passed, %d failed =====\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
