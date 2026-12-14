#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <functional>
#include <string>
#include <utility>
#include <vector>

// Hernesway host bookkeeping with no device dependencies, so it can be tested
// natively: the Readings index, the end-of-day rule, the "Last time…" recap and
// placing lexicon marks on the laid-out words.
namespace hwreadings {

// The host screen a reading was left on, kept with its page.
enum class HostState : uint8_t { None = 0, EndOfDay = 1, EndOfBook = 2 };

// One reading of a book. Its Core save is <dir>/r<number>.hws2 and is the
// truth for the story; the index keeps labels, host presentation for its page,
// and when it was last read.
struct Entry {
  uint16_t number = 0;
  int64_t begun = 0;     // epoch seconds; 0 when the clock was unknown
  int64_t lastRead = 0;  // epoch seconds of the last save; -1 read with no clock; 0 never
  bool finished = false;
  uint32_t page = 0;
  uint16_t screen = 0;
  HostState hostState = HostState::None;
  std::string summary;  // the page's first header line, e.g. "Day 12 · Place"
  std::string endOfDayTitle;
};

struct Index {
  uint16_t current = 0;  // the reading opened most recently
  std::vector<Entry> entries;

  Entry* find(uint16_t number) {
    for (auto& e : entries) {
      if (e.number == number) return &e;
    }
    return nullptr;
  }
  uint16_t nextNumber() const {
    uint16_t n = 0;
    for (const auto& e : entries) n = e.number > n ? e.number : n;
    return static_cast<uint16_t>(n + 1);
  }
};

inline std::string clean(const std::string& s) {
  std::string out = s;
  for (auto& c : out) {
    if (c == '\t' || c == '\n' || c == '\r') c = ' ';
  }
  return out;
}

// Text format, one reading per line:
//   HWRIDX 1
//   current <n>
//   R <n> <begun> <finished> <page> <screen> <host>\t<summary>\t<eodTitle>
//   L <n> <lastRead>
// L lines came later; readers that predate them skip them.
inline std::string serialize(const Index& idx) {
  std::string out = "HWRIDX 1\ncurrent " + std::to_string(idx.current) + "\n";
  char buf[96];
  for (const auto& e : idx.entries) {
    std::snprintf(buf, sizeof(buf), "R %u %lld %u %lu %u %u\t", unsigned(e.number), static_cast<long long>(e.begun),
                  unsigned(e.finished), static_cast<unsigned long>(e.page), unsigned(e.screen), unsigned(e.hostState));
    out += buf;
    out += clean(e.summary) + "\t" + clean(e.endOfDayTitle) + "\n";
  }
  for (const auto& e : idx.entries) {
    if (e.lastRead == 0) continue;
    std::snprintf(buf, sizeof(buf), "L %u %lld\n", unsigned(e.number), static_cast<long long>(e.lastRead));
    out += buf;
  }
  return out;
}

inline bool parse(const std::string& text, Index& idx) {
  idx = Index{};
  size_t pos = 0;
  bool header = false;
  while (pos < text.size()) {
    size_t end = text.find('\n', pos);
    if (end == std::string::npos) end = text.size();
    const std::string line = text.substr(pos, end - pos);
    pos = end + 1;
    if (line.empty()) continue;
    if (!header) {
      if (line != "HWRIDX 1") return false;
      header = true;
    } else if (line.compare(0, 8, "current ") == 0) {
      idx.current = static_cast<uint16_t>(std::strtoul(line.c_str() + 8, nullptr, 10));
    } else if (line.compare(0, 2, "R ") == 0) {
      // A damaged line is dropped, not the whole index: the saves are the truth.
      const size_t tab1 = line.find('\t');
      if (tab1 == std::string::npos) continue;
      const size_t tab2 = line.find('\t', tab1 + 1);
      unsigned number = 0, finished = 0, screen = 0, host = 0;
      long long begun = 0;
      unsigned long page = 0;
      const std::string nums = line.substr(2, tab1 - 2);
      if (std::sscanf(nums.c_str(), "%u %lld %u %lu %u %u", &number, &begun, &finished, &page, &screen, &host) != 6 ||
          number == 0 || number > 0xFFFF || idx.find(static_cast<uint16_t>(number))) {
        continue;
      }
      Entry e;
      e.number = static_cast<uint16_t>(number);
      e.begun = begun;
      e.finished = finished != 0;
      e.page = static_cast<uint32_t>(page);
      e.screen = static_cast<uint16_t>(screen);
      e.hostState = host <= 2 ? static_cast<HostState>(host) : HostState::None;
      e.summary = line.substr(tab1 + 1, tab2 == std::string::npos ? std::string::npos : tab2 - tab1 - 1);
      if (tab2 != std::string::npos) e.endOfDayTitle = line.substr(tab2 + 1);
      idx.entries.push_back(std::move(e));
    } else if (line.compare(0, 2, "L ") == 0) {
      unsigned number = 0;
      long long lastRead = 0;
      if (std::sscanf(line.c_str() + 2, "%u %lld", &number, &lastRead) == 2 && number <= 0xFFFF) {
        if (Entry* e = idx.find(static_cast<uint16_t>(number))) e->lastRead = lastRead;
      }
    }
  }
  if (!header) return false;
  if (!idx.entries.empty() && !idx.find(idx.current)) idx.current = idx.entries.back().number;
  return true;
}

// The reading number in a save file name ("r12.hws2" -> 12), or 0.
inline uint16_t numberFromSaveName(const char* name) {
  if (!name || name[0] != 'r') return 0;
  char* end = nullptr;
  const unsigned long n = std::strtoul(name + 1, &end, 10);
  if (end == name + 1 || n == 0 || n > 0xFFFF) return 0;
  if (std::string(end) != ".hws2" && std::string(end) != ".hws2.bak") return 0;
  return static_cast<uint16_t>(n);
}

// Adds an entry for every save on the card the index doesn't list (a lost or
// stale index). Returns true when anything was added.
inline bool reconcile(Index& idx, const std::vector<uint16_t>& onCard) {
  bool added = false;
  for (const uint16_t n : onCard) {
    if (n == 0 || idx.find(n)) continue;
    Entry e;
    e.number = n;
    idx.entries.push_back(e);
    added = true;
  }
  if (!idx.entries.empty() && !idx.find(idx.current)) idx.current = idx.entries.back().number;
  return added;
}

// Addendum A3: a night ends when the next page has a higher Day. Day 0 is the
// Prologue, which has no night before Day 1.
inline bool endOfDayBetween(uint16_t fromDay, uint16_t toDay) { return fromDay > 0 && toDay > fromDay; }

inline std::string endOfDayTitle(const std::string& label, uint16_t day, const std::string& endPlace,
                                 const std::string& place) {
  std::string t = "End of " + (label.empty() ? std::string("Day") : label) + " " + std::to_string(day);
  const std::string& where = endPlace.empty() ? place : endPlace;
  if (!where.empty()) t += " \xC2\xB7 " + where;
  return t;
}

inline std::string begunText(int64_t epoch) {
  if (epoch <= 0) return "";
  static const char* const MONTHS[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                       "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  const time_t at = static_cast<time_t>(epoch);
  struct tm local{};
  localtime_r(&at, &local);
  return std::to_string(local.tm_mday) + " " + MONTHS[local.tm_mon % 12];
}

// "Reading 2 · begun 13 Dec · Day 12 · Place"
inline std::string rowLabel(const Entry& e) {
  std::string t = "Reading " + std::to_string(e.number);
  const std::string date = begunText(e.begun);
  if (!date.empty()) t += " \xC2\xB7 begun " + date;
  if (e.finished) {
    t += " \xC2\xB7 Finished";
  } else if (!e.summary.empty()) {
    t += " \xC2\xB7 " + e.summary;
  }
  return t;
}

// ---------------------------------------------------------------------------
// "Last time…": a one-screen recap before the page.

constexpr int64_t RECAP_GAP_SECONDS = 8 * 60 * 60;
constexpr size_t RECAP_SHORT_ENTRY = 90;  // bytes; a shorter newest entry brings the one before

// Due after a known gap of 8 hours or more, or on the first opening after a
// power-on that lost the time (the gap is then unknown).
inline bool recapDue(int64_t now, int64_t lastRead, bool firstOpenAfterUntrustedPowerOn) {
  if (now > 0 && lastRead > 0 && now - lastRead >= RECAP_GAP_SECONDS) return true;
  return firstOpenAfterUntrustedPowerOn && lastRead != 0;
}

struct JournalLine {
  uint16_t day = 0;
  std::string text;
};

// A journal entry's text without the "Day N" it starts with ("Day 3\n…" or
// "Day 9: …"); the host shows the Day itself. Line breaks become spaces.
inline std::string journalBody(const std::string& text) {
  size_t i = 0;
  if (text.compare(0, 4, "Day ") == 0) {
    size_t j = 4;
    while (j < text.size() && text[j] >= '0' && text[j] <= '9') j++;
    if (j > 4 && (j == text.size() || text[j] == '\n' || text[j] == ':')) {
      i = j;
      while (i < text.size() && (text[i] == '\n' || text[i] == ':' || text[i] == ' ')) i++;
    }
  }
  std::string out = text.substr(i);
  for (auto& c : out) {
    if (c == '\n' || c == '\r' || c == '\t') c = ' ';
  }
  return out;
}

// Splits text after each sentence end (. ! ? and any closing quotes).
inline std::vector<std::string> sentences(const std::string& text) {
  std::vector<std::string> out;
  size_t start = 0;
  size_t i = 0;
  while (i < text.size()) {
    const char c = text[i++];
    if (c != '.' && c != '!' && c != '?') continue;
    while (i < text.size() && (text[i] == '"' || text[i] == '\'' || text[i] == ')')) i++;
    // Closing curly quotes (U+2019, U+201D).
    while (i + 2 < text.size() && static_cast<unsigned char>(text[i]) == 0xE2 &&
           static_cast<unsigned char>(text[i + 1]) == 0x80 &&
           (static_cast<unsigned char>(text[i + 2]) == 0x99 || static_cast<unsigned char>(text[i + 2]) == 0x9D)) {
      i += 3;
    }
    if (i < text.size() && text[i] != ' ') continue;
    out.push_back(text.substr(start, i - start));
    while (i < text.size() && text[i] == ' ') i++;
    start = i;
  }
  if (start < text.size()) out.push_back(text.substr(start));
  return out;
}

// The recap text: the newest journal entry, with the one before it when the
// newest is short. `fits` says whether a text fits the recap's lines. Text
// that doesn't fit keeps its leading sentences; it is never cut mid-sentence
// unless a single sentence is too long, and then it ends at a whole word.
inline std::string recapText(const std::vector<JournalLine>& journal,
                             const std::function<bool(const std::string&)>& fits) {
  if (journal.empty()) return "";
  const std::string& newest = journal.back().text;
  if (newest.size() < RECAP_SHORT_ENTRY && journal.size() >= 2) {
    const std::string both = journal[journal.size() - 2].text + " " + newest;
    if (fits(both)) return both;
  }
  if (fits(newest)) return newest;
  std::string kept;
  for (const auto& s : sentences(newest)) {
    const std::string next = kept.empty() ? s : kept + " " + s;
    if (!fits(next)) break;
    kept = next;
  }
  if (!kept.empty()) return kept;
  // One long sentence: whole words, then an ellipsis.
  std::string words;
  size_t pos = 0;
  while (pos < newest.size()) {
    size_t end = newest.find(' ', pos);
    if (end == std::string::npos) end = newest.size();
    const std::string next = (words.empty() ? "" : words + " ") + newest.substr(pos, end - pos);
    if (!fits(next + "\xE2\x80\xA6")) break;
    words = next;
    pos = end + 1;
  }
  return words.empty() ? "" : words + "\xE2\x80\xA6";
}

// Story text: paragraphs and words, with where each sits in the page prose so
// lexicon marks (prose byte ranges from Core) can be found on screen.

// Paragraphs and their offsets in `text`, split on blank lines; single newlines
// become spaces, so offsets are kept.
inline std::vector<std::pair<uint32_t, std::string>> splitParagraphs(const std::string& text) {
  std::vector<std::pair<uint32_t, std::string>> out;
  size_t start = 0;
  while (start <= text.size()) {
    size_t end = text.find("\n\n", start);
    if (end == std::string::npos) end = text.size();
    std::string para = text.substr(start, end - start);
    for (auto& c : para) {
      if (c == '\n') c = ' ';
    }
    if (!para.empty()) out.push_back({static_cast<uint32_t>(start), std::move(para)});
    start = end + 2;
  }
  return out;
}

// A word as shown, with its prose bytes [rawStart, rawEnd) and the '*' italic
// markers dropped from it (their prose offsets).
struct TextWord {
  std::string text;
  bool italic = false;
  uint32_t rawStart = 0;
  uint32_t rawEnd = 0;
  uint32_t erased[2] = {0, 0};
  int erasedCount = 0;
};

inline bool isWordChar(unsigned char c) { return std::isalnum(c) || c >= 0x80; }

// Splits a paragraph into words; *text* marks italic runs. A star may sit
// behind opening punctuation ("*Next) or before closing punctuation (*good*,).
// paraStart is the paragraph's offset in the page prose.
inline std::vector<TextWord> splitWords(const std::string& para, uint32_t paraStart) {
  std::vector<TextWord> out;
  bool italic = false;
  size_t i = 0;
  while (i < para.size()) {
    while (i < para.size() && para[i] == ' ') i++;
    size_t j = i;
    while (j < para.size() && para[j] != ' ') j++;
    if (j > i) {
      std::string w = para.substr(i, j - i);
      size_t firstWord = 0;
      while (firstWord < w.size() && !isWordChar(w[firstWord])) firstWord++;
      size_t lastWord = w.size();
      while (lastWord > 0 && !isWordChar(w[lastWord - 1])) lastWord--;
      bool startsItalic = false;
      bool endsItalic = false;
      TextWord tw;
      tw.rawStart = paraStart + static_cast<uint32_t>(i);
      tw.rawEnd = paraStart + static_cast<uint32_t>(j);
      if (firstWord < w.size()) {
        const size_t open = w.find('*');
        if (open != std::string::npos && open < firstWord) {
          startsItalic = true;
          w.erase(open, 1);
          tw.erased[tw.erasedCount++] = tw.rawStart + static_cast<uint32_t>(open);
          if (lastWord > open) lastWord--;
        }
        // Found in the shortened word: one further along in the prose if the opening star went.
        const size_t close = w.rfind('*');
        if (close != std::string::npos && close >= lastWord) {
          endsItalic = true;
          w.erase(close, 1);
          tw.erased[tw.erasedCount++] = tw.rawStart + static_cast<uint32_t>(close) + (startsItalic ? 1 : 0);
        }
      } else {
        // Punctuation only, e.g. a lone dash; drop stray stars.
        w.erase(std::remove(w.begin(), w.end(), '*'), w.end());
      }
      if (startsItalic) italic = true;
      tw.italic = italic;
      tw.text = std::move(w);
      if (!tw.text.empty()) out.push_back(std::move(tw));
      if (endsItalic) italic = false;
    }
    i = j;
  }
  return out;
}

// The part of a laid-out word that a lexicon mark covers. A word is the bytes
// [rawStart, rawEnd) of the page prose; the layout drops up to two '*' italic
// markers from it (their prose offsets in `erased`). Returns false when the mark
// [markStart, markStart + markLen) misses the word; otherwise sets the covered
// range in the displayed text.
inline bool markInWord(uint32_t rawStart, uint32_t rawEnd, const uint32_t* erased, int erasedCount, uint32_t markStart,
                       uint32_t markLen, size_t& shownStart, size_t& shownLen) {
  const uint32_t from = markStart > rawStart ? markStart : rawStart;
  const uint32_t markEnd = markStart + markLen;
  const uint32_t to = markEnd < rawEnd ? markEnd : rawEnd;
  if (markLen == 0 || from >= to) return false;
  // Prose offset -> displayed index: minus the markers dropped before it.
  const auto shown = [&](uint32_t at) {
    size_t i = at - rawStart;
    for (int k = 0; k < erasedCount; k++) {
      if (erased[k] < at) i--;
    }
    return i;
  };
  shownStart = shown(from);
  const size_t shownEnd = shown(to);
  if (shownEnd <= shownStart) return false;
  shownLen = shownEnd - shownStart;
  return true;
}

}  // namespace hwreadings
