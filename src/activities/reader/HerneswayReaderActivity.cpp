#include "HerneswayReaderActivity.h"

#include <ArduinoJson.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <Logging.h>

#include <algorithm>

#include "CrossPointSettings.h"
#include "ReaderUtils.h"
#include "activities/RenderLock.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace {
constexpr const char* TAG = "HWB";
constexpr size_t MAX_BOOK_BYTES = 512 * 1024;
constexpr size_t MAX_SAVE_BYTES = 16 * 1024;
constexpr const char* READINGS_DIR = "/hernesway/readings";
// Story styles: REGULAR, BOLD and ITALIC.
constexpr uint8_t STYLE_MASK = 0x07;

std::string savePathFor(const std::string& bookId) { return std::string(READINGS_DIR) + "/" + bookId + ".json"; }

// Splits text on blank lines into paragraphs.
std::vector<std::string> splitParagraphs(const std::string& text) {
  std::vector<std::string> out;
  size_t start = 0;
  while (start <= text.size()) {
    size_t end = text.find("\n\n", start);
    if (end == std::string::npos) end = text.size();
    std::string para = text.substr(start, end - start);
    for (auto& c : para) {
      if (c == '\n') c = ' ';
    }
    if (!para.empty()) out.push_back(std::move(para));
    start = end + 2;
  }
  return out;
}

struct Token {
  std::string text;
  EpdFontFamily::Style style;
};

// Splits a paragraph into words; *text* marks italic runs.
std::vector<Token> tokenize(const std::string& para, EpdFontFamily::Style base) {
  std::vector<Token> out;
  bool italic = false;
  size_t i = 0;
  while (i < para.size()) {
    while (i < para.size() && para[i] == ' ') i++;
    size_t j = i;
    while (j < para.size() && para[j] != ' ') j++;
    if (j > i) {
      std::string w = para.substr(i, j - i);
      bool startsItalic = false;
      bool endsItalic = false;
      if (w.size() > 1 && w.front() == '*') {
        startsItalic = true;
        w.erase(0, 1);
      }
      // Closing star may sit before trailing punctuation, e.g. *other* end or *No service.*
      const size_t star = w.rfind('*');
      if (star != std::string::npos) {
        endsItalic = true;
        w.erase(star, 1);
      }
      if (startsItalic) italic = true;
      const auto style = italic ? EpdFontFamily::ITALIC : base;
      if (!w.empty()) out.push_back({std::move(w), style});
      if (endsItalic) italic = false;
    }
    i = j;
  }
  return out;
}
}  // namespace

const HerneswayReaderActivity::BookPage* HerneswayReaderActivity::findPage(const std::string& id) const {
  for (const auto& p : pages) {
    if (p.id == id) return &p;
  }
  return nullptr;
}

const HerneswayReaderActivity::BookPage* HerneswayReaderActivity::currentPage() const {
  if (trail.empty() || trailPos < 0 || trailPos >= static_cast<int>(trail.size())) return nullptr;
  return findPage(trail[trailPos]);
}

bool HerneswayReaderActivity::realChoiceHere() const {
  const BookPage* page = currentPage();
  return page && atFrontier() && page->choices.size() >= 2;
}

bool HerneswayReaderActivity::parseBook(const std::string& json) {
  JsonDocument doc;
  const auto err = deserializeJson(doc, json);
  if (err) {
    LOG_ERR(TAG, "Book JSON error: %s", err.c_str());
    return false;
  }
  if (std::string(doc["format"] | "") != "hernesway-s2") {
    LOG_ERR(TAG, "Unknown book format");
    return false;
  }
  bookId = doc["bookId"] | "";
  title = doc["title"] | "Hernesway";
  author = doc["author"] | "";
  startPage = doc["start"] | "";
  for (JsonObject p : doc["pages"].as<JsonArray>()) {
    BookPage page;
    page.id = p["id"] | "";
    page.day = p["day"] | 0;
    page.place = p["place"] | "";
    page.time = p["time"] | "";
    page.weather = p["weather"] | "";
    page.text = p["text"] | "";
    for (JsonObject c : p["choices"].as<JsonArray>()) {
      page.choices.push_back({c["label"] | "", c["target"] | ""});
    }
    pages.push_back(std::move(page));
  }
  if (bookId.empty() || pages.empty() || !findPage(startPage)) {
    LOG_ERR(TAG, "Book is missing its id, pages or start page");
    return false;
  }
  return true;
}

bool HerneswayReaderActivity::loadBook() {
  std::string json;
  if (!Storage.readFileToString(TAG, bookPath, MAX_BOOK_BYTES, json)) {
    LOG_ERR(TAG, "Cannot read %s", bookPath.c_str());
    return false;
  }
  if (!parseBook(json)) return false;
  loadProgress();
  return true;
}

void HerneswayReaderActivity::loadProgress() {
  trail = {startPage};
  trailPos = 0;
  screenIndex = 0;
  atEnd = false;
  choiceLog.clear();

  std::string json;
  const std::string path = savePathFor(bookId);
  if (!Storage.exists(path.c_str()) || !Storage.readFileToString(TAG, path, MAX_SAVE_BYTES, json)) return;
  JsonDocument doc;
  if (deserializeJson(doc, json)) {
    LOG_ERR(TAG, "Save file unreadable; starting from the beginning");
    return;
  }
  std::vector<std::string> savedTrail;
  for (JsonVariant v : doc["trail"].as<JsonArray>()) {
    const std::string id = v | "";
    if (!findPage(id)) {
      LOG_ERR(TAG, "Save refers to unknown page %s; starting from the beginning", id.c_str());
      return;
    }
    savedTrail.push_back(id);
  }
  if (savedTrail.empty()) return;
  trail = std::move(savedTrail);
  trailPos = std::clamp(static_cast<int>(doc["pos"] | 0), 0, static_cast<int>(trail.size()) - 1);
  screenIndex = std::max(0, static_cast<int>(doc["screen"] | 0));
  atEnd = doc["end"] | false;
  for (JsonVariant v : doc["log"].as<JsonArray>()) choiceLog.push_back(v | "");
}

void HerneswayReaderActivity::saveProgress() const {
  JsonDocument doc;
  doc["book"] = bookId;
  JsonArray t = doc["trail"].to<JsonArray>();
  for (const auto& id : trail) t.add(id);
  doc["pos"] = trailPos;
  doc["screen"] = screenIndex;
  doc["end"] = atEnd;
  JsonArray log = doc["log"].to<JsonArray>();
  for (const auto& c : choiceLog) log.add(c);
  String out;
  serializeJson(doc, out);

  Storage.mkdir(READINGS_DIR);
  const std::string path = savePathFor(bookId);
  const std::string tmp = path + ".tmp";
  if (!Storage.writeFile(tmp.c_str(), out) || !Storage.replaceFile(tmp.c_str(), path.c_str())) {
    LOG_ERR(TAG, "Could not save progress");
  }
}

void HerneswayReaderActivity::applyInitialOrientation() { renderer.setOrientation(GfxRenderer::Orientation::Portrait); }

void HerneswayReaderActivity::layoutPage(const BookPage& page) {
  screens.clear();
  const int fontId = SETTINGS.getReaderFontId();
  if (renderer.isSdCardFont(fontId)) {
    std::string all = page.text;
    for (const auto& c : page.choices) all += " " + c.label;
    renderer.ensureSdCardFontReady(fontId, all.c_str(), STYLE_MASK);
  }

  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  const int margin = SETTINGS.screenMargin;
  const int x0 = left + margin;
  const int width = renderer.getScreenWidth() - left - right - 2 * margin;
  const int y0 = top + margin;
  const int yMax = renderer.getScreenHeight() - bottom - margin;
  const int lineHeight = renderer.getLineHeight(fontId, SETTINGS.getReaderLineCompression());
  const int paraGap = lineHeight / 2;
  const int smallLine = renderer.getLineHeight(SMALL_FONT_ID);

  Screen screen;
  int y = y0;

  auto newScreen = [&]() {
    screens.push_back(std::move(screen));
    screen = Screen{};
    // Running head on continuation screens: Day · Place, then a rule.
    y = y0 + smallLine + lineHeight / 2;
  };

  // Header block on the first screen.
  {
    const std::string line1 = "Day " + std::to_string(page.day) + " \xC2\xB7 " + page.place;
    const std::string line2 = page.time + " \xC2\xB7 " + page.weather;
    screen.words.push_back({static_cast<int16_t>(x0), static_cast<int16_t>(y), EpdFontFamily::BOLD, line1});
    y += lineHeight;
    screen.words.push_back({static_cast<int16_t>(x0), static_cast<int16_t>(y), EpdFontFamily::REGULAR, line2});
    y += lineHeight + lineHeight / 2;
  }

  const int space = renderer.getSpaceWidth(fontId, EpdFontFamily::REGULAR);
  auto layoutTokens = [&](const std::vector<Token>& tokens, std::vector<Word>& sink, int indent, bool justify,
                          int& yRef, bool allowBreak) {
    size_t i = 0;
    while (i < tokens.size()) {
      if (allowBreak && yRef + lineHeight > yMax) newScreen();
      // Gather one line.
      std::vector<int> widths;
      int used = 0;
      size_t j = i;
      while (j < tokens.size()) {
        const int w = renderer.getTextAdvanceX(fontId, tokens[j].text.c_str(), tokens[j].style);
        const int need = (j == i ? 0 : space) + w;
        if (j > i && used + need > width - indent) break;
        widths.push_back(w);
        used += need;
        j++;
      }
      const bool lastLine = j >= tokens.size();
      const int gaps = static_cast<int>(j - i) - 1;
      const int extra = (justify && !lastLine && gaps > 0) ? (width - indent - used) : 0;
      int x = x0 + indent;
      for (size_t k = i; k < j; k++) {
        auto& target = allowBreak ? screen.words : sink;
        target.push_back({static_cast<int16_t>(x), static_cast<int16_t>(yRef), tokens[k].style, tokens[k].text});
        const int idx = static_cast<int>(k - i);
        x += widths[idx] + space;
        if (extra > 0) x += extra / gaps + (idx < extra % gaps ? 1 : 0);
      }
      yRef += lineHeight;
      i = j;
    }
  };

  // Body.
  for (const auto& para : splitParagraphs(page.text)) {
    layoutTokens(tokenize(para, EpdFontFamily::REGULAR), screen.words, 0, true, y, true);
    y += paraGap;
  }

  // Choices: measure the block, move to a fresh screen if it does not fit.
  std::vector<ChoiceRow> rows;
  int blockHeight = lineHeight;  // ornament gap
  for (const auto& c : page.choices) {
    ChoiceRow row;
    int rowY = 0;
    layoutTokens(tokenize(c.label, EpdFontFamily::ITALIC), row.words, lineHeight, false, rowY, false);
    row.height = static_cast<int16_t>(rowY + lineHeight / 3);
    blockHeight += row.height;
    rows.push_back(std::move(row));
  }
  if (!rows.empty() && y + blockHeight > yMax) newScreen();
  if (!rows.empty()) {
    y += lineHeight / 2;  // the ornament is drawn in this gap
    for (auto& row : rows) {
      row.top = static_cast<int16_t>(y);
      for (auto& w : row.words) w.y = static_cast<int16_t>(w.y + y);
      y += row.height;
    }
    screen.choiceRows = std::move(rows);
  }
  screens.push_back(std::move(screen));
  laidOutPageId = page.id;
}

int HerneswayReaderActivity::choiceRowAt(const int x, const int y) const {
  (void)x;
  if (screens.empty() || !onLastScreen()) return -1;
  const auto& rows = screens.back().choiceRows;
  for (size_t i = 0; i < rows.size(); i++) {
    if (y >= rows[i].top && y < rows[i].top + rows[i].height) return static_cast<int>(i);
  }
  return -1;
}

void HerneswayReaderActivity::followChoice(const int index) {
  const BookPage* page = currentPage();
  if (!page || index < 0 || index >= static_cast<int>(page->choices.size())) return;
  const auto& choice = page->choices[index];
  choiceLog.push_back(page->id + ":" + std::to_string(index));
  highlight = -1;
  if (choice.target == "END") {
    atEnd = true;
  } else if (page->choices.size() >= 2) {
    // A real choice: the reader can no longer turn back past it.
    trail = {choice.target};
    trailPos = 0;
    fullRefreshNext = true;
  } else {
    trail.push_back(choice.target);
    trailPos = static_cast<int>(trail.size()) - 1;
  }
  screenIndex = 0;
  laidOutPending = true;
  saveProgress();
}

bool HerneswayReaderActivity::pageTurn(const bool isForward) {
  RenderLock lock(*this);
  const BookPage* page = currentPage();
  if (!page) return false;
  highlight = -1;
  if (isForward) {
    if (!onLastScreen()) {
      screenIndex++;
    } else if (!atFrontier()) {
      trailPos++;
      screenIndex = 0;
      laidOutPending = true;
    } else if (page->choices.size() == 1) {
      followChoice(0);
      return true;
    } else {
      return false;  // a real choice waits for the reader
    }
  } else {
    if (screenIndex > 0) {
      screenIndex--;
    } else if (trailPos > 0) {
      trailPos--;
      laidOutPending = true;
      screenToLastOnLayout = true;
    } else {
      return false;  // as far back as the reader may turn
    }
  }
  saveProgress();
  return true;
}

void HerneswayReaderActivity::onReturnFromEndOfBook() {
  RenderLock lock(*this);
  atEnd = false;
  saveProgress();
}

bool HerneswayReaderActivity::handleFormatInput() {
  if (atEnd) return false;
  int tx = 0;
  int ty = 0;
  const bool tapped = mappedInput.wasScreenTapped(tx, ty);
  const int row = tapped ? choiceRowAt(tx, ty) : -1;

  // Tap on a choice row: a Read on follows at once; a real choice highlights, then confirms.
  if (row >= 0 && atFrontier()) {
    RenderLock lock(*this);
    if (!realChoiceHere()) {
      followChoice(row);
    } else if (highlight == row) {
      followChoice(row);
    } else {
      highlight = row;
      highlightOnlyRefresh = true;
    }
    requestUpdate();
    return true;
  }

  if (!realChoiceHere() || !onLastScreen()) return false;

  // Buttons on a real choice. A short press of Next or Prev moves the highlight
  // round the choices (wrapping both ways); a long press of either, or Confirm,
  // takes the highlighted choice. Buttons act on release so a hold can be told
  // from a tap; wasLongPressed() swallows the release that follows a hold.
  using Btn = MappedInputManager::Button;
  const auto front = ReaderUtils::getFrontPageTurnButtons(mappedInput);
  const Btn nextButtons[] = {Btn::PageForward, front.next};
  const Btn prevButtons[] = {Btn::PageBack, front.previous};
  const auto any = [&](const Btn(&buttons)[2], auto test) { return test(buttons[0]) || test(buttons[1]); };
  const auto held = [&](Btn b) { return mappedInput.wasLongPressed(b, ReaderUtils::SKIP_HOLD_MS); };
  const auto released = [&](Btn b) { return mappedInput.wasReleased(b); };
  const auto pressed = [&](Btn b) { return mappedInput.wasPressed(b); };
  const int count = static_cast<int>(currentPage()->choices.size());

  if (mappedInput.wasReleased(Btn::Confirm)) {
    RenderLock lock(*this);
    if (highlight >= 0) {
      followChoice(highlight);
    } else {
      highlight = 0;
      highlightOnlyRefresh = true;
    }
    requestUpdate();
    return true;
  }
  if (highlight >= 0 && (any(nextButtons, held) || any(prevButtons, held))) {
    RenderLock lock(*this);
    followChoice(highlight);
    requestUpdate();
    return true;
  }
  if (any(nextButtons, released)) {
    RenderLock lock(*this);
    highlight = (highlight + 1) % count;
    highlightOnlyRefresh = true;
    requestUpdate();
    return true;
  }
  if (highlight >= 0 && any(prevButtons, released)) {
    RenderLock lock(*this);
    highlight = (highlight + count - 1) % count;
    highlightOnlyRefresh = true;
    requestUpdate();
    return true;
  }
  // Hold presses here so the reader's page turn does not act on them; with
  // nothing highlighted, Prev still turns back a screen.
  if (any(nextButtons, pressed) || (highlight >= 0 && any(prevButtons, pressed))) return true;
  return false;
}

void HerneswayReaderActivity::renderBook() {
  const BookPage* page = currentPage();
  if (!page) return;
  if (laidOutPending || laidOutPageId != page->id || screens.empty()) {
    layoutPage(*page);
    laidOutPending = false;
    if (screenToLastOnLayout) {
      screenIndex = static_cast<int>(screens.size()) - 1;
      screenToLastOnLayout = false;
    }
  }
  screenIndex = std::clamp(screenIndex, 0, static_cast<int>(screens.size()) - 1);
  const Screen& screen = screens[screenIndex];
  const int fontId = SETTINGS.getReaderFontId();
  const int lineHeight = renderer.getLineHeight(fontId, SETTINGS.getReaderLineCompression());

  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  const int margin = SETTINGS.screenMargin;
  const int x0 = left + margin;
  const int x1 = renderer.getScreenWidth() - right - margin;
  const int y0 = top + margin;

  renderer.clearScreen();

  if (screenIndex == 0) {
    // Rule under the header block (two header lines, then half a line).
    const int ruleY = y0 + 2 * lineHeight + lineHeight / 4;
    renderer.drawLine(x0, ruleY, x1, ruleY);
  } else {
    const std::string head = "Day " + std::to_string(page->day) + " \xC2\xB7 " + page->place;
    renderer.drawText(SMALL_FONT_ID, x0, y0, head.c_str());
    const int ruleY = y0 + renderer.getLineHeight(SMALL_FONT_ID) + lineHeight / 4;
    renderer.drawLine(x0, ruleY, x1, ruleY);
  }

  // Turn-back limit mark: a short bar at the left of the first screen of trail[0].
  if (trailPos == 0 && screenIndex == 0 && trail.size() > 0 && !choiceLog.empty()) {
    renderer.fillRect(left + 1, y0, 3, lineHeight * 2);
  }

  for (const auto& w : screen.words) {
    renderer.drawText(fontId, w.x, w.y, w.text.c_str(), true, w.style);
  }

  if (!screen.choiceRows.empty()) {
    const int ornamentY = screen.choiceRows.front().top - lineHeight / 4;
    const int mid = (x0 + x1) / 2;
    renderer.drawLine(mid - 30, ornamentY, mid + 30, ornamentY);
    const bool live = atFrontier();
    for (size_t i = 0; i < screen.choiceRows.size(); i++) {
      const auto& row = screen.choiceRows[i];
      const bool selected = live && static_cast<int>(i) == highlight;
      if (selected) renderer.fillRect(x0, row.top - 2, x1 - x0, row.height);
      for (const auto& w : row.words) {
        renderer.drawText(fontId, w.x, w.y, w.text.c_str(), !selected, w.style);
      }
      if (!live) break;  // re-reading: only the path that was taken is shown
    }
  }

  if (fullRefreshNext) {
    renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    fullRefreshNext = false;
  } else if (highlightOnlyRefresh) {
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  } else {
    ReaderUtils::displayWithRefreshCycle(renderer, pagesUntilFullRefresh);
  }
  highlightOnlyRefresh = false;
  markPageRendered();
}
