#pragma once

// custom.7: plausibility checks for SNTP answers (no Arduino dependencies, unit tested in test/test_sntp_check).

#include <stdint.h>
#include <string.h>

#define SNTP_PACKET_LEN        48
#define SNTP_NTP_TO_UNIX       2208988800UL
#define SNTP_MIN_EPOCH         1735689600UL                 // 2025-01-01
#define SNTP_MAX_YEARS_AFTER_BUILD  10                      // hard ceiling, see sntpCheckJump()
#define SNTP_MAX_STEP_SECS     (24UL * 3600UL)              // max forward step once synced in this boot

// Checks an SNTP server answer against the request we sent.
// 'sent_xmt' are the 8 (random) transmit timestamp bytes of our request; the server must echo
// them as originate timestamp (RFC 4330, bytes 24-31), so an off-path sender cannot forge answers.
// Returns NULL and sets *epoch (unix seconds, rounded) if the answer is usable, else an error text.
static inline const char* sntpCheckReply(const uint8_t* buf, int len, const uint8_t* sent_xmt, uint32_t* epoch) {
  if (len < SNTP_PACKET_LEN) return "short answer";
  if (memcmp(&buf[24], sent_xmt, 8) != 0) return "originate mismatch";
  uint8_t mode = buf[0] & 0x07, leap = buf[0] >> 6, stratum = buf[1];
  if (mode != 4 && mode != 5) return "invalid answer";
  if (leap == 3 || stratum < 1 || stratum > 15) return "server not synced";
  uint32_t secs = ((uint32_t)buf[40] << 24) | ((uint32_t)buf[41] << 16) | ((uint32_t)buf[42] << 8) | buf[43];
  if (secs <= SNTP_NTP_TO_UNIX) return "invalid answer";
  uint32_t e = secs - SNTP_NTP_TO_UNIX;
  if ((buf[44] & 0x80) != 0) e++;   // round by the fraction
  *epoch = e;
  return NULL;
}

// Parses a __DATE__ string ("Mmm dd yyyy") into unix seconds (00:00 UTC). Returns 0 on error.
static inline uint32_t sntpParseBuildDate(const char* d) {
  static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
  if (d == NULL || strlen(d) < 11) return 0;
  int mon = -1;
  for (int i = 0; i < 12; i++) {
    if (memcmp(d, &months[i * 3], 3) == 0) { mon = i; break; }
  }
  if (mon < 0) return 0;
  int day = (d[4] == ' ' ? 0 : d[4] - '0') * 10 + (d[5] - '0');
  int year = (d[7] - '0') * 1000 + (d[8] - '0') * 100 + (d[9] - '0') * 10 + (d[10] - '0');
  if (day < 1 || day > 31 || year < 1970 || year > 2105) return 0;
  // days since 1970-01-01 (civil-from-days inverse, valid for the Gregorian calendar)
  int y = year - (mon < 2 ? 1 : 0);
  int m = mon + 1;
  int era = y / 400;
  int yoe = y - era * 400;
  int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  long days = (long)era * 146097 + doe - 719468;
  return (uint32_t)days * 86400UL;
}

// Decides whether a network time may be applied to the clock.
//  - never before 2025 or before the firmware build date (minus one day for time zones)
//  - never more than SNTP_MAX_YEARS_AFTER_BUILD after the build date: a forged answer can push the
//    clock forward, and since the room clock never goes back (and is persisted), that would be permanent
//  - once an answer was accepted in this boot, the clock runs on its own and later answers only
//    correct drift: forward steps above SNTP_MAX_STEP_SECS are refused.
//    The first sync after boot/reflash may still move the clock forward by days or weeks.
// Returns NULL if acceptable, else an error text.
static inline const char* sntpCheckJump(uint32_t epoch, uint32_t now_ts, uint32_t build_ts, bool synced_in_boot) {
  uint32_t floor_ts = SNTP_MIN_EPOCH;
  if (build_ts > 86400UL && build_ts - 86400UL > floor_ts) floor_ts = build_ts - 86400UL;
  if (epoch < floor_ts) return "time before build date";
  uint32_t base = build_ts > SNTP_MIN_EPOCH ? build_ts : SNTP_MIN_EPOCH;
  uint32_t ceil_ts = base + (uint32_t)SNTP_MAX_YEARS_AFTER_BUILD * 366UL * 86400UL;
  if (epoch > ceil_ts) return "time implausibly far ahead";
  if (synced_in_boot && epoch > now_ts && epoch - now_ts > SNTP_MAX_STEP_SECS) return "jump too large";
  return NULL;
}
