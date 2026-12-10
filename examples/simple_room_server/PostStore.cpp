#include "PostStore.h"

#if defined(ROOM_PERSIST_POSTS) && ROOM_PERSIST_POSTS && defined(NRF52_PLATFORM)

#include <CustomLFS.h>

using namespace Adafruit_LittleFS_Namespace;

#ifndef ROOM_FS_ADDR
  #define ROOM_FS_ADDR   0xD4000   // same region as the companion firmware's ExtraFS
#endif
#ifndef ROOM_FS_SIZE
  #define ROOM_FS_SIZE   0x19000   // 100 KB, ends at 0xED000 where InternalFS begins
#endif
#ifndef ROOM_FS_BLOCK
  #define ROOM_FS_BLOCK  128
#endif

#define POST_DIR        "/room"
#define CLOCK_FILE      "/room/clock"
#define CLOCK_FILE_TMP  "/room/clock.tmp"

static CustomLFS RoomFS(ROOM_FS_ADDR, ROOM_FS_SIZE, ROOM_FS_BLOCK);

// provided by the nRF52 linker script: end of code and size of initialised data (loaded from flash)
extern uint32_t __etext;
extern uint32_t __data_start__;
extern uint32_t __data_end__;

static uintptr_t imageEnd() {
  return (uintptr_t)&__etext + ((uintptr_t)&__data_end__ - (uintptr_t)&__data_start__);
}

static_assert(sizeof(PostRecord) == 204, "PostRecord layout changed: bump POST_STORE_MAGIC");

PostStore::PostStore() : _state(ST_DISABLED) {
  memset(&_stats, 0, sizeof(_stats));
}

const char* PostStore::getStateName() const {
  switch (_state) {
    case ST_UNFORMATTED: return "unformatted";
    case ST_OK: return "ok";
    case ST_ERROR: return "error";
    default: return "disabled";
  }
}

bool PostStore::begin() {
  // Safety net: refuse to touch the region if the firmware image itself reaches into it
  // (i.e. it was linked without the *_extrafs.ld linker script).
  uintptr_t image_end = imageEnd();
  if (image_end > ROOM_FS_ADDR) {
    _state = ST_ERROR;
    return false;
  }
  // Mount only. CustomLFS::begin() would erase+format on failure, which we must not do silently.
  if (!RoomFS.Adafruit_LittleFS::begin()) {
    _state = ST_UNFORMATTED;
    return false;
  }
  if (!RoomFS.exists(POST_DIR)) {
    RoomFS.mkdir(POST_DIR);
  }
  _state = ST_OK;
  return true;
}

void PostStore::segName(char* dest, int seg) {
  sprintf(dest, POST_DIR "/s%02d", seg);
}

uint32_t PostStore::crc32(const uint8_t* data, size_t len) {
  uint32_t crc = 0xFFFFFFFF;
  while (len--) {
    crc ^= *data++;
    for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320UL & (0 - (crc & 1)));
  }
  return ~crc;
}

bool PostStore::isValid(const PostRecord& r) {
  if (r.magic != POST_STORE_MAGIC) return false;
  if (r.text_len >= POST_STORE_TEXT_SIZE) return false;
  if (r.text[r.text_len] != 0) return false;
  return crc32((const uint8_t*)&r, offsetof(PostRecord, crc)) == r.crc;
}

int PostStore::recover(RecoverFn fn, void* ctx, uint32_t max_records, uint32_t* next_seq, uint32_t* max_ts) {
  *next_seq = 0;
  *max_ts = 0;
  if (_state != ST_OK) return 0;

  PostRecord r;
  char name[16];
  bool found = false;
  uint32_t max_seq = 0;

  // pass 1: find newest sequence number
  for (int seg = 0; seg < POST_STORE_NUM_SEGS; seg++) {
    segName(name, seg);
    File f = RoomFS.open(name, FILE_O_READ);
    if (!f) continue;
    while (f.read((uint8_t*)&r, sizeof(r)) == sizeof(r)) {
      if (!isValid(r)) { _stats.crc_errors++; continue; }
      if ((r.seq / POST_STORE_SEG_RECS) % POST_STORE_NUM_SEGS != (uint32_t)seg) { _stats.stale++; continue; }
      if (!found || r.seq > max_seq) { max_seq = r.seq; found = true; }
      if (r.timestamp > *max_ts) *max_ts = r.timestamp;
    }
    f.close();
  }
  if (!found) return 0;

  uint32_t lower = (max_seq + 1 >= max_records) ? (max_seq + 1 - max_records) : 0;
  int count = 0;

  // pass 2: deliver the newest max_records records
  for (int seg = 0; seg < POST_STORE_NUM_SEGS; seg++) {
    segName(name, seg);
    File f = RoomFS.open(name, FILE_O_READ);
    if (!f) continue;
    while (f.read((uint8_t*)&r, sizeof(r)) == sizeof(r)) {
      if (!isValid(r)) continue;   // already counted in pass 1
      if ((r.seq / POST_STORE_SEG_RECS) % POST_STORE_NUM_SEGS != (uint32_t)seg) continue;
      if (r.seq < lower || r.seq > max_seq) { _stats.stale++; continue; }
      fn(ctx, r.seq, r.timestamp, r.author, r.text);
      count++;
    }
    f.close();
  }
  _stats.recovered = count;
  *next_seq = max_seq + 1;
  return count;
}

bool PostStore::append(uint32_t seq, uint32_t timestamp, const uint8_t* author, const char* text) {
  if (_state != ST_OK) return false;
  unsigned long t0 = millis();
  bool ok = appendInt(seq, timestamp, author, text);
  unsigned long dt = millis() - t0;
  _stats.last_write_ms = dt > 0xFFFF ? 0xFFFF : (uint16_t)dt;
  if (_stats.last_write_ms > _stats.max_write_ms) _stats.max_write_ms = _stats.last_write_ms;
  return ok;
}

bool PostStore::appendInt(uint32_t seq, uint32_t timestamp, const uint8_t* author, const char* text) {

  PostRecord r;
  memset(&r, 0, sizeof(r));
  r.magic = POST_STORE_MAGIC;
  r.seq = seq;
  r.timestamp = timestamp;
  memcpy(r.author, author, PUB_KEY_SIZE);
  size_t len = strnlen(text, POST_STORE_TEXT_SIZE - 1);
  memcpy(r.text, text, len);
  r.text_len = (uint8_t)len;
  r.crc = crc32((const uint8_t*)&r, offsetof(PostRecord, crc));

  char name[16];
  int seg = (seq / POST_STORE_SEG_RECS) % POST_STORE_NUM_SEGS;
  segName(name, seg);

  // Recycle the segment if it is empty-slot 0, or still holds records of an older ring cycle.
  bool recycle = (seq % POST_STORE_SEG_RECS) == 0;
  if (!recycle && RoomFS.exists(name)) {
    File f = RoomFS.open(name, FILE_O_READ);
    if (f) {
      PostRecord first;
      if (f.read((uint8_t*)&first, sizeof(first)) == sizeof(first)) {
        if (!isValid(first) || first.seq / POST_STORE_SEG_RECS != seq / POST_STORE_SEG_RECS) recycle = true;
      }
      if (f.size() >= 2 * POST_STORE_SEG_RECS * sizeof(PostRecord)) recycle = true;  // bound growth
      f.close();
    }
  }
  if (recycle && RoomFS.exists(name)) {
    RoomFS.remove(name);   // drops the oldest POST_STORE_SEG_RECS records of the ring (intended overwrite)
  }

  File f = RoomFS.open(name, FILE_O_WRITE);   // opens at end (append)
  if (!f) { _stats.write_errors++; return false; }
  // A previously failed (short) write would shift every following record. Pad the file up to the
  // next record boundary first; the padding is rejected by the CRC check during recovery.
  uint32_t misalign = f.size() % sizeof(PostRecord);
  if (misalign) {
    uint8_t zeros[32];
    memset(zeros, 0, sizeof(zeros));
    uint32_t pad = sizeof(PostRecord) - misalign;
    while (pad > 0) {
      uint32_t n = pad < sizeof(zeros) ? pad : sizeof(zeros);
      if (f.write(zeros, n) != n) { f.close(); _stats.write_errors++; return false; }
      pad -= n;
    }
  }
  bool ok = f.write((const uint8_t*)&r, sizeof(r)) == sizeof(r);
  f.close();   // LittleFS commits here
  if (ok) _stats.writes++; else _stats.write_errors++;
  return ok;
}

bool PostStore::removeAllPosts() {
  if (_state != ST_OK) return false;
  char name[16];
  bool ok = true;
  for (int seg = 0; seg < POST_STORE_NUM_SEGS; seg++) {
    segName(name, seg);
    if (RoomFS.exists(name) && !RoomFS.remove(name)) ok = false;
  }
  return ok;
}

bool PostStore::formatRegion() {
  uintptr_t image_end = imageEnd();
  if (image_end > ROOM_FS_ADDR) return false;   // never erase our own code
  if (!RoomFS.formatRegion()) { _state = ST_ERROR; return false; }
  if (!RoomFS.Adafruit_LittleFS::begin()) { _state = ST_ERROR; return false; }
  RoomFS.mkdir(POST_DIR);
  memset(&_stats, 0, sizeof(_stats));
  _state = ST_OK;
  return true;
}

bool PostStore::saveClock(uint32_t t) {
  if (_state != ST_OK) return false;
  uint32_t buf[2] = { t, crc32((const uint8_t*)&t, 4) };
  if (RoomFS.exists(CLOCK_FILE_TMP)) RoomFS.remove(CLOCK_FILE_TMP);
  File f = RoomFS.open(CLOCK_FILE_TMP, FILE_O_WRITE);
  if (!f) return false;
  bool ok = f.write((const uint8_t*)buf, sizeof(buf)) == sizeof(buf);
  f.close();
  if (!ok) return false;
  return RoomFS.rename(CLOCK_FILE_TMP, CLOCK_FILE);   // atomic replace in LittleFS
}

bool PostStore::loadClock(uint32_t* t) {
  if (_state != ST_OK) return false;
  File f = RoomFS.open(CLOCK_FILE, FILE_O_READ);
  if (!f) return false;
  uint32_t buf[2];
  bool ok = f.read((uint8_t*)buf, sizeof(buf)) == sizeof(buf);
  f.close();
  if (!ok || crc32((const uint8_t*)&buf[0], 4) != buf[1]) return false;
  *t = buf[0];
  return true;
}

bool PostStore::clearClock() {
  if (_state != ST_OK) return false;
  return !RoomFS.exists(CLOCK_FILE) || RoomFS.remove(CLOCK_FILE);
}

bool PostStore::writeFileAtomic(const char* path, const uint8_t* data, size_t len) {
  if (_state != ST_OK) return false;
  char tmp[40];
  snprintf(tmp, sizeof(tmp), "%s.tmp", path);
  if (RoomFS.exists(tmp)) RoomFS.remove(tmp);
  File f = RoomFS.open(tmp, FILE_O_WRITE);
  if (!f) return false;
  bool ok = f.write(data, len) == len;
  f.close();
  if (!ok) { RoomFS.remove(tmp); return false; }
  return RoomFS.rename(tmp, path);   // atomic replace in LittleFS
}

int PostStore::readFile(const char* path, uint8_t* dest, size_t max_len) {
  if (_state != ST_OK) return -1;
  File f = RoomFS.open(path, FILE_O_READ);
  if (!f) return -1;
  int n = f.read(dest, max_len);
  f.close();
  return n;
}

static int countBlock(void* data, lfs_block_t block) {
  (void)block;
  (*(uint32_t*)data)++;
  return 0;
}

bool PostStore::getUsage(uint32_t* used_bytes, uint32_t* total_bytes) {
  *total_bytes = ROOM_FS_SIZE;
  *used_bytes = 0;
  if (_state != ST_OK) return false;
  uint32_t blocks = 0;
  RoomFS._lockFS();
  int err = lfs_traverse(RoomFS._getFS(), countBlock, &blocks);
  RoomFS._unlockFS();
  if (err) return false;
  *used_bytes = blocks * ROOM_FS_BLOCK;
  return true;
}

#endif
