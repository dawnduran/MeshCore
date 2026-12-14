#pragma once

#include <Arduino.h>   // needed for PlatformIO
#include <Mesh.h>

#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  #include <InternalFileSystem.h>
#elif defined(RP2040_PLATFORM)
  #include <LittleFS.h>
#elif defined(ESP32)
  #include <SPIFFS.h>
#endif

#include <helpers/ArduinoHelpers.h>
#include <helpers/StaticPoolPacketManager.h>
#include <helpers/SimpleMeshTables.h>
#include <helpers/IdentityStore.h>
#include <helpers/AdvertDataHelpers.h>
#include <helpers/TxtDataHelpers.h>
#include <helpers/CommonCLI.h>
#include <helpers/StatsFormatHelper.h>
#include <helpers/ClientACL.h>
#include <helpers/ReplyEchoGuard.h>
#include <helpers/RegionMap.h>
#include <helpers/RoutingPolicy.h>
#include <RTClib.h>
#include <target.h>
#include "PostStore.h"
#include "MemberStore.h"
#include "SyncPolicy.h"

/* ------------------------------ Config -------------------------------- */

#ifndef FIRMWARE_BUILD_DATE
  #define FIRMWARE_BUILD_DATE   "3 Dec 2026"
#endif

#ifndef FIRMWARE_VERSION
  #define FIRMWARE_VERSION   "v1.19.0"
#endif

#ifndef LORA_FREQ
  #define LORA_FREQ   915.0
#endif
#ifndef LORA_BW
  #define LORA_BW     250
#endif
#ifndef LORA_SF
  #define LORA_SF     10
#endif
#ifndef LORA_CR
  #define LORA_CR      5
#endif
#ifndef LORA_TX_POWER
  #define LORA_TX_POWER  20
#endif

#ifndef ADVERT_NAME
  #define  ADVERT_NAME   "Test BBS"
#endif
#ifndef ADVERT_LAT
  #define  ADVERT_LAT  0.0
#endif
#ifndef ADVERT_LON
  #define  ADVERT_LON  0.0
#endif

#ifndef ADMIN_PASSWORD
  #define  ADMIN_PASSWORD  "password"
#endif

#ifndef MAX_UNSYNCED_POSTS
  #define MAX_UNSYNCED_POSTS    32
#endif

#ifndef SERVER_RESPONSE_DELAY
  #define SERVER_RESPONSE_DELAY   300
#endif

#ifndef TXT_ACK_DELAY
  #define TXT_ACK_DELAY     200
#endif

#define PACKET_LOG_FILE  "/packet_log"

#define MAX_POST_TEXT_LEN    (160-9)

struct PostInfo {
  mesh::Identity author;
  uint32_t post_timestamp;   // by OUR clock
  char text[MAX_POST_TEXT_LEN+1];
};

#if defined(ROOM_REPEATER) && ROOM_REPEATER
// custom.3: room server that also forwards packets like a repeater
#define ROOM_REPEATER_ACTIVE 1
#if defined(ROOM_RPT_IDENTITY) && ROOM_RPT_IDENTITY && ROOM_PERSIST_ACTIVE
  #define ROOM_RPT_ID_ACTIVE 1
  #include "../simple_repeater/RateLimiter.h"
  #define RPT_ADVERT_GAP_MILLIS  2000   // repeater advert follows the room advert after 2 s
  #define RPT_MAX_CLIENTS  4
#endif
#ifndef ROOM_MAX_NEIGHBOURS
  #define ROOM_MAX_NEIGHBOURS  50
#endif
struct RoomNeighbour {
  mesh::Identity id;
  uint32_t advert_timestamp;
  uint32_t heard_timestamp;
  int8_t snr;   // multiplied by 4
};
struct RepeatStats {
  uint32_t allowed;        // packets handed to the mesh for retransmission
  uint32_t drop_disabled;  // repeat off
  uint32_t drop_hops;      // flood hop limit
  uint32_t drop_region;    // unknown/denied region (transport code)
  uint32_t drop_loop;      // loop detected
  uint16_t max_queue;      // highest outbound queue length seen
};
#endif

#if defined(ETHERNET_NET_CONFIG) && ROOM_PERSIST_ACTIVE
// custom.4a: network settings (static IP / DHCP / NTP) stored in the post store FS
#define ROOM_NET_CONFIG_ACTIVE 1
#include <helpers/nrf52/EthernetNetConfig.h>
#endif

#if ROOM_PERSIST_ACTIVE
// custom.7: network-friendly sync (store size, history limits, history path, airtime budget, traffic stats)
#define ROOM_SYNC_ACTIVE 1
enum { TR_ROOM = 0, TR_HIST, TR_RPT, TR_FWD, TR_NUM };   // traffic classes (TR_HIST is part of the room's traffic)
struct TrafficStats { uint32_t direct, flood, fail, air_ms; };
struct SyncStats {
  uint32_t hist_sent;       // history pushes sent (incl. retries)
  uint32_t hist_acked;      // history posts confirmed by the client
  uint32_t hist_retries;    // history retries
  uint32_t hist_skipped;    // stored posts NOT delivered because of the history limits / give-up
  uint32_t hist_giveup;     // sessions in which the remaining history was given up
  uint32_t discover;        // path discoveries sent (small flood PATH packets)
  uint32_t live_sent;       // live pushes sent (incl. retries)
  uint32_t live_retries;
  uint32_t late_acks;       // ACKs that arrived after the timeout (not forwarded, post counted as delivered)
  uint32_t budget_waits;    // history push postponed (airtime budget / busy channel)
};
#endif

#if defined(ROOM_BATT_WARN) && ROOM_BATT_WARN && ROOM_PERSIST_ACTIVE
// custom.3: battery warning posted to all room members (below 50 % and below 30 %)
#define ROOM_BATT_WARN_ACTIVE 1
#endif

class MyMesh : public mesh::Mesh, public CommonCLICallbacks {
  FILESYSTEM* _fs;
  uint32_t last_millis;
  uint64_t uptime_millis;
  unsigned long next_local_advert, next_flood_advert;
  bool _logging;
  bool region_load_active;
  NodePrefs _prefs;
  TransportKeyStore key_store;
  RegionMap region_map, temp_map;
  ClientACL acl;
  ReplyEchoGuard _reply_echo;
  CommonCLI _cli;
  unsigned long dirty_contacts_expiry;
  uint8_t reply_data[MAX_PACKET_PAYLOAD];
  unsigned long next_push;
  uint16_t _num_posted, _num_post_pushes;
  int next_client_idx;  // for round-robin polling
  int next_post_idx;
  PostInfo posts[MAX_UNSYNCED_POSTS];   // cyclic queue
  CayenneLPP telemetry;
#if ROOM_PERSIST_ACTIVE
  // custom.1: persistent post ring
  PostStore _post_store;
  uint32_t _next_seq;          // sequence number for the next post (== total posts ever stored)
  uint32_t _persisted_seq;     // all posts with seq < this have been handed to the store
  unsigned long _next_clock_save;
  uint32_t _clock_fwd_secs;     // last automatic forward correction by an admin login (0 = none)
  int32_t _clock_ntp_delta;     // last NTP result: + = clock moved forward, - = clock ahead (left as is)
  bool _clock_ntp_seen;
  uint32_t _confirm_code;      // one-time code for destructive store commands
  unsigned long _confirm_expiry;
  uint8_t _confirm_action;
  static void onRecoverPost(void* ctx, uint32_t seq, uint32_t timestamp, const uint8_t* author, const char* text);
  void restorePosts();
  void persistPendingPosts();
  bool handleStoreCommand(char* command, char* reply);
  bool checkConfirm(uint8_t action, const char* arg, const char* warn, const char* cmdline, char* reply);
#endif
  Print* _cli_out;   // sink for multi-line CLI output (USB or Ethernet), NULL for LoRa admin CLI
  // custom.6c: last logins incl. refused ones (room.logins)
  enum { LOGIN_OK = 0, LOGIN_BAD_PW, LOGIN_BLOCKED, LOGIN_REPLAY, LOGIN_FULL };
  #define LOGIN_LOG_SIZE 8
  struct LoginNote { uint8_t prefix[3]; uint8_t result; uint32_t when; bool flood; uint8_t hops; int8_t snr_x4; };
  LoginNote _login_log[LOGIN_LOG_SIZE];
  uint8_t _login_log_idx;
  void noteLogin(const mesh::Packet* pkt, const uint8_t* pub_key, uint8_t result);
  bool handleLoginLogCommand(char* command, char* reply);
#if ROOM_MEMBERS_ACTIVE
  // custom.2: participant register
  MemberStore _members;
  unsigned long _next_member_save;
  static MyMesh* s_self;
  bool isExplicitMember(const ClientInfo* c);
  bool isBlockedKey(const uint8_t* pub_key);
  void touchMember(const uint8_t* pub_key, bool posted);
  const char* aliasFor(const uint8_t* pub_key);
  void applyMemberAccess(MemberRecord* m);
  int countAclAdmins();
  bool handleMemberCommand(char* command, char* reply);
  void exportPosts(Print& out, char fmt);
  void printMemberLine(Print& out, MemberRecord* m);
  // private replies to chat commands (/help, /name, /passwd, /whoami): sent only to the sender,
  // and only once that client is fully synced, so its sync_since can never skip unsynced posts
  struct PendingNotice { bool used; uint8_t pub_key[PUB_KEY_SIZE]; char text[MAX_POST_TEXT_LEN + 1]; unsigned long not_before; };
  PendingNotice _notices[4];
  uint32_t _notice_acks[4];
  uint8_t _notice_ack_idx;
#endif
#if ROOM_RPT_ID_ACTIVE
  // custom.5: separate repeater identity (own key, name, REPEATER adverts, forwarding hash, discovery)
  mesh::LocalIdentity _rpt_id;
  bool _rpt_ok;
  char _rpt_name[32];
  RateLimiter _discover_limiter;
  uint32_t _pending_discover_tag;
  unsigned long _pending_discover_until;
  void loadRepeaterName();
  bool saveRepeaterName();
  mesh::Packet* createRepeaterAdvert();
  void sendRepeaterAdvert(bool flood, uint32_t delay_millis);
  void sendNodeDiscoverReq();
  const char* repeaterName(char* buf);
  // custom.6 (R2): remote admin via the repeater contact (repeater login/requests/CLI, like simple_repeater)
  ClientInfo _rpt_clients[RPT_MAX_CLIENTS];   // logged-in sessions on the repeater identity (RAM only)
  mesh::Identity _room_pub;                   // room public key (forward hash while the identities are swapped)
  bool _as_rpt;                               // true while a packet addressed to the repeater identity is processed
  mesh::LocalIdentity _room_saved;            // room identity, kept here while self_id is the repeater's
  RateLimiter _anon_limiter;
  bool isForRepeater(const mesh::Packet* pkt) const;
  ClientInfo* rptGetClient(const uint8_t* pub_key);
  ClientInfo* rptPutClient(const mesh::Identity& id);
  void rptOnAnonDataRecv(mesh::Packet* packet, const uint8_t* secret, const mesh::Identity& sender, uint8_t* data, size_t len);
  void rptOnPeerDataRecv(mesh::Packet* packet, uint8_t type, int sender_idx, const uint8_t* secret, uint8_t* data, size_t len);
  int  rptHandleRequest(ClientInfo* sender, uint32_t sender_timestamp, uint8_t* payload, size_t payload_len);
  void rptSendReply(mesh::Packet* packet, ClientInfo* client, const mesh::Identity& to, const uint8_t* secret,
                    uint8_t type, const uint8_t* data, int len, uint32_t delay, const uint8_t* path, int8_t path_len);
#endif
#if ROOM_REPEATER_ACTIVE
  RoomNeighbour _neighbours[ROOM_MAX_NEIGHBOURS];
  RepeatStats _rstats;
  void putNeighbour(const mesh::Identity& id, uint32_t timestamp, float snr);
  bool isLooped(const mesh::Packet* packet, const uint8_t max_counters[]);
  int sortedNeighbours(RoomNeighbour** out, uint8_t order_by);
  int handleNeighboursReq(const uint8_t* payload, size_t payload_len);
  bool handleRepeatCommand(char* command, char* reply);
#endif
#if ROOM_BATT_WARN_ACTIVE
  uint16_t _batt_avg_mv;        // smoothed battery voltage, 0 = no valid reading yet
  uint8_t _batt_warned;         // 0 = none, 1 = below 50 % sent, 2 = below 30 % sent
  uint8_t _batt_low_count;      // consecutive checks below the next threshold
  bool _batt_warn_on;
  unsigned long _next_batt_check;
  void loadBattState();
  void saveBattState();
  void checkBattery();
  bool handleBattCommand(char* command, char* reply);
  static uint8_t battPercent(uint16_t mv);
#endif
#if ROOM_SYNC_ACTIVE
  SyncSettings _sync;
  AirBucket _hist_air;
  int _hist_busy;                  // ACL index with a history push in flight, -1 = none
  unsigned long _hist_next_ok;     // gap between two history pushes (all clients)
  struct LateAck { uint32_t ack; uint32_t post_ts; uint8_t key[4]; unsigned long until; };
  LateAck _late_acks[8];
  uint8_t _late_idx;
  struct InPath { uint8_t key[4]; uint8_t len; uint8_t path[MAX_PATH_SIZE]; unsigned long when; };
  InPath _in_paths[4];             // last inbound flood paths (for a limited path discovery)
  uint8_t _in_path_idx;
  TrafficStats _traffic[TR_NUM];
  SyncStats _sstats;
  struct TxTag { mesh::Packet* pkt; uint8_t cls; unsigned long when; };
  #define TX_TAGS 32   // == packet pool size
  TxTag _tx_tags[TX_TAGS];
  uint8_t _tx_tag_rr;
  void tagTx(mesh::Packet* pkt, uint8_t cls);
  void countTx(mesh::Packet* pkt, int len, bool ok);
  void loadSyncSettings();
  bool saveSyncSettings();
  void beginSyncSession(ClientInfo* c, uint32_t client_since, bool login);
  bool historyReady(ClientInfo* c, int idx);
  void giveUpHistory(ClientInfo* c);
  void noteInboundPath(ClientInfo* c, const mesh::Packet* pkt);
  bool sendPathDiscovery(ClientInfo* c);
  void rememberLateAck(ClientInfo* c);
  bool matchLateAck(uint32_t ack);
  void trimToStoreMax();
  uint16_t storedPostCount();
  bool handleSyncCommand(char* command, char* reply);
  void sendDirectLowPri(mesh::Packet* pkt, const uint8_t* path, uint8_t path_len);
#endif
#if ROOM_RPT_ID_ACTIVE
  // custom.7: separate advert intervals for the repeater identity (-1 = same as the room)
  int16_t _rpt_adv_local;          // minutes
  int16_t _rpt_adv_flood;          // hours
  unsigned long _next_rpt_local, _next_rpt_flood;
  void loadRptAdvert();
  bool saveRptAdvert();
  void updateRptAdvertTimers();
  bool rptHidden() const;
#endif
#if ROOM_NET_CONFIG_ACTIVE
  EthNetConfig* _netcfg;
  bool saveNetConfig();
  bool handleNetCommand(char* command, char* reply);
#endif
  RegionEntry* load_stack[8];
  RegionEntry* recv_pkt_region;
  TransportKey default_scope;
  unsigned long set_radio_at, revert_radio_at;
  float pending_freq;
  float pending_bw;
  uint8_t pending_sf;
  uint8_t pending_cr;
  int  matching_peer_indexes[MAX_CLIENTS];

  void addPost(ClientInfo* client, const char* postData);
  void storePost(const mesh::Identity& author, const char* postData);
  void pushPostToClient(ClientInfo* client, PostInfo& post, bool hist = false);
  uint8_t getUnsyncedCount(ClientInfo* client);
  bool processAck(const uint8_t *data);
  mesh::Packet* createSelfAdvert();
  File openAppend(const char* fname);
  int handleRequest(ClientInfo* sender, uint32_t sender_timestamp, uint8_t* payload, size_t payload_len);

protected:
  float getAirtimeBudgetFactor() const override {
    return _prefs.airtime_factor;
  }

  void logRxRaw(float snr, float rssi, const uint8_t raw[], int len) override;
  void logRx(mesh::Packet* pkt, int len, float score) override;
  void logTx(mesh::Packet* pkt, int len) override;
  void logTxFail(mesh::Packet* pkt, int len) override;

  int calcRxDelay(float score, uint32_t air_time) const override;
  const char* getLogDateTime() override;
  uint32_t getRetransmitDelay(const mesh::Packet* packet) override;
  uint32_t getDirectRetransmitDelay(const mesh::Packet* packet) override;

  int getInterferenceThreshold() const override {
    return _prefs.interference_threshold;
  }
  bool getCADEnabled() const override {
    return _prefs.cad_enabled;
  }
  int getAGCResetInterval() const override {
    return ((int)_prefs.agc_reset_interval) * 4000;   // milliseconds
  }
  uint8_t getExtraAckTransmitCount() const override {
    return _prefs.multi_acks;
  }

  mesh::DispatcherAction onRecvPacket(mesh::Packet* pkt) override;

  bool allowPacketForward(const mesh::Packet* packet) override;
#if ROOM_RPT_ID_ACTIVE
  const mesh::Identity& getForwardIdentity() const override { return _rpt_ok ? (const mesh::Identity&)_rpt_id : (const mesh::Identity&)self_id; }
  bool isForwardHashMatch(const uint8_t* hash, uint8_t len) const override {
    // repeater hash, or (paths learned before custom.5) the room hash
    if (!_rpt_ok) return self_id.isHashMatch(hash, len);
    return _rpt_id.isHashMatch(hash, len) || _room_pub.isHashMatch(hash, len);
  }
  void onControlDataRecv(mesh::Packet* packet) override;
#endif
  void onAnonDataRecv(mesh::Packet* packet, const uint8_t* secret, const mesh::Identity& sender, uint8_t* data, size_t len) override;
  int searchPeersByHash(const uint8_t* hash) override ;
  void getPeerSharedSecret(uint8_t* dest_secret, int peer_idx) override;
  void onPeerDataRecv(mesh::Packet* packet, uint8_t type, int sender_idx, const uint8_t* secret, uint8_t* data, size_t len) override;
  bool onPeerPathRecv(mesh::Packet* packet, int sender_idx, const uint8_t* secret, uint8_t* path, uint8_t path_len, uint8_t extra_type, uint8_t* extra, uint8_t extra_len) override;
  void onAckRecv(mesh::Packet* packet, uint32_t ack_crc) override;
#if ROOM_MEMBERS_ACTIVE || ROOM_REPEATER_ACTIVE
  void onAdvertRecv(mesh::Packet* packet, const mesh::Identity& id, uint32_t timestamp, const uint8_t* app_data, size_t app_data_len) override;
#endif
#if ROOM_MEMBERS_ACTIVE
  bool handleMemberChatCommand(ClientInfo* client, const char* text);
  void queueNotice(const uint8_t* pub_key, const char* text);
  void processNotices();
  bool sendNotice(ClientInfo* client, const char* text);
#endif

#if ENV_INCLUDE_GPS == 1
  void applyGpsPrefs() {
    if (sensors.getSettingByKey("gps_interval") != nullptr) {
      // gps_interval was introduced only for EnvironmentSensorManager
      // and has little interest ... kept only as a legacy
      char interval[11];
      snprintf(interval, sizeof(interval), "%lu", (unsigned long)_prefs.gps_interval);
      sensors.setSettingValue("gps_interval", interval);
    }
    _prefs.getGpsPrefs()->apply(sensors);
  }
#endif

  void sendFloodReply(mesh::Packet* packet, unsigned long delay_millis, uint8_t path_hash_size);

public:
  MyMesh(mesh::MainBoard& board, mesh::Radio& radio, mesh::MillisecondClock& ms, mesh::RNG& rng, mesh::RTCClock& rtc, mesh::MeshTables& tables);

  void begin(FILESYSTEM* fs);
  void addSystemPost(const char* postData);

  const char* getFirmwareVer() override { return FIRMWARE_VERSION; }
  const char* getBuildDate() override { return FIRMWARE_BUILD_DATE; }
  const char* getRole() override { return "room_server"; }
  const char* getNodeName() { return _prefs.node_name; }
  NodePrefs* getNodePrefs() {
    return &_prefs;
  }

  void savePrefs() override {
    _cli.savePrefs(_fs);
  }

  void sendFloodScoped(const TransportKey& scope, mesh::Packet* pkt, uint32_t delay_millis, uint8_t path_hash_size);

  // CommonCLICallbacks
  void applyTempRadioParams(float freq, float bw, uint8_t sf, uint8_t cr, int timeout_mins) override;
  bool formatFileSystem() override;
  void sendSelfAdvertisement(int delay_millis, bool flood) override;
  void updateAdvertTimer() override;
  void updateFloodAdvertTimer() override;

  void setLoggingOn(bool enable) override { _logging = enable; }
  void setCliOutput(Print* out) { _cli_out = out; }
  void writeStatusJson(Print& out);         // custom.4b: status for the web interface
#if ROOM_SYNC_ACTIVE
  void writeConfigBackup(Print& out);       // custom.7: settings as CLI lines (no keys, no passwords)
  bool restoreConfigLine(char* line, char* reply);   // custom.7: one whitelisted backup line
#endif
#if ROOM_RPT_ID_ACTIVE
  void setRepeaterIdentity(const mesh::LocalIdentity& id, bool ok) { _rpt_id = id; _rpt_ok = ok; _room_pub = mesh::Identity(self_id.pub_key); }
  bool hasRepeaterIdentity() const { return _rpt_ok; }
#endif
#if ROOM_MEMBERS_ACTIVE
  void exportPostsTo(Print& out, char fmt) { exportPosts(out, fmt); }   // 'c' csv, 'j' json, 't' txt
  void writeMembersJson(Print& out);        // custom.4c: member register for the web interface
#endif
#if ROOM_NET_CONFIG_ACTIVE
  void setNetConfig(EthNetConfig* cfg);     // loads /room/net into cfg (defaults if missing); keeps the pointer
  void applyNetworkTime(uint32_t epoch);    // NTP result: moves the clock forward only
#endif

  void eraseLogFile() override {
    _fs->remove(PACKET_LOG_FILE);
  }

  void dumpLogFile() override;
  void setTxPower(int8_t power_dbm) override;
  bool setRxBoostedGain(bool enable) override;

#if ROOM_REPEATER_ACTIVE
  void formatNeighborsReply(char *reply) override;
  void removeNeighbor(const uint8_t* pubkey, int key_len) override;
#else
  void formatNeighborsReply(char *reply) override {
    strcpy(reply, "not supported");
  }
#endif
  void formatStatsReply(char *reply) override;
  void formatRadioStatsReply(char *reply) override;
  void formatPacketStatsReply(char *reply) override;
  void startRegionsLoad() override;
  bool saveRegions() override;
  void onDefaultRegionChanged(const RegionEntry* r) override;

  mesh::LocalIdentity& getSelfId() override { return self_id; }

  static bool saveFilter(ClientInfo* client);

  void saveIdentity(const mesh::LocalIdentity& new_id) override;
  void clearStats() override;
  void handleCommand(uint32_t sender_timestamp, char* command, char* reply);
  void loop();
};
