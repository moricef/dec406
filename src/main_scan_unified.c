/**
 * @file main_scan_unified.c
 * @brief dec406_scan — unified real-time FGB+SGB scanner with auto hardware detection.
 *
 * Detects connected SDR hardware (Airspy Mini, RTL-SDR, PlutoSDR, HackRF One) and uses the first
 * available backend. The spectral burst detector and FGB/SGB decoders are
 * shared across all backends via the scanner module.
 *
 * Usage: dec406_scan <freq_start> <freq_end> [gain] [extra]
 *   e.g. dec406_scan 406.0M 406.1M
 *        dec406_scan 431.9M 432.0M 15
 */

#define _GNU_SOURCE
#include "backend.h"
#include "compat.h"
#include "diag_log.h"
#include "dsss_demod.h"
#include "scan_alert.h"
#include "scanner.h"
#include "json_out.h"
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

static volatile sig_atomic_t running = 1;
static void on_sigint(int s) { (void)s; running = 0; }

/* --stop-on-eof: a parent program stops the scanner by closing its stdin,
 * which works the same on Windows, where it cannot send SIGINT. */
static void *stdin_main(void *arg) {
    (void)arg;
    char buf[256];
    while (read(STDIN_FILENO, buf, sizeof buf) > 0) { }
    running = 0;
    return NULL;
}

static void *process_main(void *arg) {
    scanner_process((scanner_t *)arg);
    return NULL;
}

static double parse_freq(const char *s) {
    char *end;
    double v = strtod(s, &end);
    switch (*end) {
    case 'k': case 'K': v *= 1e3; break;
    case 'M': v *= 1e6; break;
    case 'G': v *= 1e9; break;
    }
    return v;
}

static const backend_ops_t *backends[] = {
#ifdef HAVE_AIRSPY
    &backend_airspy,
#endif
#ifdef HAVE_RTLSDR
    &backend_rtlsdr,
#endif
#ifdef HAVE_PLUTO
    &backend_pluto,
#endif
#ifdef HAVE_HACKRF
    &backend_hackrf,
#endif
    NULL
};

const backend_ops_t *backend_find_by_name(const char *name) {
    if (!name || !*name) return NULL;
    for (int i = 0; backends[i]; i++) {
        if (strcasecmp(name, backends[i]->name) == 0)
            return backends[i];
        if ((strcasecmp(name, "rtl") == 0) &&
            strcmp(backends[i]->name, "RTL-SDR") == 0)
            return backends[i];
        if ((strcasecmp(name, "airspy") == 0) &&
            strcmp(backends[i]->name, "Airspy Mini") == 0)
            return backends[i];
        if ((strcasecmp(name, "pluto") == 0) &&
            strcmp(backends[i]->name, "PlutoSDR") == 0)
            return backends[i];
        if ((strcasecmp(name, "hackrf") == 0 || strcasecmp(name, "hackrf one") == 0) &&
            strcmp(backends[i]->name, "HackRF One") == 0)
            return backends[i];
    }
    return NULL;
}

int main(int argc, char **argv) {
    compat_init();

    /* Options may appear anywhere; the remaining arguments are positional. */
    const char *json_dest[JSON_MAX_SINKS];
    int n_json = 0;
    const char *station = getenv("DEC406_STATION");
    const char *mail_config = "data/config_mail.txt";
    int alert_json = 0;
    int stop_on_eof = 0;
    int nargs = 0;
    for (int i = 0; i < argc; i++) {
        if (i > 0 && strcmp(argv[i], "--json") == 0 && i + 1 < argc) {
            if (n_json == JSON_MAX_SINKS) {
                fprintf(stderr, "ERROR: at most %d --json outputs\n", JSON_MAX_SINKS);
                return 1;
            }
            json_dest[n_json++] = argv[++i];
        }
        else if (i > 0 && strcmp(argv[i], "--station") == 0 && i + 1 < argc)
            station = argv[++i];
        else if (i > 0 && strcmp(argv[i], "--mail-config") == 0 && i + 1 < argc)
            mail_config = argv[++i];
        else if (i > 0 && strcmp(argv[i], "--stop-on-eof") == 0)
            stop_on_eof = 1;
        else if (i > 0 && strcmp(argv[i], "--alert-delivery") == 0 && i + 1 < argc) {
            const char *d = argv[++i];
            if (strcmp(d, "json") == 0) alert_json = 1;
            else if (strcmp(d, "mail") != 0) {
                fprintf(stderr, "ERROR: --alert-delivery mail|json\n");
                return 1;
            }
        }
        else
            argv[nargs++] = argv[i];
    }
    argc = nargs;

    if (argc < 3) {
        fprintf(stderr,
                "Usage: %s <freq_start> <freq_end> [gain] [extra]"
                " [--json -|file|udp://host:port]... [--station id] [--mail-config file]"
                " [--alert-delivery mail|json] [--stop-on-eof]\n"
                "  e.g. %s 406.0M 406.1M\n"
                "       %s 431.9M 432.0M 15\n"
                "       %s 406.0M 406.1M --json receptions.jsonl --json udp://192.168.1.50:4060\n"
                "\n"
        "Set DEC406_BACKEND=rtl|airspy|pluto|hackrf to force a device.\n"
        "--json - writes JSON Lines on stdout and moves the text output to stderr;\n"
        "--json may be repeated, every event goes to every output.\n"
        "The station id may also come from DEC406_STATION.\n"
        "--mail-config: alert mail settings (default data/config_mail.txt).\n"
        "--alert-delivery json: alerts become JSON alert events (status requested,\n"
        "  with the mail subject and text) for the JSON reader to send; no sendemail.\n"
        "--stop-on-eof: stop when standard input closes.\n",
                argv[0], argv[0], argv[0], argv[0]);
        return 1;
    }
    for (int k = 0; k < n_json; k++) {
        if (json_out_add(json_dest[k]) != 0) {
            fprintf(stderr, "ERROR: cannot open JSON output %s\n", json_dest[k]);
            return 1;
        }
    }
    if (n_json && json_out_start(station) != 0) {
        fprintf(stderr, "ERROR: cannot start the JSON output\n");
        return 1;
    }
    if (n_json) scan_alert_set_reporter(json_out_alert);

    double f1 = parse_freq(argv[1]);
    double f2 = parse_freq(argv[2]);
    if (f2 < f1) { double t = f1; f1 = f2; f2 = t; }
    int gain = (argc > 3) ? atoi(argv[3]) : -1;
    int extra = (argc > 4) ? atoi(argv[4]) : 0;

    double center_hz = (f1 + f2) / 2.0;
    double span = f2 - f1;

    printf("dec406_scan — unified FGB+SGB real-time decoder\n");
    printf("  band    : %.3f - %.3f MHz   (span %.0f kHz)\n",
           f1 / 1e6, f2 / 1e6, span / 1e3);
    printf("  center  : %.3f MHz\n", center_hz / 1e6);
    if (center_hz > 1e9) {
        dsss_set_long_acquisition(1);
        printf("  SGB acq : long second attempt (satellite downlink)\n");
    }
    fflush(stdout);

    const char *forced = getenv("DEC406_BACKEND");
    const backend_ops_t *ops = NULL;

    if (forced && *forced) {
        ops = backend_find_by_name(forced);
        if (!ops) {
            fprintf(stderr, "ERROR: unsupported DEC406_BACKEND=%s\n", forced);
            return 1;
        }
        printf("  backend : forced by DEC406_BACKEND=%s\n", forced);
    } else {
        for (int i = 0; backends[i]; i++) {
            printf("  probing : %s ... ", backends[i]->name);
            fflush(stdout);
            if (backends[i]->probe()) {
                printf("found\n");
                ops = backends[i];
                break;
            }
            printf("not found\n");
        }
    }

    if (!ops) {
        fprintf(stderr, "ERROR: no supported SDR hardware found\n");
        return 1;
    }

    uint32_t samp_rate;
    backend_t *backend = ops->open((uint32_t)center_hz, &samp_rate, gain, extra);
    if (!backend) {
        fprintf(stderr, "ERROR: failed to open %s\n", ops->name);
        return 1;
    }

    const char *using_name = ops->model ? ops->model(backend) : NULL;
    printf("  using   : %s\n", using_name ? using_name : ops->name);

    printf("  rate    : %.4f MSPS   (SPS=%.1f for SGB)\n",
           samp_rate / 1e6, (double)samp_rate / 38400.0);
    if (gain >= 0)
        printf("  gain    : %d\n", gain);
    else if (ops->has_agc)
        printf("  gain    : auto (hardware AGC)\n");
    else
        printf("  gain    : backend default\n");
    if (strcmp(ops->name, "RTL-SDR") == 0)
        printf("  %-8s: %d\n", "ppm", extra);
    else if (strcmp(ops->name, "HackRF One") == 0)
        printf("  %-8s: %d\n", "amp", extra);
    else
        printf("  %-8s: %d\n", "extra", extra);

    if (span > samp_rate)
        DWARN("WARNING: band span %.0f Hz > sample rate %u Hz\n", span, samp_rate);

    if (alert_json && !n_json) {
        fprintf(stderr, "ERROR: --alert-delivery json needs a --json output\n");
        return 1;
    }
    int alerts_ok;
    if (alert_json) {
        scan_alert_set_json_delivery();
        alerts_ok = 1;
    } else {
#ifdef _WIN32
        (void)mail_config;   /* no sendemail on Windows */
        alerts_ok = 0;
#else
        alerts_ok = (scan_alert_load_config(mail_config) == 0);
#endif
    }
    printf("  alerts  : %s\n", !alerts_ok ? "disabled" : alert_json ? "enabled, sent by the JSON reader" : "enabled");
    if (alerts_ok && !alert_json) scan_alert_print_config_summary();
    printf("\n");
    fflush(stdout);

    scanner_t scanner;
    if (scanner_init(&scanner, samp_rate, center_hz, f1, f2, ops->dc_guard_bins) < 0) {
        fprintf(stderr, "ERROR: scanner_init failed\n");
        ops->close(backend);
        return 1;
    }

    scanner.receiver_name = using_name ? using_name : ops->name;
    for (int k = 0; k < n_json; k++)
        printf("  json    : %s%s%s\n", json_dest[k],
               k == 0 && station && *station ? "   station " : "",
               k == 0 && station ? station : "");
    printf("  ring    : %.0f MB   (~%.1f s)\n\n",
           (double)SCANNER_RING_SAMPLES * sizeof(float complex) / 1e6,
           (double)SCANNER_RING_SAMPLES / samp_rate);
    fflush(stdout);

    compat_on_stop(on_sigint);
    if (stop_on_eof) {
        pthread_t t;
        if (pthread_create(&t, NULL, stdin_main, NULL) == 0) pthread_detach(t);
    }

    if (ops->start(backend, &scanner) != 0) {
        fprintf(stderr, "ERROR: backend start failed\n");
        scanner_free(&scanner);
        ops->close(backend);
        return 1;
    }

    pthread_t proc_t;
    int proc_started = pthread_create(&proc_t, NULL, process_main, &scanner) == 0;
    if (!proc_started) {
        DERR("ERROR: cannot start the detection thread\n");
        json_out_error("cannot start the detection thread");
    }

    /* A backend that loses its receiver stops the scanner by itself. */
    while (proc_started && running && scanner.running) usleep(100000);
    int failed = running != 0;
    if (failed && proc_started) {
        DERR("ERROR: the receiver stopped unexpectedly\n");
        json_out_error("the receiver stopped unexpectedly");
    }

    scanner_stop(&scanner);
    ops->stop(backend);
    if (proc_started) pthread_join(proc_t, NULL);

    ops->close(backend);
    /* Joins the decoders, which redirect stdout while they print a frame. */
    scanner_free(&scanner);
    printf("\nstopped — %lu ring overrun(s)\n", scanner.overruns);
    if (n_json) {
        json_out_close();
        unsigned long lost = json_out_dropped();
        printf("json    : %lu event(s) dropped\n", lost);
    }

    return failed ? 1 : 0;
}
