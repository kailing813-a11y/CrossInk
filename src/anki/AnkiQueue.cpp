#include "AnkiQueue.h"

#include <Logging.h>

#include <cstring>

namespace anki {

namespace {
constexpr size_t READ_CHUNK = 512;
}  // namespace

LineResult readLine(HalFile& file, char* buffer, const size_t capacity, size_t& length) {
  length = 0;
  if (!file || capacity < 2) return LineResult::IoError;
  const size_t start = file.position();
  // Read in small chunks so short lines do not pull a whole 16 KiB buffer
  // from the SD card; only the bytes up to the newline are consumed.
  while (true) {
    const size_t room = capacity - 1 - length;
    if (room == 0) {
      buffer[length] = '\0';
      return LineResult::TooLong;
    }
    const size_t want = room < READ_CHUNK ? room : READ_CHUNK;
    const int got = file.read(buffer + length, want);
    if (got < 0) return LineResult::IoError;
    if (got == 0) {
      buffer[length] = '\0';
      return length > 0 ? LineResult::Ok : LineResult::Eof;
    }
    const auto* newline = static_cast<const char*>(memchr(buffer + length, '\n', static_cast<size_t>(got)));
    if (newline) {
      const size_t lineLength = static_cast<size_t>(newline - buffer);
      buffer[lineLength] = '\0';
      length = lineLength;
      if (!file.seek(start + lineLength + 1)) return LineResult::IoError;
      return LineResult::Ok;
    }
    length += static_cast<size_t>(got);
  }
}

bool parseHeader(char* line, QueueHeader& header) {
  JsonDocument doc;
  if (deserializeJson(doc, line, DeserializationOption::NestingLimit(2))) return false;
  if (doc["v"].as<unsigned>() != 1 || !doc["b"].is<uint32_t>() || !doc["n"].is<uint16_t>()) return false;
  header.batch = doc["b"].as<uint32_t>();
  header.count = doc["n"].as<uint16_t>();
  return true;
}

bool isValidMediaName(const char* name) {
  if (!name || strlen(name) != MEDIA_NAME_LEN || strcmp(name + 20, ".bmp") != 0) return false;
  for (int i = 0; i < 20; ++i) {
    const char c = name[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

bool parseCard(char* line, JsonDocument& doc, Card& card) {
  doc.clear();
  // Mutable input: ArduinoJson decodes strings in place instead of copying them.
  if (deserializeJson(doc, line, DeserializationOption::NestingLimit(3))) return false;
  if (!doc["cid"].is<uint64_t>() || !doc["f"].is<const char*>() || !doc["k"].is<const char*>()) return false;
  card = Card{};
  card.cid = doc["cid"].as<uint64_t>();
  card.deck = doc["deck"] | "";
  card.front = doc["f"].as<const char*>();
  card.back = doc["k"].as<const char*>();
  for (JsonVariantConst name : doc["img"].as<JsonArrayConst>()) {
    if (card.imageCount >= MAX_CARD_IMAGES) break;
    const char* value = name.as<const char*>();
    if (!isValidMediaName(value)) return false;
    card.images[card.imageCount++] = value;
  }
  return card.cid != 0;
}

bool hasQueue() { return Storage.exists(QUEUE_PATH); }

bool loadProgress(Progress& progress) {
  HalFile file;
  if (!Storage.exists(PROGRESS_PATH) || !Storage.openFileForRead("ANKI", PROGRESS_PATH, file)) return false;
  Progress loaded;
  const int got = file.read(&loaded, sizeof(loaded));
  file.close();
  if (got != static_cast<int>(sizeof(loaded)) || loaded.magic != Progress::MAGIC ||
      loaded.version != Progress::VERSION || loaded.againCount > MAX_AGAIN) {
    LOG_ERR("ANKI", "Ignoring unreadable progress file");
    return false;
  }
  progress = loaded;
  return true;
}

bool saveProgress(const Progress& progress) {
  // Write-then-rename so a power loss never leaves a torn progress record.
  HalFile file;
  if (!Storage.openFileForWrite("ANKI", PROGRESS_TMP_PATH, file)) return false;
  const size_t written = file.write(&progress, sizeof(progress));
  const bool synced = file.sync();
  file.close();
  if (written != sizeof(progress) || !synced) {
    LOG_ERR("ANKI", "Cannot write progress");
    return false;
  }
  Storage.remove(PROGRESS_PATH);
  if (!Storage.rename(PROGRESS_TMP_PATH, PROGRESS_PATH)) {
    LOG_ERR("ANKI", "Cannot replace progress");
    return false;
  }
  return true;
}

bool appendGrade(const char* line, const size_t length) {
  Storage.mkdir(DIR);
  HalFile file = Storage.open(GRADES_PATH, O_WRONLY | O_CREAT | O_AT_END);
  if (!file) {
    LOG_ERR("ANKI", "Cannot open grade log");
    return false;
  }
  const size_t written = file.write(line, length);
  // Each grade is flushed on its own: a dead battery loses at most the answer
  // being written, never earlier ones.
  const bool synced = file.sync();
  file.close();
  if (written != length || !synced) {
    LOG_ERR("ANKI", "Cannot append grade");
    return false;
  }
  return true;
}

}  // namespace anki
