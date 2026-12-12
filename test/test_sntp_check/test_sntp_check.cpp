#include <gtest/gtest.h>
#include "helpers/SntpCheck.h"

static const uint8_t XMT[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};

// builds a server answer (mode 4, stratum 2) for the given unix time, echoing 'orig'
static void makeReply(uint8_t* buf, uint32_t unix_secs, const uint8_t* orig) {
  memset(buf, 0, SNTP_PACKET_LEN);
  buf[0] = 0x24;   // LI=0, VN=4, mode 4
  buf[1] = 2;
  memcpy(&buf[24], orig, 8);
  uint32_t ntp = unix_secs + SNTP_NTP_TO_UNIX;
  buf[40] = ntp >> 24; buf[41] = ntp >> 16; buf[42] = ntp >> 8; buf[43] = ntp;
}

TEST(SntpCheckReply, AcceptsMatchingAnswer) {
  uint8_t buf[SNTP_PACKET_LEN];
  makeReply(buf, 1800000000UL, XMT);
  uint32_t epoch = 0;
  EXPECT_EQ(nullptr, sntpCheckReply(buf, SNTP_PACKET_LEN, XMT, &epoch));
  EXPECT_EQ(1800000000UL, epoch);
}

TEST(SntpCheckReply, RoundsByFraction) {
  uint8_t buf[SNTP_PACKET_LEN];
  makeReply(buf, 1800000000UL, XMT);
  buf[44] = 0x80;
  uint32_t epoch = 0;
  EXPECT_EQ(nullptr, sntpCheckReply(buf, SNTP_PACKET_LEN, XMT, &epoch));
  EXPECT_EQ(1800000001UL, epoch);
}

TEST(SntpCheckReply, RejectsWrongOriginate) {
  uint8_t buf[SNTP_PACKET_LEN];
  uint8_t other[8] = {0};
  makeReply(buf, 4102444800UL, other);   // forged: 2100-01-01, originate not ours
  uint32_t epoch = 0;
  EXPECT_STREQ("originate mismatch", sntpCheckReply(buf, SNTP_PACKET_LEN, XMT, &epoch));
  EXPECT_EQ(0u, epoch);
}

TEST(SntpCheckReply, RejectsShortAndBadMode) {
  uint8_t buf[SNTP_PACKET_LEN];
  uint32_t epoch = 0;
  makeReply(buf, 1800000000UL, XMT);
  EXPECT_STREQ("short answer", sntpCheckReply(buf, 47, XMT, &epoch));
  buf[0] = 0x23;   // mode 3 (client)
  EXPECT_STREQ("invalid answer", sntpCheckReply(buf, SNTP_PACKET_LEN, XMT, &epoch));
  buf[0] = 0xE4;   // LI=3 (not synced)
  EXPECT_STREQ("server not synced", sntpCheckReply(buf, SNTP_PACKET_LEN, XMT, &epoch));
  buf[0] = 0x24; buf[1] = 0;   // kiss of death
  EXPECT_STREQ("server not synced", sntpCheckReply(buf, SNTP_PACKET_LEN, XMT, &epoch));
}

TEST(SntpBuildDate, ParsesDateMacroFormat) {
  EXPECT_EQ(1764720000UL, sntpParseBuildDate("Dec  3 2025"));
  EXPECT_EQ(1796256000UL, sntpParseBuildDate("Dec  3 2026"));
  EXPECT_EQ(1709164800UL, sntpParseBuildDate("Feb 29 2024"));
  EXPECT_EQ(0u, sntpParseBuildDate("Foo  1 2026"));
  EXPECT_EQ(0u, sntpParseBuildDate(""));
  EXPECT_NE(0u, sntpParseBuildDate(__DATE__));
}

static const uint32_t BUILD = 1796256000UL;   // 2026-12-03
static const uint32_t DAY = 86400UL;

TEST(SntpCheckJump, FirstSyncMayCatchUpWeeks) {
  // after a reflash the clock restarts at the last checkpoint, e.g. 6 weeks behind
  uint32_t now_ts = BUILD + 10 * DAY;
  EXPECT_EQ(nullptr, sntpCheckJump(now_ts + 42 * DAY, now_ts, BUILD, false));
}

TEST(SntpCheckJump, RejectsFarFuture) {
  EXPECT_STREQ("time implausibly far ahead", sntpCheckJump(4102444800UL, BUILD, BUILD, false));   // 2100
  EXPECT_EQ(nullptr, sntpCheckJump(BUILD + 9 * 365 * DAY, BUILD, BUILD, false));
}

TEST(SntpCheckJump, RejectsBeforeBuild) {
  EXPECT_STREQ("time before build date", sntpCheckJump(BUILD - 30 * DAY, BUILD, BUILD, false));
  EXPECT_STREQ("time before build date", sntpCheckJump(1700000000UL, 1700000000UL, 0, false));   // < 2025, no build date
  EXPECT_EQ(nullptr, sntpCheckJump(BUILD - 3600, BUILD, BUILD, false));   // time zone slack
}

TEST(SntpCheckJump, LimitsStepOnceSynced) {
  uint32_t now_ts = BUILD + 100 * DAY;
  EXPECT_EQ(nullptr, sntpCheckJump(now_ts + 300, now_ts, BUILD, true));          // drift
  EXPECT_EQ(nullptr, sntpCheckJump(now_ts - 300, now_ts, BUILD, true));          // clock ahead: left as is by caller
  EXPECT_STREQ("jump too large", sntpCheckJump(now_ts + 2 * DAY, now_ts, BUILD, true));
  EXPECT_EQ(nullptr, sntpCheckJump(now_ts + 2 * DAY, now_ts, BUILD, false));
}

int main(int argc, char **argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
