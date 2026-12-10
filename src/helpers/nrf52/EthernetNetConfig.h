#pragma once
// custom.4a: persistent network settings for the RAK13800 Ethernet module.
// Plain data + validation only (no Ethernet library dependency), so it can be host-tested.

#include <stdint.h>
#include <string.h>
#include <stdio.h>

#define ETH_NETCFG_VERSION   1
#define ETH_MODE_DHCP        0
#define ETH_MODE_STATIC      1
#define ETH_NTP_HOST_LEN     40

struct EthNetConfig {
  uint8_t version;
  uint8_t mode;                  // ETH_MODE_DHCP / ETH_MODE_STATIC
  uint8_t ip[4], mask[4], gw[4], dns[4];
  uint8_t ntp_on;                // 1 = sync the clock via NTP
  char ntp_host[ETH_NTP_HOST_LEN];   // host name or dotted IP
};

static inline void ethNetConfigDefaults(EthNetConfig* c) {
  memset(c, 0, sizeof(*c));
  c->version = ETH_NETCFG_VERSION;
  c->mode = ETH_MODE_DHCP;
  c->ntp_on = 1;
  strcpy(c->ntp_host, "pool.ntp.org");
}

// strict dotted quad: 4 decimal parts 0..255, no leading/trailing junk. Returns pointer after it, NULL on error
static inline const char* ethParseIp(const char* s, uint8_t out[4]) {
  for (int i = 0; i < 4; i++) {
    if (*s < '0' || *s > '9') return NULL;
    int v = 0, digits = 0;
    while (*s >= '0' && *s <= '9') {
      v = v * 10 + (*s - '0'); s++;
      if (++digits > 3 || v > 255) return NULL;
    }
    out[i] = (uint8_t)v;
    if (i < 3) { if (*s != '.') return NULL; s++; }
  }
  if (*s != 0 && *s != ' ') return NULL;
  return s;
}

static inline uint32_t ethIpU32(const uint8_t a[4]) {
  return ((uint32_t)a[0] << 24) | ((uint32_t)a[1] << 16) | ((uint32_t)a[2] << 8) | a[3];
}

// NULL if ok, otherwise a short English error text
static inline const char* ethValidateStatic(const uint8_t ip[4], const uint8_t mask[4], const uint8_t gw[4], const uint8_t dns[4]) {
  uint32_t m = ethIpU32(mask), i = ethIpU32(ip), g = ethIpU32(gw), d = ethIpU32(dns);
  if (m == 0 || m == 0xFFFFFFFFUL) return "bad netmask";
  if (((~m + 1) & ~m) != 0) return "netmask not contiguous";
  if (i == 0 || ip[0] == 127 || ip[0] >= 224) return "bad ip";
  if ((i & ~m) == 0 || (i & ~m) == (~m)) return "ip is network/broadcast address";
  if ((g & m) != (i & m)) return "gateway not in the same network";
  if (g == i) return "gateway equals ip";
  if ((g & ~m) == 0 || (g & ~m) == (~m)) return "bad gateway";
  if (d == 0 || dns[0] == 127 || dns[0] >= 224) return "bad dns";
  return NULL;
}

static inline bool ethNtpHostValid(const char* h) {
  size_t n = strlen(h);
  if (n == 0 || n >= ETH_NTP_HOST_LEN) return false;
  for (size_t i = 0; i < n; i++) {
    char c = h[i];
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-')) return false;
  }
  return true;
}

static inline void ethFmtIp(char* dst, const uint8_t a[4]) {
  sprintf(dst, "%u.%u.%u.%u", a[0], a[1], a[2], a[3]);
}
