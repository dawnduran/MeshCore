#pragma once

// custom.2: persistent participant register (aliases, roles, blocking, own passwords, statistics).
// Stored as /room/members in the post-store LittleFS (ExtraFS), written atomically (tmp + rename).
// Passwords are kept only as salted SHA-256, never in plain text.

#include "PostStore.h"

#if ROOM_PERSIST_ACTIVE && defined(ROOM_MEMBERS) && ROOM_MEMBERS

#define ROOM_MEMBERS_ACTIVE 1

#ifndef MAX_MEMBERS
  #define MAX_MEMBERS  64
#endif
#define MEMBER_ALIAS_SIZE   24      // incl. NUL
#define MEMBER_MAGIC_V1     0x314D434DUL   // "MCM1" (custom.2, 124 bytes)
#define MEMBER_MAGIC        0x324D434DUL   // "MCM2" (adds device name)
#define MEMBER_DEVNAME_SIZE 24

#define MF_BLOCKED     0x01   // no login, no posts, no pushes
#define MF_NO_SHARED   0x02   // shared room password not accepted for this member
#define MF_HAS_PW      0x04   // own password set
#define MF_EXPLICIT    0x08   // authorised by an admin: role is authoritative and persisted in the ACL
#define MF_ALIAS_LOCKED 0x10  // alias set by an admin: '/name' from the member is refused

struct __attribute__((packed)) MemberRecord {
  uint32_t magic;
  uint8_t  pub_key[PUB_KEY_SIZE];
  char     alias[MEMBER_ALIAS_SIZE];
  uint8_t  role;          // PERM_ACL_* (0..3)
  uint8_t  flags;         // MF_*
  uint16_t reserved;
  uint8_t  pw_salt[8];
  uint8_t  pw_hash[32];   // SHA-256(salt || password)
  uint32_t first_seen;    // 0 = unknown (clock not plausible at that time)
  uint32_t last_activity;
  uint32_t post_count;
  uint32_t last_post_ts;
  char     device_name[MEMBER_DEVNAME_SIZE];   // as advertised by the companion (automatic)
  uint32_t crc;
};

class MemberStore {
public:
  MemberStore();

  // load from fs (may be NULL: then the register works in RAM only)
  int load(PostStore* store);
  bool save();                       // atomic full write
  bool isDirty() const { return _dirty; }
  void markDirty() { _dirty = true; }

  int count() const { return _num; }
  MemberRecord* byIdx(int i) { return (i >= 0 && i < _num) ? &_m[i] : NULL; }
  MemberRecord* find(const uint8_t* pub_key);
  // resolve a hex prefix (>= 8 hex chars). Returns NULL and sets *ambiguous if more than one matches.
  MemberRecord* findByHexPrefix(const char* hex, bool* ambiguous);
  // resolve by hex prefix, else by alias, else by device name (case-insensitive, exact)
  MemberRecord* resolve(const char* token, bool* ambiguous);
  // find or create (evicts the least recently active non-explicit, non-blocked entry when full)
  MemberRecord* getOrCreate(const uint8_t* pub_key, uint32_t now);
  bool remove(const uint8_t* pub_key);

  static void setPassword(MemberRecord* m, const char* pw, const uint8_t salt[8]);
  static bool checkPassword(const MemberRecord* m, const char* pw);
  static bool isValidAlias(const char* alias);
  // alias already used by another member (case-insensitive)?
  bool aliasTaken(const char* alias, const MemberRecord* except);
  static bool clockPlausible(uint32_t t) { return t >= 1735689600UL; }   // >= 2025-01-01

  bool hasStorage() const { return _store != NULL; }
  // (re)attach storage after room.format; keeps the RAM content and marks it for saving
  void attach(PostStore* store) {
    _store = (store && store->getState() == PostStore::ST_OK) ? store : NULL;
    _dirty = true;
  }

private:
  MemberRecord _m[MAX_MEMBERS];
  int _num;
  bool _dirty;
  PostStore* _store;
  static uint32_t calcCrc(const MemberRecord& r);
};

#endif
