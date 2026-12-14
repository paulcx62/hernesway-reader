#include "HerneswaySleepScreen.h"

#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <Logging.h>

#include <string>
#include <utility>

#include "CrossPointSettings.h"
#include "fontIds.h"

namespace hernesway_sleep {
namespace {
std::string cardFirst;
std::string cardSecond;

void drawCentredLines(GfxRenderer& renderer, int fontId, const std::string& text, int width, int& y,
                      EpdFontFamily::Style style) {
  const int lineHeight = renderer.getLineHeight(fontId);
  for (const auto& line : renderer.wrappedText(fontId, text.c_str(), width, 3, style)) {
    renderer.drawCenteredText(fontId, y, line.c_str(), true, style);
    y += lineHeight;
  }
}
}  // namespace

void setCard(std::string first, std::string second) {
  cardFirst = std::move(first);
  cardSecond = std::move(second);
}

void clearCard() {
  cardFirst.clear();
  cardSecond.clear();
}

bool available() { return !cardFirst.empty(); }

bool render(GfxRenderer& renderer) {
  if (cardFirst.empty()) return false;
  const std::string& first = cardFirst;
  const std::string& second = cardSecond;

  // The reader's own font, as on the page header.
  const int fontId = SETTINGS.getReaderFontId();
  if (renderer.isSdCardFont(fontId)) {
    renderer.ensureSdCardFontReady(fontId, (first + " " + second).c_str(), 0x07);
  }

  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  const int width = renderer.getScreenWidth() - left - right - 2 * SETTINGS.screenMargin;
  const int height = renderer.getScreenHeight();
  const int lineHeight = renderer.getLineHeight(fontId);

  renderer.clearScreen();
  renderer.drawCenteredText(SMALL_FONT_ID, top + height / 10, "Hernesway");
  // The header block sits a little above the middle.
  int y = height * 2 / 5;
  drawCentredLines(renderer, fontId, first, width, y, EpdFontFamily::BOLD);
  if (!second.empty()) {
    const int mid = renderer.getScreenWidth() / 2;
    const int ruleY = y + lineHeight / 4;
    renderer.drawLine(mid - 30, ruleY, mid + 30, ruleY);
    y += lineHeight / 2;
    drawCentredLines(renderer, fontId, second, width, y, EpdFontFamily::REGULAR);
  }
  renderer.displayBuffer(HalDisplay::HALF_REFRESH);
  LOG_INF("HWS", "Hernesway sleep screen: %s", first.c_str());
  return true;
}

}  // namespace hernesway_sleep
