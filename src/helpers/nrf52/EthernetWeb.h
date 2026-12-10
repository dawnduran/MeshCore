#pragma once
// custom.4b: tiny HTTP server (port 80) on the RAK13800 / W5100S.
// One connection at a time, "Connection: close", non-blocking reading in loop().
// Include after EthernetCLI.h. The application sets 'web_handler'.

#if defined(ETHERNET_ENABLED) && defined(ETHERNET_WEB)

#include <helpers/WebCore.h>
#include <nrf_soc.h>
#include <nrf_sdm.h>
#include <stdarg.h>

#ifndef ETHERNET_WEB_PORT
  #define ETHERNET_WEB_PORT  80
#endif
#define WEB_REQ_TIMEOUT_MS   5000UL

typedef void (*WebHandler)(WebRequest& req, EthernetClient& out);

static EthernetServer web_server(ETHERNET_WEB_PORT);
static EthernetClient web_client;
static WebRequest web_req;
static unsigned long web_started = 0;
static bool web_listening = false;
static WebHandler web_handler = NULL;

// hardware random bytes (SoftDevice API if it is enabled, else the RNG peripheral directly)
static void web_random(uint8_t* out, size_t n) {
  uint8_t sd_en = 0;
  sd_softdevice_is_enabled(&sd_en);
  if (sd_en) {
    size_t got = 0;
    while (got < n) {
      uint8_t avail = 0;
      sd_rand_application_bytes_available_get(&avail);
      if (avail == 0) continue;
      uint8_t take = (n - got) < avail ? (uint8_t)(n - got) : avail;
      if (sd_rand_application_vector_get(out + got, take) == NRF_SUCCESS) got += take;
    }
    return;
  }
  NRF_RNG->CONFIG = RNG_CONFIG_DERCEN_Msk;   // bias correction
  NRF_RNG->EVENTS_VALRDY = 0;
  NRF_RNG->TASKS_START = 1;
  for (size_t i = 0; i < n; i++) {
    while (NRF_RNG->EVENTS_VALRDY == 0) { }
    out[i] = (uint8_t)NRF_RNG->VALUE;
    NRF_RNG->EVENTS_VALRDY = 0;
  }
  NRF_RNG->TASKS_STOP = 1;
}

// EthernetClient::write() hands at most one socket buffer (W5100S: 2 KB) to the chip but reports
// the full length as written, so anything longer is silently truncated. Send in chunks instead.
static size_t web_write_all(Print& c, const uint8_t* data, size_t len) {
  size_t done = 0;
  while (done < len) {
    size_t n = len - done > 1024 ? 1024 : len - done;
    if (c.write(data + done, n) != n) break;
    done += n;
  }
  return done;
}
static size_t web_print(Print& c, const char* s) { return web_write_all(c, (const uint8_t*)s, strlen(s)); }

// Adafruit core's Print::printf has a 256-byte buffer and writes the *untruncated* length
// (reads past the buffer for longer output). Use this instead for anything that can be long.
static size_t web_printf(Print& c, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
static size_t web_printf(Print& c, const char* fmt, ...) {
  static char buf[768];   // main loop only
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (n <= 0) return 0;
  if (n >= (int)sizeof(buf)) n = sizeof(buf) - 1;
  return web_write_all(c, (const uint8_t*)buf, n);
}

static void web_send_simple(EthernetClient& c, int code, const char* text) {
  web_printf(c, "HTTP/1.1 %d %s\r\nContent-Type: text/plain; charset=utf-8\r\nConnection: close\r\nCache-Control: no-store\r\n\r\n%d %s\r\n",
           code, text, code, text);
}

static void web_finish() {
  web_client.flush();
  web_client.stop();
  webReqReset(&web_req);
}

// call from loop() (after ethernet_loop_maintain)
static void web_loop() {
  if (!ethernet_running) return;
  if (!web_listening) {
    web_server.begin();
    web_listening = true;
    Serial.printf("ETH: web interface on port %d\n", ETHERNET_WEB_PORT);
  }
  if (!web_client) {
    EthernetClient c = web_server.accept();
    if (!c) return;
    web_client = c;
    web_client.setConnectionTimeout(300);   // stop() waits at most 300 ms
    webReqReset(&web_req);
    web_started = millis();
  }
  uint8_t tmp[128];
  int avail;
  while ((avail = web_client.available()) > 0) {
    int n = web_client.read(tmp, avail < (int)sizeof(tmp) ? avail : (int)sizeof(tmp));
    if (n <= 0) break;
    WebReqState st = webFeed(&web_req, tmp, n);
    if (st == WEB_REQ_DONE) {
      if (web_handler) web_handler(web_req, web_client);
      else web_send_simple(web_client, 503, "Service Unavailable");
      web_finish();
      return;
    }
    if (st == WEB_REQ_BAD) { web_send_simple(web_client, 400, "Bad Request"); web_finish(); return; }
    if (st == WEB_REQ_TOO_BIG) { web_send_simple(web_client, 413, "Request Too Large"); web_finish(); return; }
  }
  if (!web_client.connected() || millis() - web_started > WEB_REQ_TIMEOUT_MS) {
    web_finish();
  }
}

#endif
