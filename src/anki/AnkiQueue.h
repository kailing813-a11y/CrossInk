#pragma once

#include <ArduinoJson.h>
#include <HalStorage.h>

#include <cstddef>
#include <cstdint>

#include "AnkiSession.h"

// SD-card side of the Anki review queue written by anki-bridge
// (see docs/anki-review.md). Files under /.crosspoint/anki/:
//   queue.jsonl   header line + one JSON card per line
//   media/*.bmp   1-bit card images, already dithered by the bridge
//   grades.log    append-only "cid,batch,ease,unix_ms,took_ms" lines
//   progress.bin  anki::Progress for the current batch
namespace anki {

inline constexpr char DIR[] = "/.crosspoint/anki";
inline constexpr char QUEUE_PATH[] = "/.crosspoint/anki/queue.jsonl";
inline constexpr char QUEUE_NEW_PATH[] = "/.crosspoint/anki/queue.new";
inline constexpr char MEDIA_DIR[] = "/.crosspoint/anki/media";
inline constexpr char GRADES_PATH[] = "/.crosspoint/anki/grades.log";
inline constexpr char PROGRESS_PATH[] = "/.crosspoint/anki/progress.bin";
inline constexpr char PROGRESS_TMP_PATH[] = "/.crosspoint/anki/progress.tmp";

// The bridge keeps every line below 15000 bytes.
inline constexpr size_t QUEUE_LINE_MAX = 16 * 1024;
inline constexpr size_t MAX_CARD_IMAGES = 8;
// 20 hex digits + ".bmp"
inline constexpr size_t MEDIA_NAME_LEN = 24;
// A line that is exactly IMG_MARK + digits stands for one of the card's images.
inline constexpr char IMG_MARK = '\x1e';

struct QueueHeader {
  uint32_t batch = 0;
  uint16_t count = 0;
  uint32_t firstCardOffset = 0;
};

// A parsed card. Strings point into the caller's line buffer (ArduinoJson
// zero-copy parse), so they stay valid until that buffer is reused.
struct Card {
  uint64_t cid = 0;
  const char* deck = "";
  const char* front = "";
  const char* back = "";
  uint8_t imageCount = 0;
  const char* images[MAX_CARD_IMAGES] = {};
};

enum class LineResult : uint8_t { Ok, Eof, TooLong, IoError };

// Reads one '\n'-terminated line starting at the file's current position into
// `buffer` (NUL-terminated, newline stripped) and leaves the file positioned
// after it. A final line without a newline is returned as Ok.
LineResult readLine(HalFile& file, char* buffer, size_t capacity, size_t& length);

bool parseHeader(char* line, QueueHeader& header);
bool parseCard(char* line, JsonDocument& doc, Card& card);
bool isValidMediaName(const char* name);

bool hasQueue();
bool loadProgress(Progress& progress);
bool saveProgress(const Progress& progress);
bool appendGrade(const char* line, size_t length);

}  // namespace anki
