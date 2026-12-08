#pragma once

#include <ArduinoJson.h>
#include <HalStorage.h>

#include <cstdint>
#include <memory>
#include <vector>

#include "activities/Activity.h"
#include "anki/AnkiQueue.h"

// Reviews the Anki queue that "Sync Books" / "Sync Clippings" download from anki-bridge.
// The device only shows cards and logs answers; Anki's scheduler runs on the
// bridge when the log is replayed at the next sync.
//
// Buttons (front buttons left to right are btn1..btn4):
//   question side: Back = exit, Confirm/Right = show answer, Left = mark as a bad card
//   answer side:   Again / Hard / Good / Easy
//   side buttons (PageBack/PageForward) and Up/Down page through a long card.
class AnkiReviewActivity final : public Activity {
 public:
  AnkiReviewActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("AnkiReview", renderer, mappedInput) {}
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  enum class State : uint8_t { Question, Answer, Done, Empty, Error };
  enum class Part : uint8_t { Front, Back, Divider };

  // One laid-out row of the current card. Text rows refer to a byte range of
  // the front or back string; image rows to an index into card.images.
  struct Row {
    uint16_t start = 0;
    uint16_t length = 0;
    int16_t height = 0;
    int8_t image = -1;
    Part part = Part::Front;
    // Image rows only: why the image could not be laid out (0 = fine). The row
    // then shows the reason instead of leaving a silent blank.
    int8_t imageError = 0;
  };

  State state = State::Empty;
  HalFile queueFile;
  // 16 KiB line buffer, allocated once in onEnter(): card strings point into it
  // (zero-copy JSON parse), so it lives as long as the card is on screen.
  std::unique_ptr<char[]> line;
  JsonDocument doc;
  anki::QueueHeader header;
  anki::Progress progress;
  anki::Pick pick;
  anki::Card card;
  uint32_t lineEnd = 0;
  bool fileExhausted = false;
  unsigned long shownAtMs = 0;
  bool initialConfirm = false;

  // NUL-terminated copy of one row for measuring and drawing. A member rather
  // than a stack array: layout (main task) and render (render task) both use it,
  // always under the render lock, and the render task's stack is small.
  static constexpr size_t SCRATCH_MAX = 384;  // wider than any screen row
  char scratch[SCRATCH_MAX + 1] = {};

  std::vector<Row> rows;
  std::vector<uint16_t> pageStarts;  // index into rows of each page's first row
  uint16_t page = 0;
  int fontId = 0;

  bool openQueue();
  bool loadNextCard();
  void layout();
  void layoutText(const char* text, Part part, int width);
  // Height the image will take, or a negative ImageError when it cannot be used.
  int imageHeight(uint8_t index, int maxWidth, int maxHeight) const;
  void paginate(int contentHeight);
  void answer(anki::Ease ease);
  void confirmBadCard();
  const char* partText(Part part) const { return part == Part::Back ? card.back : card.front; }
};
