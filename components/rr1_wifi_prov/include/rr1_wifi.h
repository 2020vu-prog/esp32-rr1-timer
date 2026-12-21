#pragma once

/* Provision (if needed) and connect Wi-Fi; blocks until an IP is obtained. */
void rr1WifiProv(void);

/* Dotted-quad station IP, or "" while disconnected. */
extern char wifi_ip[20];
