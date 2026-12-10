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
  if (strcmp(command, "eth.status") == 0) {
    if (!ethernet_running) {
      strcpy(reply, "ETH: not connected");
    } else {
      IPAddress ip = Ethernet.localIP();
      sprintf(reply, "ETH: %u.%u.%u.%u:%d", ip[0], ip[1], ip[2], ip[3], ETHERNET_TCP_PORT);
    }
    return true;
  }
  return false;
}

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
    ethernet_fail_count = 0;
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
// Call for every complete Ethernet command line BEFORE any other handler.
// Returns true if the line was consumed here (login/logout/blocked), with 'reply' filled in.
static bool ethernet_gate_command(const char* command, char* reply) {
  ethernet_last_activity = millis();
  if (!ethernet_authed) {
    if (strncmp(command, "login ", 6) == 0) {
      if (ethernet_pw_check && ethernet_pw_check(&command[6])) {
        ethernet_authed = true;
        ethernet_fail_count = 0;
        ethernet_lock_ms = ETHERNET_LOCK_MIN_MS;
        strcpy(reply, "OK - logged in");
        Serial.println("ETH: login OK");
      } else {
        ethernet_fail_count++;
        Serial.println("ETH: login FAILED");
        if (ethernet_fail_count >= ETHERNET_MAX_FAILS) {
          ethernet_fail_count = 0;
          ethernet_lock_until = millis() + ethernet_lock_ms;
          if (ethernet_lock_until == 0) ethernet_lock_until = 1;
          sprintf(reply, "ERR - login failed, locked for %lu s", ethernet_lock_ms / 1000);
          ethernet_lock_ms = ethernet_lock_ms * 2 > ETHERNET_LOCK_MAX_MS ? ETHERNET_LOCK_MAX_MS : ethernet_lock_ms * 2;
          ethernet_close_pending = true;
        } else {
          strcpy(reply, "ERR - login failed");
        }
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
