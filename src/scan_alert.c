/**
 * @file scan_alert.c
 * @brief Email alert + T.012 channel whitelist, ported from scan406.pl.
 */

#include "scan_alert.h"
#include "diag_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#ifndef _WIN32
#include <sys/wait.h>
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* SMTP / recipient settings, populated by scan_alert_load_config().
 * If load failed, alerts_enabled stays 0. */
static char smtp_server[128] = "";
static char smtp_user[128] = "";
static char smtp_pass[128] = "";
static char recipients[256] = "";
static int  alerts_enabled = 0;

/* T.012 Table H.2 distress channels (MHz). Same set as scan406.pl. */
static const double authorised_channels[] = {
    406.025,  /* B */
    406.028,  /* C */
    406.031,  /* D */
    406.037,  /* F */
    406.040,  /* G */
    406.049,  /* J */
    406.052,  /* K */
    406.061,  /* N */
    406.064,  /* O */
    406.073,  /* R */
    406.076,  /* S */
};
#define N_AUTH_CHAN (sizeof(authorised_channels) / sizeof(authorised_channels[0]))
#define CHAN_TOL_MHZ 0.002  /* ±2 kHz */

static int alert_mode_downlink(void);
static int parse_alert_center(double *lat, double *lon);
static double alert_radius_km(void);

static void rstrip(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n-1] == '\n' || s[n-1] == '\r' ||
                     s[n-1] == ' '  || s[n-1] == '\t')) {
        s[--n] = '\0';
    }
}

int scan_alert_load_config(const char *path) {
    FILE *fp = fopen(path, "r");
    if (!fp) {
        DWARN("scan_alert: config %s not found, alerts disabled\n", path);
        return -1;
    }
    char line[512];
    while (fgets(line, sizeof line, fp)) {
        rstrip(line);
        if (line[0] == '#' || line[0] == '\0') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *key = line;
        const char *val = eq + 1;
        if      (!strcmp(key, "smtp_serveur"))   snprintf(smtp_server, sizeof smtp_server, "%s", val);
        else if (!strcmp(key, "utilisateur"))    snprintf(smtp_user,   sizeof smtp_user,   "%s", val);
        else if (!strcmp(key, "password"))       snprintf(smtp_pass,   sizeof smtp_pass,   "%s", val);
        else if (!strcmp(key, "destinataires"))  snprintf(recipients,  sizeof recipients,  "%s", val);
    }
    fclose(fp);

    if (!smtp_server[0] || !smtp_user[0] || !smtp_pass[0] || !recipients[0]) {
        DWARN("scan_alert: config %s incomplete, alerts disabled\n", path);
        return -1;
    }
    alerts_enabled = 1;
    return 0;
}

void scan_alert_print_config_summary(void) {
    printf("  mail smtp : %s\n", smtp_server);
    printf("  mail user : %s\n", smtp_user);
    printf("  mail to   : %s\n", recipients);
    printf("  alert mode: %s\n", alert_mode_downlink() ? "downlink" : "direct");
    if (alert_mode_downlink()) {
        double lat = 0.0, lon = 0.0;
        double radius = alert_radius_km();
        if (parse_alert_center(&lat, &lon) && radius > 0.0) {
            printf("  alert area: %.5f,%.5f radius %.0f km\n", lat, lon, radius);
        } else {
            printf("  alert area: invalid\n");
        }
    }
}

const char *scan_alert_extract_hex_id(const char *body) {
    if (!body) return NULL;
    const char *p = strstr(body, "Hex ID:");
    if (!p) return NULL;
    p += 7;  /* strlen("Hex ID:") */
    while (*p == ' ' || *p == '\t') p++;
    static char id[64];
    size_t n = 0;
    while (n < sizeof(id) - 1 && *p && *p != '\n' && *p != '\r' && *p != ' ') {
        id[n++] = *p++;
    }
    id[n] = '\0';
    return n > 0 ? id : NULL;
}

/* Repetition tracker. Real distress beacons repeat every ~50 s for
 * hours; bench tests and one-shot transmissions don't. Confirming a
 * second sighting of the same Hex ID within REPEAT_WINDOW_SEC
 * filters out single-burst false positives (e.g. Airbus ground tests
 * on channel B observed at firmin). */
#define REPEAT_MAX_SEEN     64
#define REPEAT_WINDOW_SEC   180   /* 3 minutes */

static struct {
    char   hex_id[64];
    time_t last_seen;
} seen[REPEAT_MAX_SEEN];
static int seen_n = 0;

int scan_alert_is_repeat(const char *hex_id) {
    if (!hex_id || !*hex_id) return 0;
    time_t now = time(NULL);

    for (int i = 0; i < seen_n; i++) {
        if (strcmp(seen[i].hex_id, hex_id) == 0) {
            int delta = (int)(now - seen[i].last_seen);
            seen[i].last_seen = now;
            return (delta <= REPEAT_WINDOW_SEC) ? 1 : 0;
        }
    }

    /* New entry. Evict the oldest if the table is full. */
    int slot;
    if (seen_n < REPEAT_MAX_SEEN) {
        slot = seen_n++;
    } else {
        slot = 0;
        time_t oldest = seen[0].last_seen;
        for (int i = 1; i < REPEAT_MAX_SEEN; i++) {
            if (seen[i].last_seen < oldest) {
                oldest = seen[i].last_seen;
                slot = i;
            }
        }
    }
    snprintf(seen[slot].hex_id, sizeof seen[slot].hex_id, "%s", hex_id);
    seen[slot].last_seen = now;
    return 0;
}

int scan_alert_freq_authorised(double freq_mhz) {
    for (size_t i = 0; i < N_AUTH_CHAN; i++) {
        double c = authorised_channels[i];
        if (freq_mhz >= c - CHAN_TOL_MHZ && freq_mhz <= c + CHAN_TOL_MHZ)
            return 1;
    }
    return 0;
}

int scan_alert_test_mode(void) {
    /* 0=disabled, 1=all beacons, 2=SGB only */
    const char *e = getenv("DEC406_ALERT_TEST");
    if (!e || !*e) return 0;
    return atoi(e);
}

static int alert_mode_downlink(void) {
    const char *mode = getenv("DEC406_ALERT_MODE");
    return mode && strcmp(mode, "downlink") == 0;
}

static int parse_alert_center(double *lat, double *lon) {
    const char *e = getenv("DEC406_ALERT_CENTER");
    if (!e || !*e) return 0;
    char *end = NULL;
    double a = strtod(e, &end);
    if (end == e || *end != ',') return 0;
    const char *lon_start = end + 1;
    double b = strtod(lon_start, &end);
    if (end == lon_start || (end && *end != '\0')) return 0;
    if (!isfinite(a) || !isfinite(b) ||
        a < -90.0 || a > 90.0 || b < -180.0 || b > 180.0) return 0;
    *lat = a;
    *lon = b;
    return 1;
}

static double alert_radius_km(void) {
    const char *e = getenv("DEC406_ALERT_RADIUS_KM");
    if (!e || !*e) return -1.0;
    char *end = NULL;
    double r = strtod(e, &end);
    if (end == e || (end && *end != '\0') || !isfinite(r) || r <= 0.0) return -1.0;
    return r;
}

static int parse_position_line(const char *line, double *lat, double *lon) {
    const char *p = strchr(line, ':');
    if (!p) return 0;
    p++;

    char *end = NULL;
    double a = strtod(p, &end);
    if (end == p) return 0;
    p = end;
    while (*p && *p != 'N' && *p != 'S') p++;
    if (*p != 'N' && *p != 'S') return 0;
    char ns = *p++;

    while (*p && *p != ',') p++;
    if (*p != ',') return 0;
    p++;

    double b = strtod(p, &end);
    if (end == p) return 0;
    p = end;
    while (*p && *p != 'E' && *p != 'W') p++;
    if (*p != 'E' && *p != 'W') return 0;
    char ew = *p;

    if (ns == 'S') a = -a;
    if (ew == 'W') b = -b;
    if (a < -90.0 || a > 90.0 || b < -180.0 || b > 180.0) return 0;
    *lat = a;
    *lon = b;
    return 1;
}

static int scan_alert_extract_position(const char *body, double *lat, double *lon) {
    if (!body) return 0;
    const char *keys[] = {
        "Composite position:",
        "Position:",
        "Coordinates:",
        "Position (PDF-1):",
        NULL
    };

    for (int k = 0; keys[k]; k++) {
        const char *p = body;
        while ((p = strstr(p, keys[k])) != NULL) {
            const char *end = strchr(p, '\n');
            size_t n = end ? (size_t)(end - p) : strlen(p);
            char line[160];
            if (n >= sizeof line) n = sizeof line - 1;
            memcpy(line, p, n);
            line[n] = '\0';
            if (parse_position_line(line, lat, lon))
                return 1;
            p += strlen(keys[k]);
        }
    }
    return 0;
}

static double haversine_km(double lat1, double lon1, double lat2, double lon2) {
    const double r = 6371.0;
    double p1 = lat1 * M_PI / 180.0;
    double p2 = lat2 * M_PI / 180.0;
    double dp = (lat2 - lat1) * M_PI / 180.0;
    double dl = (lon2 - lon1) * M_PI / 180.0;
    double a = sin(dp / 2.0) * sin(dp / 2.0) +
               cos(p1) * cos(p2) * sin(dl / 2.0) * sin(dl / 2.0);
    return 2.0 * r * atan2(sqrt(a), sqrt(1.0 - a));
}

int scan_alert_channel_allows(double freq_mhz, const char *body_text) {
    if (!alert_mode_downlink())
        return scan_alert_freq_authorised(freq_mhz);

    double center_lat = 0.0, center_lon = 0.0;
    double radius = alert_radius_km();
    if (!parse_alert_center(&center_lat, &center_lon) || radius <= 0.0) {
        DWARN("scan_alert: downlink mode needs DEC406_ALERT_CENTER=lat,lon "
              "and DEC406_ALERT_RADIUS_KM\n");
        return 0;
    }

    double lat = 0.0, lon = 0.0;
    if (!scan_alert_extract_position(body_text, &lat, &lon)) {
        DIAG("scan_alert: downlink alert skipped (no valid decoded position)\n");
        return 0;
    }

    double d = haversine_km(center_lat, center_lon, lat, lon);
    if (d > radius) {
        DIAG("scan_alert: downlink alert skipped "
             "(position %.5f,%.5f is %.0f km from center, radius %.0f km)\n",
             lat, lon, d, radius);
        return 0;
    }

    DIAG("scan_alert: downlink alert allowed "
         "(position %.5f,%.5f is %.0f km from center, radius %.0f km)\n",
         lat, lon, d, radius);
    return 1;
}

scan_alert_exclusion_t scan_alert_exclusion(const dec406_result_t *r) {
    if (!r || !r->valid) return SCAN_ALERT_NOT_VALID;
    if (r->self_test) return SCAN_ALERT_SELF_TEST;
    if (r->test_protocol) return SCAN_ALERT_TEST_PROTOCOL;
    if (r->generation == DEC406_GEN_FGB) {
        if (r->orbitography) return SCAN_ALERT_ORBITOGRAPHY;
        if (r->id_not_available) return SCAN_ALERT_NO_IDENTIFICATION;
    }
    return SCAN_ALERT_ELIGIBLE;
}

const char *scan_alert_exclusion_name(scan_alert_exclusion_t e) {
    switch (e) {
        case SCAN_ALERT_ELIGIBLE:          return "eligible";
        case SCAN_ALERT_NOT_VALID:         return "not valid";
        case SCAN_ALERT_SELF_TEST:         return "self-test";
        case SCAN_ALERT_TEST_PROTOCOL:     return "test protocol";
        case SCAN_ALERT_ORBITOGRAPHY:      return "orbitography";
        case SCAN_ALERT_NO_IDENTIFICATION: return "no identification";
    }
    return "?";
}

int scan_alert_decide(const dec406_result_t *r, double freq_mhz, int test_mode) {
    if (test_mode) return 1;
    scan_alert_exclusion_t why = scan_alert_exclusion(r);
    if (why != SCAN_ALERT_ELIGIBLE) {
        DIAG("scan_alert: %s not alerted (%s)\n",
             r && r->hex_id[0] ? r->hex_id : "frame", scan_alert_exclusion_name(why));
        return 0;
    }
    /* Channel and zone first: a burst that may not alert is no sighting. */
    if (!scan_alert_result_allows(freq_mhz, r)) return 0;
    return scan_alert_is_repeat(r->hex_id);
}

int scan_alert_result_allows(double freq_mhz, const dec406_result_t *r) {
    if (!alert_mode_downlink())
        return scan_alert_freq_authorised(freq_mhz);

    double center_lat = 0.0, center_lon = 0.0;
    double radius = alert_radius_km();
    if (!parse_alert_center(&center_lat, &center_lon) || radius <= 0.0) {
        DWARN("scan_alert: downlink mode needs DEC406_ALERT_CENTER=lat,lon "
              "and DEC406_ALERT_RADIUS_KM\n");
        return 0;
    }
    if (!r || !r->has_position) {
        DIAG("scan_alert: downlink alert skipped (no valid decoded position)\n");
        return 0;
    }
    double d = haversine_km(center_lat, center_lon, r->lat, r->lon);
    if (d > radius) {
        DIAG("scan_alert: downlink alert skipped "
             "(position %.5f,%.5f is %.0f km from center, radius %.0f km)\n",
             r->lat, r->lon, d, radius);
        return 0;
    }
    DIAG("scan_alert: downlink alert allowed "
         "(position %.5f,%.5f is %.0f km from center, radius %.0f km)\n",
         r->lat, r->lon, d, radius);
    return 1;
}

/* MSB-first hex of n_bits bits. Buffer must hold (n_bits+3)/4 + 1 bytes.
 * Trailing bits in the last nibble are padded with zeros. */
static void bits_to_hex(const uint8_t *bits, size_t n_bits, char *out) {
    size_t n_nib = (n_bits + 3) / 4;
    for (size_t i = 0; i < n_nib; i++) {
        unsigned v = 0;
        for (int j = 0; j < 4; j++) {
            size_t bi = i * 4 + j;
            unsigned b = (bi < n_bits) ? (bits[bi] & 1u) : 0u;
            v = (v << 1) | b;
        }
        out[i] = (char)(v < 10 ? '0' + v : 'A' + v - 10);
    }
    out[n_nib] = '\0';
}

static scan_alert_reporter_fn reporter = NULL;

void scan_alert_set_reporter(scan_alert_reporter_fn fn) { reporter = fn; }

static int deliver_json = 0;

void scan_alert_set_json_delivery(void) {
    deliver_json = 1;
    alerts_enabled = 1;
}

static void report(unsigned id, const char *type, const char *hex_id,
                   double freq_mhz, int test_mode, const char *status, int exit_code,
                   const char *subject, const char *body) {
    if (!reporter) return;
    scan_alert_report_t r = { id, type, hex_id, freq_mhz, test_mode, status, exit_code, subject, body };
    reporter(&r);
}

#ifndef _WIN32   /* no sendemail on Windows: JSON delivery only */
typedef struct {
    unsigned id;
    char type[8];
    char hex_id[32];
    double freq_mhz;
    int test_mode;
    char cmd[2048];
    char body_path[96];
} mail_job_t;

/* Runs sendemail and reports how it ended; detached, so the TLS handshake
 * (about 1-2 s, more on a slow SMTP server) never blocks decoding. */
static void *mail_main(void *arg) {
    mail_job_t *j = arg;
    int rc = system(j->cmd);
    unlink(j->body_path);
    int code = (rc != -1 && WIFEXITED(rc)) ? WEXITSTATUS(rc) : -1;
    if (code != 0)
        DWARN("scan_alert: sending the %s alert for %s failed (exit %d)\n",
              j->type, j->hex_id, code);
    report(j->id, j->type, j->hex_id, j->freq_mhz, j->test_mode,
           code == 0 ? "sent" : "failed", code, NULL, NULL);
    free(j);
    return NULL;
}
#endif

int scan_alert_send(const char *type, double freq_mhz, double snr_db,
                    const uint8_t *bits, size_t n_bits,
                    const char *body_text) {
    return scan_alert_send_ex(type, freq_mhz, snr_db, bits, n_bits, body_text,
                              scan_alert_extract_hex_id(body_text));
}

int scan_alert_send_ex(const char *type, double freq_mhz, double snr_db,
                       const uint8_t *bits, size_t n_bits,
                       const char *body_text, const char *hex_id) {
    if (!alerts_enabled) return -1;
    static unsigned alert_id = 0;
    unsigned id = ++alert_id;
    if (!hex_id) hex_id = "";

    time_t now = time(NULL);
    struct tm tm_utc;
    gmtime_r(&now, &tm_utc);
    char utc[64];
    strftime(utc, sizeof utc, "%Y-%m-%d %H:%M:%S UTC", &tm_utc);

    char hex[256];
    bits_to_hex(bits, n_bits, hex);

    size_t text_size = strlen(body_text) + 1024;
    char *text = malloc(text_size);
    if (!text) {
        report(id, type, hex_id, freq_mhz, scan_alert_test_mode(), "failed", -1, NULL, NULL);
        return -1;
    }
    snprintf(text, text_size,
            "%s"
            "Date     : %s\n"
            "Type     : %s\n"
            "Frequence: %.4f MHz\n"
            "SNR      : %.0f dB\n"
            "Hex frame: %s\n"
            "\n"
            "%s",
            scan_alert_test_mode() ? "*** DEC406_ALERT_TEST — alert filters bypassed.\n"
                                     "*** This is NOT a distress alert.\n\n" : "",
            utc, type, freq_mhz, snr_db, hex, body_text);

    char subject[128];
    snprintf(subject, sizeof subject,
             "%sAlerte_Balise_406 [%s] f=%.4f MHz",
             scan_alert_test_mode() ? "[TEST] " : "", type, freq_mhz);

    /* The program reading the JSON events sends the mail (graywolf). */
    if (deliver_json) {
        report(id, type, hex_id, freq_mhz, scan_alert_test_mode(), "requested", 0, subject, text);
        free(text);
        return 0;
    }

#ifdef _WIN32
    free(text);
    report(id, type, hex_id, freq_mhz, scan_alert_test_mode(), "failed", -1, NULL, NULL);
    return -1;
#else
    /* Unique body file name: several alerts may be in flight at once. */
    static unsigned counter = 0;
    char body_path[96];
    snprintf(body_path, sizeof body_path,
             "/tmp/scan406_mail_%d_%lld_%u.txt",
             (int)getpid(), (long long)now, ++counter);
    FILE *fp = fopen(body_path, "w");
    if (!fp) {
        DWARN("scan_alert: cannot open %s\n", body_path);
        free(text);
        return -1;
    }
    fputs(text, fp);
    fclose(fp);
    free(text);

    /* sendemail runs in a detached thread (mail_main) so the TLS handshake
     * doesn't block the decode pipeline (caused ring overruns on SGB bursts). */
    mail_job_t *j = calloc(1, sizeof *j);
    if (!j) {
        unlink(body_path);
        report(id, type, hex_id, freq_mhz, scan_alert_test_mode(), "failed", -1, NULL, NULL);
        return -1;
    }
    j->id = id;
    snprintf(j->type, sizeof j->type, "%s", type);
    snprintf(j->hex_id, sizeof j->hex_id, "%s", hex_id);
    j->freq_mhz = freq_mhz;
    j->test_mode = scan_alert_test_mode();
    snprintf(j->body_path, sizeof j->body_path, "%s", body_path);
    snprintf(j->cmd, sizeof j->cmd,
             "sendemail -f '%s' -u '%s' -t '%s' -s '%s' "
             "-o tls=yes -o message-file='%s' "
             "-xu '%s' -xp '%s' 2>/dev/null 1>/dev/null",
             smtp_user, subject, recipients, smtp_server,
             body_path, smtp_user, smtp_pass);

    report(id, type, hex_id, freq_mhz, j->test_mode, "sending", 0, NULL, NULL);
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    int started = pthread_create(&th, &at, mail_main, j) == 0;
    pthread_attr_destroy(&at);
    if (!started) {
        DWARN("scan_alert: cannot start the mail thread for %.4f MHz\n", freq_mhz);
        unlink(body_path);
        report(id, type, hex_id, freq_mhz, j->test_mode, "failed", -1, NULL, NULL);
        free(j);
        return -1;
    }
    return 0;
#endif
}
