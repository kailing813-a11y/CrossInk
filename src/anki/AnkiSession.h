#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>

// Pure review-session bookkeeping for the Anki queue: which card comes next and
// where "Again" cards come back. No I/O here, so it is covered by native tests
// (test/anki_session). The device does no spaced-repetition scheduling of its
// own: the bridge replays every logged grade into Anki, which schedules.
namespace anki {

enum class Ease : uint8_t { Reject = 0, Again = 1, Hard = 2, Good = 3, Easy = 4 };

// An "Again" card returns after this many other answers, standing in for an
// Anki learning step without needing a clock.
inline constexpr uint16_t AGAIN_GAP = 10;
inline constexpr uint8_t MAX_AGAIN = 32;

struct AgainEntry {
  uint32_t offset;  // byte offset of the card's line in queue.jsonl
  uint16_t dueAt;   // value of `shown` at which it may come back
  uint16_t reserved;
};

// Persisted as-is (POD) in progress.bin; bump VERSION when the layout changes.
struct Progress {
  static constexpr uint32_t MAGIC = 0x314B4E41;  // "ANK1"
  static constexpr uint16_t VERSION = 1;
  uint32_t magic = MAGIC;
  uint16_t version = VERSION;
  uint16_t againCount = 0;
  uint32_t batch = 0;
  uint32_t nextOffset = 0;  // first card line never shown yet
  uint16_t shown = 0;       // answers given in this batch
  uint16_t finished = 0;    // cards that will not come back this session
  uint64_t lastStampMs = 0;
  AgainEntry again[MAX_AGAIN] = {};

  bool valid(uint32_t expectedBatch) const {
    return magic == MAGIC && version == VERSION && batch == expectedBatch && againCount <= MAX_AGAIN;
  }

  void reset(uint32_t newBatch, uint32_t firstCardOffset) {
    *this = Progress{};
    batch = newBatch;
    nextOffset = firstCardOffset;
  }
};

enum class PickSource : uint8_t { Again, File, Done };

struct Pick {
  PickSource source = PickSource::Done;
  uint32_t offset = 0;
  uint8_t againIndex = 0;
};

// Next card: an Again card that is due, else the next unseen line, else the
// earliest Again card (the session's tail), else nothing.
inline Pick pickNext(const Progress& p, const bool fileExhausted) {
  int earliest = -1;
  for (int i = 0; i < p.againCount; ++i) {
    if (earliest < 0 || p.again[i].dueAt < p.again[earliest].dueAt) earliest = i;
  }
  if (earliest >= 0 && (p.again[earliest].dueAt <= p.shown || fileExhausted)) {
    return {PickSource::Again, p.again[earliest].offset, static_cast<uint8_t>(earliest)};
  }
  if (!fileExhausted) return {PickSource::File, p.nextOffset, 0};
  return {};
}

// Record an answer to `pick`. `lineEndOffset` is the offset just past the
// card's line (only used when it came from the file).
inline void recordAnswer(Progress& p, const Pick& pick, const Ease ease, const uint32_t lineEndOffset) {
  if (pick.source == PickSource::Done) return;
  if (pick.source == PickSource::Again) {
    for (int i = pick.againIndex; i + 1 < p.againCount; ++i) p.again[i] = p.again[i + 1];
    --p.againCount;
  } else {
    p.nextOffset = lineEndOffset;
  }
  if (p.shown < UINT16_MAX) ++p.shown;
  if (ease == Ease::Again && p.againCount < MAX_AGAIN) {
    p.again[p.againCount++] = {pick.offset, static_cast<uint16_t>(p.shown + AGAIN_GAP), 0};
  } else if (p.finished < UINT16_MAX) {
    // A full Again list ends the card for this session; its grade is still logged.
    ++p.finished;
  }
}

// Timestamps identify grades to the bridge (idempotency key with the card id),
// so they must never repeat even if the clock is unset or steps backwards.
inline uint64_t nextStampMs(Progress& p, const uint64_t nowMs) {
  const uint64_t stamp = nowMs > p.lastStampMs ? nowMs : p.lastStampMs + 1;
  p.lastStampMs = stamp;
  return stamp;
}

// "cid,batch,ease,unix_ms,took_ms\n". Returns the length, or 0 if it did not fit.
inline size_t formatGradeLine(char* out, const size_t capacity, const uint64_t cid, const uint32_t batch,
                              const Ease ease, const uint64_t unixMs, const uint32_t tookMs) {
  const int n = snprintf(out, capacity, "%llu,%lu,%u,%llu,%lu\n", static_cast<unsigned long long>(cid),
                         static_cast<unsigned long>(batch), static_cast<unsigned>(ease),
                         static_cast<unsigned long long>(unixMs), static_cast<unsigned long>(tookMs));
  return n > 0 && static_cast<size_t>(n) < capacity ? static_cast<size_t>(n) : 0;
}

struct GradeRecord {
  uint64_t cid = 0;
  uint32_t batch = 0;
  uint8_t ease = 0;
  uint64_t unixMs = 0;
  uint32_t tookMs = 0;
};

// Parses one grades.log line (without its newline). Rejects anything malformed.
inline bool parseGradeLine(const char* line, GradeRecord& out) {
  unsigned long long cid = 0, ms = 0;
  unsigned long batch = 0, took = 0;
  unsigned ease = 0;
  int consumed = 0;
  if (sscanf(line, "%llu,%lu,%u,%llu,%lu%n", &cid, &batch, &ease, &ms, &took, &consumed) != 5) return false;
  if (line[consumed] != '\0' || ease > static_cast<unsigned>(Ease::Easy) || cid == 0) return false;
  out = {static_cast<uint64_t>(cid), static_cast<uint32_t>(batch), static_cast<uint8_t>(ease),
         static_cast<uint64_t>(ms), static_cast<uint32_t>(took)};
  return true;
}

}  // namespace anki
