#pragma once

// custom.1: persistent ring storage for room-server posts.
//
// Posts are kept in a dedicated LittleFS instance ("ExtraFS", flash 0xD4000..0xED000,
// the same region the official companion firmware uses), separate from InternalFS
// (identity, prefs, ACL, regions), so the existing configuration is never touched.
//
// On-flash layout: POST_STORE_NUM_SEGS segment files of POST_STORE_SEG_RECS fixed-size
// records each. A record carries a global sequence number and a CRC32. A segment is only
// recreated when the ring wraps onto it, so a single post costs one small append, never a
// rewrite of the whole store. LittleFS commits each append atomically on close; the CRC and
// sequence checks additionally reject anything stale or damaged during recovery.

#include <Arduino.h>

#if defined(ROOM_PERSIST_POSTS) && ROOM_PERSIST_POSTS && defined(NRF52_PLATFORM)

#include <Mesh.h>

#define ROOM_PERSIST_ACTIVE 1

#ifndef POST_STORE_SEG_RECS
  #define POST_STORE_SEG_RECS   16
#endif
#ifndef POST_STORE_CAPACITY
  #define POST_STORE_CAPACITY   256
#endif
// one spare segment, so that at least POST_STORE_CAPACITY records survive while the oldest segment is recycled
#define POST_STORE_NUM_SEGS   ((POST_STORE_CAPACITY + POST_STORE_SEG_RECS - 1) / POST_STORE_SEG_RECS + 1)

#define POST_STORE_TEXT_SIZE  152   // == MAX_POST_TEXT_LEN+1 of the room server
#define POST_STORE_MAGIC      0x3150434DUL   // "MCP1" (format version 1)

struct __attribute__((packed)) PostRecord {
  uint32_t magic;
  uint32_t seq;
  uint32_t timestamp;
  uint8_t  author[PUB_KEY_SIZE];
  uint8_t  text_len;
  uint8_t  flags;      // reserved, 0
  uint16_t reserved;   // reserved, 0
  char     text[POST_STORE_TEXT_SIZE];
  uint32_t crc;        // CRC32 over all preceding bytes
};

class PostStore {
public:
  enum State : uint8_t { ST_DISABLED = 0, ST_UNFORMATTED, ST_OK, ST_ERROR };

  typedef void (*RecoverFn)(void* ctx, uint32_t seq, uint32_t timestamp, const uint8_t* author, const char* text);

  struct Stats {
    uint16_t recovered;     // valid records loaded at boot
    uint16_t crc_errors;    // damaged records skipped at boot
    uint16_t stale;         // valid but outdated records skipped at boot
    uint16_t write_errors;  // failed appends since boot
    uint32_t writes;        // successful appends since boot
    uint16_t last_write_ms; // duration of the last append (flash commit included)
    uint16_t max_write_ms;  // longest append since boot
  };

  PostStore();

  // Mount the store. Never formats: an unreadable region leaves the store in ST_UNFORMATTED.
  bool begin();

  // Scan all segments, call fn for the newest 'max_records' valid records in ascending seq order.
  // Returns number of records delivered. next_seq/max_ts receive the values to continue from.
  int recover(RecoverFn fn, void* ctx, uint32_t max_records, uint32_t* next_seq, uint32_t* max_ts);

  bool append(uint32_t seq, uint32_t timestamp, const uint8_t* author, const char* text);

  bool removeAllPosts();   // destructive: deletes all segment files (keeps clock checkpoint)
  bool formatRegion();     // destructive: erases and formats the whole ExtraFS region

  bool saveClock(uint32_t t);
  bool loadClock(uint32_t* t);
  bool clearClock();

  // generic helpers for other custom modules (files under /room)
  bool writeFileAtomic(const char* path, const uint8_t* data, size_t len);   // tmp + rename
  int  readFile(const char* path, uint8_t* dest, size_t max_len);            // bytes read, -1 if missing
  static uint32_t crc32(const uint8_t* data, size_t len);

  State getState() const { return _state; }
  const char* getStateName() const;
  const Stats& getStats() const { return _stats; }
  bool getUsage(uint32_t* used_bytes, uint32_t* total_bytes);

private:
  State _state;
  Stats _stats;

  bool appendInt(uint32_t seq, uint32_t timestamp, const uint8_t* author, const char* text);
  static void segName(char* dest, int seg);
  static bool isValid(const PostRecord& r);
};

#endif
