#include "MyMesh.h"
#include <helpers/WebCore.h>
#include <helpers/UTF8Helpers.h>
#include <algorithm>

#define REPLY_DELAY_MILLIS          1500
#define PUSH_NOTIFY_DELAY_MILLIS    2000
#define SYNC_PUSH_INTERVAL          1200

#define PUSH_ACK_TIMEOUT_FLOOD      12000
#define PUSH_TIMEOUT_BASE           4000
#define PUSH_ACK_TIMEOUT_FACTOR     2000

#define POST_SYNC_DELAY_SECS        6

#if ROOM_SYNC_ACTIVE
// custom.7: network-friendly history sync. Derivation in Design_Custom7.md (section 4).
#define HIST_MAX_TRIES              2        // attempts per history post (= 1 retry)
#define HIST_MAX_FAILS              2        // history posts that failed twice: the rest of the session's history is skipped
#define HIST_DISCOVER_MAX           2        // path discoveries per session (only "direct" history path)
#define HIST_PATH_WAIT_MILLIS       15000    // after a login: time for the client's reciprocal path
#define HIST_DISCOVER_WAIT_MILLIS   20000    // after a path discovery
#define HIST_FAIL_PAUSE_MILLIS      30000    // after a history post failed twice
#define HIST_AIRTIME_PER_HOUR_MS    36000UL  // history may use at most 1 % of the time (36 s per hour)
#define HIST_GAP_MIN_MILLIS         3000     // gap between two history pushes (all clients) ...
#define HIST_GAP_AIRTIME_FACTOR     3        // ... and at least 3x the airtime of the last one
#define HIST_TX_PRIORITY            6        // lower than own replies (0..2), adverts (3) and floods up to 5 hops
#define HIST_BUDGET_MIN_PCT         50       // duty-cycle budget of the dispatcher must be at least half full
#define SESSION_KEEP_MILLIS         (10UL * 60UL * 1000UL)   // re-login within 10 min keeps the session's history counters
#define LATE_ACK_MILLIS             60000    // ACKs of timed-out pushes are still recognised for 60 s
#define SYNC_FILE                   "/room/sync"

#define RS_SESSION    0x01   // sync session started (login, or first activity after a reboot)
#define RS_PUSH_HIST  0x02   // the pending push is a history post
#define RS_HIST_DONE  0x04   // remaining history of this session given up

static_assert(sizeof(((ClientInfo*)0)->extra.room) <= sizeof(((ClientInfo*)0)->extra.sensor),
              "custom.7 room fields must not enlarge ClientInfo");
#endif

#define FIRMWARE_VER_LEVEL       1

#define REQ_TYPE_GET_STATUS         0x01 // same as _GET_STATS
#define REQ_TYPE_KEEP_ALIVE         0x02
#define REQ_TYPE_GET_TELEMETRY_DATA 0x03
#define REQ_TYPE_GET_ACCESS_LIST    0x05
#define REQ_TYPE_GET_NEIGHBOURS     0x06

#define RESP_SERVER_LOGIN_OK        0 // response to ANON_REQ

#define LAZY_CONTACTS_WRITE_DELAY    5000

struct ServerStats {
  uint16_t batt_milli_volts;
  uint16_t curr_tx_queue_len;
  int16_t noise_floor;
  int16_t last_rssi;
  uint32_t n_packets_recv;
  uint32_t n_packets_sent;
  uint32_t total_air_time_secs;
  uint32_t total_up_time_secs;
  uint32_t n_sent_flood, n_sent_direct;
  uint32_t n_recv_flood, n_recv_direct;
  uint16_t err_events; // was 'n_full_events'
  int16_t last_snr;    // x 4
  uint16_t n_direct_dups, n_flood_dups;
  uint16_t n_posted, n_post_push;
};

void MyMesh::addPost(ClientInfo *client, const char *postData) {
  storePost(client->id, postData);
}

void MyMesh::addSystemPost(const char *postData) {
  if (!postData || postData[0] == 0) return;

  MESH_DEBUG_PRINTLN("room.post: addSystemPost: %s", postData);

  storePost(self_id, postData);
}

void MyMesh::storePost(const mesh::Identity &author, const char *postData) {
  int idx = next_post_idx;
  // TODO: suggested postData format: <title>/<descrption>
  posts[idx].author = author; // add to cyclic queue
  StrHelper::strncpy(posts[idx].text, postData, MAX_POST_TEXT_LEN);

  posts[idx].post_timestamp = getRTCClock()->getCurrentTimeUnique();
  MESH_DEBUG_PRINTLN("room.post: storePost idx=%d text=%s", idx, posts[idx].text);
  MESH_DEBUG_PRINTLN("room.post: timestamp=%u", posts[idx].post_timestamp);
  next_post_idx = (next_post_idx + 1) % MAX_UNSYNCED_POSTS;
#if ROOM_PERSIST_ACTIVE
#if ROOM_SYNC_ACTIVE
  if (_sync.store_max < MAX_UNSYNCED_POSTS && _next_seq >= _sync.store_max) {
    posts[(_next_seq - _sync.store_max) % MAX_UNSYNCED_POSTS].post_timestamp = 0;   // falls out of the store
  }
#endif
  _next_seq++;
  // Write-through: commit to flash BEFORE the caller schedules the ACK, so a post the
  // sender sees as delivered survives a total power loss. Unacknowledged posts are
  // re-sent by the companion anyway.
  persistPendingPosts();
#endif

  next_push = futureMillis(PUSH_NOTIFY_DELAY_MILLIS);
  _num_posted++; // stats
  MESH_DEBUG_PRINTLN("room.post: next_post_idx=%d num_posted=%d push scheduled", next_post_idx, _num_posted);
}

void MyMesh::pushPostToClient(ClientInfo *client, PostInfo &post, bool hist) {
  MESH_DEBUG_PRINTLN("room.post: pushPostToClient text=%s", post.text);
#if ROOM_SYNC_ACTIVE
  bool retry = client->extra.room.push_post_timestamp == post.post_timestamp;   // same post again
#endif
  int len = 0;
  memcpy(&reply_data[len], &post.post_timestamp, 4);
  len += 4; // this is a PAST timestamp... but should be accepted by client

  uint8_t attempt;
  getRNG()->random(&attempt, 1); // need this for re-tries, so packet hash (and ACK) will be different
  reply_data[len++] = (TXT_TYPE_SIGNED_PLAIN << 2) | (attempt & 3); // 'signed' plain text

  // encode prefix of post.author.pub_key
  memcpy(&reply_data[len], post.author.pub_key, 4);
  len += 4; // just first 4 bytes

  int text_len = strlen(post.text);
  memcpy(&reply_data[len], post.text, text_len);
  len += text_len;

  // calc expected ACK reply
  mesh::Utils::sha256((uint8_t *)&client->extra.room.pending_ack, 4, reply_data, len, client->id.pub_key, PUB_KEY_SIZE);
  client->extra.room.push_post_timestamp = post.post_timestamp;

  auto reply = createDatagram(PAYLOAD_TYPE_TXT_MSG, client->id, client->shared_secret, reply_data, len);
#if ROOM_SYNC_ACTIVE
  if (reply) {
    client->extra.room.sync_flags &= ~RS_PUSH_HIST;
    if (hist) {
      client->extra.room.sync_flags |= RS_PUSH_HIST;
      uint32_t air = _radio->getEstAirtimeFor(reply->getRawLength());
      airSpend(&_hist_air, air);
      uint32_t gap = air * HIST_GAP_AIRTIME_FACTOR;
      _hist_next_ok = futureMillis(gap > HIST_GAP_MIN_MILLIS ? gap : HIST_GAP_MIN_MILLIS);
      _sstats.hist_sent++;
      if (client->extra.room.hist_tries > 0) _sstats.hist_retries++;
      client->extra.room.hist_tries++;
    } else {
      _sstats.live_sent++;
      if (retry) _sstats.live_retries++;
    }
    if (hist && client->out_path_len != OUT_PATH_UNKNOWN) {
      sendDirectLowPri(reply, client->out_path, client->out_path_len);   // history: low priority, direct
      uint8_t path_hash_count = client->out_path_len & 63;
      client->extra.room.ack_timeout = futureMillis(PUSH_TIMEOUT_BASE + PUSH_ACK_TIMEOUT_FACTOR * (path_hash_count + 1));
      tagTx(reply, TR_HIST);
      _num_post_pushes++;
      return;
    }
    if (hist) tagTx(reply, TR_HIST);   // flood history (only with room.hist.path flood)
  }
#endif
  if (reply) {
    if (client->out_path_len == OUT_PATH_UNKNOWN) {
      unsigned long delay_millis = 0;
      sendFloodScoped(default_scope, reply, delay_millis, _prefs.path_hash_mode + 1); // REVISIT
      client->extra.room.ack_timeout = futureMillis(PUSH_ACK_TIMEOUT_FLOOD);
    } else {
      sendDirect(reply, client->out_path, client->out_path_len);

      uint8_t path_hash_count = client->out_path_len & 63;
      client->extra.room.ack_timeout = futureMillis(PUSH_TIMEOUT_BASE + PUSH_ACK_TIMEOUT_FACTOR * (path_hash_count + 1));
    }
    _num_post_pushes++; // stats
  } else {
    client->extra.room.pending_ack = 0;
    MESH_DEBUG_PRINTLN("Unable to push post to client");
  }
}

uint8_t MyMesh::getUnsyncedCount(ClientInfo *client) {
  uint8_t count = 0;
  for (int k = 0; k < MAX_UNSYNCED_POSTS; k++) {
    if (posts[k].post_timestamp > client->extra.room.sync_since // is new post for this Client?
        && !posts[k].author.matches(client->id)) {   // don't push posts to the author
      if (count < 255) count++;   // uint8_t on the wire: saturate (MAX_UNSYNCED_POSTS may be 256)
    }
  }
  return count;
}

bool MyMesh::processAck(const uint8_t *data) {
  for (int i = 0; i < acl.getNumClients(); i++) {
    auto client = acl.getClientByIdx(i);
    if (client->extra.room.pending_ack && memcmp(data, &client->extra.room.pending_ack, 4) == 0) { // got an ACK from Client!
      client->extra.room.pending_ack = 0; // clear this, so next push can happen
      client->extra.room.push_failures = 0;
      client->extra.room.sync_since = client->extra.room.push_post_timestamp; // advance Client's SINCE timestamp, to sync next post
#if ROOM_SYNC_ACTIVE
      if (client->extra.room.sync_flags & RS_PUSH_HIST) {
        _sstats.hist_acked++;
        client->extra.room.sync_flags &= ~RS_PUSH_HIST;
        if (_hist_busy == i) _hist_busy = -1;
      }
      client->extra.room.hist_tries = 0;
#endif
      return true;
    }
  }
  return false;
}

mesh::Packet *MyMesh::createSelfAdvert() {
  uint8_t app_data[MAX_ADVERT_DATA_SIZE];
  uint8_t app_data_len = _cli.buildAdvertData(ADV_TYPE_ROOM, app_data);

  return createAdvert(self_id, app_data, app_data_len);
}

File MyMesh::openAppend(const char *fname) {
#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  return _fs->open(fname, FILE_O_WRITE);
#elif defined(RP2040_PLATFORM)
  return _fs->open(fname, "a");
#else
  return _fs->open(fname, "a", true);
#endif
}

int MyMesh::handleRequest(ClientInfo *sender, uint32_t sender_timestamp, uint8_t *payload,
                          size_t payload_len) {
  // uint32_t now = getRTCClock()->getCurrentTimeUnique();
  // memcpy(reply_data, &now, 4);   // response packets always prefixed with timestamp
  memcpy(reply_data, &sender_timestamp, 4); // reflect sender_timestamp back in response packet (kind of like a 'tag')

  if (payload[0] == REQ_TYPE_GET_STATUS) {
    ServerStats stats;
    stats.batt_milli_volts = board.getBattMilliVolts();
    stats.curr_tx_queue_len = _mgr->getOutboundTotal();
    stats.noise_floor = (int16_t)_radio->getNoiseFloor();
    stats.last_rssi = (int16_t)radio_driver.getLastRSSI();
    stats.n_packets_recv = radio_driver.getPacketsRecv();
    stats.n_packets_sent = radio_driver.getPacketsSent();
    stats.total_air_time_secs = getTotalAirTime() / 1000;
    stats.total_up_time_secs = uptime_millis / 1000;
    stats.n_sent_flood = getNumSentFlood();
    stats.n_sent_direct = getNumSentDirect();
    stats.n_recv_flood = getNumRecvFlood();
    stats.n_recv_direct = getNumRecvDirect();
    stats.err_events = _err_flags;
    stats.last_snr = (int16_t)(radio_driver.getLastSNR() * 4);
    stats.n_direct_dups = std::min<uint32_t>(((SimpleMeshTables *)getTables())->getNumDirectDups(), 0xFFFF);
    stats.n_flood_dups = std::min<uint32_t>(((SimpleMeshTables *)getTables())->getNumFloodDups(), 0xFFFF);
    stats.n_posted = _num_posted;
    stats.n_post_push = _num_post_pushes;

    memcpy(&reply_data[4], &stats, sizeof(stats));
    return 4 + sizeof(stats);
  }
  if (payload[0] == REQ_TYPE_GET_TELEMETRY_DATA) {
    uint8_t perm_mask = ~(payload[1]); // NEW: first reserved byte (of 4), is now inverse mask to apply to permissions

    telemetry.reset();
    telemetry.addVoltage(TELEM_CHANNEL_SELF, (float)board.getBattMilliVolts() / 1000.0f);
    // query other sensors -- target specific
    if ((sender->permissions & PERM_ACL_ROLE_MASK) == PERM_ACL_GUEST) {
      perm_mask = 0x00;  // just base telemetry allowed
    }
    sensors.querySensors(perm_mask, telemetry);

    // This default temperature will be overridden by external sensors (if any)
    float temperature = board.getMCUTemperature();
    if(!isnan(temperature)) { // Supported boards with built-in temperature sensor. ESP32-C3 may return NAN
      telemetry.addTemperature(TELEM_CHANNEL_SELF, temperature); // Built-in MCU Temperature
    }

    uint8_t tlen = telemetry.getSize();
    memcpy(&reply_data[4], telemetry.getBuffer(), tlen);
    return 4 + tlen; // reply_len
  }
#if ROOM_REPEATER_ACTIVE
  if (payload[0] == REQ_TYPE_GET_NEIGHBOURS && sender->isAdmin()) {
    return handleNeighboursReq(payload, payload_len);
  }
#endif
  if (payload[0] == REQ_TYPE_GET_ACCESS_LIST && sender->isAdmin()) {
    uint8_t res1 = payload[1];   // reserved for future  (extra query params)
    uint8_t res2 = payload[2];
    if (res1 == 0 && res2 == 0) {
      uint8_t ofs = 4;
      for (int i = 0; i < acl.getNumClients() && ofs + 7 <= sizeof(reply_data) - 4; i++) {
        auto c = acl.getClientByIdx(i);
        if (!c->isAdmin()) continue;  // skip non-Admin entries
        memcpy(&reply_data[ofs], c->id.pub_key, 6); ofs += 6;  // just 6-byte pub_key prefix
        reply_data[ofs++] = c->permissions;
      }
      return ofs;
    }
  }
  return 0; // unknown command
}

void MyMesh::logRxRaw(float snr, float rssi, const uint8_t raw[], int len) {
#if MESH_PACKET_LOGGING
  Serial.print(getLogDateTime());
  Serial.print(" RAW: ");
  mesh::Utils::printHex(Serial, raw, len);
  Serial.println();
#endif
}

void MyMesh::logRx(mesh::Packet *pkt, int len, float score) {
  if (_logging) {
    File f = openAppend(PACKET_LOG_FILE);
    if (f) {
      f.print(getLogDateTime());
      f.printf(": RX, len=%d (type=%d, route=%s, payload_len=%d) SNR=%d RSSI=%d score=%d", len,
               pkt->getPayloadType(), pkt->isRouteDirect() ? "D" : "F", pkt->payload_len,
               (int)_radio->getLastSNR(), (int)_radio->getLastRSSI(), (int)(score * 1000));

      if (pkt->getPayloadType() == PAYLOAD_TYPE_PATH || pkt->getPayloadType() == PAYLOAD_TYPE_REQ ||
          pkt->getPayloadType() == PAYLOAD_TYPE_RESPONSE || pkt->getPayloadType() == PAYLOAD_TYPE_TXT_MSG) {
        f.printf(" [%02X -> %02X]\n", (uint32_t)pkt->payload[1], (uint32_t)pkt->payload[0]);
      } else {
        f.printf("\n");
      }
      f.close();
    }
  }
}
void MyMesh::logTx(mesh::Packet *pkt, int len) {
#if ROOM_SYNC_ACTIVE
  countTx(pkt, len, true);
#endif
  if (_logging) {
    File f = openAppend(PACKET_LOG_FILE);
    if (f) {
      f.print(getLogDateTime());
      f.printf(": TX, len=%d (type=%d, route=%s, payload_len=%d)", len, pkt->getPayloadType(),
               pkt->isRouteDirect() ? "D" : "F", pkt->payload_len);

      if (pkt->getPayloadType() == PAYLOAD_TYPE_PATH || pkt->getPayloadType() == PAYLOAD_TYPE_REQ ||
          pkt->getPayloadType() == PAYLOAD_TYPE_RESPONSE || pkt->getPayloadType() == PAYLOAD_TYPE_TXT_MSG) {
        f.printf(" [%02X -> %02X]\n", (uint32_t)pkt->payload[1], (uint32_t)pkt->payload[0]);
      } else {
        f.printf("\n");
      }
      f.close();
    }
  }
}
void MyMesh::logTxFail(mesh::Packet *pkt, int len) {
#if ROOM_SYNC_ACTIVE
  countTx(pkt, len, false);
#endif
  if (_logging) {
    File f = openAppend(PACKET_LOG_FILE);
    if (f) {
      f.print(getLogDateTime());
      f.printf(": TX FAIL!, len=%d (type=%d, route=%s, payload_len=%d)\n", len, pkt->getPayloadType(),
               pkt->isRouteDirect() ? "D" : "F", pkt->payload_len);
      f.close();
    }
  }
}

int MyMesh::calcRxDelay(float score, uint32_t air_time) const {
  if (_prefs.rx_delay_base <= 0.0f) return 0;
  return (int)((pow(_prefs.rx_delay_base, 0.85f - score) - 1.0) * air_time);
}

const char *MyMesh::getLogDateTime() {
  static char tmp[32];
  uint32_t now = getRTCClock()->getCurrentTime();
  DateTime dt = DateTime(now);
  sprintf(tmp, "%02d:%02d:%02d - %d/%d/%d U", dt.hour(), dt.minute(), dt.second(), dt.day(), dt.month(),
          dt.year());
  return tmp;
}

uint32_t MyMesh::getRetransmitDelay(const mesh::Packet *packet) {
  uint32_t t = (_radio->getEstAirtimeFor(packet->getPathByteLen() + packet->payload_len + 2) * _prefs.tx_delay_factor);
  return getRNG()->nextInt(0, 5*t + 1);
}
uint32_t MyMesh::getDirectRetransmitDelay(const mesh::Packet *packet) {
  uint32_t t = (_radio->getEstAirtimeFor(packet->getPathByteLen() + packet->payload_len + 2) * _prefs.direct_tx_delay_factor);
  return getRNG()->nextInt(0, 5*t + 1);
}

#if ROOM_REPEATER_ACTIVE
// custom.3: same forwarding rules as examples/simple_repeater (region check + loop detection)
static uint8_t max_loop_minimal[] =  { 0, /* 1-byte */  4, /* 2-byte */  2, /* 3-byte */  1 };
static uint8_t max_loop_moderate[] = { 0, /* 1-byte */  2, /* 2-byte */  1, /* 3-byte */  1 };
static uint8_t max_loop_strict[] =   { 0, /* 1-byte */  1, /* 2-byte */  1, /* 3-byte */  1 };

bool MyMesh::isLooped(const mesh::Packet* packet, const uint8_t max_counters[]) {
  uint8_t hash_size = packet->getPathHashSize();
  uint8_t hash_count = packet->getPathHashCount();
  uint8_t n = 0;
  const uint8_t* path = packet->path;
  while (hash_count > 0) {      // count how many times this node is already in the path
#if ROOM_RPT_ID_ACTIVE
    if (isForwardHashMatch(path, hash_size)) n++;   // repeater hash or (older paths) room hash
#else
    if (self_id.isHashMatch(path, hash_size)) n++;
#endif
    hash_count--;
    path += hash_size;
  }
  return n >= max_counters[hash_size];
}

bool MyMesh::allowPacketForward(const mesh::Packet *packet) {
  if (_prefs.disable_fwd) { _rstats.drop_disabled++; return false; }
  if (packet->isRouteFlood()
      && mesh::isFloodHopLimitExceeded(packet, _prefs.flood_max, _prefs.flood_max_unscoped, _prefs.flood_max_advert)) {
    _rstats.drop_hops++;
    return false;
  }
  if (packet->isRouteFlood() && recv_pkt_region == NULL) {   // unknown transport code, or wildcard denied
    _rstats.drop_region++;
    return false;
  }
  if (packet->isRouteFlood() && _prefs.loop_detect != LOOP_DETECT_OFF) {
    const uint8_t* maximums;
    if (_prefs.loop_detect == LOOP_DETECT_MINIMAL) {
      maximums = max_loop_minimal;
    } else if (_prefs.loop_detect == LOOP_DETECT_MODERATE) {
      maximums = max_loop_moderate;
    } else {
      maximums = max_loop_strict;
    }
    if (isLooped(packet, maximums)) { _rstats.drop_loop++; return false; }
  }
  _rstats.allowed++;
  uint16_t q = _mgr->getOutboundTotal();
  if (q > _rstats.max_queue) _rstats.max_queue = q;
  return true;
}

void MyMesh::putNeighbour(const mesh::Identity &id, uint32_t timestamp, float snr) {
  uint32_t oldest_timestamp = 0xFFFFFFFF;
  RoomNeighbour *neighbour = &_neighbours[0];
  for (int i = 0; i < ROOM_MAX_NEIGHBOURS; i++) {
    if (id.matches(_neighbours[i].id)) { neighbour = &_neighbours[i]; break; }
    if (_neighbours[i].heard_timestamp < oldest_timestamp) {
      neighbour = &_neighbours[i];
      oldest_timestamp = neighbour->heard_timestamp;
    }
  }
  neighbour->id = id;
  neighbour->advert_timestamp = timestamp;
  neighbour->heard_timestamp = getRTCClock()->getCurrentTime();
  if (neighbour->heard_timestamp == 0) neighbour->heard_timestamp = 1;   // 0 marks an empty slot
  neighbour->snr = (int8_t)(snr * 4);
}

int MyMesh::sortedNeighbours(RoomNeighbour** out, uint8_t order_by) {
  int n = 0;
  for (int i = 0; i < ROOM_MAX_NEIGHBOURS; i++) {
    if (_neighbours[i].heard_timestamp > 0) out[n++] = &_neighbours[i];
  }
  if (order_by == 1) {
    std::sort(out, out + n, [](const RoomNeighbour* a, const RoomNeighbour* b) { return a->heard_timestamp < b->heard_timestamp; });
  } else if (order_by == 2) {
    std::sort(out, out + n, [](const RoomNeighbour* a, const RoomNeighbour* b) { return a->snr > b->snr; });
  } else if (order_by == 3) {
    std::sort(out, out + n, [](const RoomNeighbour* a, const RoomNeighbour* b) { return a->snr < b->snr; });
  } else {
    std::sort(out, out + n, [](const RoomNeighbour* a, const RoomNeighbour* b) { return a->heard_timestamp > b->heard_timestamp; });
  }
  return n;
}

// same wire format as simple_repeater REQ_TYPE_GET_NEIGHBOURS (version 0), so the official app can show it
int MyMesh::handleNeighboursReq(const uint8_t* payload, size_t payload_len) {
  if (payload_len < 7 || payload[1] != 0) return 0;
  uint8_t count = payload[2];
  uint16_t offset;
  memcpy(&offset, &payload[3], 2);
  uint8_t order_by = payload[5];
  uint8_t prefix_len = payload[6];
  if (prefix_len > PUB_KEY_SIZE) prefix_len = PUB_KEY_SIZE;

  RoomNeighbour* sorted[ROOM_MAX_NEIGHBOURS];
  int16_t total = sortedNeighbours(sorted, order_by);

  int reply_offset = 4;
  int16_t results_count = 0;
  int results_offset = 0;
  uint8_t results[130];
  uint32_t now = getRTCClock()->getCurrentTime();
  for (int index = 0; index < count && index + offset < total; index++) {
    int entry_size = prefix_len + 4 + 1;
    if (results_offset + entry_size > (int)sizeof(results)) break;
    RoomNeighbour* nb = sorted[index + offset];
    uint32_t secs_ago = now - nb->heard_timestamp;
    memcpy(&results[results_offset], nb->id.pub_key, prefix_len); results_offset += prefix_len;
    memcpy(&results[results_offset], &secs_ago, 4); results_offset += 4;
    memcpy(&results[results_offset], &nb->snr, 1); results_offset += 1;
    results_count++;
  }
  memcpy(&reply_data[reply_offset], &total, 2); reply_offset += 2;
  memcpy(&reply_data[reply_offset], &results_count, 2); reply_offset += 2;
  memcpy(&reply_data[reply_offset], results, results_offset); reply_offset += results_offset;
  return reply_offset;
}

void MyMesh::formatNeighborsReply(char *reply) {
  char *dp = reply;
  RoomNeighbour* sorted[ROOM_MAX_NEIGHBOURS];
  int n = sortedNeighbours(sorted, 0);
  uint32_t now = getRTCClock()->getCurrentTime();
  for (int i = 0; i < n && dp - reply < 134; i++) {
    if (i > 0) *dp++ = '\n';
    char hex[10];
    mesh::Utils::toHex(hex, sorted[i]->id.pub_key, 4);
    sprintf(dp, "%s:%lu:%d", hex, (unsigned long)(now - sorted[i]->heard_timestamp), sorted[i]->snr);
    while (*dp) dp++;
  }
  if (dp == reply) { strcpy(dp, "-none-"); dp += 6; }
  *dp = 0;
}

void MyMesh::removeNeighbor(const uint8_t *pubkey, int key_len) {
  for (int i = 0; i < ROOM_MAX_NEIGHBOURS; i++) {
    if (memcmp(_neighbours[i].id.pub_key, pubkey, key_len) == 0) _neighbours[i] = RoomNeighbour();
  }
}

static const char* loopName(uint8_t m) {
  return m == LOOP_DETECT_OFF ? "off" : m == LOOP_DETECT_MINIMAL ? "minimal" : m == LOOP_DETECT_MODERATE ? "moderate" : "strict";
}

// "set repeat on|off" (re-enabled) and "room.repeat" (status + counters)
bool MyMesh::handleRepeatCommand(char* command, char* reply) {
#if ROOM_RPT_ID_ACTIVE
  if (memcmp(command, "discover.neighbors", 18) == 0) {   // official repeater syntax
    const char* sub = command + 18;
    while (*sub == ' ') sub++;
    if (*sub != 0) {
      strcpy(reply, "Err - discover.neighbors has no options");
    } else {
      sendNodeDiscoverReq();
      strcpy(reply, "OK - Discover sent");
    }
    return true;
  }
  if (strcmp(command, "get repeater.name") == 0) {
    char nm[32];
    sprintf(reply, "> %s%s", repeaterName(nm), _rpt_name[0] ? "" : " (default)");
    return true;
  }
  if (memcmp(command, "set repeater.name ", 18) == 0) {
    const char* v = command + 18;
    while (*v == ' ') v++;
    size_t n = strlen(v);
    while (n > 0 && v[n - 1] == ' ') n--;
    bool ok = n < sizeof(_rpt_name);
    for (size_t i = 0; ok && i < n; i++) if ((uint8_t)v[i] < 0x20) ok = false;
    if (!ok) { strcpy(reply, "Err - name max 31 chars, printable"); return true; }
    if (n == 0 || (n == 7 && memcmp(v, "default", 7) == 0)) {
      _rpt_name[0] = 0;
    } else {
      memcpy(_rpt_name, v, n); _rpt_name[n] = 0;
    }
    char nm[32];
    if (saveRepeaterName()) sprintf(reply, "OK - repeater name: %s (sent with next advert)", repeaterName(nm));
    else strcpy(reply, "Err - could not save (post store not available)");
    return true;
  }
  if (strcmp(command, "get repeater.key") == 0) {
    if (!_rpt_ok) { strcpy(reply, "Err - no repeater identity"); return true; }
    strcpy(reply, "> ");
    mesh::Utils::toHex(&reply[2], _rpt_id.pub_key, PUB_KEY_SIZE);
    return true;
  }
  if (strcmp(command, "repeater.info") == 0) {
    char nm[32];
    if (!_rpt_ok) { strcpy(reply, "repeater identity: none (forwarding uses room hash)"); return true; }
    char rh[7], mh[7];
    mesh::Utils::toHex(rh, _rpt_id.pub_key, 3);
    mesh::Utils::toHex(mh, self_id.pub_key, 3);
    snprintf(reply, MAX_POST_TEXT_LEN, "repeater: %s hash=%s room hash=%s adverts=%s",
      repeaterName(nm), rh, mh, _prefs.disable_fwd ? "off (repeat off)" : "on");
    return true;
  }
  if (strcmp(command, "repeater.advert") == 0) {
    if (!_rpt_ok || _prefs.disable_fwd) { strcpy(reply, "Err - repeat is off or no repeater identity"); return true; }
    sendRepeaterAdvert(true, 500);
    strcpy(reply, "OK - repeater advert sent");
    return true;
  }
#endif
  if (memcmp(command, "set repeat on", 13) == 0) {
    _prefs.disable_fwd = 0;
    if (_prefs.loop_detect == LOOP_DETECT_OFF) _prefs.loop_detect = LOOP_DETECT_MINIMAL;   // repeater default
    savePrefs();
    sprintf(reply, "OK - repeat is now ON (loop.detect=%s)", loopName(_prefs.loop_detect));
    return true;
  }
  if (memcmp(command, "set repeat off", 14) == 0) {
    _prefs.disable_fwd = 1;
    savePrefs();
    strcpy(reply, "OK - repeat is now OFF");
    return true;
  }
  if (strcmp(command, "room.repeat") == 0) {
    int nb = 0;
    for (int i = 0; i < ROOM_MAX_NEIGHBOURS; i++) if (_neighbours[i].heard_timestamp > 0) nb++;
    snprintf(reply, MAX_POST_TEXT_LEN, "repeat=%s loop=%s fwd=%lu drop: off=%lu hops=%lu region=%lu loop=%lu q=%u/%u nb=%d",
      _prefs.disable_fwd ? "off" : "on", loopName(_prefs.loop_detect),
      (unsigned long)_rstats.allowed, (unsigned long)_rstats.drop_disabled, (unsigned long)_rstats.drop_hops,
      (unsigned long)_rstats.drop_region, (unsigned long)_rstats.drop_loop,
      (unsigned)_mgr->getOutboundTotal(), (unsigned)_rstats.max_queue, nb);
    return true;
  }
  return false;
}

#if ROOM_RPT_ID_ACTIVE
#define RPT_NAME_FILE  "/room/rpt"

const char* MyMesh::repeaterName(char* buf) {   // buf: 32 bytes
  if (_rpt_name[0]) {
    strcpy(buf, _rpt_name);
  } else {
    snprintf(buf, 32, "%.27s RPT", _prefs.node_name);
  }
  return buf;
}

void MyMesh::loadRepeaterName() {
  uint8_t buf[2 + sizeof(_rpt_name)];
  int n = _post_store.readFile(RPT_NAME_FILE, buf, sizeof(buf));
  if (n >= 2 && buf[0] == 'R' && buf[1] == 1) {
    int len = n - 2;
    if (len > (int)sizeof(_rpt_name) - 1) len = sizeof(_rpt_name) - 1;
    memcpy(_rpt_name, &buf[2], len);
    _rpt_name[len] = 0;
  }
}

bool MyMesh::saveRepeaterName() {
  if (_post_store.getState() != PostStore::ST_OK) return false;
  uint8_t buf[2 + sizeof(_rpt_name)];
  size_t len = strlen(_rpt_name);
  buf[0] = 'R'; buf[1] = 1;
  memcpy(&buf[2], _rpt_name, len);
  return _post_store.writeFileAtomic(RPT_NAME_FILE, buf, 2 + len);
}

mesh::Packet* MyMesh::createRepeaterAdvert() {
  char nm[32];
  repeaterName(nm);
  uint8_t app_data[MAX_ADVERT_DATA_SIZE];
  uint8_t app_data_len;
  if (_prefs.advert_loc_policy == ADVERT_LOC_NONE) {
    AdvertDataBuilder builder(ADV_TYPE_REPEATER, nm);
    app_data_len = builder.encodeTo(app_data);
  } else if (_prefs.advert_loc_policy == ADVERT_LOC_SHARE) {
    AdvertDataBuilder builder(ADV_TYPE_REPEATER, nm, sensors.node_lat, sensors.node_lon);
    app_data_len = builder.encodeTo(app_data);
  } else {
    AdvertDataBuilder builder(ADV_TYPE_REPEATER, nm, _prefs.node_lat, _prefs.node_lon);
    app_data_len = builder.encodeTo(app_data);
  }
  return createAdvert(_rpt_id, app_data, app_data_len);
}

// The repeater only announces itself while forwarding is on.
void MyMesh::sendRepeaterAdvert(bool flood, uint32_t delay_millis) {
  if (!_rpt_ok || _prefs.disable_fwd) return;
  mesh::Packet* pkt = createRepeaterAdvert();
  if (pkt == NULL) return;
  if (flood) {
    sendFloodScoped(default_scope, pkt, delay_millis, _prefs.path_hash_mode + 1);
  } else {
    sendZeroHop(pkt, delay_millis);
  }
#if ROOM_SYNC_ACTIVE
  tagTx(pkt, TR_RPT);
#endif
}

#define CTL_TYPE_NODE_DISCOVER_REQ   0x80
#define CTL_TYPE_NODE_DISCOVER_RESP  0x90

// ported from simple_repeater (v1.19.0); answers with the REPEATER identity
void MyMesh::onControlDataRecv(mesh::Packet* packet) {
  uint8_t type = packet->payload[0] & 0xF0;
  if (type == CTL_TYPE_NODE_DISCOVER_REQ && packet->payload_len >= 6
      && _rpt_ok && !_prefs.disable_fwd
      && !rptHidden()   // hidden node (custom.7: the repeater's own advert intervals)
      && _discover_limiter.allow(getRTCClock()->getCurrentTime())) {
    int i = 1;
    uint8_t filter = packet->payload[i++];
    uint32_t tag;
    memcpy(&tag, &packet->payload[i], 4); i += 4;
    uint32_t since = 0;
    if (packet->payload_len >= i + 4) { memcpy(&since, &packet->payload[i], 4); i += 4; }

    if ((filter & (1 << ADV_TYPE_REPEATER)) != 0 && _prefs.discovery_mod_timestamp >= since) {
      bool prefix_only = packet->payload[0] & 1;
      uint8_t data[6 + PUB_KEY_SIZE];
      data[0] = CTL_TYPE_NODE_DISCOVER_RESP | ADV_TYPE_REPEATER;
      data[1] = packet->_snr;
      memcpy(&data[2], &tag, 4);
      memcpy(&data[6], _rpt_id.pub_key, PUB_KEY_SIZE);
      auto resp = createControlData(data, prefix_only ? 6 + 8 : 6 + PUB_KEY_SIZE);
      if (resp) {
        sendZeroHop(resp, getRetransmitDelay(resp) * 4);
#if ROOM_SYNC_ACTIVE
        tagTx(resp, TR_RPT);
#endif
      }
    }
  } else if (type == CTL_TYPE_NODE_DISCOVER_RESP && packet->payload_len >= 6 + PUB_KEY_SIZE) {
    if ((packet->payload[0] & 0x0F) != ADV_TYPE_REPEATER) return;
    if (_pending_discover_tag == 0 || millisHasNowPassed(_pending_discover_until)) {
      _pending_discover_tag = 0;
      return;
    }
    uint32_t tag;
    memcpy(&tag, &packet->payload[2], 4);
    if (tag != _pending_discover_tag) return;
    mesh::Identity id(&packet->payload[6]);
    if (id.matches(self_id) || (_rpt_ok && id.matches(_rpt_id))) return;
    putNeighbour(id, getRTCClock()->getCurrentTime(), packet->getSNR());
  }
}

void MyMesh::sendNodeDiscoverReq() {
  uint8_t data[10];
  data[0] = CTL_TYPE_NODE_DISCOVER_REQ;   // prefix_only = 0
  data[1] = (1 << ADV_TYPE_REPEATER);
  getRNG()->random(&data[2], 4);          // tag
  memcpy(&_pending_discover_tag, &data[2], 4);
  _pending_discover_until = futureMillis(60000);
  uint32_t since = 0;
  memcpy(&data[6], &since, 4);
  auto pkt = createControlData(data, sizeof(data));
  if (pkt) {
    sendZeroHop(pkt);
#if ROOM_SYNC_ACTIVE
    tagTx(pkt, TR_RPT);
#endif
  }
}
#endif
#if ROOM_RPT_ID_ACTIVE
// ---------------- custom.6 (R2): remote admin via the repeater contact ----------------
// Packets whose destination hash is the repeater's are processed with self_id temporarily set to the
// repeater identity (decrypt, reply src hash), and routed to the rpt* handlers below. The room identity
// itself is never modified (it is restored right after the call).

#define RPT_REQ_TYPE_GET_STATUS      0x01
#define RPT_REQ_TYPE_GET_OWNER_INFO  0x07
#define RPT_ANON_REQ_TYPE_REGIONS    0x01
#define RPT_ANON_REQ_TYPE_OWNER      0x02
#define RPT_ANON_REQ_TYPE_BASIC      0x03
#define RPT_CLI_REPLY_DELAY_MILLIS   600

struct RptStats {   // same layout as simple_repeater's RepeaterStats
  uint16_t batt_milli_volts;
  uint16_t curr_tx_queue_len;
  int16_t  noise_floor;
  int16_t  last_rssi;
  uint32_t n_packets_recv;
  uint32_t n_packets_sent;
  uint32_t total_air_time_secs;
  uint32_t total_up_time_secs;
  uint32_t n_sent_flood, n_sent_direct;
  uint32_t n_recv_flood, n_recv_direct;
  uint16_t err_events;
  int16_t  last_snr;
  uint16_t n_direct_dups, n_flood_dups;
  uint32_t total_rx_air_time_secs;
  uint32_t n_recv_errors;
};

bool MyMesh::isForRepeater(const mesh::Packet* pkt) const {
  if (!_rpt_ok || pkt->payload_len < 2) return false;
  switch (pkt->getPayloadType()) {
    case PAYLOAD_TYPE_PATH: case PAYLOAD_TYPE_REQ: case PAYLOAD_TYPE_RESPONSE:
    case PAYLOAD_TYPE_TXT_MSG: case PAYLOAD_TYPE_ANON_REQ:
      // 1-byte dest hash; it always differs from the room's (guaranteed when the key was created)
      return _rpt_id.isHashMatch(&pkt->payload[0]) && !_room_pub.isHashMatch(&pkt->payload[0]);
    default:
      return false;
  }
}

ClientInfo* MyMesh::rptGetClient(const uint8_t* pub_key) {
  for (int i = 0; i < RPT_MAX_CLIENTS; i++) {
    if (_rpt_clients[i].permissions != 0xFF && _rpt_clients[i].id.matches(pub_key)) return &_rpt_clients[i];
  }
  return NULL;
}

ClientInfo* MyMesh::rptPutClient(const mesh::Identity& id) {
  ClientInfo* c = rptGetClient(id.pub_key);
  if (c) return c;
  ClientInfo* oldest = &_rpt_clients[0];
  for (int i = 0; i < RPT_MAX_CLIENTS; i++) {
    if (_rpt_clients[i].permissions == 0xFF) { oldest = &_rpt_clients[i]; break; }   // free slot
    if (_rpt_clients[i].last_activity < oldest->last_activity) oldest = &_rpt_clients[i];
  }
  memset(oldest, 0, sizeof(ClientInfo));
  oldest->id = id;
  oldest->out_path_len = OUT_PATH_UNKNOWN;
  return oldest;
}

// sends 'data' as RESPONSE / TXT_MSG: flood requests get a path-return, otherwise direct (supplied path or out_path) or flood
void MyMesh::rptSendReply(mesh::Packet* packet, ClientInfo* client, const mesh::Identity& to, const uint8_t* secret,
                          uint8_t type, const uint8_t* data, int len, uint32_t delay, const uint8_t* path, int8_t path_len) {
  if (packet->isRouteFlood() && type == PAYLOAD_TYPE_RESPONSE && path == NULL) {
    mesh::Packet* p = createPathReturn(to, secret, packet->path, packet->path_len, PAYLOAD_TYPE_RESPONSE, data, len);
    if (p) sendFloodReply(p, delay, packet->getPathHashSize());
    return;
  }
  mesh::Packet* reply = createDatagram(type, to, secret, data, len);
  if (reply == NULL) return;
  if (path != NULL) {
    sendDirect(reply, path, path_len, delay);
  } else if (client && client->out_path_len != OUT_PATH_UNKNOWN) {
    sendDirect(reply, client->out_path, client->out_path_len, delay);
  } else {
    sendFloodReply(reply, delay, packet->getPathHashSize());
  }
}

void MyMesh::rptOnAnonDataRecv(mesh::Packet* packet, const uint8_t* secret, const mesh::Identity& sender,
                               uint8_t* data, size_t len) {
  if (packet->getPayloadType() != PAYLOAD_TYPE_ANON_REQ || len < 5) return;
  uint32_t timestamp;
  memcpy(&timestamp, data, 4);
  data[len] = 0;
#if ROOM_MEMBERS_ACTIVE
  MemberRecord* member = _members.find(sender.pub_key);
  if (member && (member->flags & MF_BLOCKED)) return;   // blocked members get no answer (like a wrong password)
#endif
  uint8_t rpath[MAX_PATH_SIZE];
  uint8_t rpath_len = 0xFF;
  int reply_len = 0;
  ClientInfo* client = NULL;
  uint32_t now = getRTCClock()->getCurrentTime();

  if (data[4] == 0 || data[4] >= ' ') {   // login (password)
    const char* pw = (const char*)&data[4];
    uint8_t perms;
    if (pw[0] == 0 && (client = rptGetClient(sender.pub_key)) != NULL) {
      perms = client->permissions;          // blank password: already logged in (this boot)
    } else if (strcmp(pw, _prefs.password) == 0) {
      perms = PERM_ACL_ADMIN;
    } else if (pw[0] != 0 && (strcmp(pw, _prefs.guest_password) == 0
               || (_prefs.ro_password[0] && strcmp(pw, _prefs.ro_password) == 0))) {
      perms = PERM_ACL_GUEST;               // status / telemetry / neighbours only
    } else {
      return;   // wrong password: no answer
    }
    if (client == NULL) client = rptPutClient(sender);
    if (timestamp <= client->last_timestamp) return;   // replay
    client->last_timestamp = timestamp;
    client->permissions = perms;
    memcpy(client->shared_secret, secret, PUB_KEY_SIZE);
    client->last_activity = now;
    if (packet->isRouteFlood()) client->out_path_len = OUT_PATH_UNKNOWN;

    uint32_t t = getRTCClock()->getCurrentTimeUnique();
    memcpy(reply_data, &t, 4);
    reply_data[4] = RESP_SERVER_LOGIN_OK;
    reply_data[5] = 0;
    reply_data[6] = client->isAdmin() ? 1 : 0;
    reply_data[7] = client->permissions;
    getRNG()->random(&reply_data[8], 4);
    reply_data[12] = 2;   // FIRMWARE_VER_LEVEL of simple_repeater v1.19.0 (owner info request supported)
    reply_len = 13;
  } else if (packet->isRouteDirect() && len >= 6
             && (data[4] == RPT_ANON_REQ_TYPE_REGIONS || data[4] == RPT_ANON_REQ_TYPE_OWNER || data[4] == RPT_ANON_REQ_TYPE_BASIC)) {
    if (!_anon_limiter.allow(now)) return;
    rpath_len = data[5];
    if (!mesh::Packet::isValidPathLen(rpath_len)) return;
    mesh::Packet::writePath(rpath, &data[6], rpath_len);
    memcpy(reply_data, &timestamp, 4);
    memcpy(&reply_data[4], &now, 4);
    if (data[4] == RPT_ANON_REQ_TYPE_REGIONS) {
      reply_len = 8 + region_map.exportNamesTo((char*)&reply_data[8], sizeof(reply_data) - 12, REGION_DENY_FLOOD);
    } else if (data[4] == RPT_ANON_REQ_TYPE_OWNER) {
      char nm[32];
      snprintf((char*)&reply_data[8], sizeof(reply_data) - 8, "%s\n%s", repeaterName(nm), _prefs.owner_info);
      reply_len = 8 + strlen((char*)&reply_data[8]);
    } else {
      reply_data[8] = _prefs.disable_fwd ? 0x80 : 0;   // features: bit 7 = repeater disabled
      reply_len = 9;
    }
  } else {
    return;
  }
  client = rptGetClient(sender.pub_key);
  rptSendReply(packet, client, sender, secret, PAYLOAD_TYPE_RESPONSE, reply_data, reply_len, SERVER_RESPONSE_DELAY,
               rpath_len != 0xFF ? rpath : NULL, rpath_len);
}

int MyMesh::rptHandleRequest(ClientInfo* sender, uint32_t sender_timestamp, uint8_t* payload, size_t payload_len) {
  memcpy(reply_data, &sender_timestamp, 4);
  if (payload_len < 1) return 0;
  if (payload[0] == RPT_REQ_TYPE_GET_STATUS) {
    RptStats stats;
    stats.batt_milli_volts = board.getBattMilliVolts();
    stats.curr_tx_queue_len = _mgr->getOutboundTotal();
    stats.noise_floor = (int16_t)_radio->getNoiseFloor();
    stats.last_rssi = (int16_t)radio_driver.getLastRSSI();
    stats.n_packets_recv = radio_driver.getPacketsRecv();
    stats.n_packets_sent = radio_driver.getPacketsSent();
    stats.total_air_time_secs = getTotalAirTime() / 1000;
    stats.total_up_time_secs = uptime_millis / 1000;
    stats.n_sent_flood = getNumSentFlood();
    stats.n_sent_direct = getNumSentDirect();
    stats.n_recv_flood = getNumRecvFlood();
    stats.n_recv_direct = getNumRecvDirect();
    stats.err_events = _err_flags;
    stats.last_snr = (int16_t)(radio_driver.getLastSNR() * 4);
    stats.n_direct_dups = std::min<uint32_t>(((SimpleMeshTables *)getTables())->getNumDirectDups(), 0xFFFF);
    stats.n_flood_dups = std::min<uint32_t>(((SimpleMeshTables *)getTables())->getNumFloodDups(), 0xFFFF);
    stats.total_rx_air_time_secs = getReceiveAirTime() / 1000;
    stats.n_recv_errors = radio_driver.getPacketsRecvErrors();
    memcpy(&reply_data[4], &stats, sizeof(stats));
    return 4 + sizeof(stats);
  }
  if (payload[0] == REQ_TYPE_GET_TELEMETRY_DATA || payload[0] == REQ_TYPE_GET_ACCESS_LIST) {
    return handleRequest(sender, sender_timestamp, payload, payload_len);   // same as the room
  }
  if (payload[0] == REQ_TYPE_GET_NEIGHBOURS) {
    return handleNeighboursReq(payload, payload_len);
  }
  if (payload[0] == RPT_REQ_TYPE_GET_OWNER_INFO) {
    char nm[32];
    snprintf((char*)&reply_data[4], sizeof(reply_data) - 4, "%s\n%s\n%s", FIRMWARE_VERSION, repeaterName(nm), _prefs.owner_info);
    return 4 + strlen((char*)&reply_data[4]);
  }
  return 0;
}

void MyMesh::rptOnPeerDataRecv(mesh::Packet* packet, uint8_t type, int sender_idx, const uint8_t* secret,
                               uint8_t* data, size_t len) {
  int i = matching_peer_indexes[sender_idx];
  if (i < 0 || i >= RPT_MAX_CLIENTS) return;
  ClientInfo* client = &_rpt_clients[i];
  uint32_t now = getRTCClock()->getCurrentTime();

  if (type == PAYLOAD_TYPE_REQ && len >= 5) {
    uint32_t ts;
    memcpy(&ts, data, 4);
    if (ts <= client->last_req_timestamp) return;   // replay
    int reply_len = rptHandleRequest(client, ts, &data[4], len - 4);
    if (reply_len == 0) return;
    client->last_req_timestamp = ts;
    client->last_activity = now;
    rptSendReply(packet, client, client->id, secret, PAYLOAD_TYPE_RESPONSE, reply_data, reply_len, SERVER_RESPONSE_DELAY, NULL, 0);
  } else if (type == PAYLOAD_TYPE_TXT_MSG && len > 5 && client->isAdmin()) {   // CLI command
    uint32_t sender_timestamp;
    memcpy(&sender_timestamp, data, 4);
    uint8_t flags = data[4] >> 2;
    if (!(flags == TXT_TYPE_PLAIN || flags == TXT_TYPE_CLI_DATA || flags == TXT_TYPE_CLI_COMMAND)) return;
    if (!mesh::isValidUtf8TextAndPadding(&data[5], len - 5)) { _err_flags |= ERR_EVENT_DIAG1; return; }
    if (_reply_echo.matches(data, 5 + strnlen((const char*)&data[5], len - 5))) return;
    if (sender_timestamp < client->last_timestamp) return;   // replay
    bool is_retry = sender_timestamp == client->last_timestamp;
    client->last_timestamp = sender_timestamp;
    client->last_activity = now;
    data[len] = 0;

    if (flags == TXT_TYPE_PLAIN) {   // legacy CLI: send ACK
      uint32_t ack_hash;
      mesh::Utils::sha256((uint8_t*)&ack_hash, 4, data, 5 + strlen((char*)&data[5]), client->id.pub_key, PUB_KEY_SIZE);
      mesh::Packet* ack = createAck(ack_hash);
      if (ack) {
        if (client->out_path_len == OUT_PATH_UNKNOWN) sendFloodReply(ack, TXT_ACK_DELAY, packet->getPathHashSize());
        else sendDirect(ack, client->out_path, client->out_path_len, TXT_ACK_DELAY);
      }
    }
    uint8_t temp[169];
    char* command = (char*)&data[5];
    char* reply = (char*)&temp[5];
    reply[0] = 0;
    if (!is_retry) {
      while (*command == ' ') command++;
      if (strstr(command, "prv.key") != NULL) {   // would act on the ROOM identity: not via the repeater contact
        strcpy(reply, "Err - not available via repeater (room identity)");
      } else {
        // the CLI runs as the room (ACL secrets, system posts, adverts use the room identity)
        self_id = _room_saved;
        _as_rpt = false;
        handleCommand(sender_timestamp, command, reply);
        _as_rpt = true;
        self_id = _rpt_id;
      }
    }
    int text_len = strlen(reply);
    if (text_len > 0) {
      uint32_t t = getRTCClock()->getCurrentTimeUnique();
      if (t == sender_timestamp) t++;
      memcpy(temp, &t, 4);
      temp[4] = (TXT_TYPE_CLI_DATA << 2);
      _reply_echo.note(temp, 5 + text_len);
      rptSendReply(packet, client, client->id, secret, PAYLOAD_TYPE_TXT_MSG, temp, 5 + text_len, RPT_CLI_REPLY_DELAY_MILLIS, NULL, 0);
    }
  }
}
#endif

#else
bool MyMesh::allowPacketForward(const mesh::Packet *packet) {
  if (_prefs.disable_fwd) return false;
  if (packet->isRouteFlood()
      && mesh::isFloodHopLimitExceeded(packet, _prefs.flood_max, _prefs.flood_max_unscoped, _prefs.flood_max_advert)) {
    return false;
  }
  return true;
}
#endif

mesh::DispatcherAction MyMesh::onRecvPacket(mesh::Packet* pkt) {
  if (pkt->getRouteType() == ROUTE_TYPE_TRANSPORT_FLOOD) {
    recv_pkt_region = region_map.findMatch(pkt, REGION_DENY_FLOOD);
  } else if (pkt->getRouteType() == ROUTE_TYPE_FLOOD) {
    if (region_map.getWildcard().flags & REGION_DENY_FLOOD) {
      recv_pkt_region = NULL;
    } else {
      recv_pkt_region =  &region_map.getWildcard();
    }
  } else {
    recv_pkt_region = NULL;
  }
#if ROOM_SYNC_ACTIVE
  int q0 = _mgr->getOutboundTotal();
#endif
  mesh::DispatcherAction a;
#if ROOM_RPT_ID_ACTIVE
  if (isForRepeater(pkt)) {   // addressed to the repeater identity: process as the repeater
    _room_saved = self_id;
    self_id = _rpt_id;
    _as_rpt = true;
    a = Mesh::onRecvPacket(pkt);
    _as_rpt = false;
    self_id = _room_saved;
    int q1 = _mgr->getOutboundTotal();
    for (int i = q0; i < q1; i++) tagTx(_mgr->getOutboundByIdx(i), TR_RPT);   // replies of the repeater identity
  } else
#endif
  a = Mesh::onRecvPacket(pkt);
#if ROOM_SYNC_ACTIVE
  // custom.7: traffic statistics per identity
  if (a != ACTION_RELEASE && a != ACTION_MANUAL_HOLD) tagTx(pkt, TR_FWD);   // forwarded as a repeater
  if (pkt->isRouteDirect() && (pkt->getPayloadType() == PAYLOAD_TYPE_ACK || pkt->getPayloadType() == PAYLOAD_TYPE_MULTIPART)) {
    int q1 = _mgr->getOutboundTotal();   // direct ACKs are forwarded as new packets
    for (int i = q0; i < q1; i++) tagTx(_mgr->getOutboundByIdx(i), TR_FWD);
  }
#endif
  return a;
}

void MyMesh::onAnonDataRecv(mesh::Packet *packet, const uint8_t *secret, const mesh::Identity &sender,
                            uint8_t *data, size_t len) {
#if ROOM_RPT_ID_ACTIVE
  if (_as_rpt) { rptOnAnonDataRecv(packet, secret, sender, data, len); return; }
#endif
  if (packet->getPayloadType() == PAYLOAD_TYPE_ANON_REQ) { // received an initial request by a possible admin
                                                           // client (unknown at this stage)
    uint32_t sender_timestamp, sender_sync_since;
    memcpy(&sender_timestamp, data, 4);
    memcpy(&sender_sync_since, &data[4], 4); // sender's "sync messags SINCE x" timestamp

    data[len] = 0;                                        // ensure null terminator

#if ROOM_MEMBERS_ACTIVE
    MemberRecord* member = _members.find(sender.pub_key);
    if (member && (member->flags & MF_BLOCKED)) {
      MESH_DEBUG_PRINTLN("Login refused: member blocked");
      noteLogin(packet, sender.pub_key, LOGIN_BLOCKED);
      return;   // same as a wrong password: no response
    }
#endif
    ClientInfo* client = NULL;
    if (data[8] == 0) {   // blank password, just check if sender is in ACL
      client = acl.getClient(sender.pub_key, PUB_KEY_SIZE);
      if (client == NULL) {
      #if MESH_DEBUG
        MESH_DEBUG_PRINTLN("Login, sender not in ACL");
      #endif
      }
    }
    if (client == NULL) {
      uint8_t perm;
      if (strcmp((char *)&data[8], _prefs.password) == 0) { // check for valid admin password
        perm = PERM_ACL_ADMIN;
#if ROOM_MEMBERS_ACTIVE
      } else if (member && MemberStore::checkPassword(member, (const char *)&data[8])) {   // member's own password
        perm = member->role & PERM_ACL_ROLE_MASK;
#endif
      } else {
        if (strcmp((char *)&data[8], _prefs.guest_password) == 0
#if ROOM_MEMBERS_ACTIVE
            && !(member && (member->flags & MF_NO_SHARED))   // own password required for this member
#endif
            ) {   // check the room/public password
          perm = PERM_ACL_READ_WRITE;
#if ROOM_MEMBERS_ACTIVE
          if (member && (member->flags & MF_EXPLICIT)) {
            perm = member->role & PERM_ACL_ROLE_MASK;   // admin-set role is authoritative (no upgrade)
          }
#endif
        } else if (_prefs.allow_read_only) {
          perm = PERM_ACL_GUEST;
        } else {
          MESH_DEBUG_PRINTLN("Incorrect room password");
          noteLogin(packet, sender.pub_key, LOGIN_BAD_PW);
          return; // no response. Client will timeout
        }
      }

      client = acl.putClient(sender, 0);  // add to known clients (if not already known)
      if (client == NULL) { noteLogin(packet, sender.pub_key, LOGIN_FULL); return; }

      if (sender_timestamp <= client->last_timestamp) {
        MESH_DEBUG_PRINTLN("possible replay attack!");
        noteLogin(packet, sender.pub_key, LOGIN_REPLAY);
        return;
      }

      MESH_DEBUG_PRINTLN("Login success!");
      client->last_timestamp = sender_timestamp;
#if !ROOM_SYNC_ACTIVE
      client->extra.room.sync_since = sender_sync_since;
#endif
      client->extra.room.pending_ack = 0;
      client->extra.room.push_failures = 0;

      client->permissions &= ~0x03;
      client->permissions |= perm;
      memcpy(client->shared_secret, secret, PUB_KEY_SIZE);

      dirty_contacts_expiry = futureMillis(LAZY_CONTACTS_WRITE_DELAY);
    }
#if ROOM_PERSIST_ACTIVE
    // custom.3: after a power-off/reflash the clock resumes from the last checkpoint and lags behind
    // by the time the device was off. An admin login carries the admin phone's time: move the clock
    // FORWARD only (never back, post order stays intact), if it lags more than 60 s and less than a year.
    if (client->isAdmin()) {
      uint32_t now_ts = getRTCClock()->getCurrentTime();
      if (sender_timestamp > now_ts + 60 && sender_timestamp < now_ts + 366UL * 86400UL) {
        getRTCClock()->setCurrentTime(sender_timestamp);
        _post_store.saveClock(sender_timestamp);
        _clock_fwd_secs = sender_timestamp - now_ts;
      }
    }
#endif
    client->last_activity = getRTCClock()->getCurrentTime();
#if ROOM_MEMBERS_ACTIVE
    touchMember(sender.pub_key, false);
#endif
    noteLogin(packet, sender.pub_key, LOGIN_OK);

    if (packet->isRouteFlood()) {
      client->out_path_len = OUT_PATH_UNKNOWN;  // need to rediscover out_path
    }
#if ROOM_SYNC_ACTIVE
    // custom.7: the login starts a sync session with limited history (SyncPolicy.h)
    if (packet->isRouteFlood()) noteInboundPath(client, packet);
    beginSyncSession(client, sender_sync_since, true);
#endif

    uint32_t now = getRTCClock()->getCurrentTimeUnique();
    memcpy(reply_data, &now, 4); // response packets always prefixed with timestamp
    // TODO: maybe reply with count of messages waiting to be synced for THIS client?
    reply_data[4] = RESP_SERVER_LOGIN_OK;
    reply_data[5] = 0; // Legacy: was recommended keep-alive interval (secs / 16)
    reply_data[6] = (client->isAdmin() ? 1 : (client->permissions == 0 ? 2 : 0));
    // LEGACY: reply_data[7] = getUnsyncedCount(client);
    reply_data[7] = client->permissions; // NEW
    getRNG()->random(&reply_data[8], 4);   // random blob to help packet-hash uniqueness
    reply_data[12] = FIRMWARE_VER_LEVEL;  // New field

    next_push = futureMillis(PUSH_NOTIFY_DELAY_MILLIS); // delay next push, give RESPONSE packet time to arrive first

    if (packet->isRouteFlood()) {
      // let this sender know path TO here, so they can use sendDirect(), and ALSO encode the response
      mesh::Packet *path = createPathReturn(sender, client->shared_secret, packet->path, packet->path_len,
                                            PAYLOAD_TYPE_RESPONSE, reply_data, 13);
      if (path) sendFloodReply(path, SERVER_RESPONSE_DELAY, packet->getPathHashSize());
    } else {
      mesh::Packet *reply = createDatagram(PAYLOAD_TYPE_RESPONSE, sender, client->shared_secret, reply_data, 13);
      if (reply) {
        if (client->out_path_len != OUT_PATH_UNKNOWN) { // we have an out_path, so send DIRECT
          sendDirect(reply, client->out_path, client->out_path_len, SERVER_RESPONSE_DELAY);
        } else {
          sendFloodReply(reply, SERVER_RESPONSE_DELAY, packet->getPathHashSize());
        }
      }
    }
  }
}

int MyMesh::searchPeersByHash(const uint8_t *hash) {
  int n = 0;
#if ROOM_RPT_ID_ACTIVE
  if (_as_rpt) {
    for (int i = 0; i < RPT_MAX_CLIENTS; i++) {
      if (_rpt_clients[i].permissions != 0xFF && _rpt_clients[i].id.isHashMatch(hash)) matching_peer_indexes[n++] = i;
    }
    return n;
  }
#endif
  for (int i = 0; i < acl.getNumClients(); i++) {
    if (acl.getClientByIdx(i)->id.isHashMatch(hash)) {
      matching_peer_indexes[n++] = i; // store the INDEXES of matching contacts (for subsequent 'peer' methods)
    }
  }
  return n;
}

void MyMesh::getPeerSharedSecret(uint8_t *dest_secret, int peer_idx) {
  int i = matching_peer_indexes[peer_idx];
#if ROOM_RPT_ID_ACTIVE
  if (_as_rpt) {
    if (i >= 0 && i < RPT_MAX_CLIENTS) memcpy(dest_secret, _rpt_clients[i].shared_secret, PUB_KEY_SIZE);
    return;
  }
#endif
  if (i >= 0 && i < acl.getNumClients()) {
    // lookup pre-calculated shared_secret
    memcpy(dest_secret, acl.getClientByIdx(i)->shared_secret, PUB_KEY_SIZE);
  } else {
    MESH_DEBUG_PRINTLN("getPeerSharedSecret: Invalid peer idx: %d", i);
  }
}

void MyMesh::onPeerDataRecv(mesh::Packet *packet, uint8_t type, int sender_idx, const uint8_t *secret,
                            uint8_t *data, size_t len) {
#if ROOM_RPT_ID_ACTIVE
  if (_as_rpt) { rptOnPeerDataRecv(packet, type, sender_idx, secret, data, len); return; }
#endif
  int i = matching_peer_indexes[sender_idx];
  if (i < 0 || i >= acl.getNumClients()) { // get from our known_clients table (sender SHOULD already be known in this context)
    MESH_DEBUG_PRINTLN("onPeerDataRecv: invalid peer idx: %d", i);
    return;
  }
  auto client = acl.getClientByIdx(i);
#if ROOM_SYNC_ACTIVE
  if (packet->isRouteFlood()) noteInboundPath(client, packet);
#endif
  if (type == PAYLOAD_TYPE_TXT_MSG && len > 5) { // a CLI command or new Post
    uint32_t sender_timestamp;
    memcpy(&sender_timestamp, data, 4); // timestamp (by sender's RTC clock - which could be wrong)
    uint8_t flags = (data[4] >> 2);        // message attempt number, and other flags

    if (!(flags == TXT_TYPE_PLAIN || flags == TXT_TYPE_CLI_DATA || flags == TXT_TYPE_CLI_COMMAND)) {
      MESH_DEBUG_PRINTLN("onPeerDataRecv: unsupported command flags received: flags=%02x", (uint32_t)flags);
    } else if (!mesh::isValidUtf8TextAndPadding(&data[5], len - 5)) {
      MESH_DEBUG_PRINTLN("onPeerDataRecv: invalid text payload! (id prefix: %02X:%02X)", client->id.pub_key[0], client->id.pub_key[1]);
      _err_flags |= ERR_EVENT_DIAG1;   // report in next Get Stats
    } else if (_reply_echo.matches(data, 5 + strnlen((const char *)&data[5], len - 5))) {
      MESH_DEBUG_PRINTLN("onPeerDataRecv: text is our own CLI reply");
    } else if (sender_timestamp >= client->last_timestamp) { // prevent replay attacks, but send Acks for retries
      bool is_retry = (sender_timestamp == client->last_timestamp);
      client->last_timestamp = sender_timestamp;

      uint32_t now = getRTCClock()->getCurrentTimeUnique();
      client->last_activity = now;
      client->extra.room.push_failures = 0; // reset so push can resume (if prev failed)

      // len can be > original length, but 'text' will be padded with zeroes
      data[len] = 0; // need to make a C string again, with null terminator

      uint32_t ack_hash; // calc truncated hash of the message timestamp + text + sender pub_key, to prove to
                         // sender that we got it
      mesh::Utils::sha256((uint8_t *)&ack_hash, 4, data, 5 + strlen((char *)&data[5]), client->id.pub_key,
                          PUB_KEY_SIZE);

      // 5-byte datagram header + 3-byte reflected CLI prefix + 160-byte reply text + NUL
      uint8_t temp[169];
      bool send_ack;
      if (flags == TXT_TYPE_CLI_DATA || flags == TXT_TYPE_CLI_COMMAND) {
        if (client->isAdmin()) {
          if (is_retry) {
            temp[5] = 0; // no reply
          } else {
            handleCommand(sender_timestamp, (char *)&data[5], (char *)&temp[5]);
            temp[4] = (TXT_TYPE_CLI_DATA << 2); // attempt and flags,  (NOTE: legacy was: TXT_TYPE_PLAIN)
          }
          send_ack = false;
        } else {
          temp[5] = 0;      // no reply
          send_ack = false; // and no ACK...  user shoudn't be sending these
        }
      } else { // TXT_TYPE_PLAIN
#if ROOM_MEMBERS_ACTIVE
        if ((client->permissions & PERM_ACL_ROLE_MASK) == PERM_ACL_READ_ONLY && !isBlockedKey(client->id.pub_key)
            && data[5] == '/' && (is_retry || handleMemberChatCommand(client, (const char *)&data[5]))) {
          temp[5] = 0;
          send_ack = true;   // read-only members may set their name, but not post
        } else
#endif
        if ((client->permissions & PERM_ACL_ROLE_MASK) == PERM_ACL_GUEST
            || (client->permissions & PERM_ACL_ROLE_MASK) == PERM_ACL_READ_ONLY   // custom: read-only may not post
#if ROOM_MEMBERS_ACTIVE
            || isBlockedKey(client->id.pub_key)
#endif
            ) {
          temp[5] = 0;      // no reply
          send_ack = false; // no ACK
        } else {
#if ROOM_MEMBERS_ACTIVE
          if (!is_retry && handleMemberChatCommand(client, (const char *)&data[5])) {
            // member chat command: acknowledged, answered privately, never stored or distributed
          } else if (is_retry && data[5] == '/') {
            // retry of a command: ACK again only
          } else
#endif
          if (!is_retry) {
            addPost(client, (const char *)&data[5]);
#if ROOM_MEMBERS_ACTIVE
            touchMember(client->id.pub_key, true);
#endif
          }
          temp[5] = 0; // no reply (ACK is enough)
          send_ack = true;
        }
      }

      uint32_t delay_millis;
      if (send_ack) {
        if (client->out_path_len == OUT_PATH_UNKNOWN) {
          mesh::Packet *ack = createAck(ack_hash);
          if (ack) sendFloodReply(ack, TXT_ACK_DELAY, packet->getPathHashSize());
          delay_millis = TXT_ACK_DELAY + REPLY_DELAY_MILLIS;
        } else {
          uint32_t d = TXT_ACK_DELAY;
          if (getExtraAckTransmitCount() > 0) {
            mesh::Packet *a1 = createMultiAck(ack_hash, 1);
            if (a1) sendDirect(a1, client->out_path, client->out_path_len, d);
            d += 300;
          }

          mesh::Packet *a2 = createAck(ack_hash);
          if (a2) sendDirect(a2, client->out_path, client->out_path_len, d);
          delay_millis = d + REPLY_DELAY_MILLIS;
        }
      } else {
        delay_millis = 0;
      }

      int text_len = strlen((char *)&temp[5]);
      if (text_len > 0) {
        if (now == sender_timestamp) {
          // WORKAROUND: the two timestamps need to be different, in the CLI view
          now++;
        }
        memcpy(temp, &now, 4); // mostly an extra blob to help make packet_hash unique
        _reply_echo.note(temp, 5 + text_len);

        // calc expected ACK reply
        // mesh::Utils::sha256((uint8_t *)&expected_ack_crc, 4, temp, 5 + text_len, self_id.pub_key,
        // PUB_KEY_SIZE);

        auto reply = createDatagram(PAYLOAD_TYPE_TXT_MSG, client->id, secret, temp, 5 + text_len);
        if (reply) {
          if (client->out_path_len == OUT_PATH_UNKNOWN) {
            sendFloodReply(reply, delay_millis + SERVER_RESPONSE_DELAY, packet->getPathHashSize());
          } else {
            sendDirect(reply, client->out_path, client->out_path_len, delay_millis + SERVER_RESPONSE_DELAY);
          }
        }
      }
    } else {
      MESH_DEBUG_PRINTLN("onPeerDataRecv: possible replay attack detected");
    }
  } else if (type == PAYLOAD_TYPE_REQ && len >= 5) {
    uint32_t sender_timestamp;
    memcpy(&sender_timestamp, data, 4); // timestamp (by sender's RTC clock - which could be wrong)
    if (sender_timestamp < client->last_req_timestamp) { // prevent replay attacks
      MESH_DEBUG_PRINTLN("onPeerDataRecv: possible replay attack detected");
    } else {
      client->last_req_timestamp = sender_timestamp;

      uint32_t now = getRTCClock()->getCurrentTime();
      client->last_activity = now; // <-- THIS will keep client connection alive
      client->extra.room.push_failures = 0;   // reset so push can resume (if prev failed)

      if (data[4] == REQ_TYPE_KEEP_ALIVE && packet->isRouteDirect()) { // request type
        uint32_t forceSince = 0;
        if (len >= 9) {                     // optional - last post_timestamp client received
          memcpy(&forceSince, &data[5], 4); // NOTE: this may be 0, if part of decrypted PADDING!
        } else {
          memcpy(&data[5], &forceSince, 4); // make sure there are zeroes in payload (for ack_hash calc below)
        }
#if ROOM_SYNC_ACTIVE
        // custom.7: forward only, a lower value would restart a history transfer outside the limits
        if (forceSince > client->extra.room.sync_since && client->extra.room.pending_ack == 0) {
#else
        if (forceSince > 0) {
#endif
          client->extra.room.sync_since = forceSince; // force-update the 'sync since'
        }

        client->extra.room.pending_ack = 0;

        // TODO: Throttle KEEP_ALIVE requests!
        // if client sends too quickly, evict()

        // RULE: only send keep_alive response DIRECT!
        if (client->out_path_len != OUT_PATH_UNKNOWN) {
          uint32_t ack_hash; // calc ACK to prove to sender that we got request
          mesh::Utils::sha256((uint8_t *)&ack_hash, 4, data, 9, client->id.pub_key, PUB_KEY_SIZE);

          auto reply = createAck(ack_hash);
          if (reply) {
            reply->payload[reply->payload_len++] = getUnsyncedCount(client); // NEW: add unsynced counter to end of ACK packet
            sendDirect(reply, client->out_path, client->out_path_len, SERVER_RESPONSE_DELAY);
          }
        }
      } else {
        int reply_len = handleRequest(client, sender_timestamp, &data[4], len - 4);
        if (reply_len > 0) { // valid command
          if (packet->isRouteFlood()) {
            // let this sender know path TO here, so they can use sendDirect(), and ALSO encode the response
            mesh::Packet *path = createPathReturn(client->id, secret, packet->path, packet->path_len,
                                                  PAYLOAD_TYPE_RESPONSE, reply_data, reply_len);
            if (path) sendFloodReply(path, SERVER_RESPONSE_DELAY, packet->getPathHashSize());
          } else {
            mesh::Packet *reply = createDatagram(PAYLOAD_TYPE_RESPONSE, client->id, secret, reply_data, reply_len);
            if (reply) {
              if (client->out_path_len != OUT_PATH_UNKNOWN) { // we have an out_path, so send DIRECT
                sendDirect(reply, client->out_path, client->out_path_len, SERVER_RESPONSE_DELAY);
              } else {
                sendFloodReply(reply, SERVER_RESPONSE_DELAY, packet->getPathHashSize());
              }
            }
          }
        }
      }
    }
  }
}

bool MyMesh::onPeerPathRecv(mesh::Packet *packet, int sender_idx, const uint8_t *secret, uint8_t *path,
                            uint8_t path_len, uint8_t extra_type, uint8_t *extra, uint8_t extra_len) {
  // TODO: prevent replay attacks
  int i = matching_peer_indexes[sender_idx];
#if ROOM_RPT_ID_ACTIVE
  if (_as_rpt) {
    if (i >= 0 && i < RPT_MAX_CLIENTS) {
      _rpt_clients[i].out_path_len = mesh::Packet::copyPath(_rpt_clients[i].out_path, path, path_len);
      _rpt_clients[i].last_activity = getRTCClock()->getCurrentTime();
    }
    return false;
  }
#endif

  if (i >= 0 && i < acl.getNumClients()) { // get from our known_clients table (sender SHOULD already be known in this context)
    MESH_DEBUG_PRINTLN("PATH to client, path_len=%d", (uint32_t)path_len);
    auto client = acl.getClientByIdx(i);
    client->out_path_len = mesh::Packet::copyPath(client->out_path, path, path_len); // store a copy of path, for sendDirect()
    client->last_activity = getRTCClock()->getCurrentTime();
  } else {
    MESH_DEBUG_PRINTLN("onPeerPathRecv: invalid peer idx: %d", i);
  }

  if (extra_type == PAYLOAD_TYPE_ACK && extra_len >= 4) {
    // also got an encoded ACK!
#if ROOM_SYNC_ACTIVE
    uint32_t ack;
    memcpy(&ack, extra, 4);
    if (!processAck(extra)) matchLateAck(ack);   // custom.7: also a late ACK moves the sync on
#else
    processAck(extra);
#endif
  }

  // NOTE: no reciprocal path send!!
  return false;
}

void MyMesh::onAckRecv(mesh::Packet *packet, uint32_t ack_crc) {
  if (processAck((uint8_t *)&ack_crc)) {
    packet->markDoNotRetransmit(); // ACK was for this node, so don't retransmit
  }
#if ROOM_SYNC_ACTIVE
  else if (matchLateAck(ack_crc)) {
    packet->markDoNotRetransmit(); // custom.7: late ACK for one of our pushes, the repeater must not forward it
  }
#endif
#if ROOM_MEMBERS_ACTIVE
  else {
    for (int i = 0; i < 4; i++) {
      if (_notice_acks[i] && _notice_acks[i] == ack_crc) {   // ACK for one of our private notices
        _notice_acks[i] = 0;
        packet->markDoNotRetransmit();
        break;
      }
    }
  }
#endif
}

MyMesh::MyMesh(mesh::MainBoard &board, mesh::Radio &radio, mesh::MillisecondClock &ms, mesh::RNG &rng,
               mesh::RTCClock &rtc, mesh::MeshTables &tables)
    : mesh::Mesh(radio, ms, rng, rtc, *new StaticPoolPacketManager(32), tables),
      region_map(key_store), temp_map(key_store),
      _cli(board, rtc, sensors, region_map, acl, &_prefs, this),
      telemetry(MAX_PACKET_PAYLOAD - 4)
#if ROOM_RPT_ID_ACTIVE
      , _discover_limiter(4, 120)    // like simple_repeater: max 4 discover responses per 2 minutes
      , _anon_limiter(4, 180)        // like simple_repeater: max 4 anonymous requests per 3 minutes
#endif
{
#if ROOM_RPT_ID_ACTIVE
  _rpt_ok = false;
  _rpt_name[0] = 0;                  // empty = default "<node name> RPT"
  _pending_discover_tag = 0;
  _pending_discover_until = 0;
  _as_rpt = false;
  memset(_rpt_clients, 0, sizeof(_rpt_clients));
  for (int i = 0; i < RPT_MAX_CLIENTS; i++) _rpt_clients[i].permissions = 0xFF;   // 0xFF = free slot
#endif
  last_millis = 0;
  uptime_millis = 0;
  memset(_login_log, 0, sizeof(_login_log));
  _login_log_idx = 0;
  next_local_advert = next_flood_advert = 0;
  dirty_contacts_expiry = 0;
  _logging = false;
  region_load_active = false;
#if ROOM_BATT_WARN_ACTIVE
  _batt_avg_mv = 0;
  _batt_warned = 0;
  _batt_low_count = 0;
  _batt_warn_on = true;
  _next_batt_check = 0;   // set in begin()
#endif
#if ROOM_REPEATER_ACTIVE
  for (int i = 0; i < ROOM_MAX_NEIGHBOURS; i++) _neighbours[i] = RoomNeighbour();
  memset(&_rstats, 0, sizeof(_rstats));
#endif
  set_radio_at = revert_radio_at = 0;
  recv_pkt_region = NULL;

  // defaults
  _prefs.airtime_factor = 1.0;
  _prefs.rx_delay_base = 0.0f;   // off by default, was 10.0
  _prefs.tx_delay_factor = 0.5f; // was 0.25f;
  _prefs.direct_tx_delay_factor = 0.2f; // was zero
  StrHelper::strncpy(_prefs.node_name, ADVERT_NAME, sizeof(_prefs.node_name));
  _prefs.node_lat = ADVERT_LAT;
  _prefs.node_lon = ADVERT_LON;
  StrHelper::strncpy(_prefs.password, ADMIN_PASSWORD, sizeof(_prefs.password));
  _prefs.freq = LORA_FREQ;
  _prefs.sf = LORA_SF;
  _prefs.bw = LORA_BW;
  _prefs.cr = LORA_CR;
  _prefs.tx_power_dbm = LORA_TX_POWER;
  _prefs.disable_fwd = 1;
  _prefs.advert_interval = 1;        // default to 2 minutes for NEW installs
  _prefs.flood_advert_interval = 47; // 47 hours
  _prefs.flood_max = 64;
  _prefs.flood_max_unscoped = 64;
  _prefs.flood_max_advert = 8;
  _prefs.interference_threshold = 0; // disabled
  _prefs.cad_enabled = 0;            // hardware CAD before TX (off by default; 'set cad on')
#ifdef ROOM_PASSWORD
  StrHelper::strncpy(_prefs.guest_password, ROOM_PASSWORD, sizeof(_prefs.guest_password));
#endif

  // GPS defaults
  _prefs.gps_enabled = 0;
  _prefs.gps_interval = 0;
  _prefs.advert_loc_policy = ADVERT_LOC_PREFS;

#if defined(USE_SX1262) || defined(USE_SX1268)
#ifdef SX126X_RX_BOOSTED_GAIN
  _prefs.rx_boosted_gain = SX126X_RX_BOOSTED_GAIN;
#else
  _prefs.rx_boosted_gain = 1; // enabled by default;
#endif
#endif
  _prefs.radio_fem_rxgain = 1;
  _prefs.radio_fem_txgain = 0;

  next_post_idx = 0;
  next_client_idx = 0;
  next_push = 0;
  memset(posts, 0, sizeof(posts));
  _num_posted = _num_post_pushes = 0;
  _cli_out = NULL;
#if ROOM_SYNC_ACTIVE
  syncDefaults(&_sync);
  airInit(&_hist_air, HIST_AIRTIME_PER_HOUR_MS, 0);
  _hist_busy = -1;
  _hist_next_ok = 0;
  memset(_late_acks, 0, sizeof(_late_acks));
  _late_idx = 0;
  memset(_in_paths, 0, sizeof(_in_paths));
  _in_path_idx = 0;
  memset(_traffic, 0, sizeof(_traffic));
  memset(&_sstats, 0, sizeof(_sstats));
  memset(_tx_tags, 0, sizeof(_tx_tags));
  _tx_tag_rr = 0;
#endif
#if ROOM_RPT_ID_ACTIVE
  _rpt_adv_local = _rpt_adv_flood = -1;
  _next_rpt_local = _next_rpt_flood = 0;
#endif
#if ROOM_MEMBERS_ACTIVE
  s_self = this;
  _next_member_save = 0;
  memset(_notices, 0, sizeof(_notices));
  memset(_notice_acks, 0, sizeof(_notice_acks));
  _notice_ack_idx = 0;
#endif
#if ROOM_PERSIST_ACTIVE
  _next_seq = _persisted_seq = 0;
  _next_clock_save = 0;
  _clock_fwd_secs = 0;
  _clock_ntp_delta = 0;
  _clock_ntp_seen = false;
#if ROOM_NET_CONFIG_ACTIVE
  _netcfg = NULL;
#endif
  _confirm_code = 0;
  _confirm_expiry = 0;
  _confirm_action = 0;
#endif

  memset(default_scope.key, 0, sizeof(default_scope.key));
}

void MyMesh::begin(FILESYSTEM *fs) {
  mesh::Mesh::begin();
  _fs = fs;
  // load persisted prefs
  _cli.loadPrefs(_fs);

  acl.load(_fs, self_id);
  region_map.load(_fs);

#if ROOM_PERSIST_ACTIVE
  _post_store.begin();
#if ROOM_SYNC_ACTIVE
  loadSyncSettings();   // before restorePosts(): store size
  airInit(&_hist_air, HIST_AIRTIME_PER_HOUR_MS, _ms->getMillis());
  _hist_next_ok = futureMillis(0);
#endif
#if ROOM_RPT_ID_ACTIVE
  if (_post_store.getState() == PostStore::ST_OK) loadRptAdvert();
#endif
  restorePosts();
#if ROOM_BATT_WARN_ACTIVE
  if (_post_store.getState() == PostStore::ST_OK) loadBattState();
#if ROOM_RPT_ID_ACTIVE
  if (_post_store.getState() == PostStore::ST_OK) loadRepeaterName();
#endif
  _next_batt_check = futureMillis(120000UL);   // first reading 2 minutes after boot
#endif
#endif
#if ROOM_MEMBERS_ACTIVE
  _members.load(&_post_store);
  // import persisted ACL entries (admins, explicitly authorised members) that the register does not know yet,
  // e.g. after the first start of custom.2 on an existing installation
  {
    bool added = false;
    for (int i = 0; i < acl.getNumClients(); i++) {
      ClientInfo* c = acl.getClientByIdx(i);
      if ((c->permissions & PERM_ACL_ROLE_MASK) == PERM_ACL_GUEST) continue;
      MemberRecord* m = _members.find(c->id.pub_key);
      if (m && (m->flags & MF_EXPLICIT)) continue;              // admin-configured: register is authoritative
      if (m == NULL) m = _members.getOrCreate(c->id.pub_key, 0);   // first_seen unknown
      if (m) {
        m->role = c->permissions & PERM_ACL_ROLE_MASK;
        m->flags |= MF_EXPLICIT;
        added = true;
      }
    }
    // also everyone who wrote one of the stored posts (e.g. room-password users from before custom.2);
    // only fills free slots, never evicts anybody
    for (int k = 0; k < MAX_UNSYNCED_POSTS; k++) {
      PostInfo& p = posts[k];
      if (p.post_timestamp == 0 || p.author.matches(self_id)) continue;
      MemberRecord* m = _members.find(p.author.pub_key);
      if (m == NULL) {
        if (_members.count() >= MAX_MEMBERS) continue;
        m = _members.getOrCreate(p.author.pub_key, 0);   // first_seen unknown
        if (m == NULL) continue;
        m->flags |= 0x80;   // temp marker: created by this import (cleared below)
        added = true;
      }
      if (m->flags & 0x80) {
        m->post_count++;
        if (p.post_timestamp > m->last_post_ts) m->last_post_ts = p.post_timestamp;
        if (p.post_timestamp > m->last_activity) m->last_activity = p.post_timestamp;
      }
    }
    for (int i = 0; i < _members.count(); i++) _members.byIdx(i)->flags &= ~0x80;
    if (added) _members.save();
  }
#endif

  // establish default-scope
  {
    RegionEntry* r = region_map.getDefaultRegion();
    if (r) {
      region_map.getTransportKeysFor(*r, &default_scope, 1);
    } else {
#ifdef DEFAULT_FLOOD_SCOPE_NAME
      r = region_map.findByName(DEFAULT_FLOOD_SCOPE_NAME);
      if (r == NULL) {
        r = region_map.putRegion(DEFAULT_FLOOD_SCOPE_NAME, 0);  // auto-create the default scope region
        if (r) { r->flags = 0; }   // Allow-flood
      }
      if (r) {
        region_map.setDefaultRegion(r);
        region_map.getTransportKeysFor(*r, &default_scope, 1);
      }
#endif
    }
  }

  radio_driver.setParams(_prefs.freq, _prefs.bw, _prefs.sf, _prefs.cr);
  radio_driver.setTxPower(_prefs.tx_power_dbm);
  radio_driver.setRxBoostedGainMode(_prefs.rx_boosted_gain);

  board.attachDynamicPrefs(_prefs.getCustom());

  updateAdvertTimer();
  updateFloodAdvertTimer();
#if ROOM_RPT_ID_ACTIVE
  updateRptAdvertTimers();
#endif

  board.setAdcMultiplier(_prefs.adc_multiplier);

#if ENV_INCLUDE_GPS == 1
  applyGpsPrefs();
#endif
}

void MyMesh::sendFloodScoped(const TransportKey& scope, mesh::Packet* pkt, uint32_t delay_millis, uint8_t path_hash_size) {
  if (scope.isNull()) {
    sendFlood(pkt, delay_millis, path_hash_size);
  } else {
    uint16_t codes[2];
    codes[0] = scope.calcTransportCode(pkt);
    codes[1] = 0;  // REVISIT: set to 'home' Region, for sender/return region?
    sendFlood(pkt, codes, delay_millis, path_hash_size);
  }
}

void MyMesh::sendFloodReply(mesh::Packet* packet, unsigned long delay_millis, uint8_t path_hash_size) {
  TransportKey req_scope;
  bool is_wildcard = recv_pkt_region != NULL && recv_pkt_region->isWildcard();
  bool req_scope_known = recv_pkt_region != NULL && !is_wildcard
                      && region_map.getTransportKeysFor(*recv_pkt_region, &req_scope, 1) > 0;

  switch (mesh::chooseReplyScope(req_scope_known, is_wildcard, !default_scope.isNull())) {
    case mesh::REPLY_SCOPE_REQUEST:
      sendFloodScoped(req_scope, packet, delay_millis, path_hash_size);   // reply with same scope as request
      break;
    case mesh::REPLY_SCOPE_DEFAULT:
      // requester's scope is unknown: DIRECT request (no transport codes), or code matched no Region.
      // un-scoped would be dropped at hop 0 by repeaters running flood.max.unscoped=0
      sendFloodScoped(default_scope, packet, delay_millis, path_hash_size);
      break;
    case mesh::REPLY_SCOPE_NONE:
      sendFlood(packet, delay_millis, path_hash_size);   // send un-scoped
      break;
  }
}

void MyMesh::applyTempRadioParams(float freq, float bw, uint8_t sf, uint8_t cr, int timeout_mins) {
  set_radio_at = futureMillis(2000); // give CLI reply some time to be sent back, before applying temp radio params
  pending_freq = freq;
  pending_bw = bw;
  pending_sf = sf;
  pending_cr = cr;

  revert_radio_at = futureMillis(2000 + timeout_mins * 60 * 1000); // schedule when to revert radio params
}

bool MyMesh::formatFileSystem() {
#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  return InternalFS.format();
#elif defined(RP2040_PLATFORM)
  return LittleFS.format();
#elif defined(ESP32)
  return SPIFFS.format();
#else
#error "need to implement file system erase"
  return false;
#endif
}

void MyMesh::sendSelfAdvertisement(int delay_millis, bool flood) {
  mesh::Packet *pkt = createSelfAdvert();
  if (pkt) {
    if (flood) {
      sendFloodScoped(default_scope, pkt, delay_millis, _prefs.path_hash_mode + 1);
    } else {
      sendZeroHop(pkt, delay_millis);
    }
  } else {
    MESH_DEBUG_PRINTLN("ERROR: unable to create advertisement packet!");
  }
#if ROOM_RPT_ID_ACTIVE
  sendRepeaterAdvert(flood, (uint32_t)delay_millis + RPT_ADVERT_GAP_MILLIS);
#endif
}

void MyMesh::updateAdvertTimer() {
  if (_prefs.advert_interval > 0) { // schedule local advert timer
    next_local_advert = futureMillis((uint32_t)_prefs.advert_interval * 2 * 60 * 1000);
  } else {
    next_local_advert = 0; // stop the timer
  }
}
void MyMesh::updateFloodAdvertTimer() {
  if (_prefs.flood_advert_interval > 0) { // schedule flood advert timer
    next_flood_advert = futureMillis(((uint32_t)_prefs.flood_advert_interval) * 60 * 60 * 1000);
  } else {
    next_flood_advert = 0; // stop the timer
  }
}

void MyMesh::dumpLogFile() {
#if defined(RP2040_PLATFORM)
  File f = _fs->open(PACKET_LOG_FILE, "r");
#else
  File f = _fs->open(PACKET_LOG_FILE);
#endif
  if (f) {
    while (f.available()) {
      int c = f.read();
      if (c < 0) break;
      Serial.print((char)c);
    }
    f.close();
  }
}

void MyMesh::setTxPower(int8_t power_dbm) {
  radio_driver.setTxPower(power_dbm);
}

bool MyMesh::setRxBoostedGain(bool enable) {
  return radio_driver.setRxBoostedGainMode(enable);
}

void MyMesh::saveIdentity(const mesh::LocalIdentity &new_id) {
#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  IdentityStore store(*_fs, "");
#elif defined(ESP32)
  IdentityStore store(*_fs, "/identity");
#elif defined(RP2040_PLATFORM)
  IdentityStore store(*_fs, "/identity");
#else
#error "need to define saveIdentity()"
#endif
  store.save("_main", new_id);
}

void MyMesh::startRegionsLoad() {
  temp_map.resetFrom(region_map);   // rebuild regions in a temp instance
  memset(load_stack, 0, sizeof(load_stack));
  load_stack[0] = &temp_map.getWildcard();
  region_load_active = true;
}

bool MyMesh::saveRegions() {
  return region_map.save(_fs);
}

void MyMesh::onDefaultRegionChanged(const RegionEntry* r) {
  if (r) {
    region_map.getTransportKeysFor(*r, &default_scope, 1);
  } else {
    memset(default_scope.key, 0, sizeof(default_scope.key));
  }
}

void MyMesh::clearStats() {
  radio_driver.resetStats();
  resetStats();
  ((SimpleMeshTables *)getTables())->resetStats();
}

void MyMesh::formatStatsReply(char *reply) {
  StatsFormatHelper::formatCoreStats(reply, board, *_ms, _err_flags, _mgr);
}

void MyMesh::formatRadioStatsReply(char *reply) {
  StatsFormatHelper::formatRadioStats(reply, _radio, radio_driver, getTotalAirTime(), getReceiveAirTime());
}

void MyMesh::formatPacketStatsReply(char *reply) {
  StatsFormatHelper::formatPacketStats(reply, radio_driver, getNumSentFlood(), getNumSentDirect(), 
                                       getNumRecvFlood(), getNumRecvDirect());
}

void MyMesh::handleCommand(uint32_t sender_timestamp, char *command, char *reply) {
  if (region_load_active) {
    if (StrHelper::isBlank(command)) {  // empty/blank line, signal to terminate 'load' operation
      region_map = temp_map;  // copy over the temp instance as new current map
      region_load_active = false;

      sprintf(reply, "OK - loaded %d regions", region_map.getCount());
    } else {
      char *np = command;
      while (*np == ' ') np++;   // skip indent
      int indent = np - command;

      char *ep = np;
      while (RegionMap::is_name_char(*ep)) ep++;
      if (*ep) { *ep++ = 0; }  // set null terminator for end of name

      while (*ep && *ep != 'F') ep++;  // look for (optional) flags

      if (indent > 0 && indent < 8 && strlen(np) > 0) {
        auto parent = load_stack[indent - 1];
        if (parent) {
          auto old = region_map.findByName(np);
          auto nw = temp_map.putRegion(np, parent->id, old ? old->id : 0);  // carry-over the current ID (if name already exists)
          if (nw) {
            nw->flags = old ? old->flags : (*ep == 'F' ? 0 : REGION_DENY_FLOOD);   // carry-over flags from curr

            load_stack[indent] = nw;  // keep pointers to parent regions, to resolve parent_id's
          }
        }
      }
      reply[0] = 0;
    }
    return;
  }

  while (*command == ' ')
    command++; // skip leading spaces

  if (strlen(command) > 4 && command[2] == '|') { // optional prefix (for companion radio CLI)
    memcpy(reply, command, 3);                    // reflect the prefix back
    reply += 3;
    command += 3;
  }

  // handle ACL related commands
  if (memcmp(command, "setperm ", 8) == 0) {   // format:  setperm {pubkey-hex} {permissions-int8}
    char* hex = &command[8];
    char* sp = strchr(hex, ' ');   // look for separator char
    if (sp == NULL) {
      strcpy(reply, "Err - bad params");
    } else {
      *sp++ = 0;   // replace space with null terminator

      uint8_t pubkey[PUB_KEY_SIZE];
      int hex_len = min(sp - hex, PUB_KEY_SIZE*2);
      if (mesh::Utils::fromHex(pubkey, hex_len / 2, hex)) {
        uint8_t perms = atoi(sp);
        if (acl.applyPermissions(self_id, pubkey, hex_len / 2, perms)) {
#if ROOM_MEMBERS_ACTIVE
          if (hex_len / 2 == PUB_KEY_SIZE) {   // keep the register in step, so the role survives a reboot
            MemberRecord* m = _members.getOrCreate(pubkey, getRTCClock()->getCurrentTime());
            if (m) {
              m->role = perms & PERM_ACL_ROLE_MASK;
              if (m->role) m->flags |= MF_EXPLICIT; else m->flags &= ~MF_EXPLICIT;
              _members.save();
            }
          }
#endif
          dirty_contacts_expiry = futureMillis(LAZY_CONTACTS_WRITE_DELAY);   // trigger acl.save()
          strcpy(reply, "OK");
        } else {
          strcpy(reply, "Err - invalid params");
        }
      } else {
        strcpy(reply, "Err - bad pubkey");
      }
    }
  } else if (sender_timestamp == 0 && strcmp(command, "get acl") == 0) {
    Serial.println("ACL:");
    for (int i = 0; i < acl.getNumClients(); i++) {
      auto c = acl.getClientByIdx(i);
      if (c->permissions == 0) continue;  // skip deleted (or guest) entries

      Serial.printf("%02X ", c->permissions);
      mesh::Utils::printHex(Serial, c->id.pub_key, PUB_KEY_SIZE);
      Serial.printf("\n");
    }
    reply[0] = 0;
#if ROOM_MEMBERS_ACTIVE
  } else if (handleMemberCommand(command, reply)) {
    // custom.2 commands (member.* / export / room.clock.reset)
#endif
#if ROOM_SYNC_ACTIVE
  } else if (handleSyncCommand(command, reply)) {
    // custom.7: room.store.max / room.hist.* / room.sync / room.traffic / config.backup / rpt.*advert.interval
#endif
#if ROOM_PERSIST_ACTIVE
  } else if (handleStoreCommand(command, reply)) {
    // custom.1 store commands (room.store / room.show / room.dump / room.clear / room.format)
#endif
  } else if (strncmp(command, "room.post", 9) == 0) {
    char* msg = command + 9;
    while (*msg == ' ') msg++;
    if (*msg == 0) {
      snprintf(reply, MAX_POST_TEXT_LEN, "ERR empty message");
    } else {
      addSystemPost(msg);
      snprintf(reply, MAX_POST_TEXT_LEN, "OK");
    }
#if ROOM_NET_CONFIG_ACTIVE
  } else if (handleNetCommand(command, reply)) {
    // custom.4a: eth.ip / eth.dhcp / eth.config / ntp.*
#endif
#if ROOM_BATT_WARN_ACTIVE
  } else if (handleBattCommand(command, reply)) {
    // custom.3: room.batt
#endif
  } else if (handleLoginLogCommand(command, reply)) {
    // custom.6c: room.logins
#if ROOM_REPEATER_ACTIVE
  } else if (handleRepeatCommand(command, reply)) {
    // custom.3: set repeat on|off, room.repeat
#else
  } else if (memcmp(command, "set repeat on", 13) == 0) {
    strcpy(reply, "ERR - repeat now deprecated");
#endif
  } else{
    _cli.handleCommand(sender_timestamp, command, reply);  // common CLI commands
  }
}

bool MyMesh::saveFilter(ClientInfo* client) {
#if ROOM_MEMBERS_ACTIVE
  // custom: also persist participants an admin explicitly authorised (setperm / member.*)
  if (s_self && s_self->isExplicitMember(client)) return true;
#endif
  return client->isAdmin();    // only save Admins
}


#if ROOM_BATT_WARN_ACTIVE
// Single-cell Li-ion/LiPo, light load. 3.30 V counts as empty (0 %), 4.20 V as full.
static const uint16_t BATT_CURVE_MV[]  = { 3300, 3400, 3500, 3600, 3650, 3700, 3750, 3800, 3900, 4000, 4100, 4200 };
static const uint8_t  BATT_CURVE_PCT[] = {    0,    3,    8,   15,   25,   35,   45,   52,   65,   78,   90,  100 };
#define BATT_CURVE_N  (sizeof(BATT_CURVE_MV) / sizeof(BATT_CURVE_MV[0]))
#define BATT_FILE  "/room/batt"
#define BATT_CHECK_MILLIS   60000UL    // one reading per minute
#define BATT_CONFIRM        3          // 3 smoothed readings in a row below the threshold
#define BATT_MIN_VALID_MV   2500       // below: no battery connected / bad reading, ignored
#define BATT_MAX_VALID_MV   4500

uint8_t MyMesh::battPercent(uint16_t mv) {
  if (mv <= BATT_CURVE_MV[0]) return 0;
  if (mv >= BATT_CURVE_MV[BATT_CURVE_N - 1]) return 100;
  for (size_t i = 1; i < BATT_CURVE_N; i++) {
    if (mv < BATT_CURVE_MV[i]) {   // linear between the two curve points
      uint32_t span_mv = BATT_CURVE_MV[i] - BATT_CURVE_MV[i - 1];
      uint32_t span_pct = BATT_CURVE_PCT[i] - BATT_CURVE_PCT[i - 1];
      return BATT_CURVE_PCT[i - 1] + (uint8_t)(((uint32_t)(mv - BATT_CURVE_MV[i - 1]) * span_pct) / span_mv);
    }
  }
  return 100;
}

void MyMesh::loadBattState() {
  uint8_t buf[4];
  if (_post_store.readFile(BATT_FILE, buf, sizeof(buf)) == 4 && buf[0] == 'B' && buf[1] == 1) {
    _batt_warn_on = buf[2] != 0;
    _batt_warned = buf[3] <= 2 ? buf[3] : 0;
  }
}

void MyMesh::saveBattState() {
  uint8_t buf[4] = { 'B', 1, (uint8_t)(_batt_warn_on ? 1 : 0), _batt_warned };
  _post_store.writeFileAtomic(BATT_FILE, buf, sizeof(buf));
}

void MyMesh::checkBattery() {
  if (!millisHasNowPassed(_next_batt_check)) return;
  _next_batt_check = futureMillis(BATT_CHECK_MILLIS);
  if (_post_store.getState() != PostStore::ST_OK) return;

  uint16_t mv = board.getBattMilliVolts();
  if (mv < BATT_MIN_VALID_MV || mv > BATT_MAX_VALID_MV) return;
  _batt_avg_mv = _batt_avg_mv ? (uint16_t)(((uint32_t)_batt_avg_mv * 3 + mv) / 4) : mv;   // smooth out TX dips
  uint8_t pct = battPercent(_batt_avg_mv);

  // re-arm after charging (hysteresis: 10 points above the threshold)
  uint8_t old = _batt_warned;
  if (pct >= 60) _batt_warned = 0;
  else if (pct >= 40 && _batt_warned > 1) _batt_warned = 1;
  if (_batt_warned != old) saveBattState();

  uint8_t target = pct < 30 ? 2 : pct < 50 ? 1 : 0;
  if (target <= _batt_warned) { _batt_low_count = 0; return; }
  if (++_batt_low_count < BATT_CONFIRM) return;
  _batt_low_count = 0;

  _batt_warned = target;   // a drop straight below 30 % sends only the 30 % warning
  saveBattState();
  if (!_batt_warn_on) return;
  char msg[MAX_POST_TEXT_LEN + 1];
  snprintf(msg, sizeof(msg), "Akkuwarnung: Akku des Roomservers unter %d %% (%u.%02u V, ca. %d %%). Bitte bald laden.",
           target == 2 ? 30 : 50, _batt_avg_mv / 1000, (_batt_avg_mv % 1000) / 10, pct);
  addSystemPost(msg);
}

// room.batt | room.batt warn on|off | room.batt test
bool MyMesh::handleBattCommand(char* command, char* reply) {
  if (strncmp(command, "room.batt", 9) != 0) return false;
  const char* arg = command + 9;
  while (*arg == ' ') arg++;
  uint16_t mv = board.getBattMilliVolts();
  const char* wname = _batt_warned == 2 ? "30" : _batt_warned == 1 ? "50" : "none";
  if (*arg == 0) {
    char avg[40];
    if (_batt_avg_mv) {
      snprintf(avg, sizeof(avg), "%u.%02uV ~%d%%", _batt_avg_mv / 1000, (_batt_avg_mv % 1000) / 10, battPercent(_batt_avg_mv));
    } else {
      strcpy(avg, "n/a (first check 2 min after boot)");
    }
    snprintf(reply, MAX_POST_TEXT_LEN, "batt=%u.%02uV ~%d%% avg=%s warned=%s warn=%s",
      mv / 1000, (mv % 1000) / 10, battPercent(mv), avg, wname, _batt_warn_on ? "on" : "off");
  } else if (strcmp(arg, "warn on") == 0 || strcmp(arg, "warn off") == 0) {
    _batt_warn_on = arg[6] == 'n';
    saveBattState();
    sprintf(reply, "OK - battery warning %s", _batt_warn_on ? "on" : "off");
  } else if (strcmp(arg, "test") == 0) {
    char msg[MAX_POST_TEXT_LEN + 1];
    snprintf(msg, sizeof(msg), "Test der Akkuwarnung: Akku des Roomservers %u.%02u V, ca. %d %%.",
             mv / 1000, (mv % 1000) / 10, battPercent(mv));
    addSystemPost(msg);
    strcpy(reply, "OK - test warning posted");
  } else {
    strcpy(reply, "ERR: room.batt [warn on|off|test]");
  }
  return true;
}
#endif


#if ROOM_NET_CONFIG_ACTIVE
#define NET_FILE  "/room/net"

void MyMesh::setNetConfig(EthNetConfig* cfg) {
  _netcfg = cfg;
  ethNetConfigDefaults(cfg);
  if (_post_store.getState() != PostStore::ST_OK) return;
  EthNetConfig tmp;
  uint8_t buf[sizeof(EthNetConfig) + 4];
  int n = _post_store.readFile(NET_FILE, buf, sizeof(buf));
  if (n != (int)sizeof(EthNetConfig) + 4) return;
  uint32_t crc;
  memcpy(&crc, &buf[sizeof(EthNetConfig)], 4);
  if (crc != PostStore::crc32(buf, sizeof(EthNetConfig))) return;
  memcpy(&tmp, buf, sizeof(tmp));
  if (tmp.version != ETH_NETCFG_VERSION) return;
  tmp.ntp_host[ETH_NTP_HOST_LEN - 1] = 0;
  if (tmp.mode == ETH_MODE_STATIC && ethValidateStatic(tmp.ip, tmp.mask, tmp.gw, tmp.dns) != NULL) tmp.mode = ETH_MODE_DHCP;
  if (!ethNtpHostValid(tmp.ntp_host)) strcpy(tmp.ntp_host, "pool.ntp.org");
  *cfg = tmp;
}

bool MyMesh::saveNetConfig() {
  if (_netcfg == NULL || _post_store.getState() != PostStore::ST_OK) return false;
  uint8_t buf[sizeof(EthNetConfig) + 4];
  memcpy(buf, _netcfg, sizeof(EthNetConfig));
  uint32_t crc = PostStore::crc32(buf, sizeof(EthNetConfig));
  memcpy(&buf[sizeof(EthNetConfig)], &crc, 4);
  return _post_store.writeFileAtomic(NET_FILE, buf, sizeof(buf));
}

void MyMesh::applyNetworkTime(uint32_t epoch) {
  if (epoch < 1735689600UL) return;   // before 2025-01-01: implausible
  uint32_t now_ts = getRTCClock()->getCurrentTime();
  _clock_ntp_seen = true;
  if (epoch > now_ts + 2) {
    getRTCClock()->setCurrentTime(epoch);
    _post_store.saveClock(epoch);
    _clock_ntp_delta = (int32_t)(epoch - now_ts);
  } else if (now_ts > epoch + 2) {
    // never move the clock back: new posts must stay newer than everything clients have synced
    _clock_ntp_delta = -(int32_t)(now_ts - epoch);
  } else {
    _clock_ntp_delta = 0;
  }
}

// eth.ip <ip> <mask> <gateway> [dns] | eth.dhcp | eth.config | ntp.set <host|ip> | ntp.on | ntp.off
bool MyMesh::handleNetCommand(char* command, char* reply) {
  if (strncmp(command, "eth.", 4) != 0 && strncmp(command, "ntp.", 4) != 0) return false;
  if (_netcfg == NULL) { strcpy(reply, "ERR - network config not available"); return true; }
  if (strncmp(command, "eth.ip ", 7) == 0) {
    uint8_t ip[4], mask[4], gw[4], dns[4];
    const char* p = ethParseIp(command + 7, ip);
    if (p) { while (*p == ' ') p++; p = ethParseIp(p, mask); }
    if (p) { while (*p == ' ') p++; p = ethParseIp(p, gw); }
    if (!p) { strcpy(reply, "ERR - usage: eth.ip <ip> <mask> <gateway> [dns]"); return true; }
    while (*p == ' ') p++;
    if (*p) {
      p = ethParseIp(p, dns);
      if (!p || *p) { strcpy(reply, "ERR - bad dns"); return true; }
    } else {
      memcpy(dns, gw, 4);
    }
    const char* err = ethValidateStatic(ip, mask, gw, dns);
    if (err) { sprintf(reply, "ERR - %s", err); return true; }
    _netcfg->mode = ETH_MODE_STATIC;
    memcpy(_netcfg->ip, ip, 4); memcpy(_netcfg->mask, mask, 4); memcpy(_netcfg->gw, gw, 4); memcpy(_netcfg->dns, dns, 4);
    char a[16];
    ethFmtIp(a, ip);
    if (saveNetConfig()) sprintf(reply, "OK - static IP %s saved, active after reboot (undo: eth.dhcp)", a);
    else strcpy(reply, "ERR - could not save");
    return true;
  }
  if (strcmp(command, "eth.dhcp") == 0) {
    _netcfg->mode = ETH_MODE_DHCP;
    strcpy(reply, saveNetConfig() ? "OK - DHCP saved, active after reboot" : "ERR - could not save");
    return true;
  }
  if (strcmp(command, "eth.config") == 0) {
    if (_netcfg->mode == ETH_MODE_STATIC) {
      char a[16], b[16], g[16], d[16];
      ethFmtIp(a, _netcfg->ip); ethFmtIp(b, _netcfg->mask); ethFmtIp(g, _netcfg->gw); ethFmtIp(d, _netcfg->dns);
      snprintf(reply, MAX_POST_TEXT_LEN, "saved: static %s mask=%s gw=%s dns=%s ntp=%s %s", a, b, g, d,
               _netcfg->ntp_on ? "on" : "off", _netcfg->ntp_host);
    } else {
      snprintf(reply, MAX_POST_TEXT_LEN, "saved: dhcp ntp=%s %s", _netcfg->ntp_on ? "on" : "off", _netcfg->ntp_host);
    }
    return true;
  }
  if (strncmp(command, "ntp.set ", 8) == 0) {
    const char* h = command + 8;
    while (*h == ' ') h++;
    if (!ethNtpHostValid(h)) { strcpy(reply, "ERR - bad host name"); return true; }
    strcpy(_netcfg->ntp_host, h);
    strcpy(reply, saveNetConfig() ? "OK - NTP host saved (ntp.sync to test)" : "ERR - could not save");
    return true;
  }
  if (strcmp(command, "ntp.on") == 0 || strcmp(command, "ntp.off") == 0) {
    _netcfg->ntp_on = command[5] == 'n';
    strcpy(reply, saveNetConfig() ? (_netcfg->ntp_on ? "OK - NTP on" : "OK - NTP off") : "ERR - could not save");
    return true;
  }
  return false;   // eth.status / ntp.sync / ntp.status are answered by the Ethernet layer
}
#endif


// custom.4b: status as one JSON object (names are escaped, numbers only otherwise)
void MyMesh::writeStatusJson(Print& out) {
  char b[320], name[100];
  webEscape(name, sizeof(name), _prefs.node_name, 'j');
  uint16_t mv = board.getBattMilliVolts();
  int pct = -1;
#if ROOM_BATT_WARN_ACTIVE
  pct = battPercent(mv);
#endif
  snprintf(b, sizeof(b), "{\"name\":\"%s\",\"ver\":\"%s\",\"build\":\"%s\",\"uptime\":%lu,\"clock\":%lu,",
    name, FIRMWARE_VERSION, FIRMWARE_BUILD_DATE, (unsigned long)(uptime_millis / 1000), (unsigned long)getRTCClock()->getCurrentTime());
  out.print(b);
  snprintf(b, sizeof(b), "\"batt_mv\":%u,\"batt_pct\":%d,\"freq_khz\":%lu,\"bw_hz\":%lu,\"sf\":%u,\"cr\":%u,\"tx\":%d,",
    mv, pct, (unsigned long)(_prefs.freq * 1000.0f + 0.5f), (unsigned long)(_prefs.bw * 1000.0f + 0.5f), _prefs.sf, _prefs.cr, _prefs.tx_power_dbm);
  out.print(b);
  snprintf(b, sizeof(b), "\"noise\":%d,\"rssi\":%d,\"snr_x4\":%d,\"recv\":%lu,\"sent\":%lu,\"airtime\":%lu,\"queue\":%d,",
    (int)_radio->getNoiseFloor(), (int)radio_driver.getLastRSSI(), (int)(radio_driver.getLastSNR() * 4),
    (unsigned long)radio_driver.getPacketsRecv(), (unsigned long)radio_driver.getPacketsSent(),
    (unsigned long)(getTotalAirTime() / 1000), _mgr->getOutboundTotal());
  out.print(b);
  int clients = 0;
  for (int i = 0; i < acl.getNumClients(); i++) if (acl.getClientByIdx(i)->last_activity) clients++;
  int used = 0;
  for (int k = 0; k < MAX_UNSYNCED_POSTS; k++) if (posts[k].post_timestamp) used++;
  snprintf(b, sizeof(b), "\"clients\":%d,\"posts\":%d,\"posts_max\":%d,\"posted\":%u,\"pushes\":%u,",
#if ROOM_SYNC_ACTIVE
    clients, used, _sync.store_max, _num_posted, _num_post_pushes);
#else
    clients, used, MAX_UNSYNCED_POSTS, _num_posted, _num_post_pushes);
#endif
  out.print(b);
#if ROOM_SYNC_ACTIVE
  // custom.7: sync settings and statistics, traffic per identity (air = estimated airtime in ms)
  airRefill(&_hist_air, _ms->getMillis());
  snprintf(b, sizeof(b), "\"sync\":{\"store_max\":%u,\"hist_first\":%u,\"hist_relogin\":%u,\"hist_path\":\"%s\",\"hist_sent\":%lu,"
    "\"hist_acked\":%lu,\"hist_retries\":%lu,\"hist_skipped\":%lu,\"hist_giveup\":%lu,\"discover\":%lu,\"live_sent\":%lu,"
    "\"live_retries\":%lu,\"late_acks\":%lu,\"budget_waits\":%lu,\"hist_budget_ms\":%lu},",
    _sync.store_max, _sync.hist_first, _sync.hist_relogin, _sync.hist_path == HIST_PATH_FLOOD ? "flood" : "direct",
    (unsigned long)_sstats.hist_sent, (unsigned long)_sstats.hist_acked, (unsigned long)_sstats.hist_retries,
    (unsigned long)_sstats.hist_skipped, (unsigned long)_sstats.hist_giveup, (unsigned long)_sstats.discover,
    (unsigned long)_sstats.live_sent, (unsigned long)_sstats.live_retries, (unsigned long)_sstats.late_acks,
    (unsigned long)_sstats.budget_waits, (unsigned long)_hist_air.tokens_ms);
  out.print(b);
  {
    static const char* const TR_NAMES[TR_NUM] = { "room", "hist", "rpt", "fwd" };
    out.print("\"traffic\":{");
    for (int i = 0; i < TR_NUM; i++) {
      const TrafficStats& t = _traffic[i];
      snprintf(b, sizeof(b), "%s\"%s\":{\"direct\":%lu,\"flood\":%lu,\"fail\":%lu,\"air_ms\":%lu}", i ? "," : "", TR_NAMES[i],
        (unsigned long)t.direct, (unsigned long)t.flood, (unsigned long)t.fail, (unsigned long)t.air_ms);
      out.print(b);
    }
    out.print("},");
  }
#endif
#if ROOM_PERSIST_ACTIVE
  uint32_t fs_used = 0, fs_total = 0;
  _post_store.getUsage(&fs_used, &fs_total);
  snprintf(b, sizeof(b), "\"store\":\"%s\",\"fs_used\":%lu,\"fs_total\":%lu,\"wms\":%u,",
    _post_store.getStateName(), (unsigned long)fs_used, (unsigned long)fs_total, (unsigned)_post_store.getStats().last_write_ms);
  out.print(b);
#endif
#if ROOM_MEMBERS_ACTIVE
  snprintf(b, sizeof(b), "\"members\":%d,", _members.count());
  out.print(b);
#endif
#if ROOM_REPEATER_ACTIVE
  int nb = 0;
  for (int i = 0; i < ROOM_MAX_NEIGHBOURS; i++) if (_neighbours[i].heard_timestamp > 0) nb++;
  snprintf(b, sizeof(b), "\"repeat\":%s,\"loop\":%u,\"fwd\":%lu,\"drop_hops\":%lu,\"drop_region\":%lu,\"drop_loop\":%lu,\"neighbours\":%d,",
    _prefs.disable_fwd ? "false" : "true", _prefs.loop_detect, (unsigned long)_rstats.allowed, (unsigned long)_rstats.drop_hops,
    (unsigned long)_rstats.drop_region, (unsigned long)_rstats.drop_loop, nb);
  out.print(b);
#endif
#if ROOM_BATT_WARN_ACTIVE
  snprintf(b, sizeof(b), "\"batt_warn\":%s,\"batt_warned\":%u,", _batt_warn_on ? "true" : "false", _batt_warned);
  out.print(b);
#endif
#if ROOM_RPT_ID_ACTIVE
  if (_rpt_ok) {
    char nm[32], key[2 * PUB_KEY_SIZE + 1];
    repeaterName(nm);
    webEscape(name, sizeof(name), nm, 'j');
    mesh::Utils::toHex(key, _rpt_id.pub_key, PUB_KEY_SIZE);
    snprintf(b, sizeof(b), "\"rpt_name\":\"%s\",\"rpt_key\":\"%s\",", name, key);
    out.print(b);
  }
#endif
#if ROOM_PERSIST_ACTIVE
  snprintf(b, sizeof(b), "\"clock_admin_fwd\":%lu,\"clock_ntp_delta\":%ld}", (unsigned long)_clock_fwd_secs,
    _clock_ntp_seen ? (long)_clock_ntp_delta : 0L);
#else
  strcpy(b, "\"clock_admin_fwd\":0,\"clock_ntp_delta\":0}");   // custom.7: fixes the build without ROOM_PERSIST_POSTS
#endif
  out.print(b);
}

void MyMesh::loop() {
  mesh::Mesh::loop();

#if ROOM_SYNC_ACTIVE
  // custom.7: like upstream (round robin, one post per client, wait for the ACK), plus: posts that were
  // stored before the client's session started are 'history' and only go out through historyReady()
  if (millisHasNowPassed(next_push) && acl.getNumClients() > 0) {
    // check for ACK timeouts
    for (int i = 0; i < acl.getNumClients(); i++) {
      auto c = acl.getClientByIdx(i);
      if (c->extra.room.pending_ack && millisHasNowPassed(c->extra.room.ack_timeout)) {
        rememberLateAck(c);   // a late ACK is still recognised (not forwarded, post counted as delivered)
        c->extra.room.pending_ack = 0;
        if (c->extra.room.sync_flags & RS_PUSH_HIST) {
          c->extra.room.sync_flags &= ~RS_PUSH_HIST;
          if (_hist_busy == i) _hist_busy = -1;
          if (c->extra.room.hist_tries >= HIST_MAX_TRIES) {   // this history post failed twice: pause
            c->extra.room.hist_tries = 0;
            c->extra.room.hist_fails++;
            c->extra.room.hist_pause = futureMillis(HIST_FAIL_PAUSE_MILLIS);
            if (c->extra.room.hist_fails >= HIST_MAX_FAILS) giveUpHistory(c);
          }
        } else {
          c->extra.room.push_failures++;
        }
        MESH_DEBUG_PRINTLN("pending ACK timed out: push_failures: %d", (uint32_t)c->extra.room.push_failures);
      }
    }
    if (next_client_idx >= acl.getNumClients()) next_client_idx = 0;
    // check next Round-Robin client, and sync next new post
    int ci = next_client_idx;
    auto client = acl.getClientByIdx(ci);
    bool did_push = false;
    if (client->extra.room.pending_ack == 0 && client->last_activity != 0 &&
        client->extra.room.push_failures < 3) { // not already waiting for ACK, AND not evicted, AND retries not max
      if (!(client->extra.room.sync_flags & RS_SESSION)) {
        beginSyncSession(client, 0, false);   // first activity after a reboot: same limits as a re-login
      }
      uint32_t now = getRTCClock()->getCurrentTime();
      for (int k = 0, idx = next_post_idx; k < MAX_UNSYNCED_POSTS; k++) {
        auto p = &posts[idx];
        if (now >= p->post_timestamp + POST_SYNC_DELAY_SECS &&
            p->post_timestamp > client->extra.room.sync_since // is new post for this Client?
            && !p->author.matches(client->id)) {   // don't push posts to the author
          if (p->post_timestamp > client->extra.room.hist_until) {   // live post: as before
            pushPostToClient(client, *p);
            did_push = true;
          } else if (historyReady(client, ci)) {                     // history: only within the limits
            _hist_busy = ci;
            pushPostToClient(client, *p, true);
            did_push = true;
          }
          break;   // posts go out in order: nothing newer before this one
        }
        idx = (idx + 1) % MAX_UNSYNCED_POSTS; // wrap to start of cyclic queue
      }
    }
    next_client_idx = (next_client_idx + 1) % acl.getNumClients(); // round robin polling for each client

    if (did_push) {
      next_push = futureMillis(SYNC_PUSH_INTERVAL);
    } else {
      next_push = futureMillis(SYNC_PUSH_INTERVAL / 8);
    }
  }
#else
  if (millisHasNowPassed(next_push) && acl.getNumClients() > 0) {
    // check for ACK timeouts
    for (int i = 0; i < acl.getNumClients(); i++) {
      auto c = acl.getClientByIdx(i);
      if (c->extra.room.pending_ack && millisHasNowPassed(c->extra.room.ack_timeout)) {
        c->extra.room.push_failures++;
        c->extra.room.pending_ack = 0; // reset  (TODO: keep prev expected_ack's in a list, incase they arrive LATER, after we retry)
        MESH_DEBUG_PRINTLN("pending ACK timed out: push_failures: %d", (uint32_t)c->extra.room.push_failures);
      }
    }
    // check next Round-Robin client, and sync next new post
    auto client = acl.getClientByIdx(next_client_idx);
    bool did_push = false;
    if (client->extra.room.pending_ack == 0 && client->last_activity != 0 &&
        client->extra.room.push_failures < 3) { // not already waiting for ACK, AND not evicted, AND retries not max
      MESH_DEBUG_PRINTLN("loop - checking for client %02X", (uint32_t)client->id.pub_key[0]);
      uint32_t now = getRTCClock()->getCurrentTime();
      for (int k = 0, idx = next_post_idx; k < MAX_UNSYNCED_POSTS; k++) {
        auto p = &posts[idx];
        if (now >= p->post_timestamp + POST_SYNC_DELAY_SECS &&
            p->post_timestamp > client->extra.room.sync_since // is new post for this Client?
            && !p->author.matches(client->id)) {   // don't push posts to the author
          // push this post to Client, then wait for ACK
          pushPostToClient(client, *p);
          did_push = true;
          MESH_DEBUG_PRINTLN("loop - pushed to client %02X: %s", (uint32_t)client->id.pub_key[0], p->text);
          break;
        }
        idx = (idx + 1) % MAX_UNSYNCED_POSTS; // wrap to start of cyclic queue
      }
    } else {
      MESH_DEBUG_PRINTLN("loop - skipping busy (or evicted) client %02X", (uint32_t)client->id.pub_key[0]);
    }
    next_client_idx = (next_client_idx + 1) % acl.getNumClients(); // round robin polling for each client

    if (did_push) {
      next_push = futureMillis(SYNC_PUSH_INTERVAL);
    } else {
      // were no unsynced posts for curr client, so process next client much quicker! (in next loop())
      next_push = futureMillis(SYNC_PUSH_INTERVAL / 8);
    }
  }
#endif

  if (next_flood_advert && millisHasNowPassed(next_flood_advert)) {
    mesh::Packet *pkt = createSelfAdvert();
    uint32_t delay_millis = 0;
    if (pkt) sendFloodScoped(default_scope, pkt, delay_millis, _prefs.path_hash_mode + 1);
#if ROOM_RPT_ID_ACTIVE
    if (_rpt_adv_flood < 0) sendRepeaterAdvert(true, RPT_ADVERT_GAP_MILLIS);   // follows the room
#endif

    updateFloodAdvertTimer(); // schedule next flood advert
    updateAdvertTimer();      // also schedule local advert (so they don't overlap)
  } else if (next_local_advert && millisHasNowPassed(next_local_advert)) {
    mesh::Packet *pkt = createSelfAdvert();
    if (pkt) sendZeroHop(pkt);
#if ROOM_RPT_ID_ACTIVE
    if (_rpt_adv_local < 0) sendRepeaterAdvert(false, RPT_ADVERT_GAP_MILLIS);   // follows the room
#endif

    updateAdvertTimer(); // schedule next local advert
  }
#if ROOM_RPT_ID_ACTIVE
  // custom.7: own advert intervals of the repeater identity
  if (_next_rpt_flood && millisHasNowPassed(_next_rpt_flood)) {
    sendRepeaterAdvert(true, 0);
    updateRptAdvertTimers();   // also the local one, so they don't overlap
  } else if (_next_rpt_local && millisHasNowPassed(_next_rpt_local)) {
    sendRepeaterAdvert(false, 0);
    _next_rpt_local = futureMillis((uint32_t)_rpt_adv_local * 60UL * 1000UL);
  }
#endif

  if (set_radio_at && millisHasNowPassed(set_radio_at)) { // apply pending (temporary) radio params
    set_radio_at = 0;                                     // clear timer
    radio_driver.setParams(pending_freq, pending_bw, pending_sf, pending_cr);
    MESH_DEBUG_PRINTLN("Temp radio params");
  }

  if (revert_radio_at && millisHasNowPassed(revert_radio_at)) { // revert radio params to orig
    revert_radio_at = 0;                                        // clear timer
    radio_driver.setParams(_prefs.freq, _prefs.bw, _prefs.sf, _prefs.cr);
    MESH_DEBUG_PRINTLN("Radio params restored");
  }

#if ROOM_PERSIST_ACTIVE
  persistPendingPosts();
#endif
#if ROOM_BATT_WARN_ACTIVE
  checkBattery();
#endif
#if ROOM_MEMBERS_ACTIVE
  processNotices();
  if (_members.isDirty() && _members.hasStorage() && millisHasNowPassed(_next_member_save)) {
    _members.save();   // statistics are written at most every 15 minutes
    _next_member_save = futureMillis(15UL * 60UL * 1000UL);
  }
#endif

  // is pending dirty contacts write needed?
  if (dirty_contacts_expiry && millisHasNowPassed(dirty_contacts_expiry)) {
    acl.save(_fs, MyMesh::saveFilter);
    dirty_contacts_expiry = 0;
  }

  // TODO: periodically check for OLD/inactive entries in known_clients[], and evict

  // update uptime
  uint32_t now = millis();
  uptime_millis += now - last_millis;
  last_millis = now;
}

#if ROOM_PERSIST_ACTIVE
/* ---------------- custom.1: persistent post ring ---------------- */

#ifndef ROOM_CLOCK_SAVE_MILLIS
  #define ROOM_CLOCK_SAVE_MILLIS   (60UL * 60UL * 1000UL)   // clock checkpoint every hour
#endif
#define CONFIRM_TIMEOUT_MILLIS     60000
#define CONFIRM_CLEAR              1
#define CONFIRM_FORMAT             2

void MyMesh::onRecoverPost(void* ctx, uint32_t seq, uint32_t timestamp, const uint8_t* author, const char* text) {
  MyMesh* self = (MyMesh*)ctx;
#if ROOM_SYNC_ACTIVE
  if (seq < self->_sync.floor_seq) return;   // deleted by reducing room.store.max
#endif
  PostInfo& p = self->posts[seq % MAX_UNSYNCED_POSTS];
  p.author = mesh::Identity(author);
  StrHelper::strncpy(p.text, text, MAX_POST_TEXT_LEN);   // same limit as storePost()
  p.post_timestamp = timestamp;
}

void MyMesh::restorePosts() {
  uint32_t next_seq = 0, max_ts = 0;
#if ROOM_SYNC_ACTIVE
  int n = _post_store.recover(onRecoverPost, this, _sync.store_max, &next_seq, &max_ts);
#else
  int n = _post_store.recover(onRecoverPost, this, MAX_UNSYNCED_POSTS, &next_seq, &max_ts);
#endif
  _next_seq = _persisted_seq = next_seq;
  next_post_idx = next_seq % MAX_UNSYNCED_POSTS;
#if ROOM_SYNC_ACTIVE
  trimToStoreMax();   // posts below floor_seq (store size was reduced) stay deleted
  n = storedPostCount();
#endif

  // Without a battery-backed RTC the clock restarts at a fixed 2024 date after power loss.
  // Posts must keep strictly increasing timestamps, otherwise clients (whose sync_since is in
  // OUR clock) would never receive new posts. So never let the clock start behind the newest
  // stored post or the last clock checkpoint. The clock is only moved forward, never back.
  uint32_t floor_ts = max_ts, ck;
  if (_post_store.loadClock(&ck) && ck > floor_ts) floor_ts = ck;
  if (floor_ts > 0 && getRTCClock()->getCurrentTime() <= floor_ts) {
    getRTCClock()->setCurrentTime(floor_ts + 1);
  }
  if (n > 0) next_push = futureMillis(PUSH_NOTIFY_DELAY_MILLIS);
  _next_clock_save = futureMillis(ROOM_CLOCK_SAVE_MILLIS);
  Serial.printf("room.store: %s, restored %d posts, next_seq=%u\n", _post_store.getStateName(), n, next_seq);
}

void MyMesh::persistPendingPosts() {
  if (_post_store.getState() != PostStore::ST_OK) return;

  if (_persisted_seq != _next_seq) {
    if (_next_seq - _persisted_seq > MAX_UNSYNCED_POSTS) {
      _persisted_seq = _next_seq - MAX_UNSYNCED_POSTS;   // older ones are no longer in RAM
    }
    // normally exactly one pending post (write-through); after room.format up to 256 are
    // re-written, one per loop() pass, to keep the loop responsive
    PostInfo& p = posts[_persisted_seq % MAX_UNSYNCED_POSTS];
    if (p.post_timestamp != 0) {   // skip cleared slots
      _post_store.append(_persisted_seq, p.post_timestamp, p.author.pub_key, p.text);
    }
    _persisted_seq++;
  } else if (millisHasNowPassed(_next_clock_save)) {
    _post_store.saveClock(getRTCClock()->getCurrentTime());
    _next_clock_save = futureMillis(ROOM_CLOCK_SAVE_MILLIS);
  }
}

bool MyMesh::handleStoreCommand(char* command, char* reply) {
  if (strcmp(command, "room.clock") == 0) {
    DateTime dt = DateTime(getRTCClock()->getCurrentTime());
    char ntp[32];
    if (_clock_ntp_seen) snprintf(ntp, sizeof(ntp), "%+lds", (long)_clock_ntp_delta);
    else strcpy(ntp, "none");
    sprintf(reply, "%02d:%02d:%02d %d.%d.%d UTC, last correction: admin login +%lus, ntp %s",
            dt.hour(), dt.minute(), dt.second(), dt.day(), dt.month(), dt.year(), (unsigned long)_clock_fwd_secs, ntp);
    return true;
  }
  if (strcmp(command, "room.store") == 0) {
    int used = 0;
    for (int k = 0; k < MAX_UNSYNCED_POSTS; k++) if (posts[k].post_timestamp) used++;
    uint32_t fs_used, fs_total;
    _post_store.getUsage(&fs_used, &fs_total);
    const PostStore::Stats& st = _post_store.getStats();
    snprintf(reply, 150, "store=%s posts=%d/%d seq=%u pend=%u rec=%u crc=%u stale=%u wr=%u werr=%u wms=%u/%u fs=%u/%uB",
#if ROOM_SYNC_ACTIVE
             _post_store.getStateName(), used, _sync.store_max, _next_seq, _next_seq - _persisted_seq,
#else
             _post_store.getStateName(), used, MAX_UNSYNCED_POSTS, _next_seq, _next_seq - _persisted_seq,
#endif
             st.recovered, st.crc_errors, st.stale, st.writes, st.write_errors, st.last_write_ms, st.max_write_ms,
             fs_used, fs_total);
    return true;
  }
  if (strncmp(command, "room.show", 9) == 0 && (command[9] == 0 || command[9] == ' ')) {
    int n = (command[9] == ' ') ? atoi(&command[10]) : 1;   // 1 = newest
    if (n < 1 || n > MAX_UNSYNCED_POSTS) { strcpy(reply, "ERR: room.show <1..256>, 1 = newest"); return true; }
    int idx = next_post_idx, found = 0;
    for (int k = 0; k < MAX_UNSYNCED_POSTS; k++) {
      idx = (idx + MAX_UNSYNCED_POSTS - 1) % MAX_UNSYNCED_POSTS;
      if (posts[idx].post_timestamp == 0) continue;
      if (++found == n) {
        DateTime dt(posts[idx].post_timestamp);
        const uint8_t* a = posts[idx].author.pub_key;
        snprintf(reply, 150, "%02d.%02d.%d %02d:%02d %02X%02X%02X%02X: %s", dt.day(), dt.month(), dt.year(),
                 dt.hour(), dt.minute(), a[0], a[1], a[2], a[3], posts[idx].text);
        return true;
      }
    }
    sprintf(reply, "ERR: only %d posts", found);
    return true;
  }
  if (strcmp(command, "room.dump") == 0) {   // output goes to the CLI sink (USB or Ethernet)
    if (_cli_out == NULL) { strcpy(reply, "ERR: only via USB or Ethernet CLI"); return true; }
    Print& Serial = *_cli_out;   // shadow: print to the requesting CLI
    int idx = next_post_idx, count = 0;
    for (int k = 0; k < MAX_UNSYNCED_POSTS; k++) {
      PostInfo& p = posts[idx];
      if (p.post_timestamp) {
        DateTime dt(p.post_timestamp);
        Serial.printf("%u;%04d-%02d-%02d %02d:%02d:%02d;", p.post_timestamp, dt.year(), dt.month(), dt.day(),
                      dt.hour(), dt.minute(), dt.second());
        { char hex[PUB_KEY_SIZE * 2 + 1]; mesh::Utils::toHex(hex, p.author.pub_key, PUB_KEY_SIZE); Serial.print(hex); }
        Serial.printf(";%s\n", p.text);
        count++;
      }
      idx = (idx + 1) % MAX_UNSYNCED_POSTS;
    }
    sprintf(reply, "OK - %d posts listed", count);
    return true;
  }

  // destructive commands: two-step with a one-time code
  uint8_t action = 0;
  const char* arg = NULL;
  if (strncmp(command, "room.clear", 10) == 0 && (command[10] == 0 || command[10] == ' ')) {
    action = CONFIRM_CLEAR; arg = &command[10];
  } else if (strncmp(command, "room.format", 11) == 0 && (command[11] == 0 || command[11] == ' ')) {
    action = CONFIRM_FORMAT; arg = &command[11];
  }
  if (action == 0) return false;

  while (*arg == ' ') arg++;
  if (*arg == 0) {
    uint8_t rnd[2];
    getRNG()->random(rnd, 2);
    _confirm_code = 1000 + ((rnd[0] << 8) | rnd[1]) % 9000;
    _confirm_action = action;
    _confirm_expiry = futureMillis(CONFIRM_TIMEOUT_MILLIS);
    if (action == CONFIRM_CLEAR) {
      sprintf(reply, "WARN: deletes ALL stored posts (RAM+flash). Confirm in 60s: room.clear %u", _confirm_code);
    } else {
      sprintf(reply, "WARN: erases post store region 0xD4000-0xED000 (not config/identity). Confirm in 60s: room.format %u", _confirm_code);
    }
    return true;
  }
  bool valid = _confirm_code != 0 && _confirm_action == action && !millisHasNowPassed(_confirm_expiry)
               && (uint32_t)atoi(arg) == _confirm_code;
  _confirm_code = 0;   // single use, also on failure
  if (!valid) { strcpy(reply, "ERR: wrong or expired code, nothing changed"); return true; }

  if (action == CONFIRM_CLEAR) {
    bool ok = _post_store.getState() != PostStore::ST_OK || _post_store.removeAllPosts();
    memset(posts, 0, sizeof(posts));
    _persisted_seq = _next_seq;
    strcpy(reply, ok ? "OK - all posts deleted" : "ERR: RAM cleared, flash delete incomplete");
  } else {
    if (_post_store.formatRegion()) {
      // write the posts still held in RAM back to the fresh store
      _persisted_seq = (_next_seq > MAX_UNSYNCED_POSTS) ? _next_seq - MAX_UNSYNCED_POSTS : 0;
      _post_store.saveClock(getRTCClock()->getCurrentTime());
#if ROOM_MEMBERS_ACTIVE
      _members.attach(&_post_store);
      _members.save();
#endif
      strcpy(reply, "OK - post store formatted, RAM posts are being re-written");
    } else {
      strcpy(reply, "ERR: format failed");
    }
  }
  return true;
}
#endif

#if ROOM_PERSIST_ACTIVE
// generic two-step confirmation for destructive commands.
// Returns true when 'arg' carries the valid one-time code; otherwise fills 'reply' (code issued, or error).
bool MyMesh::checkConfirm(uint8_t action, const char* arg, const char* warn, const char* cmdline, char* reply) {
  while (arg && *arg == ' ') arg++;
  if (arg == NULL || *arg == 0) {
    uint8_t rnd[2];
    getRNG()->random(rnd, 2);
    _confirm_code = 1000 + ((rnd[0] << 8) | rnd[1]) % 9000;
    _confirm_action = action;
    _confirm_expiry = futureMillis(60000);
    snprintf(reply, 150, "WARN: %s. Confirm in 60s: %s %u", warn, cmdline, _confirm_code);
    return false;
  }
  bool valid = _confirm_code != 0 && _confirm_action == action && !millisHasNowPassed(_confirm_expiry)
               && (uint32_t)atoi(arg) == _confirm_code;
  _confirm_code = 0;   // single use
  if (!valid) strcpy(reply, "ERR: wrong or expired code, nothing changed");
  return valid;
}
#endif

// custom.6c: the last logins (also refused ones), to tell radio problems from password/role problems
void MyMesh::noteLogin(const mesh::Packet* pkt, const uint8_t* pub_key, uint8_t result) {
  LoginNote& n = _login_log[_login_log_idx];
  _login_log_idx = (_login_log_idx + 1) % LOGIN_LOG_SIZE;
  memcpy(n.prefix, pub_key, 3);
  n.when = getRTCClock()->getCurrentTime();
  n.result = result;
  n.flood = pkt->isRouteFlood();
  n.hops = pkt->isRouteFlood() ? pkt->getPathHashCount() : 0;
  n.snr_x4 = (int8_t)(pkt->getSNR() * 4);
}

bool MyMesh::handleLoginLogCommand(char* command, char* reply) {
  if (strcmp(command, "room.logins") != 0) return false;
  static const char* names[] = { "ok", "falsches-pw", "gesperrt", "replay", "acl-voll" };
  uint32_t now = getRTCClock()->getCurrentTime();
  int len = 0, shown = 0;
  reply[0] = 0;
  for (int k = 1; k <= LOGIN_LOG_SIZE; k++) {
    LoginNote& n = _login_log[(_login_log_idx + LOGIN_LOG_SIZE - k) % LOGIN_LOG_SIZE];
    if (n.when == 0) break;
    uint32_t mins = now >= n.when ? (now - n.when) / 60 : 0;
    int w = snprintf(&reply[len], MAX_POST_TEXT_LEN - len, "%s%02X%02X%02X %lum %s %s%u snr%d",
      shown ? "\n" : "", n.prefix[0], n.prefix[1], n.prefix[2], (unsigned long)mins,
      n.result < 5 ? names[n.result] : "?", n.flood ? "F" : "D", n.hops, n.snr_x4 / 4);
    if (w <= 0 || len + w >= MAX_POST_TEXT_LEN) break;
    len += w; shown++;
  }
  if (shown == 0) strcpy(reply, "-keine Logins seit Start-");
  return true;
}

#if ROOM_MEMBERS_ACTIVE
/* ---------------- custom.2: participants, own passwords, export ---------------- */

#define CONFIRM_MEMBER_REMOVE   3
#define CONFIRM_CLOCK_RESET     4

MyMesh* MyMesh::s_self = NULL;

static const char* roleName(uint8_t role) {
  switch (role & PERM_ACL_ROLE_MASK) {
    case PERM_ACL_READ_ONLY: return "ro";
    case PERM_ACL_READ_WRITE: return "rw";
    case PERM_ACL_ADMIN: return "admin";
    default: return "guest";
  }
}

static void fmtTime(char* dest, size_t sz, uint32_t t) {
  if (t == 0) { snprintf(dest, sz, "-"); return; }
  DateTime dt(t);
  snprintf(dest, sz, "%04d-%02d-%02d %02d:%02d", dt.year(), dt.month(), dt.day(), dt.hour(), dt.minute());
}

bool MyMesh::isExplicitMember(const ClientInfo* c) {
  MemberRecord* m = _members.find(c->id.pub_key);
  return m && (m->flags & MF_EXPLICIT) && !(m->flags & MF_BLOCKED) && (m->role & PERM_ACL_ROLE_MASK) != 0;
}

bool MyMesh::isBlockedKey(const uint8_t* pub_key) {
  MemberRecord* m = _members.find(pub_key);
  return m && (m->flags & MF_BLOCKED);
}


void MyMesh::touchMember(const uint8_t* pub_key, bool posted) {
  uint32_t now = getRTCClock()->getCurrentTime();
  MemberRecord* m = _members.getOrCreate(pub_key, now);
  if (m == NULL) return;   // register full of configured members: statistics not kept for this one
  m->last_activity = now;
  if (!(m->flags & MF_EXPLICIT)) {   // not admin-configured: mirror the role the member actually has
    ClientInfo* c = acl.getClient(pub_key, PUB_KEY_SIZE);
    if (c) m->role = c->permissions & PERM_ACL_ROLE_MASK;
  }
  if (posted) {
    m->post_count++;
    m->last_post_ts = now;
  }
  _members.markDirty();
}

const char* MyMesh::aliasFor(const uint8_t* pub_key) {
  if (memcmp(pub_key, self_id.pub_key, PUB_KEY_SIZE) == 0) return _prefs.node_name;   // system posts
  MemberRecord* m = _members.find(pub_key);
  return (m && m->alias[0]) ? m->alias : "";
}

// bring the ACL in line with the register entry (role, block)
void MyMesh::applyMemberAccess(MemberRecord* m) {
  uint8_t role = m->role & PERM_ACL_ROLE_MASK;
  if ((m->flags & MF_BLOCKED) || !(m->flags & MF_EXPLICIT) || role == PERM_ACL_GUEST) {
    acl.applyPermissions(self_id, m->pub_key, PUB_KEY_SIZE, PERM_ACL_GUEST);   // drops entry + session
  } else {
    acl.applyPermissions(self_id, m->pub_key, PUB_KEY_SIZE, role);
  }
  dirty_contacts_expiry = futureMillis(LAZY_CONTACTS_WRITE_DELAY);   // trigger acl.save()
}

int MyMesh::countAclAdmins() {
  int n = 0;
  for (int i = 0; i < acl.getNumClients(); i++) if (acl.getClientByIdx(i)->isAdmin()) n++;
  return n;
}

void MyMesh::printMemberLine(Print& out, MemberRecord* m) {
  char line[220], last[20], first[20];
  fmtTime(last, sizeof(last), m->last_activity);
  fmtTime(first, sizeof(first), m->first_seen);
  ClientInfo* c = acl.getClient(m->pub_key, PUB_KEY_SIZE);
  char sync[48];
  if (c) {
    snprintf(sync, sizeof(sync), "acl since=%u pend=%c fail=%u", c->extra.room.sync_since,
             c->extra.room.pending_ack ? 'y' : 'n', (uint32_t)c->extra.room.push_failures);
  } else {
    snprintf(sync, sizeof(sync), "not in acl");
  }
  snprintf(line, sizeof(line), "%02X%02X%02X%02X %-23s %-23s %-5s %c%c%c%c%c posts=%u last=%s first=%s %s\r\n",
           m->pub_key[0], m->pub_key[1], m->pub_key[2], m->pub_key[3], m->alias[0] ? m->alias : "-",
           m->device_name[0] ? m->device_name : "-",
           roleName(c ? c->permissions : m->role),   // effective role (ACL), else register
           (m->flags & MF_BLOCKED) ? 'B' : '.', (m->flags & MF_EXPLICIT) ? 'X' : '.',
           (m->flags & MF_HAS_PW) ? 'P' : '.', (m->flags & MF_NO_SHARED) ? 'N' : '.',
           (m->flags & MF_ALIAS_LOCKED) ? 'L' : '.',
           m->post_count, last, first, sync);
  out.write((const uint8_t*)line, strlen(line));
}


// custom.4c: member register as JSON array (strings escaped)
void MyMesh::writeMembersJson(Print& out) {
  char line[400], alias[80], dev[80], key[PUB_KEY_SIZE * 2 + 1];
  out.write((const uint8_t*)"[", 1);
  for (int i = 0; i < _members.count(); i++) {
    MemberRecord* m = _members.byIdx(i);
    ClientInfo* c = acl.getClient(m->pub_key, PUB_KEY_SIZE);
    webEscape(alias, sizeof(alias), m->alias, 'j');
    webEscape(dev, sizeof(dev), m->device_name, 'j');
    mesh::Utils::toHex(key, m->pub_key, PUB_KEY_SIZE);
    int n = snprintf(line, sizeof(line),
      "%s{\"key\":\"%s\",\"alias\":\"%s\",\"device\":\"%s\",\"role\":\"%s\",\"blocked\":%s,\"explicit\":%s,\"own_pw\":%s,"
      "\"no_shared\":%s,\"alias_locked\":%s,\"posts\":%u,\"last\":%lu,\"first\":%lu,\"in_acl\":%s,\"self\":%s}",
      i ? "," : "", key, alias, dev, roleName(c ? c->permissions : m->role),
      (m->flags & MF_BLOCKED) ? "true" : "false", (m->flags & MF_EXPLICIT) ? "true" : "false",
      (m->flags & MF_HAS_PW) ? "true" : "false", (m->flags & MF_NO_SHARED) ? "true" : "false",
      (m->flags & MF_ALIAS_LOCKED) ? "true" : "false", m->post_count,
      (unsigned long)m->last_activity, (unsigned long)m->first_seen, c ? "true" : "false",
      memcmp(m->pub_key, self_id.pub_key, PUB_KEY_SIZE) == 0 ? "true" : "false");
    if (n > 0) out.write((const uint8_t*)line, n < (int)sizeof(line) ? n : (int)sizeof(line) - 1);
  }
  out.write((const uint8_t*)"]", 1);
}

// CSV/JSON string escaping into a line buffer
static size_t appendEscaped(char* dest, size_t pos, size_t cap, const char* src, char fmt) {
  for (const char* p = src; *p && pos + 7 < cap; p++) {
    uint8_t c = (uint8_t)*p;
    if (fmt == 'c') {
      if (c == '"') { dest[pos++] = '"'; dest[pos++] = '"'; }
      else if (c == '\r' || c == '\n') dest[pos++] = ' ';
      else dest[pos++] = c;
    } else if (fmt == 'j') {
      if (c == '"' || c == '\\') { dest[pos++] = '\\'; dest[pos++] = c; }
      else if (c < 0x20) pos += snprintf(&dest[pos], cap - pos, "\\u%04x", c);
      else dest[pos++] = c;
    } else {
      dest[pos++] = (c == '\r' || c == '\n') ? ' ' : c;
    }
  }
  dest[pos] = 0;
  return pos;
}

void MyMesh::exportPosts(Print& out, char fmt) {
  char line[600];
  size_t n;
  bool first = true;
  if (fmt == 'c') {
    const char* hdr = "timestamp,utc,alias,device_name,author_pubkey,text\r\n";
    out.write((const uint8_t*)hdr, strlen(hdr));
  } else if (fmt == 'j') {
    out.write((const uint8_t*)"[\r\n", 3);
  }
  int idx = next_post_idx;
  for (int k = 0; k < MAX_UNSYNCED_POSTS; k++, idx = (idx + 1) % MAX_UNSYNCED_POSTS) {
    PostInfo& p = posts[idx];
    if (p.post_timestamp == 0) continue;
    DateTime dt(p.post_timestamp);
    char utc[24], key[PUB_KEY_SIZE * 2 + 1];
    snprintf(utc, sizeof(utc), "%04d-%02d-%02dT%02d:%02d:%02dZ", dt.year(), dt.month(), dt.day(), dt.hour(), dt.minute(), dt.second());
    mesh::Utils::toHex(key, p.author.pub_key, PUB_KEY_SIZE);
    const char* alias = aliasFor(p.author.pub_key);
    MemberRecord* am = _members.find(p.author.pub_key);
    const char* dev = am ? am->device_name : "";
    if (fmt == 'c') {
      n = snprintf(line, sizeof(line), "%u,%s,\"", p.post_timestamp, utc);
      n = appendEscaped(line, n, sizeof(line), alias, 'c');
      n += snprintf(&line[n], sizeof(line) - n, "\",\"");
      n = appendEscaped(line, n, sizeof(line), dev, 'c');
      n += snprintf(&line[n], sizeof(line) - n, "\",%s,\"", key);
      n = appendEscaped(line, n, sizeof(line), p.text, 'c');
      n += snprintf(&line[n], sizeof(line) - n, "\"\r\n");
    } else if (fmt == 'j') {
      n = snprintf(line, sizeof(line), "%s{\"ts\":%u,\"utc\":\"%s\",\"alias\":\"", first ? "" : ",\r\n", p.post_timestamp, utc);
      n = appendEscaped(line, n, sizeof(line), alias, 'j');
      n += snprintf(&line[n], sizeof(line) - n, "\",\"device_name\":\"");
      n = appendEscaped(line, n, sizeof(line), dev, 'j');
      n += snprintf(&line[n], sizeof(line) - n, "\",\"author\":\"%s\",\"text\":\"", key);
      n = appendEscaped(line, n, sizeof(line), p.text, 'j');
      n += snprintf(&line[n], sizeof(line) - n, "\"}");
    } else {
      n = snprintf(line, sizeof(line), "%04d-%02d-%02d %02d:%02d %s (%02X%02X%02X%02X): ", dt.year(), dt.month(), dt.day(),
                   dt.hour(), dt.minute(), alias[0] ? alias : (dev[0] ? dev : "?"), p.author.pub_key[0], p.author.pub_key[1],
                   p.author.pub_key[2], p.author.pub_key[3]);
      n = appendEscaped(line, n, sizeof(line), p.text, 't');
      n += snprintf(&line[n], sizeof(line) - n, "\r\n");
    }
    out.write((const uint8_t*)line, n);
    first = false;
  }
  if (fmt == 'j') out.write((const uint8_t*)"\r\n]\r\n", 5);
}

// parse "<key> rest": resolves the member, returns pointer to rest (or NULL + reply on error)
static char* splitArg(char* args) {
  char* sp = strchr(args, ' ');
  if (!sp) return args + strlen(args);
  *sp++ = 0;
  while (*sp == ' ') sp++;
  return sp;
}

bool MyMesh::handleMemberCommand(char* command, char* reply) {
  if (strcmp(command, "room.clock.reset") == 0 || strncmp(command, "room.clock.reset ", 17) == 0) {
    if (!checkConfirm(CONFIRM_CLOCK_RESET, command + 16, "removes the clock checkpoint (post timestamps stay)",
                      "room.clock.reset", reply)) return true;
    strcpy(reply, _post_store.clearClock() ? "OK - clock checkpoint removed, set clock with 'time' or 'clock sync'"
                                           : "ERR: store not available");
    return true;
  }

  if (strncmp(command, "export", 6) == 0 && (command[6] == 0 || command[6] == ' ')) {
    const char* f = command + 6;
    while (*f == ' ') f++;
    char fmt = strcmp(f, "csv") == 0 ? 'c' : strcmp(f, "json") == 0 ? 'j' : strcmp(f, "txt") == 0 ? 't' : 0;
    if (!fmt) { strcpy(reply, "ERR: export csv|json|txt"); return true; }
    if (_cli_out == NULL) { strcpy(reply, "ERR: only via USB or Ethernet CLI"); return true; }
    exportPosts(*_cli_out, fmt);
    strcpy(reply, "OK - export done");
    return true;
  }

  if (strncmp(command, "member.", 7) != 0) return false;
  char* cmd = command + 7;

  if (strcmp(cmd, "list") == 0) {
    if (_cli_out == NULL) { strcpy(reply, "ERR: only via USB or Ethernet CLI"); return true; }
    const char* hdr = "key      alias                   device name             role  BXPNL stats\r\n";
    _cli_out->write((const uint8_t*)hdr, strlen(hdr));
    for (int i = 0; i < _members.count(); i++) printMemberLine(*_cli_out, _members.byIdx(i));
    sprintf(reply, "OK - %d members%s", _members.count(), _members.hasStorage() ? "" : " (NOT persistent: store unformatted)");
    return true;
  }

  if (strncmp(cmd, "add ", 4) == 0) {
    char* hex = cmd + 4;
    while (*hex == ' ') hex++;
    char* rest = splitArg(hex);
    uint8_t key[PUB_KEY_SIZE];
    if (strlen(hex) != PUB_KEY_SIZE * 2 || !mesh::Utils::fromHex(key, PUB_KEY_SIZE, hex)) {
      strcpy(reply, "ERR: member.add <64 hex pubkey> [role 1-3]"); return true;
    }
    int role = *rest ? atoi(rest) : PERM_ACL_READ_WRITE;
    if (role < 1 || role > 3) { strcpy(reply, "ERR: role 1=ro 2=rw 3=admin"); return true; }
    MemberRecord* m = _members.getOrCreate(key, getRTCClock()->getCurrentTime());
    if (!m) { strcpy(reply, "ERR: register full"); return true; }
    m->role = role;
    m->flags |= MF_EXPLICIT;
    m->flags &= ~MF_BLOCKED;
    applyMemberAccess(m);
    _members.save();
    sprintf(reply, "OK - member %02X%02X%02X%02X added as %s", key[0], key[1], key[2], key[3], roleName(role));
    return true;
  }

  // all other commands: member.<sub> <key> [args]
  char* sub = cmd;
  char* args = strchr(sub, ' ');
  if (!args) { strcpy(reply, "ERR: member.list|show|add|alias|role|block|unblock|passwd|shared|remove"); return true; }
  *args++ = 0;
  while (*args == ' ') args++;
  char* rest = splitArg(args);
  bool ambiguous;
  MemberRecord* m = _members.resolve(args, &ambiguous);   // hex prefix, alias or device name
  if (!m) {
    strcpy(reply, ambiguous ? "ERR: ambiguous, give more hex digits" : "ERR: member not found (key >= 8 hex, alias or device name)");
    return true;
  }
  char kp[9];
  snprintf(kp, sizeof(kp), "%02X%02X%02X%02X", m->pub_key[0], m->pub_key[1], m->pub_key[2], m->pub_key[3]);
  ClientInfo* c = acl.getClient(m->pub_key, PUB_KEY_SIZE);
  bool is_admin = c && c->isAdmin();

  if (strcmp(sub, "show") == 0) {
    char last[20], first[20], lp[20];
    fmtTime(last, sizeof(last), m->last_activity);
    fmtTime(first, sizeof(first), m->first_seen);
    fmtTime(lp, sizeof(lp), m->last_post_ts);
    snprintf(reply, 150, "%s '%s' dev='%s' %s%s%s%s posts=%u lastpost=%s last=%s first=%s %s", kp, m->alias, m->device_name, roleName(c ? c->permissions : m->role),
             (m->flags & MF_BLOCKED) ? " BLOCKED" : "", (m->flags & MF_HAS_PW) ? " ownpw" : "",
             (m->flags & MF_NO_SHARED) ? " noshared" : "", m->post_count, lp, last, first, c ? "acl" : "-");
    return true;
  }
  if (strcmp(sub, "alias") == 0) {
    if (*rest == 0) { m->alias[0] = 0; m->flags &= ~MF_ALIAS_LOCKED; }   // cleared: member may use /name again
    else if (!MemberStore::isValidAlias(rest)) { strcpy(reply, "ERR: alias 1-23 chars, no control chars or , ; \" \\ < > &"); return true; }
    else if (_members.aliasTaken(rest, m)) { strcpy(reply, "ERR: alias already used by another member"); return true; }
    else { StrHelper::strncpy(m->alias, rest, MEMBER_ALIAS_SIZE); m->flags |= MF_ALIAS_LOCKED; }
    _members.save();
    sprintf(reply, "OK - %s alias '%s'%s", kp, m->alias, m->alias[0] ? " (locked)" : " (cleared, /name allowed)");
    return true;
  }
  if (strcmp(sub, "role") == 0) {
    int role = atoi(rest);
    if (*rest == 0 || role < 0 || role > 3) { strcpy(reply, "ERR: member.role <key> <0=guest 1=ro 2=rw 3=admin>"); return true; }
    if (is_admin && role != PERM_ACL_ADMIN && countAclAdmins() <= 1) { strcpy(reply, "ERR: last admin cannot be demoted"); return true; }
    m->role = role;
    m->flags |= MF_EXPLICIT;   // also for guest: role 0 stays sticky (room password then gives guest only)
    applyMemberAccess(m);
    _members.save();
    sprintf(reply, "OK - %s role %s", kp, roleName(role));
    return true;
  }
  if (strcmp(sub, "block") == 0 || strcmp(sub, "unblock") == 0) {
    bool block = sub[0] == 'b';
    if (block && is_admin) { strcpy(reply, "ERR: is admin, change role first"); return true; }
    if (block) m->flags |= MF_BLOCKED; else m->flags &= ~MF_BLOCKED;
    applyMemberAccess(m);   // block: drops ACL entry and session immediately
    _members.save();
    sprintf(reply, "OK - %s %s", kp, block ? "blocked" : "unblocked");
    return true;
  }
  if (strcmp(sub, "passwd") == 0) {
    if (*rest == 0) {
      MemberStore::setPassword(m, NULL, NULL);
      _members.save();
      sprintf(reply, "OK - %s own password removed, room password allowed", kp);
      return true;
    }
    if (strlen(rest) > 15) { strcpy(reply, "ERR: max 15 characters (protocol limit)"); return true; }
    uint8_t salt[8];
    getRNG()->random(salt, sizeof(salt));
    MemberStore::setPassword(m, rest, salt);
    memset(rest, 0, strlen(rest));   // don't keep the plain text in the command buffer
    m->flags |= MF_NO_SHARED | MF_EXPLICIT;
    if ((m->role & PERM_ACL_ROLE_MASK) == PERM_ACL_GUEST) m->role = PERM_ACL_READ_WRITE;
    applyMemberAccess(m);
    _members.save();
    sprintf(reply, "OK - %s own password set, room password now refused for this member", kp);
    return true;
  }
  if (strcmp(sub, "shared") == 0) {
    if (strcmp(rest, "on") == 0) m->flags &= ~MF_NO_SHARED;
    else if (strcmp(rest, "off") == 0) m->flags |= MF_NO_SHARED;
    else { strcpy(reply, "ERR: member.shared <key> on|off"); return true; }
    _members.save();
    sprintf(reply, "OK - %s room password %s", kp, (m->flags & MF_NO_SHARED) ? "refused" : "allowed");
    return true;
  }
  if (strcmp(sub, "remove") == 0) {
    if (is_admin) { strcpy(reply, "ERR: is admin, change role first"); return true; }
    char cmdline[40];
    snprintf(cmdline, sizeof(cmdline), "member.remove %s", kp);
    if (!checkConfirm(CONFIRM_MEMBER_REMOVE, rest, "removes member + ACL entry (posts stay)", cmdline, reply)) return true;
    m->flags &= ~MF_EXPLICIT;
    applyMemberAccess(m);
    _members.remove(m->pub_key);
    _members.save();
    sprintf(reply, "OK - %s removed", kp);
    return true;
  }
  strcpy(reply, "ERR: unknown member command");
  return true;
}
#endif

#if ROOM_MEMBERS_ACTIVE || ROOM_REPEATER_ACTIVE
void MyMesh::onAdvertRecv(mesh::Packet* packet, const mesh::Identity& id, uint32_t timestamp,
                          const uint8_t* app_data, size_t app_data_len) {
#if ROOM_RPT_ID_ACTIVE
  if (_rpt_ok && id.matches(_rpt_id)) return;   // our own repeater advert, echoed back by another node
#endif
  mesh::Mesh::onAdvertRecv(packet, id, timestamp, app_data, app_data_len);   // chain to super impl
  AdvertDataParser parser(app_data, app_data_len);
#if ROOM_REPEATER_ACTIVE
  // like simple_repeater: zero-hop adverts of repeaters (not via 'Share', i.e. transport codes {0,0}) are neighbours
  bool is_share = packet->hasTransportCodes() && packet->transport_codes[0] == 0 && packet->transport_codes[1] == 0;
  if (packet->getPathHashCount() == 0 && !is_share && parser.isValid() && parser.getType() == ADV_TYPE_REPEATER) {
    putNeighbour(id, timestamp, packet->getSNR());
  }
#endif
#if ROOM_MEMBERS_ACTIVE
  // automatic: remember the companion's advertised name for members we know (never creates entries)
  MemberRecord* m = _members.find(id.pub_key);
  if (m == NULL) return;
  if (!parser.isValid() || !parser.hasName()) return;
  char name[MEMBER_DEVNAME_SIZE];
  StrHelper::strncpy(name, parser.getName(), sizeof(name));
  for (char* p = name; *p; p++) if ((uint8_t)*p < 0x20) *p = ' ';   // no control chars in CLI/CSV
  if (strcmp(name, m->device_name) != 0) {
    strcpy(m->device_name, name);
    _members.markDirty();   // written with the next lazy save
  }
#endif
}
#endif

#if ROOM_MEMBERS_ACTIVE

// Member chat commands, typed as a normal room message in the official app.
// Returns false for anything that is not a known command (then it is posted as usual).
bool MyMesh::handleMemberChatCommand(ClientInfo* client, const char* text) {
  if (text[0] != '/') return false;
  const char* cmd = text + 1;
  int clen = 0;
  while (cmd[clen] && cmd[clen] != ' ') clen++;
  const char* arg = cmd + clen;
  while (*arg == ' ') arg++;
  char reply[MAX_POST_TEXT_LEN + 1];

  bool is_help = clen == 4 && strncasecmp(cmd, "help", 4) == 0;
  bool is_name = clen == 4 && strncasecmp(cmd, "name", 4) == 0;
  bool is_pw = clen == 6 && strncasecmp(cmd, "passwd", 6) == 0;
  bool is_who = clen == 6 && strncasecmp(cmd, "whoami", 6) == 0;

  // admin: '/resetpass <Name> [neues]'  or  '/<Name> resetpass [neues]'
  char target[MEMBER_ALIAS_SIZE + 8];
  const char* newpw = NULL;
  bool is_reset = false;
  if (clen == 9 && strncasecmp(cmd, "resetpass", 9) == 0) {
    int tl = 0;
    while (arg[tl] && arg[tl] != ' ' && tl < (int)sizeof(target) - 1) { target[tl] = arg[tl]; tl++; }
    target[tl] = 0;
    newpw = arg + tl;
    is_reset = true;
  } else if (!(is_help || is_name || is_pw || is_who) && strncasecmp(arg, "resetpass", 9) == 0
             && (arg[9] == 0 || arg[9] == ' ') && clen > 0 && clen < (int)sizeof(target)) {
    memcpy(target, cmd, clen);
    target[clen] = 0;
    newpw = arg + 9;
    is_reset = true;
  }
  if (newpw) while (*newpw == ' ') newpw++;
  if (!(is_help || is_name || is_pw || is_who || is_reset)) return false;

  uint32_t now = getRTCClock()->getCurrentTime();
  MemberRecord* m = _members.getOrCreate(client->id.pub_key, now);

  if (is_help) {
    if (client->isAdmin()) {
      StrHelper::strncpy(reply, "Befehle: /name <Name> | /passwd <neu> | /whoami | /help | Admin: /resetpass <Name> [neu] (oder /<Name> resetpass)", sizeof(reply));
    } else {
      StrHelper::strncpy(reply, "Befehle: /name <Name> = Anzeigename | /passwd <neu> = eigenes Passwort (max 15) | /whoami = deine Daten | /help", sizeof(reply));
    }
  } else if (is_reset) {
    bool ambiguous = false;
    MemberRecord* t = target[0] ? _members.resolve(target, &ambiguous) : NULL;
    if (!client->isAdmin()) {
      StrHelper::strncpy(reply, "Nur fuer Admins.", sizeof(reply));
    } else if (t == NULL) {
      snprintf(reply, sizeof(reply), ambiguous ? "'%s' ist nicht eindeutig, bitte Schluessel-Anfang (8 Hex) angeben."
                                               : "Teilnehmer '%s' nicht gefunden.", target);
    } else if (strlen(newpw) > 15) {
      StrHelper::strncpy(reply, "Neues Passwort zu lang: max 15 Zeichen. Nichts geaendert.", sizeof(reply));
    } else {
      const char* tn = t->alias[0] ? t->alias : (t->device_name[0] ? t->device_name : target);
      if (*newpw) {
        uint8_t salt[8];
        getRNG()->random(salt, sizeof(salt));
        MemberStore::setPassword(t, newpw, salt);
        t->flags |= MF_NO_SHARED | MF_EXPLICIT;
        if ((t->role & PERM_ACL_ROLE_MASK) == PERM_ACL_GUEST) t->role = PERM_ACL_READ_WRITE;
        applyMemberAccess(t);
        snprintf(reply, sizeof(reply), "Passwort von %s neu gesetzt (Raum-Passwort gilt fuer %s nicht).", tn, tn);
      } else {
        MemberStore::setPassword(t, NULL, NULL);   // removes own password, room password works again
        snprintf(reply, sizeof(reply), "Passwort von %s zurueckgesetzt: Anmeldung wieder mit Raum-Passwort, dann /passwd.", tn);
      }
      _members.save();
    }
  } else if (m == NULL) {
    StrHelper::strncpy(reply, "Teilnehmerliste ist voll, bitte Admin fragen.", sizeof(reply));
  } else if (is_name) {
    char buf[MEMBER_ALIAS_SIZE + 8];
    StrHelper::strncpy(buf, arg, sizeof(buf));
    int len = strlen(buf);
    while (len > 0 && buf[len - 1] == ' ') buf[--len] = 0;
    if (m->flags & MF_ALIAS_LOCKED) {
      snprintf(reply, sizeof(reply), "Dein Name '%s' wurde vom Admin festgelegt.", m->alias);
    } else if (len == 0) {
      m->alias[0] = 0; _members.save();
      StrHelper::strncpy(reply, "Name entfernt.", sizeof(reply));
    } else if (len >= MEMBER_ALIAS_SIZE || !MemberStore::isValidAlias(buf)) {
      StrHelper::strncpy(reply, "Name ungueltig: 1-23 Zeichen, ohne , ; \" \\ < > &", sizeof(reply));
    } else if (_members.aliasTaken(buf, m) || strcasecmp(buf, _prefs.node_name) == 0) {
      snprintf(reply, sizeof(reply), "Der Name '%s' ist schon vergeben.", buf);
    } else {
      strcpy(m->alias, buf); _members.save();
      snprintf(reply, sizeof(reply), "Dein Name ist jetzt '%s'.", m->alias);
    }
  } else if (is_pw) {
    size_t len = strlen(arg);
    if (len == 0) {
      StrHelper::strncpy(reply, "Nutzung: /passwd <neues Passwort> (1-15 Zeichen)", sizeof(reply));
    } else if (len > 15) {
      StrHelper::strncpy(reply, "Passwort zu lang: max 15 Zeichen. Nichts geaendert.", sizeof(reply));
    } else {
      uint8_t salt[8];
      getRNG()->random(salt, sizeof(salt));
      MemberStore::setPassword(m, arg, salt);
      m->flags |= MF_NO_SHARED | MF_EXPLICIT;
      uint8_t role = client->permissions & PERM_ACL_ROLE_MASK;
      if (role == PERM_ACL_GUEST) role = PERM_ACL_READ_ONLY;
      if (!client->isAdmin()) m->role = role;   // keep the current access, now bound to the own password
      _members.save();
      dirty_contacts_expiry = futureMillis(LAZY_CONTACTS_WRITE_DELAY);   // persist ACL entry
      StrHelper::strncpy(reply, "Passwort gesetzt. Melde dich ab jetzt damit an; das Raum-Passwort gilt fuer dich nicht mehr.", sizeof(reply));
    }
  } else {   // whoami
    snprintf(reply, sizeof(reply), "Name: %s | Geraet: %s | Rolle: %s | Posts: %u | eigenes Passwort: %s",
             m->alias[0] ? m->alias : "-", m->device_name[0] ? m->device_name : "-",
             roleName(client->permissions), m->post_count, (m->flags & MF_HAS_PW) ? "ja" : "nein");
  }
  queueNotice(client->id.pub_key, reply);
  return true;
}

void MyMesh::queueNotice(const uint8_t* pub_key, const char* text) {
  int slot = -1;
  for (int i = 0; i < 4; i++) {
    if (_notices[i].used && memcmp(_notices[i].pub_key, pub_key, PUB_KEY_SIZE) == 0) { slot = i; break; }   // replace older
    if (!_notices[i].used && slot < 0) slot = i;
  }
  if (slot < 0) return;   // all slots busy: drop (member can repeat the command)
  _notices[slot].used = true;
  memcpy(_notices[slot].pub_key, pub_key, PUB_KEY_SIZE);
  StrHelper::strncpy(_notices[slot].text, text, sizeof(_notices[slot].text));
  _notices[slot].not_before = futureMillis(3000);   // let our ACK go out first
}

void MyMesh::processNotices() {
  for (int i = 0; i < 4; i++) {
    PendingNotice& n = _notices[i];
    if (!n.used || !millisHasNowPassed(n.not_before)) continue;
    ClientInfo* c = acl.getClient(n.pub_key, PUB_KEY_SIZE);
    if (c == NULL || isBlockedKey(n.pub_key)) { n.used = false; continue; }   // gone or blocked: drop
    // only when nothing is in flight and all posts are delivered, so the notice's (newest) timestamp
    // cannot move the client's sync_since past a post it has not received yet
    if (c->extra.room.pending_ack != 0 || getUnsyncedCount(c) != 0) continue;
    sendNotice(c, n.text);
    n.used = false;
  }
}

bool MyMesh::sendNotice(ClientInfo* client, const char* text) {
  uint8_t data[MAX_PACKET_PAYLOAD];
  int len = 0;
  uint32_t ts = getRTCClock()->getCurrentTimeUnique();   // later posts get strictly larger timestamps
  memcpy(&data[len], &ts, 4); len += 4;
  uint8_t attempt;
  getRNG()->random(&attempt, 1);
  data[len++] = (TXT_TYPE_SIGNED_PLAIN << 2) | (attempt & 3);   // same format as a normal room push
  memcpy(&data[len], self_id.pub_key, 4); len += 4;              // author: the room itself
  int tl = strlen(text);
  if (tl > MAX_POST_TEXT_LEN) tl = MAX_POST_TEXT_LEN;
  memcpy(&data[len], text, tl); len += tl;

  uint32_t ack;
  mesh::Utils::sha256((uint8_t *)&ack, 4, data, len, client->id.pub_key, PUB_KEY_SIZE);
  _notice_acks[_notice_ack_idx] = ack;
  _notice_ack_idx = (_notice_ack_idx + 1) % 4;

  auto pkt = createDatagram(PAYLOAD_TYPE_TXT_MSG, client->id, client->shared_secret, data, len);
  if (!pkt) return false;
  if (client->out_path_len == OUT_PATH_UNKNOWN) {
    sendFloodScoped(default_scope, pkt, 0, _prefs.path_hash_mode + 1);
  } else {
    sendDirect(pkt, client->out_path, client->out_path_len);
  }
  return true;
}
#endif

#if ROOM_SYNC_ACTIVE
/* ---------------- custom.7: network-friendly sync ---------------- */

#define CONFIRM_STORE_MAX   5
static uint32_t s_sync_ts[MAX_UNSYNCED_POSTS];   // scratch for beginSyncSession() (main loop only)

void MyMesh::loadSyncSettings() {
  uint8_t buf[SYNC_FILE_LEN + 4];
  int n = _post_store.getState() == PostStore::ST_OK ? _post_store.readFile(SYNC_FILE, buf, sizeof(buf)) : -1;
  if (!syncDecode(buf, n, &_sync) && n >= 0) Serial.println("room.sync: settings damaged, defaults used");
}

bool MyMesh::saveSyncSettings() {
  if (_post_store.getState() != PostStore::ST_OK) return false;
  uint8_t buf[SYNC_FILE_LEN];
  syncEncode(&_sync, buf);
  return _post_store.writeFileAtomic(SYNC_FILE, buf, SYNC_FILE_LEN);
}

uint16_t MyMesh::storedPostCount() {
  uint16_t n = 0;
  for (int k = 0; k < MAX_UNSYNCED_POSTS; k++) if (posts[k].post_timestamp) n++;
  return n;
}

// keeps only the newest store_max posts (and none below floor_seq) in RAM; the flash ring follows on recovery
void MyMesh::trimToStoreMax() {
  uint32_t lo = _next_seq > MAX_UNSYNCED_POSTS ? _next_seq - MAX_UNSYNCED_POSTS : 0;
  uint32_t keep_from = _next_seq > _sync.store_max ? _next_seq - _sync.store_max : 0;
  if (_sync.floor_seq > keep_from) keep_from = _sync.floor_seq;
  for (uint32_t s = lo; s < keep_from && s < _next_seq; s++) posts[s % MAX_UNSYNCED_POSTS].post_timestamp = 0;
}

void MyMesh::tagTx(mesh::Packet* pkt, uint8_t cls) {
  if (pkt == NULL) return;
  unsigned long now = _ms->getMillis();
  int slot = -1;
  for (int i = 0; i < TX_TAGS; i++) {
    if (_tx_tags[i].pkt == pkt) { slot = i; break; }
    if (slot < 0 && (_tx_tags[i].pkt == NULL || now - _tx_tags[i].when > 60000UL)) slot = i;
  }
  if (slot < 0) { slot = _tx_tag_rr; _tx_tag_rr = (_tx_tag_rr + 1) % TX_TAGS; }
  _tx_tags[slot].pkt = pkt;
  _tx_tags[slot].cls = cls;
  _tx_tags[slot].when = now;
}

void MyMesh::countTx(mesh::Packet* pkt, int len, bool ok) {
  uint8_t cls = TR_ROOM;
  bool tagged = false;
  unsigned long now = _ms->getMillis();
  for (int i = 0; i < TX_TAGS; i++) {
    if (_tx_tags[i].pkt == pkt) {
      if (now - _tx_tags[i].when <= 60000UL) { cls = _tx_tags[i].cls; tagged = true; }
      _tx_tags[i].pkt = NULL;
      break;
    }
  }
  // own floods leave with an empty path, so an untagged flood with hops in its path was forwarded
  if (!tagged && pkt->isRouteFlood() && pkt->getPathHashCount() > 0) cls = TR_FWD;
  TrafficStats& t = _traffic[cls];
  if (!ok) { t.fail++; return; }
  if (pkt->isRouteDirect()) t.direct++; else t.flood++;
  t.air_ms += _radio->getEstAirtimeFor(len);
}

void MyMesh::sendDirectLowPri(mesh::Packet* pkt, const uint8_t* path, uint8_t path_len) {
  // same as Mesh::sendDirect(), but with a low queue priority (own replies and forwarded traffic go first)
  pkt->header &= ~PH_ROUTE_MASK;
  pkt->header |= ROUTE_TYPE_DIRECT;
  pkt->path_len = mesh::Packet::copyPath(pkt->path, path, path_len);
  getTables()->markSeen(pkt);
  sendPacket(pkt, HIST_TX_PRIORITY, 0);
}

// Starts a sync session: login (login = true) or the first activity of a known client after a reboot.
void MyMesh::beginSyncSession(ClientInfo* c, uint32_t client_since, bool login) {
  // posts of others, ascending (the ring is ordered by sequence number = by timestamp)
  int n = 0;
  uint32_t newest = 0;
  for (int k = 0, idx = next_post_idx; k < MAX_UNSYNCED_POSTS; k++, idx = (idx + 1) % MAX_UNSYNCED_POSTS) {
    PostInfo& p = posts[idx];
    if (p.post_timestamp == 0) continue;
    if (p.post_timestamp > newest) newest = p.post_timestamp;
    if (!p.author.matches(c->id)) s_sync_ts[n++] = p.post_timestamp;
  }
  bool first;
  uint16_t skipped;
  uint32_t cur = syncStartCursor(s_sync_ts, n, client_since, c->extra.room.sync_since,
                                 _sync.hist_first, _sync.hist_relogin, &first, &skipped);
  if (cur != c->extra.room.sync_since) dirty_contacts_expiry = futureMillis(LAZY_CONTACTS_WRITE_DELAY);
  c->extra.room.sync_since = cur;
  _sstats.hist_skipped += skipped;

  if (c->extra.room.sync_flags & RS_PUSH_HIST) {   // a history push of the old session is void
    for (int i = 0; i < acl.getNumClients(); i++) if (acl.getClientByIdx(i) == c && _hist_busy == i) _hist_busy = -1;
  }
  bool keep = (c->extra.room.sync_flags & RS_SESSION) && login
              && (_ms->getMillis() - c->extra.room.hist_session) < SESSION_KEEP_MILLIS;
  if (!keep) {   // repeated logins within 10 minutes do not get new retries or path discoveries
    c->extra.room.hist_fails = 0;
    c->extra.room.hist_discover = 0;
    c->extra.room.hist_session = _ms->getMillis();
    c->extra.room.hist_pause = futureMillis(0);
  }
  if (_sync.hist_path == HIST_PATH_DIRECT && c->out_path_len == OUT_PATH_UNKNOWN) {
    // the login answer carries a return path; the client answers with its path to us (reciprocal path)
    c->extra.room.hist_pause = futureMillis(HIST_PATH_WAIT_MILLIS);
  }
  c->extra.room.hist_until = newest;
  c->extra.room.hist_tries = 0;
  c->extra.room.pending_ack = 0;
  c->extra.room.sync_flags = RS_SESSION;
}

// remaining history of this session is not sent (counted as skipped, never as delivered)
void MyMesh::giveUpHistory(ClientInfo* c) {
  if (c->extra.room.hist_until > c->extra.room.sync_since) {
    for (int k = 0; k < MAX_UNSYNCED_POSTS; k++) {
      PostInfo& p = posts[k];
      if (p.post_timestamp > c->extra.room.sync_since && p.post_timestamp <= c->extra.room.hist_until
          && !p.author.matches(c->id)) _sstats.hist_skipped++;
    }
    c->extra.room.sync_since = c->extra.room.hist_until;
  }
  c->extra.room.sync_flags |= RS_HIST_DONE;
  c->extra.room.sync_flags &= ~RS_PUSH_HIST;
  c->extra.room.hist_tries = 0;
  _sstats.hist_giveup++;
}

bool MyMesh::historyReady(ClientInfo* c, int idx) {
  if (_hist_busy >= 0 && _hist_busy != idx) {   // one history transfer at a time (all clients)
    ClientInfo* b = _hist_busy < acl.getNumClients() ? acl.getClientByIdx(_hist_busy) : NULL;
    if (b && b->extra.room.pending_ack && (b->extra.room.sync_flags & RS_PUSH_HIST)) return false;
    _hist_busy = -1;   // stale (entry evicted or moved)
  }
  if (!millisHasNowPassed(c->extra.room.hist_pause)) return false;
  if (!millisHasNowPassed(_hist_next_ok)) return false;
  if (c->out_path_len == OUT_PATH_UNKNOWN && _sync.hist_path == HIST_PATH_DIRECT) {
    // no flooding of history: limited path discovery, then give up the rest of the history
    if (c->extra.room.hist_discover < HIST_DISCOVER_MAX && sendPathDiscovery(c)) {
      c->extra.room.hist_discover++;
      c->extra.room.hist_pause = futureMillis(HIST_DISCOVER_WAIT_MILLIS);
      return false;
    }
    giveUpHistory(c);
    return false;
  }
  if (_mgr->getOutboundTotal() > 0) return false;   // current traffic (own and forwarded) first
  float af = _prefs.airtime_factor < 0 ? 0 : _prefs.airtime_factor;
  unsigned long max_budget = (unsigned long)(3600000.0f / (1.0f + af));
  uint32_t est = _radio->getEstAirtimeFor(MAX_TRANS_UNIT / 2);   // typical post incl. header
  if (getRemainingTxBudget() < max_budget / 100 * HIST_BUDGET_MIN_PCT
      || !airCanSpend(&_hist_air, est, _ms->getMillis())) {
    _sstats.budget_waits++;
    c->extra.room.hist_pause = futureMillis(5000);
    return false;
  }
  return true;
}

void MyMesh::noteInboundPath(ClientInfo* c, const mesh::Packet* pkt) {
  int slot = -1;
  for (int i = 0; i < 4; i++) if (memcmp(_in_paths[i].key, c->id.pub_key, 4) == 0) { slot = i; break; }
  if (slot < 0) { slot = _in_path_idx; _in_path_idx = (_in_path_idx + 1) % 4; }
  InPath& p = _in_paths[slot];
  memcpy(p.key, c->id.pub_key, 4);
  p.len = pkt->path_len;
  memcpy(p.path, pkt->path, pkt->getPathByteLen());
  p.when = _ms->getMillis();
}

// one small flood PATH packet with the client's inbound path: the client learns its path to us and
// answers with its reciprocal path (DIRECT), which gives us the direct path for the history
bool MyMesh::sendPathDiscovery(ClientInfo* c) {
  for (int i = 0; i < 4; i++) {
    InPath& ip = _in_paths[i];
    if (memcmp(ip.key, c->id.pub_key, 4) != 0 || ip.when == 0) continue;
    if (_ms->getMillis() - ip.when > 30UL * 60UL * 1000UL) return false;   // too old
    mesh::Packet* p = createPathReturn(c->id, c->shared_secret, ip.path, ip.len, 0, NULL, 0);
    if (p == NULL) return false;
    sendFloodScoped(default_scope, p, 0, _prefs.path_hash_mode + 1);
    tagTx(p, TR_HIST);
    _sstats.discover++;
    return true;
  }
  return false;
}

void MyMesh::rememberLateAck(ClientInfo* c) {
  LateAck& a = _late_acks[_late_idx];
  _late_idx = (_late_idx + 1) % 8;
  a.ack = c->extra.room.pending_ack;
  a.post_ts = c->extra.room.push_post_timestamp;
  memcpy(a.key, c->id.pub_key, 4);
  a.until = futureMillis(LATE_ACK_MILLIS);
}

bool MyMesh::matchLateAck(uint32_t ack) {
  for (int j = 0; j < 8; j++) {
    LateAck& a = _late_acks[j];
    if (a.ack == 0 || a.ack != ack) continue;
    bool valid = !millisHasNowPassed(a.until);
    a.ack = 0;
    if (!valid) return false;
    _sstats.late_acks++;
    for (int i = 0; i < acl.getNumClients(); i++) {
      ClientInfo* c = acl.getClientByIdx(i);
      if (memcmp(c->id.pub_key, a.key, 4) != 0) continue;
      // the client did get this post: move on (instead of a retry), unless a different post is pending
      if (c->extra.room.sync_since < a.post_ts
          && (c->extra.room.pending_ack == 0 || c->extra.room.push_post_timestamp == a.post_ts)) {
        c->extra.room.sync_since = a.post_ts;
        if (c->extra.room.sync_flags & RS_PUSH_HIST) {
          c->extra.room.sync_flags &= ~RS_PUSH_HIST;
          if (_hist_busy == i) _hist_busy = -1;
        }
        if (c->extra.room.pending_ack) rememberLateAck(c);   // its ACK may still come: do not forward it either
        c->extra.room.pending_ack = 0;
        c->extra.room.hist_tries = 0;
        c->extra.room.push_failures = 0;
      }
      break;
    }
    return true;
  }
  return false;
}

static void appendTraffic(char* out, size_t sz, const char* name, const TrafficStats& t) {
  size_t l = strlen(out);
  snprintf(out + l, sz - l, "%s D=%lu F=%lu fail=%lu air=%lus", name, (unsigned long)t.direct, (unsigned long)t.flood,
           (unsigned long)t.fail, (unsigned long)(t.air_ms / 1000));
}

bool MyMesh::handleSyncCommand(char* command, char* reply) {
  // --- settings ---
  if (strcmp(command, "get room.store.max") == 0) { sprintf(reply, "> %u", _sync.store_max); return true; }
  if (strcmp(command, "get room.hist.first") == 0) { sprintf(reply, "> %u", _sync.hist_first); return true; }
  if (strcmp(command, "get room.hist.relogin") == 0) { sprintf(reply, "> %u", _sync.hist_relogin); return true; }
  if (strcmp(command, "get room.hist.path") == 0) {
    strcpy(reply, _sync.hist_path == HIST_PATH_FLOOD ? "> flood" : "> direct");
    return true;
  }
  if (strncmp(command, "set room.store.max ", 19) == 0) {
    char* a = command + 19;
    int v = atoi(a);
    while (*a == ' ') a++;
    while (*a >= '0' && *a <= '9') a++;
    if (v < 1 || v > MAX_UNSYNCED_POSTS) { sprintf(reply, "ERR: room.store.max 1..%d", MAX_UNSYNCED_POSTS); return true; }
    uint16_t used = storedPostCount();
    if (v < (int)used) {   // posts would be lost: explicit confirmation
      char warn[80], cmdline[40];
      snprintf(warn, sizeof(warn), "deletes the oldest %u of %u stored posts", (unsigned)(used - v), (unsigned)used);
      snprintf(cmdline, sizeof(cmdline), "set room.store.max %d", v);
      if (!checkConfirm(CONFIRM_STORE_MAX, a, warn, cmdline, reply)) return true;
      _sync.floor_seq = _next_seq > (uint32_t)v ? _next_seq - v : 0;
    }
    _sync.store_max = v;
    trimToStoreMax();
    if (saveSyncSettings()) sprintf(reply, "OK - room.store.max %d (%u posts stored)", v, storedPostCount());
    else strcpy(reply, "ERR: could not save (store not available)");
    return true;
  }
  if (strncmp(command, "set room.hist.first ", 20) == 0 || strncmp(command, "set room.hist.relogin ", 22) == 0) {
    bool first = command[14] == 'f';
    const char* a = command + (first ? 20 : 22);
    int v = atoi(a);
    if (*a < '0' || *a > '9' || v < 0 || v > SYNC_HIST_LIMIT) { sprintf(reply, "ERR: 0..%d", SYNC_HIST_LIMIT); return true; }
    if (first) _sync.hist_first = v; else _sync.hist_relogin = v;
    strcpy(reply, saveSyncSettings() ? "OK" : "ERR: could not save (store not available)");
    return true;
  }
  if (strncmp(command, "set room.hist.path ", 19) == 0) {
    const char* a = command + 19;
    if (strcmp(a, "direct") == 0) _sync.hist_path = HIST_PATH_DIRECT;
    else if (strcmp(a, "flood") == 0) _sync.hist_path = HIST_PATH_FLOOD;
    else { strcpy(reply, "ERR: room.hist.path direct|flood"); return true; }
    strcpy(reply, saveSyncSettings() ? "OK" : "ERR: could not save (store not available)");
    return true;
  }
  // --- diagnosis ---
  if (strcmp(command, "room.sync") == 0) {
    airRefill(&_hist_air, _ms->getMillis());
    snprintf(reply, MAX_POST_TEXT_LEN, "store %u/%u first=%u relogin=%u path=%s hist: sent=%lu ok=%lu retry=%lu skip=%lu disc=%lu late=%lu budget=%lus",
      storedPostCount(), _sync.store_max, _sync.hist_first, _sync.hist_relogin, _sync.hist_path ? "flood" : "direct",
      (unsigned long)_sstats.hist_sent, (unsigned long)_sstats.hist_acked, (unsigned long)_sstats.hist_retries,
      (unsigned long)_sstats.hist_skipped, (unsigned long)_sstats.discover, (unsigned long)_sstats.late_acks,
      (unsigned long)(_hist_air.tokens_ms / 1000));
    return true;
  }
  if (strcmp(command, "room.traffic") == 0) {
    char b[200];
    if (_cli_out) {
      const char* names[TR_NUM] = { "room (all)   ", "room history ", "repeater id  ", "forwarded    " };
      TrafficStats all_room = _traffic[TR_ROOM];
      all_room.direct += _traffic[TR_HIST].direct; all_room.flood += _traffic[TR_HIST].flood;
      all_room.fail += _traffic[TR_HIST].fail; all_room.air_ms += _traffic[TR_HIST].air_ms;
      for (int i = 0; i < TR_NUM; i++) {
        b[0] = 0;
        appendTraffic(b, sizeof(b), names[i], i == TR_ROOM ? all_room : _traffic[i]);
        strcat(b, "\r\n");
        _cli_out->write((const uint8_t*)b, strlen(b));
      }
      snprintf(b, sizeof(b), "pushes: live %lu (retries %lu), history %lu (retries %lu, acked %lu, skipped %lu), discoveries %lu, late ACKs %lu\r\n",
        (unsigned long)_sstats.live_sent, (unsigned long)_sstats.live_retries, (unsigned long)_sstats.hist_sent,
        (unsigned long)_sstats.hist_retries, (unsigned long)_sstats.hist_acked, (unsigned long)_sstats.hist_skipped,
        (unsigned long)_sstats.discover, (unsigned long)_sstats.late_acks);
      _cli_out->write((const uint8_t*)b, strlen(b));
      strcpy(reply, "OK");
    } else {   // LoRa admin CLI: one short line
      b[0] = 0;
      appendTraffic(b, sizeof(b), "R", _traffic[TR_ROOM]);
      appendTraffic(b, sizeof(b), " H", _traffic[TR_HIST]);
      appendTraffic(b, sizeof(b), " P", _traffic[TR_RPT]);
      appendTraffic(b, sizeof(b), " W", _traffic[TR_FWD]);
      StrHelper::strncpy(reply, b, MAX_POST_TEXT_LEN);
    }
    return true;
  }
  if (strcmp(command, "config.backup") == 0) {
    if (_cli_out == NULL) { strcpy(reply, "ERR: only via USB or Ethernet CLI"); return true; }
    writeConfigBackup(*_cli_out);
    strcpy(reply, "OK - backup done (no keys, no passwords)");
    return true;
  }
#if ROOM_RPT_ID_ACTIVE
  // --- separate advert intervals of the repeater identity ---
  if (strcmp(command, "get rpt.advert.interval") == 0) {
    if (_rpt_adv_local < 0) strcpy(reply, "> room"); else sprintf(reply, "> %d", _rpt_adv_local);
    return true;
  }
  if (strcmp(command, "get rpt.flood.advert.interval") == 0) {
    if (_rpt_adv_flood < 0) strcpy(reply, "> room"); else sprintf(reply, "> %d", _rpt_adv_flood);
    return true;
  }
  if (strncmp(command, "set rpt.advert.interval ", 24) == 0 || strncmp(command, "set rpt.flood.advert.interval ", 30) == 0) {
    bool flood = command[8] == 'f';
    const char* a = command + (flood ? 30 : 24);
    int v;
    if (strcmp(a, "room") == 0) v = -1;
    else if (*a >= '0' && *a <= '9') v = atoi(a);
    else { strcpy(reply, "ERR: number or 'room'"); return true; }
    if (!flood && v > 0 && (v < 60 || v > 240)) { strcpy(reply, "ERR: 60-240 minutes, 0 = off, room = like the room"); return true; }
    if (flood && v > 0 && (v < 3 || v > 168)) { strcpy(reply, "ERR: 3-168 hours, 0 = off, room = like the room"); return true; }
    if (flood) _rpt_adv_flood = v; else _rpt_adv_local = v;
    updateRptAdvertTimers();
    strcpy(reply, saveRptAdvert() ? "OK" : "ERR: could not save (store not available)");
    return true;
  }
#endif
  return false;
}

void MyMesh::writeConfigBackup(Print& out) {
  char b[200], cmd[48], reply[170];
  out.print("# MeshCore room server configuration backup\r\n");
  snprintf(b, sizeof(b), "# firmware %s (%s), node %s\r\n", FIRMWARE_VERSION, FIRMWARE_BUILD_DATE, _prefs.node_name);
  out.print(b);
  out.print("# Contains no private keys and no passwords. Restore: web interface (Einstellungen),\r\n"
            "# or paste the lines into the CLI. 'set radio' takes effect after a reboot.\r\n");
  for (unsigned i = 0; i < BACKUP_SET_KEY_COUNT; i++) {
    snprintf(cmd, sizeof(cmd), "get %s", BACKUP_SET_KEYS[i]);
    reply[0] = 0;
    Print* saved = _cli_out;
    _cli_out = NULL;
    handleCommand(0, cmd, reply);
    _cli_out = saved;
    if (reply[0] == '>' && reply[1] == ' ' && reply[2]) {
      char* v = &reply[2];
      size_t n = strlen(v);
      if (n > 10 && strcmp(v + n - 10, " (default)") == 0) {
        if (strcmp(BACKUP_SET_KEYS[i], "repeater.name") == 0) { snprintf(b, sizeof(b), "set repeater.name default\r\n"); out.print(b); continue; }
        v[n - 10] = 0;
      }
      snprintf(b, sizeof(b), "set %s %s\r\n", BACKUP_SET_KEYS[i], v);
    } else {
      snprintf(b, sizeof(b), "# %s: not available\r\n", BACKUP_SET_KEYS[i]);
    }
    out.print(b);
  }
#if ROOM_BATT_WARN_ACTIVE
  out.print(_batt_warn_on ? "room.batt warn on\r\n" : "room.batt warn off\r\n");
#endif
#if ROOM_NET_CONFIG_ACTIVE
  if (_netcfg) {
    snprintf(b, sizeof(b), "ntp.set %s\r\n", _netcfg->ntp_host);
    out.print(b);
    out.print("# Ethernet address (eth.ip / eth.dhcp) is not restored automatically: set it by hand if needed\r\n");
  }
#endif
}

bool MyMesh::restoreConfigLine(char* line, char* reply) {
  if (!restoreLineAllowed(line)) {
    strcpy(reply, "ERR - not allowed in a restore");
    return false;
  }
  handleCommand(0, line, reply);
  return true;
}
#endif

#if ROOM_RPT_ID_ACTIVE
/* ---------------- custom.7: separate advert intervals of the repeater identity ---------------- */
#define RPT_ADV_FILE "/room/rptadv"

void MyMesh::loadRptAdvert() {
  _rpt_adv_local = _rpt_adv_flood = -1;   // default: like the room (behaviour of custom.5/6)
  uint8_t buf[6];
  if (_post_store.readFile(RPT_ADV_FILE, buf, sizeof(buf)) == 6 && buf[0] == 'A' && buf[1] == 1) {
    int16_t l, f;
    memcpy(&l, &buf[2], 2); memcpy(&f, &buf[4], 2);
    if (l == -1 || l == 0 || (l >= 60 && l <= 240)) _rpt_adv_local = l;
    if (f == -1 || f == 0 || (f >= 3 && f <= 168)) _rpt_adv_flood = f;
  }
}

bool MyMesh::saveRptAdvert() {
  if (_post_store.getState() != PostStore::ST_OK) return false;
  uint8_t buf[6] = { 'A', 1 };
  memcpy(&buf[2], &_rpt_adv_local, 2); memcpy(&buf[4], &_rpt_adv_flood, 2);
  return _post_store.writeFileAtomic(RPT_ADV_FILE, buf, sizeof(buf));
}

// own timers only for own intervals; with 'room' the repeater advert follows the room advert (2 s later)
void MyMesh::updateRptAdvertTimers() {
  _next_rpt_local = _rpt_adv_local > 0 ? futureMillis((uint32_t)_rpt_adv_local * 60UL * 1000UL) : 0;
  _next_rpt_flood = _rpt_adv_flood > 0 ? futureMillis((uint32_t)_rpt_adv_flood * 3600UL * 1000UL) : 0;
}

bool MyMesh::rptHidden() const {
  int l = _rpt_adv_local < 0 ? _prefs.advert_interval : _rpt_adv_local;
  int f = _rpt_adv_flood < 0 ? _prefs.flood_advert_interval : _rpt_adv_flood;
  return l == 0 && f == 0;
}
#endif
