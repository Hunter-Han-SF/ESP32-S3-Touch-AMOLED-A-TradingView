#pragma once

#include "dashboard.h"
#include "esp_netif.h"

/* Private interface between the Wi-Fi worker and the HTTP server. */
#define NETWORK_SCAN_MAX 12
typedef struct {
    char sta_ip[16], ap_ip[16];
    const char *result;   /* idle, testing, saved, failed, storage */
    const char *link;     /* offline, connecting, online, retry */
    bool scanning;
    unsigned count;
    char networks[NETWORK_SCAN_MAX][33];
} portal_network_t;

void network_public_status(portal_network_t *out);
esp_err_t network_try_wifi(const char *ssid, const char *password);
esp_err_t network_request_scan(void);
esp_err_t network_portal_start(esp_netif_t *sta, esp_netif_t *ap);
void network_random_string(char *out, size_t length);
void network_wipe(void *buffer, size_t size);
