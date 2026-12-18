/**
 * @file scan_alert.h
 * @brief Email alert on decoded 406 MHz beacon, T.012 channel whitelist.
 *
 * Ports the scan406.pl alerting behaviour: when a beacon decodes on an
 * authorised distress channel (Table H.2 of T.012), send an email via
 * `sendemail` with the human-readable decode block as the body.
 *
 * The decoder remains running and prints to stdout regardless; the alert
 * is a side-effect emitted only when the frequency is whitelisted and a
 * configuration file is present.
 */
#ifndef SCAN_ALERT_H
#define SCAN_ALERT_H

#include <stddef.h>
#include <stdint.h>

#include "dec406_result.h"

/* Load SMTP / recipient settings from a key=value file.
 *   smtp_serveur=smtp.gmail.com:587
 *   utilisateur=user@example.org
 *   password=...
 *   destinataires=a@b.com,c@d.fr
 * Returns 0 on success, -1 if the file is absent or unreadable
 * (alerts are then disabled). Safe to call once at startup. */
int scan_alert_load_config(const char *path);

/* Print the loaded SMTP/user/recipient settings without the password.
 * Intended for scanner startup logs, after scan_alert_load_config()
 * returned success. */
void scan_alert_print_config_summary(void);

/* 1 if the frequency falls in a T.012 Table H.2 distress channel
 * (±2 kHz tolerance), 0 otherwise. */
int scan_alert_freq_authorised(double freq_mhz);

/* Alert routing policy.
 * Default mode: direct 406 MHz, require a whitelisted T.012 channel.
 * Downlink mode: set DEC406_ALERT_MODE=downlink and require a decoded
 * position inside DEC406_ALERT_CENTER=lat,lon and DEC406_ALERT_RADIUS_KM.
 * Returns 1 if an otherwise valid alert may be mailed. */
int scan_alert_channel_allows(double freq_mhz, const char *body_text);

/* How an alert mail went: reported once with status "sending" when it is
 * handed to sendemail, then "sent" or "failed" (exit_code from sendemail,
 * -1 when it could not run). Called from the mail thread. */
typedef struct {
    unsigned alert_id;
    const char *type;      /* "FGB" or "SGB" */
    const char *hex_id;
    double freq_mhz;
    int test_mode;         /* DEC406_ALERT_TEST was set */
    const char *status;
    int exit_code;
    const char *subject;   /* "requested" only: the mail to send */
    const char *body;
} scan_alert_report_t;
typedef void (*scan_alert_reporter_fn)(const scan_alert_report_t *r);
void scan_alert_set_reporter(scan_alert_reporter_fn fn);

/* Alerts are not mailed by sendemail but reported once with status
 * "requested", subject and body, for the program reading the JSON events
 * to send. Turns alerts on without a mail settings file. */
void scan_alert_set_json_delivery(void);

/* Same as scan_alert_send with the Hex ID given instead of read from the text. */
int scan_alert_send_ex(const char *type, double freq_mhz, double snr_db,
                       const uint8_t *bits, size_t n_bits,
                       const char *body_text, const char *hex_id);

/* Send an alert email. body_text is the full human-readable decode
 * (multi-line). type is "FGB" or "SGB". A summary header (timestamp,
 * type, freq, snr, hex frame) is prepended automatically.
 * Returns 0 on success, -1 if alerts are disabled or sendemail fails. */
int scan_alert_send(const char *type, double freq_mhz, double snr_db,
                    const uint8_t *bits, size_t n_bits,
                    const char *body_text);

/* 1 when DEC406_ALERT_TEST is set in the environment. Callers then skip
 * their own filters (real-distress flag, repetition, channel whitelist)
 * so that any decoded beacon fires a mail. Meant to exercise the alert
 * path end to end: test beacons can never trigger it otherwise. Alerts
 * sent in this mode carry a [TEST] subject prefix and a banner in the
 * body, so they can never be mistaken for a genuine distress alert. */
int scan_alert_test_mode(void);

/* Extract the Hex ID from a decode block (matches the "Hex ID:" line
 * printed by dec406_v1g/dec406_v2g). Returns a pointer into a static
 * buffer (overwritten on next call), or NULL if no Hex ID line is
 * found. */
const char *scan_alert_extract_hex_id(const char *body);

/* Repetition tracker: returns 1 if the given Hex ID was already seen
 * within the last REPEAT_WINDOW_SEC seconds (confirmed repetition,
 * caller should send the alert), 0 otherwise (first sighting or stale
 * entry — record and stay silent). Discriminates real beacons (which
 * repeat every ~50 s) from one-shot bench tests. */
int scan_alert_is_repeat(const char *hex_id);

/* Why a decoded frame must not raise a distress alert, decided from the
 * structured result. Checked before scan_alert_is_repeat() so that an
 * excluded frame never counts as a sighting. */
typedef enum {
    SCAN_ALERT_ELIGIBLE = 0,
    SCAN_ALERT_NOT_VALID,          /* not accepted by the decoder */
    SCAN_ALERT_SELF_TEST,          /* self-test sync (FGB) or PRN (SGB) */
    SCAN_ALERT_TEST_PROTOCOL,      /* test protocol or test coding */
    SCAN_ALERT_ORBITOGRAPHY,       /* FGB system reference beacon */
    SCAN_ALERT_NO_IDENTIFICATION   /* FGB identification not available */
} scan_alert_exclusion_t;

scan_alert_exclusion_t scan_alert_exclusion(const dec406_result_t *r);
const char *scan_alert_exclusion_name(scan_alert_exclusion_t e);

/* Same policy as scan_alert_channel_allows(), with the position taken from
 * the structured result instead of the text. */
int scan_alert_result_allows(double freq_mhz, const dec406_result_t *r);

/* Whole alert decision for one decoded frame: test_mode (DEC406_ALERT_TEST)
 * bypasses every filter; otherwise an excluded frame is logged and never
 * recorded as a sighting, then the repetition gate and the channel or zone
 * filter apply. Not thread-safe: callers serialize it. */
int scan_alert_decide(const dec406_result_t *r, double freq_mhz, int test_mode);

#endif /* SCAN_ALERT_H */
