#include "MemberStore.h"

#if ROOM_MEMBERS_ACTIVE

#include <Utils.h>

#define MEMBERS_FILE  "/room/members"

static_assert(sizeof(MemberRecord) == 148, "MemberRecord layout changed: bump MEMBER_MAGIC");

// custom.2 (v1) layout, for migration
struct __attribute__((packed)) MemberRecordV1 {
  uint32_t magic;
  uint8_t  pub_key[PUB_KEY_SIZE];
  char     alias[MEMBER_ALIAS_SIZE];
  uint8_t  role, flags;
  uint16_t reserved;
  uint8_t  pw_salt[8];
  uint8_t  pw_hash[32];
  uint32_t first_seen, last_activity, post_count, last_post_ts;
  uint32_t crc;
};
static_assert(sizeof(MemberRecordV1) == 124, "v1 layout");

MemberStore::MemberStore() : _num(0), _dirty(false), _store(NULL) {
  memset(_m, 0, sizeof(_m));
}

uint32_t MemberStore::calcCrc(const MemberRecord& r) {
  return PostStore::crc32((const uint8_t*)&r, offsetof(MemberRecord, crc));
}

int MemberStore::load(PostStore* store) {
  _store = (store && store->getState() == PostStore::ST_OK) ? store : NULL;
  _num = 0;
  _dirty = false;
  if (_store == NULL) return 0;

  int n = _store->readFile(MEMBERS_FILE, (uint8_t*)_m, sizeof(_m));
  if (n <= 0) { memset(_m, 0, sizeof(_m)); return 0; }

  // migrate a v1 file (custom.2): records are 124 bytes, magic MCM1
  if (n >= 4 && *(uint32_t*)_m == MEMBER_MAGIC_V1) {
    // convert in place, from the last record backwards (new records are larger than old ones)
    int cnt = n / (int)sizeof(MemberRecordV1);
    if (cnt > MAX_MEMBERS) cnt = MAX_MEMBERS;
    uint8_t* raw = (uint8_t*)_m;
    for (int i = cnt - 1; i >= 0; i--) {
      MemberRecordV1 o;
      memcpy(&o, raw + i * sizeof(MemberRecordV1), sizeof(o));
      MemberRecord r;
      memset(&r, 0, sizeof(r));
      if (o.magic == MEMBER_MAGIC_V1 && o.crc == PostStore::crc32((const uint8_t*)&o, offsetof(MemberRecordV1, crc))) {
        r.magic = MEMBER_MAGIC;
        memcpy(r.pub_key, o.pub_key, PUB_KEY_SIZE);
        memcpy(r.alias, o.alias, MEMBER_ALIAS_SIZE);
        r.role = o.role; r.flags = o.flags;
        memcpy(r.pw_salt, o.pw_salt, 8);
        memcpy(r.pw_hash, o.pw_hash, 32);
        r.first_seen = o.first_seen; r.last_activity = o.last_activity;
        r.post_count = o.post_count; r.last_post_ts = o.last_post_ts;
        if (r.alias[0]) r.flags |= MF_ALIAS_LOCKED;   // v1 aliases were set by the admin
        r.crc = calcCrc(r);
      }
      memcpy(&_m[i], &r, sizeof(r));   // invalid ones become empty (magic 0)
    }
    // compact
    _num = 0;
    for (int i = 0; i < cnt; i++) {
      if (_m[i].magic != MEMBER_MAGIC) continue;
      if (i != _num) _m[_num] = _m[i];
      _num++;
    }
    memset(&_m[_num], 0, sizeof(MemberRecord) * (MAX_MEMBERS - _num));
    _dirty = true;   // rewritten in the new format by the next save
    return _num;
  }

  // keep only valid records, compacted
  int total = n / (int)sizeof(MemberRecord);
  for (int i = 0; i < total; i++) {
    if (_m[i].magic == MEMBER_MAGIC && _m[i].crc == calcCrc(_m[i]) && _m[i].alias[MEMBER_ALIAS_SIZE - 1] == 0
        && _m[i].device_name[MEMBER_DEVNAME_SIZE - 1] == 0) {
      if (i != _num) _m[_num] = _m[i];
      _num++;
    }
  }
  memset(&_m[_num], 0, sizeof(MemberRecord) * (MAX_MEMBERS - _num));
  return _num;
}

bool MemberStore::save() {
  for (int i = 0; i < _num; i++) {
    _m[i].magic = MEMBER_MAGIC;
    _m[i].crc = calcCrc(_m[i]);
  }
  if (_store == NULL) return false;
  bool ok = _store->writeFileAtomic(MEMBERS_FILE, (const uint8_t*)_m, sizeof(MemberRecord) * _num);
  if (ok) _dirty = false;
  return ok;
}

MemberRecord* MemberStore::find(const uint8_t* pub_key) {
  for (int i = 0; i < _num; i++) {
    if (memcmp(_m[i].pub_key, pub_key, PUB_KEY_SIZE) == 0) return &_m[i];
  }
  return NULL;
}

MemberRecord* MemberStore::findByHexPrefix(const char* hex, bool* ambiguous) {
  *ambiguous = false;
  int hex_len = 0;
  while (hex[hex_len] && hex[hex_len] != ' ') hex_len++;
  if (hex_len < 8 || hex_len > PUB_KEY_SIZE * 2 || (hex_len & 1)) return NULL;

  uint8_t prefix[PUB_KEY_SIZE];
  char tmp[PUB_KEY_SIZE * 2 + 1];
  memcpy(tmp, hex, hex_len);
  tmp[hex_len] = 0;
  if (!mesh::Utils::fromHex(prefix, hex_len / 2, tmp)) return NULL;

  MemberRecord* found = NULL;
  for (int i = 0; i < _num; i++) {
    if (memcmp(_m[i].pub_key, prefix, hex_len / 2) == 0) {
      if (found) { *ambiguous = true; return NULL; }
      found = &_m[i];
    }
  }
  return found;
}

MemberRecord* MemberStore::resolve(const char* token, bool* ambiguous) {
  MemberRecord* m = findByHexPrefix(token, ambiguous);
  if (m || *ambiguous) return m;
  for (int pass = 0; pass < 2; pass++) {   // 0: alias, 1: device name
    MemberRecord* found = NULL;
    for (int i = 0; i < _num; i++) {
      const char* n = pass == 0 ? _m[i].alias : _m[i].device_name;
      if (n[0] && strcasecmp(n, token) == 0) {
        if (found) { *ambiguous = true; return NULL; }
        found = &_m[i];
      }
    }
    if (found) return found;
  }
  return NULL;
}

MemberRecord* MemberStore::getOrCreate(const uint8_t* pub_key, uint32_t now) {
  MemberRecord* m = find(pub_key);
  if (m) return m;

  if (_num >= MAX_MEMBERS) {
    // evict the least recently active entry that an admin has not configured
    int victim = -1;
    for (int i = 0; i < _num; i++) {
      if (_m[i].flags & (MF_EXPLICIT | MF_BLOCKED | MF_HAS_PW | MF_ALIAS_LOCKED)) continue;
      if (_m[i].alias[0]) continue;
      if (victim < 0 || _m[i].last_activity < _m[victim].last_activity) victim = i;
    }
    if (victim < 0) return NULL;   // register full of configured members
    m = &_m[victim];
  } else {
    m = &_m[_num++];
  }
  memset(m, 0, sizeof(*m));
  m->magic = MEMBER_MAGIC;
  memcpy(m->pub_key, pub_key, PUB_KEY_SIZE);
  m->role = 0;
  m->first_seen = clockPlausible(now) ? now : 0;
  _dirty = true;
  return m;
}

bool MemberStore::remove(const uint8_t* pub_key) {
  MemberRecord* m = find(pub_key);
  if (!m) return false;
  int i = m - _m;
  for (; i < _num - 1; i++) _m[i] = _m[i + 1];
  _num--;
  memset(&_m[_num], 0, sizeof(MemberRecord));
  _dirty = true;
  return true;
}

void MemberStore::setPassword(MemberRecord* m, const char* pw, const uint8_t salt[8]) {
  if (pw == NULL || pw[0] == 0) {
    memset(m->pw_salt, 0, sizeof(m->pw_salt));
    memset(m->pw_hash, 0, sizeof(m->pw_hash));
    m->flags &= ~(MF_HAS_PW | MF_NO_SHARED);
    return;
  }
  memcpy(m->pw_salt, salt, 8);
  mesh::Utils::sha256(m->pw_hash, sizeof(m->pw_hash), m->pw_salt, 8, (const uint8_t*)pw, strlen(pw));
  m->flags |= MF_HAS_PW;
}

bool MemberStore::checkPassword(const MemberRecord* m, const char* pw) {
  if (!(m->flags & MF_HAS_PW) || pw == NULL || pw[0] == 0) return false;
  uint8_t h[32];
  mesh::Utils::sha256(h, sizeof(h), m->pw_salt, 8, (const uint8_t*)pw, strlen(pw));
  uint8_t diff = 0;
  for (int i = 0; i < 32; i++) diff |= h[i] ^ m->pw_hash[i];   // constant time
  return diff == 0;
}

bool MemberStore::aliasTaken(const char* alias, const MemberRecord* except) {
  for (int i = 0; i < _num; i++) {
    if (&_m[i] == except || _m[i].alias[0] == 0) continue;
    if (strcasecmp(_m[i].alias, alias) == 0) return true;
  }
  return false;
}

bool MemberStore::isValidAlias(const char* alias) {
  size_t len = strlen(alias);
  if (len == 0 || len >= MEMBER_ALIAS_SIZE) return false;
  for (size_t i = 0; i < len; i++) {
    uint8_t c = (uint8_t)alias[i];
    if (c < 0x20 || c == 0x7F) return false;                          // control chars
    if (c == ',' || c == ';' || c == '"' || c == '\\' || c == '<' || c == '>' || c == '&') return false;
  }
  return true;
}

#endif
