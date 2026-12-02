#pragma once

#include "dashboard.h"
#include "esp_netif.h"

/* Private interface between the Wi-Fi worker and the HTTP server. */
#define NETWORK_SCAN_MAX 12
typedef struct {
    char sta_ip[16], ap_ip[16];
    const char *result;   /* idle, testing, saved, failed, storage */
    const char *link;     /* offline, connecting, online, retry */
    const char *scan_state; /* idle, scanning, ready (possibly empty), error */
    bool wifi_configured, scanning;
    unsigned count;
    char networks[NETWORK_SCAN_MAX][33];
} portal_network_t;

void network_public_status(portal_network_t *out);
/* Device-specific .local target for the STA, or "" if the responder is unavailable.
 * The returned string is immutable and can be retained across network transitions. */
const char *network_lan_host(void);
/* Keep the AP usable until HTTP has sent the acceptance response. */
esp_err_t network_prepare_wifi(const char *ssid, const char *password);
void network_finish_wifi_request(bool response_sent);
/* Opt in to a bounded AP receipt window after the candidate obtains an IP and commits. */
void network_finish_handoff_request(bool response_sent);
void network_handoff_ack(void);
esp_err_t network_request_scan(void);
esp_err_t network_portal_start(esp_netif_t *sta, esp_netif_t *ap);
void network_random_string(char *out, size_t length);
void network_wipe(void *buffer, size_t size);
