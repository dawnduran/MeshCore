#pragma once
// custom.7: network-friendly synchronisation policy of the room server.
//
// Pure helpers without Arduino dependencies (host-testable, see SyncPolicy_hosttest.cpp):
//  - the three operator settings (store size, history on first login, catch-up on re-login)
//    plus the history path option, with their persistent encoding (/room/sync)
//  - the start cursor of a sync session (how many stored posts a client gets after a login)
//  - a token bucket for the airtime that history pushes may use
//  - the whitelist for configuration restore lines

#include <stdint.h>
#include <string.h>

#define SYNC_STORE_MAX_DEF      256   // persistent posts (1..256)
#define SYNC_HIST_FIRST_DEF     5     // history posts on a first login (0..32)
#define SYNC_HIST_RELOGIN_DEF   10    // catch-up posts on a re-login (0..32)
#define SYNC_HIST_LIMIT         32

#define HIST_PATH_DIRECT        0     // history only over a known direct path (default)
#define HIST_PATH_FLOOD         1     // history may be flooded when no path is known

struct SyncSettings {
  uint16_t store_max;     // 1..256
  uint8_t  hist_first;    // 0..32
  uint8_t  hist_relogin;  // 0..32
  uint8_t  hist_path;     // HIST_PATH_*
  uint32_t floor_seq;     // posts with a lower sequence number were removed by reducing store_max
};

static inline void syncDefaults(SyncSettings* s) {
  s->store_max = SYNC_STORE_MAX_DEF;
  s->hist_first = SYNC_HIST_FIRST_DEF;
  s->hist_relogin = SYNC_HIST_RELOGIN_DEF;
  s->hist_path = HIST_PATH_DIRECT;
  s->floor_seq = 0;
}

#define SYNC_FILE_LEN  12

// layout: 'S', version 1, store_max(2), hist_first, hist_relogin, hist_path, reserved, floor_seq(4)
static inline int syncEncode(const SyncSettings* s, uint8_t* buf) {
  buf[0] = 'S'; buf[1] = 1;
  buf[2] = s->store_max & 0xFF; buf[3] = s->store_max >> 8;
  buf[4] = s->hist_first; buf[5] = s->hist_relogin; buf[6] = s->hist_path; buf[7] = 0;
  memcpy(&buf[8], &s->floor_seq, 4);
  return SYNC_FILE_LEN;
}

// false (and defaults in *s) for missing, damaged or out-of-range data
static inline bool syncDecode(const uint8_t* buf, int len, SyncSettings* s) {
  syncDefaults(s);
  if (len != SYNC_FILE_LEN || buf[0] != 'S' || buf[1] != 1) return false;
  uint16_t sm = buf[2] | (buf[3] << 8);
  if (sm < 1 || sm > SYNC_STORE_MAX_DEF || buf[4] > SYNC_HIST_LIMIT || buf[5] > SYNC_HIST_LIMIT || buf[6] > HIST_PATH_FLOOD) return false;
  s->store_max = sm; s->hist_first = buf[4]; s->hist_relogin = buf[5]; s->hist_path = buf[6];
  memcpy(&s->floor_seq, &buf[8], 4);
  return true;
}

// Start cursor of a sync session (login, or first activity after a reboot).
//   ts_others:      timestamps of the stored posts NOT written by this client, ascending (n entries)
//   client_since:   'sync since' the client sent (0 = new contact / never received anything)
//   stored_since:   the server's cursor for this key (advanced only by ACKs, kept in the ACL)
// The later of both is the base: what the client acknowledged is never sent again, so repeated
// logins cannot repeat a history transfer. Only the newest 'limit' posts after the base are kept
// pending (first login: hist_first, otherwise hist_relogin); the older ones are skipped, i.e. NOT
// delivered (counted in *skipped, never as delivered).
static inline uint32_t syncStartCursor(const uint32_t* ts_others, int n, uint32_t client_since, uint32_t stored_since,
                                       uint8_t hist_first, uint8_t hist_relogin, bool* first, uint16_t* skipped) {
  uint32_t base = client_since > stored_since ? client_since : stored_since;
  *first = (base == 0);
  uint8_t limit = *first ? hist_first : hist_relogin;
  int pending = 0;
  for (int i = n - 1; i >= 0 && ts_others[i] > base; i--) pending++;
  *skipped = 0;
  if (pending <= limit) return base;
  *skipped = (uint16_t)(pending - limit);
  // newest 'limit' posts stay pending: cursor = timestamp of the newest skipped post
  return ts_others[n - limit - 1];
}

// Token bucket for history airtime (milliseconds of airtime per hour, burst = one hour's share)
struct AirBucket {
  uint32_t tokens_ms;
  uint32_t per_hour_ms;
  uint32_t last_ms;
};

static inline void airInit(AirBucket* b, uint32_t per_hour_ms, uint32_t now_ms) {
  b->per_hour_ms = per_hour_ms; b->tokens_ms = per_hour_ms; b->last_ms = now_ms;
}
static inline void airRefill(AirBucket* b, uint32_t now_ms) {
  uint32_t elapsed = now_ms - b->last_ms;
  uint64_t add = (uint64_t)elapsed * b->per_hour_ms / 3600000UL;
  if (add == 0) return;   // keep last_ms, so small steps still add up
  b->last_ms = now_ms;
  uint64_t t = b->tokens_ms + add;
  b->tokens_ms = t > b->per_hour_ms ? b->per_hour_ms : (uint32_t)t;
}
static inline bool airCanSpend(AirBucket* b, uint32_t est_ms, uint32_t now_ms) {
  airRefill(b, now_ms);
  return b->tokens_ms >= est_ms;
}
static inline void airSpend(AirBucket* b, uint32_t ms) {
  b->tokens_ms = ms > b->tokens_ms ? 0 : b->tokens_ms - ms;
}

// 'set' keys written by the configuration backup and accepted by restore. Secrets are never
// part of it: no private keys, no admin/room/read-only passwords, no member passwords.
static const char* const BACKUP_SET_KEYS[] = {
  "name", "owner.info", "lat", "lon", "advert.loc", "advert.interval", "flood.advert.interval",
  "allow.read.only", "tx", "af", "radio.rxgain", "cad", "int.thresh", "agc.reset.interval",
  "repeat", "repeater.name", "loop.detect", "flood.max", "flood.max.unscoped", "flood.max.advert",
  "txdelay", "direct.txdelay", "rxdelay", "multi.acks", "path.hash.mode",
  "rpt.advert.interval", "rpt.flood.advert.interval",
  "room.store.max", "room.hist.first", "room.hist.relogin", "room.hist.path",
  "radio",   // last: takes effect after a reboot
};
#define BACKUP_SET_KEY_COUNT  (sizeof(BACKUP_SET_KEYS) / sizeof(BACKUP_SET_KEYS[0]))

// true if 'line' is an allowed restore line: "set <key> <value>" with a whitelisted key,
// "room.batt warn on|off" or "ntp.set <host>". Comments (#) and blank lines are not allowed here
// (the caller skips them).
static inline bool restoreLineAllowed(const char* line) {
  if (line == NULL) return false;
  for (const char* p = line; *p; p++) if ((uint8_t)*p < 0x20) return false;   // one line, printable
  if (strcmp(line, "room.batt warn on") == 0 || strcmp(line, "room.batt warn off") == 0) return true;
  if (strncmp(line, "ntp.set ", 8) == 0 && line[8] != 0 && strchr(line + 8, ' ') == NULL) return true;
  if (strncmp(line, "set ", 4) != 0) return false;
  const char* k = line + 4;
  for (unsigned i = 0; i < BACKUP_SET_KEY_COUNT; i++) {
    size_t n = strlen(BACKUP_SET_KEYS[i]);
    if (strncmp(k, BACKUP_SET_KEYS[i], n) == 0 && k[n] == ' ' && k[n + 1] != 0) return true;
  }
  return false;
}
