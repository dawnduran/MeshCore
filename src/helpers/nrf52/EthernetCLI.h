#pragma once

#ifdef ETHERNET_ENABLED

#include <Arduino.h>
#include <SPI.h>
#include <RAK13800_W5100S.h>
#include <helpers/nrf52/EthernetMac.h>

#define PIN_SPI1_MISO (29)
#define PIN_SPI1_MOSI (30)
#define PIN_SPI1_SCK  (3)

static SPIClass ETHERNET_SPI_PORT(NRF_SPIM1, PIN_SPI1_MISO, PIN_SPI1_SCK, PIN_SPI1_MOSI);

#define PIN_ETHERNET_POWER_EN  WB_IO2
#define PIN_ETHERNET_RESET 21
#define PIN_ETHERNET_SS    26

#ifndef ETHERNET_TCP_PORT
  #define ETHERNET_TCP_PORT 23  // telnet port for CLI access
#endif

#ifndef ETHERNET_CLI_BANNER
  #define ETHERNET_CLI_BANNER "MeshCore CLI"
#endif

#define ETHERNET_RETRY_INTERVAL_MS 30000

static EthernetServer ethernet_server(ETHERNET_TCP_PORT);
static EthernetClient ethernet_client;
static volatile bool ethernet_running = false;

#ifdef ETHERNET_NET_CONFIG
// custom.4a: static IP / DHCP and NTP. 'ethernet_cfg' is filled (and kept up to date) by the
// application before ethernet_start_task(); IP changes take effect after a reboot.
#include <helpers/nrf52/EthernetNetConfig.h>
#include <Dns.h>
#include <helpers/SntpCheck.h>
static EthNetConfig ethernet_cfg;
// returns NULL if the time was accepted, else the reason why not (shown by ntp.status)
typedef const char* (*EthernetTimeCallback)(uint32_t epoch_secs);
static EthernetTimeCallback ethernet_on_time = NULL;
static EthernetUDP ethernet_ntp_udp;
static bool ethernet_ntp_waiting = false;
static unsigned long ethernet_ntp_next = 0;        // millis() of the next query
static unsigned long ethernet_ntp_sent = 0;
static IPAddress ethernet_ntp_ip;
static unsigned long ethernet_ntp_ip_at = 0;       // when the host name was resolved (0 = not yet)
static uint32_t ethernet_ntp_last_ok = 0;          // epoch of the last good answer
static unsigned long ethernet_ntp_last_ok_ms = 0;
static const char* ethernet_ntp_last_err = "not yet";
static uint8_t ethernet_ntp_xmt[8];                // random transmit timestamp of the pending request
#define ETHERNET_NTP_INTERVAL_MS   (6UL * 3600UL * 1000UL)
#define ETHERNET_NTP_RETRY_MS      (5UL * 60UL * 1000UL)
#define ETHERNET_NTP_TIMEOUT_MS    3000UL
#define ETHERNET_NTP_DNS_MS        (24UL * 3600UL * 1000UL)
#define ETHERNET_NTP_LOCAL_PORT    8123
#endif

#ifdef ETHERNET_CLI_LOGIN
// custom.2: login for the (unencrypted) telnet CLI, with rate limiting and idle timeout.
// USB serial stays open (physical access = recovery path).
#ifndef ETHERNET_IDLE_TIMEOUT_MS
  #define ETHERNET_IDLE_TIMEOUT_MS   (10UL * 60UL * 1000UL)
#endif
#define ETHERNET_LOCK_MIN_MS   30000UL
#define ETHERNET_LOCK_MAX_MS   (15UL * 60UL * 1000UL)
#define ETHERNET_MAX_FAILS     3

typedef bool (*EthernetPasswordCheck)(const char* pw);
static EthernetPasswordCheck ethernet_pw_check = NULL;
static bool ethernet_authed = false;
static bool ethernet_close_pending = false;
static uint8_t ethernet_fail_count = 0;
static unsigned long ethernet_lock_until = 0;
static unsigned long ethernet_lock_ms = ETHERNET_LOCK_MIN_MS;
static unsigned long ethernet_last_activity = 0;

static bool ethernet_is_locked() {
  return ethernet_lock_until != 0 && (long)(millis() - ethernet_lock_until) < 0;
}
#endif

// FreeRTOS task: handles hw init, DHCP, and retries in the background
static void ethernet_task(void* param) {
  (void)param;

  Serial.println("ETH: Initializing hardware");
  // WB_IO2 (power enable) is already driven HIGH by early constructor
  // in RAK4631Board.cpp to support POE boot.
  // Skip hardware reset — the W5100S comes out of power-on reset cleanly,
  // and toggling reset kills the PHY link which breaks POE power.
  pinMode(PIN_ETHERNET_RESET, OUTPUT);
  digitalWrite(PIN_ETHERNET_RESET, HIGH);

  ETHERNET_SPI_PORT.begin();
  Ethernet.init(ETHERNET_SPI_PORT, PIN_ETHERNET_SS);

  uint8_t mac[6];
  generateEthernetMac(mac);
  Serial.printf("ETH: MAC: %02X:%02X:%02X:%02X:%02X:%02X\n",
      mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

#ifdef ETHERNET_NET_CONFIG
  if (ethernet_cfg.mode == ETH_MODE_STATIC) {
    IPAddress ip(ethernet_cfg.ip[0], ethernet_cfg.ip[1], ethernet_cfg.ip[2], ethernet_cfg.ip[3]);
    IPAddress dns(ethernet_cfg.dns[0], ethernet_cfg.dns[1], ethernet_cfg.dns[2], ethernet_cfg.dns[3]);
    IPAddress gw(ethernet_cfg.gw[0], ethernet_cfg.gw[1], ethernet_cfg.gw[2], ethernet_cfg.gw[3]);
    IPAddress mask(ethernet_cfg.mask[0], ethernet_cfg.mask[1], ethernet_cfg.mask[2], ethernet_cfg.mask[3]);
    Ethernet.begin(mac, ip, dns, gw, mask);
    if (Ethernet.hardwareStatus() == EthernetNoHardware) {
      Serial.println("ETH: Hardware not found, giving up");
      vTaskDelete(NULL);
      return;
    }
    Serial.printf("ETH: static IP: %u.%u.%u.%u\n", ip[0], ip[1], ip[2], ip[3]);
    Serial.printf("ETH: Listening on TCP port %d\n", ETHERNET_TCP_PORT);
    ethernet_server.begin();
    ethernet_ntp_next = millis() + 15000;   // first NTP query shortly after start
    ethernet_running = true;
    vTaskDelete(NULL);
    return;
  }
#endif
  // Retry loop: keep trying until we get an IP
  while (!ethernet_running) {
    Serial.println("ETH: Attempting DHCP...");
    if (Ethernet.begin(mac, 10000, 2000) == 0) {
      if (Ethernet.hardwareStatus() == EthernetNoHardware) {
        Serial.println("ETH: Hardware not found, giving up");
        vTaskDelete(NULL);
        return;
      }
      if (Ethernet.linkStatus() == LinkOFF) {
        Serial.println("ETH: Cable not connected, will retry");
      } else {
        Serial.println("ETH: DHCP failed, will retry");
      }
      vTaskDelay(pdMS_TO_TICKS(ETHERNET_RETRY_INTERVAL_MS));
      continue;
    }

    IPAddress ip = Ethernet.localIP();
    Serial.printf("ETH: IP: %u.%u.%u.%u\n", ip[0], ip[1], ip[2], ip[3]);
    Serial.printf("ETH: Listening on TCP port %d\n", ETHERNET_TCP_PORT);
    ethernet_server.begin();
#ifdef ETHERNET_NET_CONFIG
    ethernet_ntp_next = millis() + 15000;
#endif
    ethernet_running = true;
  }

  // DHCP succeeded, task is done
  vTaskDelete(NULL);
}

static void ethernet_start_task() {
  xTaskCreate(ethernet_task, "eth_init", 1024, NULL, 1, NULL);
}

// Format ethernet status into reply buffer. Returns true if command was handled.
static bool ethernet_handle_command(const char* command, char* reply) {
#ifdef ETHERNET_NET_CONFIG
  if (strcmp(command, "eth.status") == 0) {
    uint8_t mac[6];
    generateEthernetMac(mac);
    if (!ethernet_running) {
      sprintf(reply, "ETH: not connected (%s) mac=%02X:%02X:%02X:%02X:%02X:%02X",
        ethernet_cfg.mode == ETH_MODE_STATIC ? "static" : "dhcp", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else {
      IPAddress ip = Ethernet.localIP(), m = Ethernet.subnetMask(), g = Ethernet.gatewayIP(), d = Ethernet.dnsServerIP();
      sprintf(reply, "ETH: %s %u.%u.%u.%u:%d mask=%u.%u.%u.%u gw=%u.%u.%u.%u dns=%u.%u.%u.%u mac=%02X:%02X:%02X:%02X:%02X:%02X link=%s",
        ethernet_cfg.mode == ETH_MODE_STATIC ? "static" : "dhcp", ip[0], ip[1], ip[2], ip[3], ETHERNET_TCP_PORT,
        m[0], m[1], m[2], m[3], g[0], g[1], g[2], g[3], d[0], d[1], d[2], d[3],
        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], Ethernet.linkStatus() == LinkON ? "up" : "down");
    }
    return true;
  }
  if (strcmp(command, "ntp.sync") == 0) {
    if (!ethernet_running) { strcpy(reply, "ERR - ethernet not connected"); return true; }
    ethernet_ntp_ip_at = 0;            // resolve the host name again
    ethernet_ntp_next = millis();
    strcpy(reply, "OK - NTP query started, see ntp.status");
    return true;
  }
  if (strcmp(command, "ntp.status") == 0) {
    if (ethernet_ntp_last_ok) {
      sprintf(reply, "ntp=%s host=%s last ok %lus ago (%s)", ethernet_cfg.ntp_on ? "on" : "off", ethernet_cfg.ntp_host,
        (unsigned long)((millis() - ethernet_ntp_last_ok_ms) / 1000), ethernet_ntp_last_err);
    } else {
      sprintf(reply, "ntp=%s host=%s no sync yet (%s)", ethernet_cfg.ntp_on ? "on" : "off", ethernet_cfg.ntp_host, ethernet_ntp_last_err);
    }
    return true;
  }
#else
  if (strcmp(command, "eth.status") == 0) {
    if (!ethernet_running) {
      strcpy(reply, "ETH: not connected");
    } else {
      IPAddress ip = Ethernet.localIP();
      sprintf(reply, "ETH: %u.%u.%u.%u:%d", ip[0], ip[1], ip[2], ip[3], ETHERNET_TCP_PORT);
    }
    return true;
  }
#endif
  return false;
}

#ifdef ETHERNET_NET_CONFIG
// Non-blocking SNTP client (only the optional DNS lookup blocks, at most 2 s, once a day).
static void ethernet_ntp_loop() {
  if (!ethernet_cfg.ntp_on) return;
  if (ethernet_ntp_waiting) {
    int n = ethernet_ntp_udp.parsePacket();
    if (n >= SNTP_PACKET_LEN) {
      uint8_t buf[SNTP_PACKET_LEN];
      ethernet_ntp_udp.read(buf, SNTP_PACKET_LEN);
      ethernet_ntp_udp.flush();
      // only the server we asked, and only an answer to our request (echoed random transmit
      // timestamp); anything else is dropped and we keep waiting for the real answer
      uint32_t epoch = 0;
      const char* err;
      bool forged = false;
      if (!(ethernet_ntp_udp.remoteIP() == ethernet_ntp_ip) || ethernet_ntp_udp.remotePort() != 123) {
        err = "foreign answer";
        forged = true;
      } else {
        err = sntpCheckReply(buf, SNTP_PACKET_LEN, ethernet_ntp_xmt, &epoch);
        forged = err != NULL && strcmp(err, "originate mismatch") == 0;
      }
      if (err != NULL && !forged) {
        // genuine answer from our server, but unusable
        ethernet_ntp_udp.stop();
        ethernet_ntp_waiting = false;
        ethernet_ntp_last_err = err;
        ethernet_ntp_next = millis() + ETHERNET_NTP_RETRY_MS;
      } else if (forged) {
        ethernet_ntp_last_err = err;   // keep waiting for the real answer until the timeout
      } else {
        ethernet_ntp_udp.stop();
        ethernet_ntp_waiting = false;
        const char* rej = ethernet_on_time ? ethernet_on_time(epoch) : NULL;
        if (rej != NULL) {
          ethernet_ntp_last_err = rej;
          ethernet_ntp_next = millis() + ETHERNET_NTP_RETRY_MS;
        } else {
          ethernet_ntp_last_ok = epoch;
          ethernet_ntp_last_ok_ms = millis();
          ethernet_ntp_last_err = "ok";
          ethernet_ntp_next = millis() + ETHERNET_NTP_INTERVAL_MS;
        }
      }
    } else if (n > 0) {
      ethernet_ntp_udp.flush();
    } else if (millis() - ethernet_ntp_sent > ETHERNET_NTP_TIMEOUT_MS) {
      ethernet_ntp_udp.stop();
      ethernet_ntp_waiting = false;
      ethernet_ntp_last_err = "timeout";
      ethernet_ntp_next = millis() + ETHERNET_NTP_RETRY_MS;
    }
    return;
  }
  if ((long)(millis() - ethernet_ntp_next) < 0) return;
  ethernet_ntp_next = millis() + ETHERNET_NTP_RETRY_MS;   // in case anything below fails

  uint8_t lit[4];
  if (ethParseIp(ethernet_cfg.ntp_host, lit) != NULL) {
    ethernet_ntp_ip = IPAddress(lit[0], lit[1], lit[2], lit[3]);
  } else if (ethernet_ntp_ip_at == 0 || millis() - ethernet_ntp_ip_at > ETHERNET_NTP_DNS_MS) {
    DNSClient dns;
    dns.begin(Ethernet.dnsServerIP());
    IPAddress res;
    if (dns.getHostByName(ethernet_cfg.ntp_host, res, 2000) != 1) {
      ethernet_ntp_last_err = "dns failed";
      return;
    }
    ethernet_ntp_ip = res;
    ethernet_ntp_ip_at = millis();
    if (ethernet_ntp_ip_at == 0) ethernet_ntp_ip_at = 1;
  }
  if (!ethernet_ntp_udp.begin(ETHERNET_NTP_LOCAL_PORT)) {
    ethernet_ntp_last_err = "no free socket";
    return;
  }
  uint8_t pkt[48];
  memset(pkt, 0, sizeof(pkt));
  pkt[0] = 0x23;   // LI=0, version 4, mode 3 (client)
  // random transmit timestamp: the server echoes it as originate timestamp (RFC 4330 sec. 5),
  // which lets us drop forged answers from senders that cannot see our request
  for (int i = 0; i < 8; i++) ethernet_ntp_xmt[i] = (uint8_t)(::random(0, 256) ^ (micros() >> (i * 3)));
  memcpy(&pkt[40], ethernet_ntp_xmt, 8);
  ethernet_ntp_udp.beginPacket(ethernet_ntp_ip, 123);
  ethernet_ntp_udp.write(pkt, sizeof(pkt));
  if (!ethernet_ntp_udp.endPacket()) {
    ethernet_ntp_udp.stop();
    ethernet_ntp_last_err = "send failed";
    return;
  }
  ethernet_ntp_sent = millis();
  ethernet_ntp_waiting = true;
}
#endif

// Check for new TCP client connections, replacing any existing connection.
// Use accept() (not available()) so we only see newly-accepted sockets;
// available() also returns existing connected sockets that have data, which
// would force us to disambiguate every inbound packet from a real new client.
static void ethernet_check_client() {
  auto newClient = ethernet_server.accept();
  if (newClient) {
#ifdef ETHERNET_CLI_LOGIN
    if (ethernet_is_locked()) {
      newClient.println("ERR - too many failed logins, try again later");
      newClient.stop();
      return;
    }
#endif
    if (ethernet_client) ethernet_client.stop();
    ethernet_client = newClient;
    IPAddress ip = ethernet_client.remoteIP();
    Serial.printf("ETH: Client connected from %u.%u.%u.%u\n", ip[0], ip[1], ip[2], ip[3]);
    ethernet_client.println(ETHERNET_CLI_BANNER);
#ifdef ETHERNET_CLI_LOGIN
    ethernet_authed = false;
    // failure counter is NOT reset per connection (reconnecting must not bypass the lock)
    ethernet_last_activity = millis();
    ethernet_client.println("Login required: login <admin password>");
#endif
  }
}

// Call from loop() to maintain DHCP and check for new clients
static void ethernet_loop_maintain() {
  if (ethernet_running) {
    ethernet_check_client();
#ifdef ETHERNET_CLI_LOGIN
    if (ethernet_client && ethernet_client.connected()
        && (millis() - ethernet_last_activity) > ETHERNET_IDLE_TIMEOUT_MS) {
      ethernet_client.println("Session timed out");
      ethernet_client.stop();
      ethernet_authed = false;
    }
#endif
    Ethernet.maintain();
#ifdef ETHERNET_NET_CONFIG
    ethernet_ntp_loop();
#endif
  }
}

// Read a line from the Ethernet client into the command buffer.
// Returns true when a complete line is ready to process (command is null-terminated).
// The caller should process the command and then reset ethernet_command[0] = 0.
static bool ethernet_read_line(char* ethernet_command, size_t buf_size) {
  if (!ethernet_running || !ethernet_client || !ethernet_client.connected()) return false;

  int elen = strlen(ethernet_command);
  while (ethernet_client.available() && elen < (int)buf_size - 1) {
    char c = ethernet_client.read();
    if (c == '\n' && elen == 0) continue;  // ignore leading LF (from CR+LF)
    if (c == '\r' || c == '\n') { ethernet_command[elen++] = '\r'; break; }
    ethernet_command[elen++] = c;
    ethernet_command[elen] = 0;
  }
  if (elen == (int)buf_size - 1) {
    ethernet_command[buf_size - 1] = '\r';
  }

  if (elen > 0 && ethernet_command[elen - 1] == '\r') {
    ethernet_command[elen - 1] = 0;
    ethernet_client.println();
    return true;
  }
  return false;
}

// Send a reply to the Ethernet client
static void ethernet_send_reply(const char* reply) {
  if (reply[0]) {
    ethernet_client.print("  -> "); ethernet_client.println(reply);
  }
#ifdef ETHERNET_CLI_LOGIN
  if (ethernet_close_pending) {
    ethernet_close_pending = false;
    ethernet_client.stop();
    ethernet_authed = false;
  }
#endif
}

#ifdef ETHERNET_CLI_LOGIN
// Shared by telnet and web (one failure counter / lock for both).
// Returns 1 = ok, 0 = wrong password, -1 = now locked or still locked. 'reply' gets an English error text.
static int ethernet_login_attempt(const char* pw, char* reply) {
  if (ethernet_is_locked()) {
    sprintf(reply, "ERR - too many failed logins, try again in %lu s", (unsigned long)((ethernet_lock_until - millis()) / 1000 + 1));
    return -1;
  }
  if (ethernet_pw_check && ethernet_pw_check(pw)) {
    ethernet_fail_count = 0;
    ethernet_lock_ms = ETHERNET_LOCK_MIN_MS;
    reply[0] = 0;
    Serial.println("ETH: login OK");
    return 1;
  }
  ethernet_fail_count++;
  Serial.println("ETH: login FAILED");
  if (ethernet_fail_count >= ETHERNET_MAX_FAILS) {
    ethernet_fail_count = 0;
    ethernet_lock_until = millis() + ethernet_lock_ms;
    if (ethernet_lock_until == 0) ethernet_lock_until = 1;
    sprintf(reply, "ERR - login failed, locked for %lu s", ethernet_lock_ms / 1000);
    ethernet_lock_ms = ethernet_lock_ms * 2 > ETHERNET_LOCK_MAX_MS ? ETHERNET_LOCK_MAX_MS : ethernet_lock_ms * 2;
    return -1;
  }
  strcpy(reply, "ERR - login failed");
  return 0;
}

// Call for every complete Ethernet command line BEFORE any other handler.
// Returns true if the line was consumed here (login/logout/blocked), with 'reply' filled in.
static bool ethernet_gate_command(const char* command, char* reply) {
  ethernet_last_activity = millis();
  if (!ethernet_authed) {
    if (strncmp(command, "login ", 6) == 0) {
      int r = ethernet_login_attempt(&command[6], reply);
      if (r > 0) {
        ethernet_authed = true;
        strcpy(reply, "OK - logged in");
      } else if (r < 0) {
        ethernet_close_pending = true;
      }
    } else {
      strcpy(reply, "ERR - login required: login <admin password>");
    }
    return true;
  }
  if (strcmp(command, "logout") == 0) {
    strcpy(reply, "OK - logged out");
    ethernet_close_pending = true;
    return true;
  }
  // the private key never leaves the device over the network
  if (strstr(command, "prv.key") != NULL) {
    strcpy(reply, "ERR - private key only via USB serial");
    return true;
  }
  return false;
}
#endif

#endif // ETHERNET_ENABLED
