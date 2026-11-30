#pragma once

#include <EpdFontFamily.h>

#include <string>
#include <vector>

#include "ReaderActivity.h"

// Hernesway S2 spike: reads a small interactive book (".hwb", JSON form
// "hernesway-s2") and lays its pages out with the reader font. A page is one
// or more screens; its choices sit on the last screen. One choice is a
// "Read on" (one press); two or more need a highlight and a confirm.
class HerneswayReaderActivity final : public ReaderActivity {
  struct Choice {
    std::string label;
    std::string target;
  };
  struct BookPage {
    std::string id;
    int day = 0;
    std::string place;
    std::string time;
    std::string weather;
    std::string text;
    std::vector<Choice> choices;
  };
  struct Word {
    int16_t x;
    int16_t y;
    EpdFontFamily::Style style;
    std::string text;
  };
  struct ChoiceRow {
    int16_t top;
    int16_t height;
    std::vector<Word> words;
  };
  struct Screen {
    std::vector<Word> words;
    std::vector<ChoiceRow> choiceRows;  // only on the last screen
  };

  std::string bookId;
  std::string title;
  std::string author;
  std::string startPage;
  std::vector<BookPage> pages;

  // Reading position. `trail` holds the pages read since the last real
  // choice; trail[0] is as far back as the reader may turn.
  std::vector<std::string> trail;
  int trailPos = 0;
  int screenIndex = 0;
  int highlight = -1;
  bool atEnd = false;
  std::vector<std::string> choiceLog;

  // Layout of the page on screen, rebuilt when the page changes.
  std::string laidOutPageId;
  std::vector<Screen> screens;
  bool laidOutPending = true;
  bool screenToLastOnLayout = false;
  bool fullRefreshNext = true;
  bool highlightOnlyRefresh = false;

  const BookPage* findPage(const std::string& id) const;
  const BookPage* currentPage() const;
  bool atFrontier() const { return trailPos == static_cast<int>(trail.size()) - 1; }
  bool onLastScreen() const { return screenIndex >= static_cast<int>(screens.size()) - 1; }
  bool realChoiceHere() const;

  bool parseBook(const std::string& json);
  void loadProgress();
  void saveProgress() const;
  void layoutPage(const BookPage& page);
  void followChoice(int index);
  int choiceRowAt(int x, int y) const;

  bool loadBook() override;
  std::string getBookTitle() const override { return title; }
  std::string getBookAuthor() const override { return author; }
  bool handleFormatInput() override;
  void renderBook() override;
  void applyInitialOrientation() override;

 public:
  explicit HerneswayReaderActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string bookPath,
                                   bool allowFastInitialRefresh)
      : ReaderActivity("HerneswayReader", renderer, mappedInput, std::move(bookPath), allowFastInitialRefresh) {}
  ~HerneswayReaderActivity() override = default;

  bool pageTurn(bool isForward) override;
  bool skipPages(int amount) override { return pageTurn(amount > 0); }
  bool isAtEndOfBook() const override { return atEnd; }
  void onReturnFromEndOfBook() override;
};
