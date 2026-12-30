#include "AnkiReviewActivity.h"

#include <Arduino.h>
#include <Bitmap.h>
#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <Utf8.h>

#include <algorithm>
#include <cstring>
#include <ctime>

#include "SdCardFontSystem.h"
#include "activities/util/ConfirmationActivity.h"
#include "components/TouchActionButtons.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/InputReleaseGuard.h"

namespace {
constexpr int ROW_GAP = 4;
constexpr int SIDE_PADDING = 12;
constexpr int DIVIDER_HEIGHT = 24;

struct Area {
  int x, y, width, height;
};

// Touch devices get an on-screen action bar under the card (the front-button
// hints are not tappable).
constexpr int TOUCH_BAR_HEIGHT = TouchActionButtons::kDefaultHeight;
constexpr int TOUCH_BAR_MARGIN = 12;

Area contentArea(GfxRenderer& renderer, const bool touch) {
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const int headerHeight = UITheme::getInstance().getMetrics().headerHeight;
  const int bar = touch ? TOUCH_BAR_HEIGHT + 2 * TOUCH_BAR_MARGIN : 0;
  return {safe.x + SIDE_PADDING, safe.y + headerHeight + 8, std::max(1, safe.width - 2 * SIDE_PADDING),
          std::max(1, safe.height - headerHeight - 16 - bar)};
}

// `count` equal buttons in one row along the bottom of the safe area, left to
// right. Rendering and hit testing both use this, so they cannot drift apart.
TouchActionButtons::Layout touchBar(GfxRenderer& renderer, const uint8_t count) {
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  TouchActionButtons::Layout layout;
  const int left = safe.x + SIDE_PADDING;
  const int width = safe.width - 2 * SIDE_PADDING;
  const int top = safe.y + safe.height - TOUCH_BAR_MARGIN - TOUCH_BAR_HEIGHT;
  layout.container = Rect{left, top, width, TOUCH_BAR_HEIGHT};
  layout.count = std::min<uint8_t>(count, static_cast<uint8_t>(TouchActionButtons::kMaxButtons));
  const int gap = 8;
  const int each = layout.count > 0 ? (width - gap * (layout.count - 1)) / layout.count : width;
  for (uint8_t i = 0; i < layout.count; ++i) {
    layout.buttons[i] = Rect{left + i * (each + gap), top, each, TOUCH_BAR_HEIGHT};
  }
  return layout;
}

// Touch bar indexes, left to right.
constexpr uint8_t QUESTION_EXIT = 0, QUESTION_BAD = 1, QUESTION_SHOW = 2;

uint64_t nowUnixMs() {
  const time_t now = time(nullptr);
  if (now < 946684800LL) return 0;  // clock not set: nextStampMs() keeps stamps unique anyway
  return static_cast<uint64_t>(now) * 1000ULL + (millis() % 1000);
}

// Negative imageHeight() results. A parse failure is reported as
// IMAGE_PARSE - BmpReaderError, so the on-screen code names the reader's error.
constexpr int IMAGE_MISSING = -1;
constexpr int IMAGE_OPEN = -2;
constexpr int IMAGE_INDEX = -3;
constexpr int IMAGE_PARSE = -10;
constexpr int IMAGE_DRAW = -9;

bool isBreakAfter(const uint32_t cp) { return cp == ' ' || utf8IsCjkBreakable(cp); }

void imagePath(char* out, const size_t capacity, const char* name) {
  snprintf(out, capacity, "%s/%s", anki::MEDIA_DIR, name);
}
}  // namespace

void AnkiReviewActivity::onEnter() {
  Activity::onEnter();
  initialConfirm = mappedInput.isPressed(MappedInputManager::Button::Confirm);
  {
    // The render task reads the card, rows and page; every change to them
    // happens under the render lock.
    RenderLock lock(*this);
    // Cards use the reader font, so CJK and other scripts render with the font
    // the reader already uses for books in that language.
    sdFontSystem.ensureLoaded(renderer);
    fontId = SETTINGS.getReaderFontId();
    rows.reserve(96);
    pageStarts.reserve(8);
    if (openQueue()) loadNextCard();
  }
  requestUpdate();
}

void AnkiReviewActivity::onExit() {
  if (queueFile) queueFile.close();
  rows.clear();
  rows.shrink_to_fit();
  pageStarts.clear();
  pageStarts.shrink_to_fit();
  doc.clear();
  line.reset();
  Activity::onExit();
}

bool AnkiReviewActivity::openQueue() {
  if (!anki::hasQueue()) {
    state = State::Empty;
    return false;
  }
  line = makeUniqueNoThrow<char[]>(anki::QUEUE_LINE_MAX);
  if (!line) {
    LOG_ERR("ANKI", "Cannot allocate card buffer");
    state = State::Error;
    return false;
  }
  if (!Storage.openFileForRead("ANKI", anki::QUEUE_PATH, queueFile)) {
    state = State::Error;
    return false;
  }
  size_t length = 0;
  if (anki::readLine(queueFile, line.get(), anki::QUEUE_LINE_MAX, length) != anki::LineResult::Ok ||
      !anki::parseHeader(line.get(), header)) {
    LOG_ERR("ANKI", "Queue header unreadable");
    state = State::Error;
    return false;
  }
  header.firstCardOffset = static_cast<uint32_t>(queueFile.position());
  if (!anki::loadProgress(progress) || !progress.valid(header.batch)) {
    progress.reset(header.batch, header.firstCardOffset);
    // Without a clock, stamps count up from a per-batch base so they never
    // repeat a stamp from an earlier batch for the same card.
    progress.lastStampMs = static_cast<uint64_t>(header.batch) << 20;
  }
  return true;
}

bool AnkiReviewActivity::loadNextCard() {
  while (true) {
    pick = anki::pickNext(progress, fileExhausted);
    if (pick.source == anki::PickSource::Done) {
      state = header.count == 0 ? State::Empty : State::Done;
      return false;
    }
    size_t length = 0;
    const anki::LineResult read = queueFile.seek(pick.offset)
                                      ? anki::readLine(queueFile, line.get(), anki::QUEUE_LINE_MAX, length)
                                      : anki::LineResult::IoError;
    if (read == anki::LineResult::Eof && pick.source == anki::PickSource::File) {
      fileExhausted = true;
      continue;
    }
    if (read != anki::LineResult::Ok) {
      LOG_ERR("ANKI", "Cannot read card at %lu", static_cast<unsigned long>(pick.offset));
      state = State::Error;
      return false;
    }
    lineEnd = static_cast<uint32_t>(queueFile.position());
    if (!anki::parseCard(line.get(), doc, card)) {
      // Skip a malformed line without logging a grade for it.
      LOG_ERR("ANKI", "Skipping unreadable card line");
      if (pick.source == anki::PickSource::File) {
        progress.nextOffset = lineEnd;
      } else {
        anki::recordAnswer(progress, pick, anki::Ease::Good, lineEnd);
      }
      continue;
    }
    state = State::Question;
    page = 0;
    layout();
    shownAtMs = millis();
    return true;
  }
}

int AnkiReviewActivity::imageHeight(const uint8_t index, const int maxWidth, const int maxHeight) const {
  char path[sizeof(anki::MEDIA_DIR) + anki::MEDIA_NAME_LEN + 2];
  imagePath(path, sizeof(path), card.images[index]);
  if (!Storage.exists(path)) {
    LOG_ERR("ANKI", "Image missing: %s", path);
    return IMAGE_MISSING;
  }
  HalFile file;
  if (!Storage.openFileForRead("ANKI", path, file)) {
    LOG_ERR("ANKI", "Image open failed: %s", path);
    return IMAGE_OPEN;
  }
  Bitmap bitmap(file);
  const BmpReaderError parsed = bitmap.parseHeaders();
  int height = IMAGE_PARSE - static_cast<int>(parsed);
  if (parsed == BmpReaderError::Ok && bitmap.getWidth() > 0 && bitmap.getHeight() > 0) {
    const float scale = std::min({1.0f, static_cast<float>(maxWidth) / static_cast<float>(bitmap.getWidth()),
                                  static_cast<float>(maxHeight) / static_cast<float>(bitmap.getHeight())});
    height = std::max(1, static_cast<int>(static_cast<float>(bitmap.getHeight()) * scale));
  } else {
    LOG_ERR("ANKI", "Image parse failed (%d): %s", static_cast<int>(parsed), path);
  }
  file.close();
  return height;
}

void AnkiReviewActivity::layoutText(const char* text, const Part part, const int width) {
  const int lineHeight = renderer.getLineHeight(fontId) + ROW_GAP;
  const Area area = contentArea(renderer, mappedInput.hasTouchHardware());
  char* measure = scratch;
  const char* paragraph = text;
  while (true) {
    const char* end = strchr(paragraph, '\n');
    if (!end) end = paragraph + strlen(paragraph);
    if (*paragraph == anki::IMG_MARK) {
      const int index = atoi(paragraph + 1);
      const bool known = index >= 0 && index < card.imageCount;
      const int h = known ? imageHeight(static_cast<uint8_t>(index), width, area.height) : IMAGE_INDEX;
      Row row;
      row.image = static_cast<int8_t>(known ? index : 0);
      row.part = part;
      if (h > 0) {
        row.height = static_cast<int16_t>(h + ROW_GAP);
      } else {
        if (!known) LOG_ERR("ANKI", "Image marker %d but card has %u images", index, card.imageCount);
        row.imageError = static_cast<int8_t>(std::max(h, -127));
        row.height = static_cast<int16_t>(lineHeight);
      }
      rows.push_back(row);
    } else if (paragraph == end) {
      Row row;
      row.start = static_cast<uint16_t>(paragraph - text);
      row.height = static_cast<int16_t>(lineHeight / 2);
      row.part = part;
      rows.push_back(row);
    } else {
      // Greedy wrap by codepoint: break after a space or a CJK character, else
      // mid-word when a single word is wider than the screen.
      const char* rowStart = paragraph;
      while (rowStart < end) {
        while (rowStart < end && *rowStart == ' ') ++rowStart;
        if (rowStart >= end) break;
        const char* cursor = rowStart;
        const char* lastFit = rowStart;
        const char* lastBreak = nullptr;
        while (cursor < end) {
          const char* next = cursor;
          const uint32_t cp = utf8NextCodepoint(reinterpret_cast<const unsigned char**>(&next));
          if (next > end || cp == 0) next = end;
          const size_t bytes = static_cast<size_t>(next - rowStart);
          if (bytes > SCRATCH_MAX) break;
          memcpy(measure, rowStart, bytes);
          measure[bytes] = '\0';
          if (renderer.getTextWidth(fontId, measure) > width && lastFit > rowStart) break;
          lastFit = next;
          if (isBreakAfter(cp)) lastBreak = next;
          cursor = next;
        }
        const char* rowEnd = (cursor < end && lastBreak && lastBreak > rowStart) ? lastBreak : lastFit;
        if (rowEnd <= rowStart) rowEnd = end;  // defensive: always make progress
        Row row;
        row.start = static_cast<uint16_t>(rowStart - text);
        row.length = static_cast<uint16_t>(rowEnd - rowStart);
        row.height = static_cast<int16_t>(lineHeight);
        row.part = part;
        rows.push_back(row);
        rowStart = rowEnd;
      }
    }
    if (*end == '\0') break;
    paragraph = end + 1;
  }
}

void AnkiReviewActivity::layout() {
  rows.clear();
  const Area area = contentArea(renderer, mappedInput.hasTouchHardware());
  if (auto* fcm = renderer.getFontCacheManager()) {
    // Cold SD-card glyphs must be loaded before measuring (see IntervalSelectionActivity).
    if (!fcm->prewarmCache(fontId, card.front, 0x01)) LOG_ERR("ANKI", "Cannot prewarm question glyphs");
    if (state == State::Answer && !fcm->prewarmCache(fontId, card.back, 0x01))
      LOG_ERR("ANKI", "Cannot prewarm answer glyphs");
  }
  layoutText(card.front, Part::Front, area.width);
  uint16_t answerRow = 0;
  if (state == State::Answer) {
    Row divider;
    divider.part = Part::Divider;
    divider.height = DIVIDER_HEIGHT;
    answerRow = static_cast<uint16_t>(rows.size());
    rows.push_back(divider);
    layoutText(card.back, Part::Back, area.width);
  }
  paginate(area.height);
  page = 0;
  if (state == State::Answer) {
    // Open the answer on the page that shows the divider.
    for (uint16_t p = 0; p < pageStarts.size(); ++p) {
      if (pageStarts[p] <= answerRow) page = p;
    }
  }
}

void AnkiReviewActivity::paginate(const int contentHeight) {
  pageStarts.clear();
  pageStarts.push_back(0);
  int used = 0;
  for (uint16_t i = 0; i < rows.size(); ++i) {
    if (used > 0 && used + rows[i].height > contentHeight) {
      pageStarts.push_back(i);
      used = 0;
    }
    used += rows[i].height;
  }
}

void AnkiReviewActivity::answer(const anki::Ease ease) {
  const uint32_t tookMs = static_cast<uint32_t>(std::min<unsigned long>(millis() - shownAtMs, 3600000UL));
  const uint64_t stamp = anki::nextStampMs(progress, nowUnixMs());
  char gradeLine[96];
  const size_t length =
      anki::formatGradeLine(gradeLine, sizeof(gradeLine), card.cid, header.batch, ease, stamp, tookMs);
  if (length == 0 || !anki::appendGrade(gradeLine, length)) {
    // Not recording the answer would silently lose it: stay on the card.
    LOG_ERR("ANKI", "Grade not saved; keeping card on screen");
    return;
  }
  {
    RenderLock lock(*this);
    anki::recordAnswer(progress, pick, ease, lineEnd);
    if (!anki::saveProgress(progress)) LOG_ERR("ANKI", "Progress not saved");
    loadNextCard();
  }
  requestUpdate();
}

void AnkiReviewActivity::confirmBadCard() {
  auto confirm = makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, tr(STR_ANKI_BAD_CARD),
                                                         tr(STR_ANKI_BAD_CARD_CONFIRM));
  if (!confirm) return;
  startActivityForResult(std::move(confirm), [this](const ActivityResult& result) {
    if (!result.isCancelled) {
      answer(anki::Ease::Reject);
      return;
    }
    requestUpdate();
  });
}

void AnkiReviewActivity::loop() {
  using Button = MappedInputManager::Button;
  if (InputReleaseGuard::consumeInitialRelease(mappedInput, Button::Confirm, initialConfirm)) return;

  const bool touch = mappedInput.hasTouchHardware();
  int tapX = 0, tapY = 0;
  const bool tapped = touch && mappedInput.wasScreenTapped(tapX, tapY);
  const auto swipe = touch ? mappedInput.wasSwipe() : MappedInputManager::SwipeDir::None;

  if (state == State::Question || state == State::Answer) {
    const bool pageForward = mappedInput.wasReleased(Button::PageForward) || mappedInput.wasReleased(Button::Down) ||
                             swipe == MappedInputManager::SwipeDir::Up;
    const bool pageBack = mappedInput.wasReleased(Button::PageBack) || mappedInput.wasReleased(Button::Up) ||
                          swipe == MappedInputManager::SwipeDir::Down;
    if (pageForward && page + 1u < pageStarts.size()) {
      {
        RenderLock lock(*this);
        ++page;
      }
      requestUpdate();
      return;
    }
    if (pageBack && page > 0) {
      {
        RenderLock lock(*this);
        --page;
      }
      requestUpdate();
      return;
    }
  }

  if (tapped) {
    switch (state) {
      case State::Question: {
        const int index = TouchActionButtons::indexAt(touchBar(renderer, 3), tapX, tapY);
        if (index == QUESTION_EXIT) {
          if (!anki::saveProgress(progress)) LOG_ERR("ANKI", "Progress not saved");
          finish();
        } else if (index == QUESTION_BAD) {
          confirmBadCard();
        } else if (index == QUESTION_SHOW) {
          // Only the button flips the card: a stray tap on the card does nothing.
          {
            RenderLock lock(*this);
            state = State::Answer;
            layout();
          }
          requestUpdate();
        }
        return;
      }
      case State::Answer: {
        // Left to right: Again, Hard, Good, Easy (worst to best).
        const int index = TouchActionButtons::indexAt(touchBar(renderer, 4), tapX, tapY);
        if (index >= 0 && index < 4) answer(static_cast<anki::Ease>(index + 1));
        return;
      }
      case State::Done:
      case State::Empty:
      case State::Error:
        if (TouchActionButtons::indexAt(touchBar(renderer, 1), tapX, tapY) == 0) finish();
        return;
    }
  }

  switch (state) {
    case State::Question:
      if (mappedInput.wasPressed(Button::Back)) {
        mappedInput.suppressNextBackRelease();
        if (!anki::saveProgress(progress)) LOG_ERR("ANKI", "Progress not saved");
        finish();
      } else if (mappedInput.wasReleased(Button::Confirm) || mappedInput.wasReleased(Button::Right)) {
        {
          RenderLock lock(*this);
          state = State::Answer;
          layout();
        }
        requestUpdate();
      } else if (mappedInput.wasReleased(Button::Left)) {
        confirmBadCard();
      }
      break;
    case State::Answer:
      // Left to right on the front buttons, as in Anki.
      if (mappedInput.wasReleased(Button::Back)) {
        answer(anki::Ease::Again);
      } else if (mappedInput.wasReleased(Button::Confirm)) {
        answer(anki::Ease::Hard);
      } else if (mappedInput.wasReleased(Button::Left)) {
        answer(anki::Ease::Good);
      } else if (mappedInput.wasReleased(Button::Right)) {
        answer(anki::Ease::Easy);
      }
      break;
    case State::Done:
    case State::Empty:
    case State::Error:
      if (mappedInput.wasPressed(Button::Back)) {
        mappedInput.suppressNextBackRelease();
        finish();
      } else if (mappedInput.wasReleased(Button::Confirm)) {
        finish();
      }
      break;
  }
}

void AnkiReviewActivity::render(RenderLock&&) {
  renderer.clearScreen();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const Rect headerRect{safe.x, safe.y, safe.width, UITheme::getInstance().getMetrics().headerHeight};

  if (state == State::Done || state == State::Empty || state == State::Error) {
    GUI.drawHeader(renderer, headerRect, tr(STR_ANKI_REVIEW));
    const char* text = state == State::Done    ? tr(STR_ANKI_DONE)
                       : state == State::Empty ? tr(STR_ANKI_EMPTY)
                                               : tr(STR_ANKI_ERROR);
    UITheme::drawCenteredWrappedText(renderer, safe, UI_10_FONT_ID, safe.y + safe.height / 3, text, 4, true,
                                     EpdFontFamily::REGULAR, 4);
    if (mappedInput.hasTouchHardware()) {
      const char* doneLabel[] = {tr(STR_DONE)};
      TouchActionButtons::draw(renderer, touchBar(renderer, 1), doneLabel, 0);
    }
    const auto labels = mappedInput.mapLabels(mappedInput.withBackArrow(tr(STR_BACK)), tr(STR_DONE), "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    renderer.displayBuffer();
    return;
  }

  char subtitle[48];
  const unsigned remaining = header.count > progress.finished ? header.count - progress.finished : 0;
  if (pageStarts.size() > 1) {
    snprintf(subtitle, sizeof(subtitle), tr(STR_ANKI_REMAINING_PAGE_FORMAT), remaining, static_cast<unsigned>(page + 1),
             static_cast<unsigned>(pageStarts.size()));
  } else {
    snprintf(subtitle, sizeof(subtitle), tr(STR_ANKI_REMAINING_FORMAT), remaining);
  }
  GUI.drawHeader(renderer, headerRect, card.deck[0] ? card.deck : tr(STR_ANKI_REVIEW), subtitle);

  const Area area = contentArea(renderer, mappedInput.hasTouchHardware());
  const uint16_t first = page < pageStarts.size() ? pageStarts[page] : 0;
  const uint16_t last = page + 1u < pageStarts.size() ? pageStarts[page + 1] : static_cast<uint16_t>(rows.size());
  int y = area.y;
  char* text = scratch;
  char path[sizeof(anki::MEDIA_DIR) + anki::MEDIA_NAME_LEN + 2];
  for (uint16_t i = first; i < last; ++i) {
    const Row& row = rows[i];
    if (row.part == Part::Divider) {
      const int lineY = y + row.height / 2;
      renderer.drawLine(area.x, lineY, area.x + area.width - 1, lineY);
    } else if (row.image >= 0) {
      int error = row.imageError;
      if (error == 0) {
        imagePath(path, sizeof(path), card.images[row.image]);
        HalFile file;
        if (Storage.openFileForRead("ANKI", path, file)) {
          Bitmap bitmap(file);
          const BmpReaderError parsed = bitmap.parseHeaders();
          if (parsed != BmpReaderError::Ok) {
            error = IMAGE_PARSE - static_cast<int>(parsed);
          } else {
            const int drawWidth = std::min(area.width, bitmap.getWidth());
            if (!renderer.drawBitmap(bitmap, area.x + (area.width - drawWidth) / 2, y, area.width,
                                     row.height - ROW_GAP)) {
              error = IMAGE_DRAW;
            }
          }
          file.close();
        } else {
          error = IMAGE_OPEN;
        }
        if (error != 0) LOG_ERR("ANKI", "Image draw failed (%d): %s", error, path);
      }
      if (error != 0) {
        // Say what went wrong where the picture should be, instead of a blank.
        char note[48];
        snprintf(note, sizeof(note), "[image error %d]", error);
        renderer.drawText(UI_10_FONT_ID, area.x, y, note);
      }
    } else if (row.length > 0) {
      const size_t bytes = std::min<size_t>(row.length, SCRATCH_MAX);
      memcpy(text, partText(row.part) + row.start, bytes);
      text[bytes] = '\0';
      renderer.drawText(fontId, area.x, y, text);
    }
    y += row.height;
  }

  if (mappedInput.hasTouchHardware()) {
    if (state == State::Question) {
      const char* actions[] = {tr(STR_EXIT), tr(STR_ANKI_BAD_CARD), tr(STR_ANKI_SHOW_ANSWER)};
      TouchActionButtons::draw(renderer, touchBar(renderer, 3), actions, QUESTION_SHOW);
    } else {
      const char* grades[] = {tr(STR_ANKI_AGAIN), tr(STR_ANKI_HARD), tr(STR_ANKI_GOOD), tr(STR_ANKI_EASY)};
      TouchActionButtons::draw(renderer, touchBar(renderer, 4), grades, 2);
    }
  }
  const auto labels =
      state == State::Question
          ? mappedInput.mapLabels(mappedInput.withBackArrow(tr(STR_EXIT)), tr(STR_ANKI_SHOW_ANSWER),
                                  tr(STR_ANKI_BAD_CARD), tr(STR_ANKI_SHOW_ANSWER))
          : mappedInput.mapLabels(tr(STR_ANKI_AGAIN), tr(STR_ANKI_HARD), tr(STR_ANKI_GOOD), tr(STR_ANKI_EASY));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer();
}
