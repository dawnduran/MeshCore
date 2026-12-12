#include <Arduino.h>   // needed for PlatformIO
#include <Mesh.h>

#include "MyMesh.h"

#ifdef ETHERNET_ENABLED
  #define ETHERNET_CLI_BANNER "MeshCore Room Server CLI"
  #include <helpers/nrf52/EthernetCLI.h>
  #ifdef ETHERNET_WEB
    #include <helpers/nrf52/EthernetWeb.h>
  #endif
#endif

StdRNG fast_rng;
SimpleMeshTables tables;
MyMesh the_mesh(board, radio_driver, *new ArduinoMillis(), fast_rng, rtc_clock, tables);

void halt() {
  while (1) ;
}

static char command[MAX_POST_TEXT_LEN+1];

#if defined(ETHERNET_ENABLED) && defined(ETHERNET_CLI_LOGIN)
// Ethernet CLI login uses the admin password (constant-time compare)
static bool eth_check_admin_password(const char* pw) {
  const char* ref = the_mesh.getNodePrefs()->password;
  const size_t n = sizeof(the_mesh.getNodePrefs()->password);
  if (pw == NULL) return false;
  size_t lp = strlen(pw), lr = strnlen(ref, n);
  if (lp == 0 || lp >= n || lr == 0) return false;
  uint8_t diff = (uint8_t)(lp ^ lr);
  for (size_t i = 0; i < n - 1; i++) {
    char a = i < lp ? pw[i] : 0;
    char b = i < lr ? ref[i] : 0;
    diff |= (uint8_t)(a ^ b);
  }
  return diff == 0;
}
#endif
#ifdef ETHERNET_ENABLED
static char ethernet_command[MAX_POST_TEXT_LEN+1];
#endif
#if defined(ETHERNET_ENABLED) && defined(ETHERNET_NET_CONFIG)
static const char* eth_on_network_time(uint32_t epoch) { return the_mesh.applyNetworkTime(epoch); }
#endif
#if defined(ETHERNET_ENABLED) && defined(ETHERNET_WEB)
  #include "WebUI.h"
#endif

void setup() {
  Serial.begin(115200);
  delay(1000);

  board.begin();

#ifdef HAS_EXTERNAL_WATCHDOG
  external_watchdog.begin();
#endif

#ifdef DISPLAY_CLASS
  if (display.begin()) {
    display.startFrame();
    display.setCursor(0, 0);
    display.print("Please wait...");
    display.endFrame();
  }
#endif

  if (!radio_init()) { halt(); }

  fast_rng.begin(radio_driver.getRngSeed());

  FILESYSTEM* fs;
#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  InternalFS.begin();
  fs = &InternalFS;
  IdentityStore store(InternalFS, "");
#elif defined(RP2040_PLATFORM)
  LittleFS.begin();
  fs = &LittleFS;
  IdentityStore store(LittleFS, "/identity");
  store.begin();
#elif defined(ESP32)
  SPIFFS.begin(true);
  fs = &SPIFFS;
  IdentityStore store(SPIFFS, "/identity");
#else
  #error "need to define filesystem"
#endif
  if (!store.load("_main", the_mesh.self_id)) {
    the_mesh.self_id = radio_new_identity();   // create new random identity
    int count = 0;
    while (count < 10 && (the_mesh.self_id.pub_key[0] == 0x00 || the_mesh.self_id.pub_key[0] == 0xFF)) {  // reserved id hashes
      the_mesh.self_id = radio_new_identity(); count++;
    }
    store.save("_main", the_mesh.self_id);
  }

  Serial.print("Room ID: ");
  mesh::Utils::printHex(Serial, the_mesh.self_id.pub_key, PUB_KEY_SIZE); Serial.println();

#if ROOM_RPT_ID_ACTIVE
  // custom.5: separate repeater identity in its own file "_rptr.id". The room identity ("_main") is never touched.
  {
    mesh::LocalIdentity rpt;
    bool rpt_ok = false;
    char rpt_file[40];
  #if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
    strcpy(rpt_file, "/_rptr.id");
  #else
    strcpy(rpt_file, "/identity/_rptr.id");
  #endif
    if (fs->exists(rpt_file)) {
      rpt_ok = store.load("_rptr", rpt);   // exists but unreadable: stays disabled, file is NOT overwritten
      if (!rpt_ok) Serial.println("Repeater ID: file unreadable, repeater identity disabled");
    } else {
      // new key whose 1-, 2- and 3-byte hashes all differ from the room's, and not a reserved hash
      int count = 0;
      do {
        rpt = radio_new_identity(); count++;
      } while (count < 50 && (rpt.pub_key[0] == 0x00 || rpt.pub_key[0] == 0xFF
               || rpt.pub_key[0] == the_mesh.self_id.pub_key[0]
               || rpt.pub_key[1] == the_mesh.self_id.pub_key[1]
               || rpt.pub_key[2] == the_mesh.self_id.pub_key[2]));
      if (count < 50 && store.save("_rptr", rpt)) {
        mesh::LocalIdentity chk;
        rpt_ok = store.load("_rptr", chk) && memcmp(chk.pub_key, rpt.pub_key, PUB_KEY_SIZE) == 0;
      }
      if (!rpt_ok) Serial.println("Repeater ID: could not create, repeater identity disabled");
    }
    if (rpt_ok && memcmp(rpt.pub_key, the_mesh.self_id.pub_key, PUB_KEY_SIZE) == 0) rpt_ok = false;   // paranoia
    the_mesh.setRepeaterIdentity(rpt, rpt_ok);
    if (rpt_ok) {
      Serial.print("Repeater ID: ");
      mesh::Utils::printHex(Serial, rpt.pub_key, PUB_KEY_SIZE); Serial.println();
    }
  }
#endif

  command[0] = 0;
#ifdef ETHERNET_ENABLED
  ethernet_command[0] = 0;
#endif

  sensors.begin();

  the_mesh.begin(fs);

#ifdef DISPLAY_CLASS
  ui_task.begin(the_mesh.getNodePrefs(), FIRMWARE_BUILD_DATE, FIRMWARE_VERSION, "< Room Server >");
#endif

#ifdef ETHERNET_ENABLED
  #ifdef ETHERNET_CLI_LOGIN
  ethernet_pw_check = eth_check_admin_password;
  #endif
  #ifdef ETHERNET_NET_CONFIG
  the_mesh.setNetConfig(&ethernet_cfg);    // static IP / DHCP / NTP from /room/net
  ethernet_on_time = eth_on_network_time;
  #endif
  #ifdef ETHERNET_WEB
  web_ui_begin();
  #endif
  ethernet_start_task();
#endif

  // send out initial zero hop Advertisement to the mesh
#if ENABLE_ADVERT_ON_BOOT == 1
  the_mesh.sendSelfAdvertisement(16000, false);
#endif

  board.onBootComplete();
}

void loop() {
  int len = strlen(command);
  // `command` must stay NUL-terminated within its bounds. If it ever isn't,
  // strlen() above can return >= sizeof(command) and the loop below would then
  // index past the buffer, so clamp defensively.
  if (len >= (int)sizeof(command)) {
    command[0] = 0;
    len = 0;
  }
  while (Serial.available() && len < sizeof(command)-1) {
    char c = Serial.read();
    if (c != '\n') {
      command[len++] = c;
      command[len] = 0;
    }
    Serial.print(c);
  }
  if (len == sizeof(command)-1) {  // buffer full: treat as a completed line
    command[sizeof(command)-2] = '\r';  // place end-of-line marker inside the buffer
    command[sizeof(command)-1] = 0;     // keep the buffer NUL-terminated
  }

  if (len > 0 && command[len - 1] == '\r') {  // received complete line
    command[len - 1] = 0;  // replace newline with C string null terminator
    char reply[160];
    reply[0] = 0;
    the_mesh.setCliOutput(&Serial);   // multi-line output (member.list, export ...) goes to USB
#ifdef ETHERNET_ENABLED
    if (!ethernet_handle_command(command, reply)) {
      the_mesh.handleCommand(0, command, reply);
    }
#else
    the_mesh.handleCommand(0, command, reply);  // NOTE: there is no sender_timestamp via serial!
#endif
    the_mesh.setCliOutput(NULL);
    if (reply[0]) {
      Serial.print("  -> "); Serial.println(reply);
    }

    command[0] = 0;  // reset command buffer
  }

#ifdef ETHERNET_ENABLED
  ethernet_loop_maintain();
#ifdef ETHERNET_WEB
  web_loop();
#endif
  if (ethernet_read_line(ethernet_command, sizeof(ethernet_command))) {
    char reply[160];
    reply[0] = 0;
#ifdef ETHERNET_CLI_LOGIN
    if (ethernet_gate_command(ethernet_command, reply)) {
      // consumed by login gate
    } else
#endif
    if (!ethernet_handle_command(ethernet_command, reply)) {
      the_mesh.setCliOutput(&ethernet_client);
      the_mesh.handleCommand(0, ethernet_command, reply);
      the_mesh.setCliOutput(NULL);
    }
    ethernet_send_reply(reply);
    ethernet_command[0] = 0;
  }
#endif

  the_mesh.loop();
  sensors.loop();
#ifdef DISPLAY_CLASS
  ui_task.loop();
#endif
  rtc_clock.tick();
  board.loop();
#ifdef HAS_EXTERNAL_WATCHDOG
  external_watchdog.loop();
#endif
}
