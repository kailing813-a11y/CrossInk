#include <gtest/gtest.h>

#include <cstring>

#include "anki/AnkiSession.h"

using namespace anki;

namespace {
// Lines of 100 bytes each starting after a 50-byte header.
uint32_t lineStart(int i) { return 50 + 100 * i; }
}  // namespace

TEST(AnkiSession, WalksFileInOrder) {
  Progress p;
  p.reset(7, lineStart(0));
  for (int i = 0; i < 3; ++i) {
    const Pick pick = pickNext(p, false);
    ASSERT_EQ(pick.source, PickSource::File);
    EXPECT_EQ(pick.offset, lineStart(i));
    recordAnswer(p, pick, Ease::Good, lineStart(i + 1));
  }
  EXPECT_EQ(p.finished, 3);
  EXPECT_EQ(pickNext(p, true).source, PickSource::Done);
}

TEST(AnkiSession, AgainComesBackAfterGap) {
  Progress p;
  p.reset(1, lineStart(0));
  Pick first = pickNext(p, false);
  recordAnswer(p, first, Ease::Again, lineStart(1));
  EXPECT_EQ(p.finished, 0);
  for (int i = 1; i <= AGAIN_GAP; ++i) {
    const Pick pick = pickNext(p, false);
    ASSERT_EQ(pick.source, PickSource::File) << i;
    recordAnswer(p, pick, Ease::Good, lineStart(i + 1));
  }
  const Pick back = pickNext(p, false);
  ASSERT_EQ(back.source, PickSource::Again);
  EXPECT_EQ(back.offset, lineStart(0));
  recordAnswer(p, back, Ease::Good, 0);
  EXPECT_EQ(p.againCount, 0);
  EXPECT_EQ(p.nextOffset, lineStart(AGAIN_GAP + 1));  // unchanged by the Again answer
}

TEST(AnkiSession, AgainCardsFinishTheSessionWhenFileRunsOut) {
  Progress p;
  p.reset(1, lineStart(0));
  recordAnswer(p, pickNext(p, false), Ease::Again, lineStart(1));
  const Pick pick = pickNext(p, true);
  ASSERT_EQ(pick.source, PickSource::Again);
  recordAnswer(p, pick, Ease::Again, 0);  // again and again: stays queued
  EXPECT_EQ(p.againCount, 1);
  recordAnswer(p, pickNext(p, true), Ease::Easy, 0);
  EXPECT_EQ(pickNext(p, true).source, PickSource::Done);
}

TEST(AnkiSession, FullAgainListFinishesCard) {
  Progress p;
  p.reset(1, lineStart(0));
  for (int i = 0; i < MAX_AGAIN + 2; ++i) {
    const Pick pick{PickSource::File, lineStart(i), 0};
    recordAnswer(p, pick, Ease::Again, lineStart(i + 1));
  }
  EXPECT_EQ(p.againCount, MAX_AGAIN);
  EXPECT_EQ(p.finished, 2);
}

TEST(AnkiSession, StampsNeverRepeat) {
  Progress p;
  EXPECT_EQ(nextStampMs(p, 1000), 1000u);
  EXPECT_EQ(nextStampMs(p, 1000), 1001u);
  EXPECT_EQ(nextStampMs(p, 5), 1002u);  // clock stepped back
  EXPECT_EQ(nextStampMs(p, 2000), 2000u);
}

TEST(AnkiSession, GradeLineRoundTrip) {
  char line[64];
  const size_t n = formatGradeLine(line, sizeof(line), 1712345678901ULL, 42, Ease::Hard, 1765432109876ULL, 3500);
  ASSERT_GT(n, 0u);
  EXPECT_STREQ(line, "1712345678901,42,2,1765432109876,3500\n");
  line[n - 1] = '\0';
  GradeRecord r;
  ASSERT_TRUE(parseGradeLine(line, r));
  EXPECT_EQ(r.cid, 1712345678901ULL);
  EXPECT_EQ(r.batch, 42u);
  EXPECT_EQ(r.ease, 2);
  EXPECT_EQ(r.unixMs, 1765432109876ULL);
  EXPECT_EQ(r.tookMs, 3500u);
  EXPECT_FALSE(parseGradeLine("1,2,9,3,4", r));
  EXPECT_FALSE(parseGradeLine("1,2,3,4,5x", r));
  EXPECT_FALSE(parseGradeLine("garbage", r));
  EXPECT_EQ(formatGradeLine(line, 8, 1, 1, Ease::Good, 1, 1), 0u);
}

TEST(AnkiSession, ProgressValidity) {
  Progress p;
  p.reset(3, 10);
  EXPECT_TRUE(p.valid(3));
  EXPECT_FALSE(p.valid(4));
  p.magic = 0;
  EXPECT_FALSE(p.valid(3));
}
