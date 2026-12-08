#include "AnkiSync.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HalStorage.h>
#include <KOReaderCredentialStore.h>
#include <Logging.h>
#include <Memory.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <vector>

#include "anki/AnkiQueue.h"
#include "network/HttpDownloader.h"

namespace {
using Result = StatsUploadClient::Result;
using MediaName = std::array<char, anki::MEDIA_NAME_LEN + 1>;

constexpr size_t GRADES_PER_PAGE = 40;
// 40 grades of up to ~60 bytes each, plus the envelope.
constexpr size_t GRADE_PAGE_BUFFER = 3 * 1024;
constexpr unsigned READY_POLLS = 90;  // 90 x 2 s: AnkiWeb + media sync can be slow
constexpr unsigned READY_POLL_MS = 2000;
constexpr size_t MAX_TRACKED_IMAGES = 1024;
constexpr size_t MAX_PRUNE_PER_SYNC = 256;

Result sendPage(StatsUploadClient& client, JsonDocument& page, char* buffer, uint16_t& sent, const size_t count) {
  if (page.overflowed() || measureJson(page) >= GRADE_PAGE_BUFFER) {
    LOG_ERR("AnkiSync", "Grade page exceeds buffer");
    return Result::InvalidResponse;
  }
  serializeJson(page, buffer, GRADE_PAGE_BUFFER);
  const Result put = client.put("/anki/grades", buffer, true);
  if (put == Result::Ok) sent += static_cast<uint16_t>(count);
  return put;
}

// Step 1. Always sends at least one (possibly empty) page: that request is
// also what tells the bridge to start building the next queue.
Result uploadGrades(StatsUploadClient& client, uint16_t& sent) {
  auto buffer = makeUniqueNoThrow<char[]>(GRADE_PAGE_BUFFER);
  if (!buffer) {
    LOG_ERR("AnkiSync", "Cannot allocate grade buffer");
    return Result::LowMemory;
  }
  JsonDocument page;
  if (!Storage.exists(anki::GRADES_PATH)) {
    page["b"] = 0;
    page["g"].to<JsonArray>();
    return sendPage(client, page, buffer.get(), sent, 0);
  }

  HalFile log;
  if (!Storage.openFileForRead("AnkiSync", anki::GRADES_PATH, log)) return Result::InvalidResponse;
  struct Closer {
    HalFile& f;
    ~Closer() { f.close(); }
  } closer{log};

  char line[96];
  size_t length = 0;
  size_t inPage = 0;
  uint32_t pageBatch = 0;
  JsonArray rows;
  Result last = Result::Ok;
  bool any = false;
  while (true) {
    const auto read = anki::readLine(log, line, sizeof(line), length);
    if (read == anki::LineResult::Eof) break;
    if (read == anki::LineResult::IoError) return Result::InvalidResponse;
    anki::GradeRecord grade;
    if (read == anki::LineResult::TooLong || !anki::parseGradeLine(line, grade)) {
      LOG_ERR("AnkiSync", "Skipping malformed grade line");
      continue;
    }
    // A page carries one batch: the bridge checks each grade against the batch it came from.
    if (inPage > 0 && (inPage >= GRADES_PER_PAGE || grade.batch != pageBatch)) {
      last = sendPage(client, page, buffer.get(), sent, inPage);
      if (last != Result::Ok) return last;
      inPage = 0;
    }
    if (inPage == 0) {
      page.clear();
      pageBatch = grade.batch;
      page["b"] = pageBatch;
      rows = page["g"].to<JsonArray>();
    }
    JsonArray row = rows.add<JsonArray>();
    row.add(grade.cid);
    row.add(grade.ease);
    row.add(grade.unixMs);
    row.add(grade.tookMs);
    ++inPage;
    any = true;
  }
  if (inPage > 0) {
    last = sendPage(client, page, buffer.get(), sent, inPage);
    if (last != Result::Ok) return last;
  }
  if (!any) {
    page.clear();
    page["b"] = 0;
    page["g"].to<JsonArray>();
    last = sendPage(client, page, buffer.get(), sent, 0);
    if (last != Result::Ok) return last;
  }
  log.close();
  // Every page was accepted (re-sending is idempotent on the bridge), so the log can go.
  if (!Storage.remove(anki::GRADES_PATH)) LOG_ERR("AnkiSync", "Cannot clear grade log");
  return Result::Ok;
}

// Step 2.
Result waitForQueue(StatsUploadClient& client) {
  char reply[384];
  for (unsigned poll = 0; poll < READY_POLLS; ++poll) {
    size_t length = 0;
    const Result got = client.get("/anki/ready", reply, sizeof(reply), length);
    if (got != Result::Ok) return got;
    JsonDocument doc;
    if (deserializeJson(doc, reply, length)) {
      LOG_ERR("AnkiSync", "Invalid ready reply");
      return Result::InvalidResponse;
    }
    if (!doc["error"].isNull()) {
      LOG_ERR("AnkiSync", "Bridge could not build a queue: %s", doc["error"].as<const char*>());
      return Result::Server;
    }
    if (doc["ready"].as<bool>() && !doc["building"].as<bool>()) return Result::Ok;
    delay(READY_POLL_MS);
  }
  LOG_ERR("AnkiSync", "Timed out waiting for the queue");
  return Result::Network;
}

bool download(const std::string& url, const char* path) {
  HttpDownloader::DownloadOptions options;
  options.stageAsPart = true;
  const auto error = HttpDownloader::downloadToFile(url, path, nullptr, nullptr, KOREADER_STORE.getUsername(),
                                                    KOREADER_STORE.getMd5Password(), options);
  if (error != HttpDownloader::OK) {
    LOG_ERR("AnkiSync", "Download failed (%d): %s", static_cast<int>(error), url.c_str());
    return false;
  }
  return true;
}

bool containsName(const std::vector<MediaName>& sorted, const char* name) {
  MediaName key{};
  strncpy(key.data(), name, anki::MEDIA_NAME_LEN);
  return std::binary_search(sorted.begin(), sorted.end(), key);
}

// Step 3b: fetch the images the new queue uses; collects their names.
bool fetchImages(const std::string& base, char* line, std::vector<MediaName>& used, uint16_t& fetched,
                 anki::QueueHeader& header) {
  HalFile queue;
  if (!Storage.openFileForRead("AnkiSync", anki::QUEUE_NEW_PATH, queue)) return false;
  struct Closer {
    HalFile& f;
    ~Closer() { f.close(); }
  } closer{queue};
  size_t length = 0;
  if (anki::readLine(queue, line, anki::QUEUE_LINE_MAX, length) != anki::LineResult::Ok ||
      !anki::parseHeader(line, header)) {
    LOG_ERR("AnkiSync", "Downloaded queue has no valid header");
    return false;
  }
  Storage.mkdir(anki::MEDIA_DIR);
  JsonDocument doc;
  char path[sizeof(anki::MEDIA_DIR) + anki::MEDIA_NAME_LEN + 2];
  while (true) {
    const auto read = anki::readLine(queue, line, anki::QUEUE_LINE_MAX, length);
    if (read == anki::LineResult::Eof) break;
    if (read != anki::LineResult::Ok) {
      LOG_ERR("AnkiSync", "Unreadable queue line");
      return false;
    }
    anki::Card card;
    if (!anki::parseCard(line, doc, card)) continue;  // the reviewer skips it too
    for (uint8_t i = 0; i < card.imageCount; ++i) {
      MediaName name{};
      strncpy(name.data(), card.images[i], anki::MEDIA_NAME_LEN);
      if (used.size() < MAX_TRACKED_IMAGES) used.push_back(name);
      snprintf(path, sizeof(path), "%s/%s", anki::MEDIA_DIR, card.images[i]);
      if (Storage.exists(path)) continue;
      if (!download(base + "/anki/media/" + card.images[i], path)) return false;
      ++fetched;
    }
  }
  std::sort(used.begin(), used.end());
  used.erase(std::unique(used.begin(), used.end()), used.end());
  return true;
}

// Step 4b: remove images that no card in the current queue uses.
void pruneMedia(const std::vector<MediaName>& used) {
  if (used.size() >= MAX_TRACKED_IMAGES) return;  // list may be partial: keep everything
  HalFile dir = Storage.open(anki::MEDIA_DIR);
  if (!dir || !dir.isDirectory()) {
    if (dir) dir.close();
    return;
  }
  std::vector<MediaName> stale;
  char name[64];
  for (auto file = dir.openNextFile(); file; file = dir.openNextFile()) {
    file.getName(name, sizeof(name));
    const bool isDir = file.isDirectory();
    file.close();
    if (isDir || containsName(used, name) || stale.size() >= MAX_PRUNE_PER_SYNC) continue;
    MediaName n{};
    strncpy(n.data(), name, anki::MEDIA_NAME_LEN);
    stale.push_back(n);
  }
  dir.close();
  char path[sizeof(anki::MEDIA_DIR) + 66];
  for (const auto& n : stale) {
    snprintf(path, sizeof(path), "%s/%s", anki::MEDIA_DIR, n.data());
    Storage.remove(path);
  }
  if (!stale.empty()) LOG_INF("AnkiSync", "Removed %u unused images", static_cast<unsigned>(stale.size()));
}
}  // namespace

AnkiSync::Result AnkiSync::run() {
  Result result;
  Storage.mkdir(anki::DIR);
  StatsUploadClient client;

  // StatsUploadClient marks the whole server as lacking the extension API on a
  // 404. A missing bridge says nothing about stats or clippings, so undo that.
  const SyncServerSupport support = KOREADER_STORE.getServerSupport();
  result.status = uploadGrades(client, result.gradesSent);
  if (result.status != StatsUploadClient::Result::Ok) {
    if (result.status == StatsUploadClient::Result::Unsupported) {
      KOREADER_STORE.setServerSupport(support);
      LOG_INF("AnkiSync", "No anki-bridge on server");
    }
    return result;
  }
  result.status = waitForQueue(client);
  if (result.status != StatsUploadClient::Result::Ok) return result;

  const std::string base = KOREADER_STORE.getBaseUrl();
  Storage.remove(anki::QUEUE_NEW_PATH);
  if (!download(base + "/anki/queue", anki::QUEUE_NEW_PATH)) {
    result.status = StatsUploadClient::Result::Network;
    return result;
  }

  // One line buffer for the whole pass: card lines can reach ~15 KB of UTF-8.
  auto line = makeUniqueNoThrow<char[]>(anki::QUEUE_LINE_MAX);
  if (!line) {
    LOG_ERR("AnkiSync", "Cannot allocate queue line buffer");
    result.status = StatsUploadClient::Result::LowMemory;
    return result;
  }
  std::vector<MediaName> used;
  used.reserve(64);
  anki::QueueHeader header;
  if (!fetchImages(base, line.get(), used, result.imagesFetched, header)) {
    // The previous queue stays in place; images fetched so far are reused next time.
    Storage.remove(anki::QUEUE_NEW_PATH);
    result.status = StatsUploadClient::Result::Network;
    return result;
  }
  line.reset();

  Storage.remove(anki::QUEUE_PATH);
  if (!Storage.rename(anki::QUEUE_NEW_PATH, anki::QUEUE_PATH)) {
    LOG_ERR("AnkiSync", "Cannot install new queue");
    result.status = StatsUploadClient::Result::InvalidResponse;
    return result;
  }
  // A new batch starts from its first card; the reviewer resets progress when
  // the batch id differs, but stale progress is removed here as well.
  Storage.remove(anki::PROGRESS_PATH);
  pruneMedia(used);
  result.cards = header.count;
  LOG_INF("AnkiSync", "Queue %lu: %u cards, %u grades sent, %u images fetched",
          static_cast<unsigned long>(header.batch), static_cast<unsigned>(result.cards),
          static_cast<unsigned>(result.gradesSent), static_cast<unsigned>(result.imagesFetched));
  return result;
}
