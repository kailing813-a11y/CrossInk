#include <gtest/gtest.h>

#include <cstring>
#include <string>
#include <vector>

#include "anki/AnkiQueue.h"

using namespace anki;

namespace {
void put(const char* path, const std::string& text) {
  Storage.put(path, std::vector<uint8_t>(text.begin(), text.end()));
}
std::string get(const char* path) {
  const auto& bytes = Storage.bytes(path);
  return std::string(bytes.begin(), bytes.end());
}

const char* kQueue =
    "{\"v\":1,\"b\":12,\"n\":2,\"ni\":1}\n"
    "{\"cid\":1712345678901,\"deck\":\"CrossInk::DDIA\",\"f\":\"Front\\n\\u001e0\",\"k\":\"\\u5e08\\u5c0a\","
    "\"img\":[\"0123456789abcdef0123.bmp\"]}\n"
    "{\"cid\":2,\"f\":\"Q\",\"k\":\"A\"}";  // last line without newline
}  // namespace

class AnkiQueueTest : public ::testing::Test {
 protected:
  void SetUp() override { Storage.reset(); }
};

TEST_F(AnkiQueueTest, ReadsHeaderAndCards) {
  put(QUEUE_PATH, kQueue);
  HalFile file;
  ASSERT_TRUE(Storage.openFileForRead("T", QUEUE_PATH, file));
  std::vector<char> line(QUEUE_LINE_MAX);
  size_t length = 0;
  ASSERT_EQ(readLine(file, line.data(), line.size(), length), LineResult::Ok);
  QueueHeader header;
  ASSERT_TRUE(parseHeader(line.data(), header));
  EXPECT_EQ(header.batch, 12u);
  EXPECT_EQ(header.count, 2u);
  const size_t firstCard = file.position();

  JsonDocument doc;
  Card card;
  ASSERT_EQ(readLine(file, line.data(), line.size(), length), LineResult::Ok);
  ASSERT_TRUE(parseCard(line.data(), doc, card));
  EXPECT_EQ(card.cid, 1712345678901ULL);
  EXPECT_STREQ(card.deck, "CrossInk::DDIA");
  EXPECT_STREQ(card.front,
               "Front\n\x1e"
               "0");
  EXPECT_STREQ(card.back, "\xe5\xb8\x88\xe5\xb0\x8a");
  ASSERT_EQ(card.imageCount, 1);
  EXPECT_STREQ(card.images[0], "0123456789abcdef0123.bmp");

  ASSERT_EQ(readLine(file, line.data(), line.size(), length), LineResult::Ok);
  ASSERT_TRUE(parseCard(line.data(), doc, card));
  EXPECT_EQ(card.cid, 2u);
  EXPECT_STREQ(card.deck, "");
  EXPECT_EQ(readLine(file, line.data(), line.size(), length), LineResult::Eof);

  // Re-reading a card by offset (how Again cards come back).
  ASSERT_TRUE(file.seek(firstCard));
  ASSERT_EQ(readLine(file, line.data(), line.size(), length), LineResult::Ok);
  ASSERT_TRUE(parseCard(line.data(), doc, card));
  EXPECT_EQ(card.cid, 1712345678901ULL);
}

TEST_F(AnkiQueueTest, LongLinesAndBadCards) {
  put(QUEUE_PATH, std::string(100, 'x') + "\nnext\n");
  HalFile file;
  ASSERT_TRUE(Storage.openFileForRead("T", QUEUE_PATH, file));
  char small[32];
  size_t length = 0;
  EXPECT_EQ(readLine(file, small, sizeof(small), length), LineResult::TooLong);

  JsonDocument doc;
  Card card;
  char bad1[] = "{\"cid\":1,\"f\":\"Q\",\"k\":\"A\",\"img\":[\"../../etc.bmp\"]}";
  EXPECT_FALSE(parseCard(bad1, doc, card));
  char bad2[] = "{\"cid\":0,\"f\":\"Q\",\"k\":\"A\"}";
  EXPECT_FALSE(parseCard(bad2, doc, card));
  char bad3[] = "not json";
  EXPECT_FALSE(parseCard(bad3, doc, card));
  char badHeader[] = "{\"v\":2,\"b\":1,\"n\":1}";
  QueueHeader header;
  EXPECT_FALSE(parseHeader(badHeader, header));
}

TEST_F(AnkiQueueTest, MediaNames) {
  EXPECT_TRUE(isValidMediaName("0123456789abcdef0123.bmp"));
  EXPECT_FALSE(isValidMediaName("0123456789ABCDEF0123.bmp"));
  EXPECT_FALSE(isValidMediaName("0123456789abcdef012.bmp"));
  EXPECT_FALSE(isValidMediaName("0123456789abcdef0123.png"));
  EXPECT_FALSE(isValidMediaName(nullptr));
}

TEST_F(AnkiQueueTest, ProgressRoundTrip) {
  Progress p;
  p.reset(5, 40);
  Pick pick{PickSource::File, 40, 0};
  recordAnswer(p, pick, Ease::Again, 90);
  ASSERT_TRUE(saveProgress(p));
  EXPECT_FALSE(Storage.exists(PROGRESS_TMP_PATH));
  Progress loaded;
  ASSERT_TRUE(loadProgress(loaded));
  EXPECT_TRUE(loaded.valid(5));
  EXPECT_EQ(loaded.nextOffset, 90u);
  EXPECT_EQ(loaded.againCount, 1);
  EXPECT_EQ(loaded.again[0].offset, 40u);

  put(PROGRESS_PATH, "short");
  EXPECT_FALSE(loadProgress(loaded));
}

TEST_F(AnkiQueueTest, GradesAppend) {
  ASSERT_TRUE(appendGrade("1,2,3,4,5\n", 10));
  ASSERT_TRUE(appendGrade("6,7,1,8,9\n", 10));
  EXPECT_EQ(get(GRADES_PATH), "1,2,3,4,5\n6,7,1,8,9\n");
}
