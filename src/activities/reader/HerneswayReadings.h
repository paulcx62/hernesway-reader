#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <string>
#include <vector>

// Hernesway host bookkeeping with no device dependencies, so it can be tested
// natively: the Readings index and the end-of-day rule.
namespace hwreadings {

// One reading of a book. Its Core save is <dir>/r<number>.hws2; the host
// presentation fields (screen, end-of-day pause) belong to the save's page.
struct Entry {
  uint16_t number = 0;
  int64_t begun = 0;  // epoch seconds; 0 when the clock was unknown
  bool finished = false;
  uint32_t page = 0;
  uint16_t screen = 0;
  bool endOfDay = false;
  std::string summary;  // "Day 12 · Dunmere"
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
//   R <n> <begun> <finished> <page> <screen> <eod>\t<summary>\t<eodTitle>
inline std::string serialize(const Index& idx) {
  std::string out = "HWRIDX 1\ncurrent " + std::to_string(idx.current) + "\n";
  char buf[96];
  for (const auto& e : idx.entries) {
    std::snprintf(buf, sizeof(buf), "R %u %lld %u %lu %u %u\t", unsigned(e.number), static_cast<long long>(e.begun),
                  unsigned(e.finished), static_cast<unsigned long>(e.page), unsigned(e.screen), unsigned(e.endOfDay));
    out += buf;
    out += clean(e.summary) + "\t" + clean(e.endOfDayTitle) + "\n";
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
      const size_t tab1 = line.find('\t');
      if (tab1 == std::string::npos) return false;
      const size_t tab2 = line.find('\t', tab1 + 1);
      unsigned number = 0, finished = 0, screen = 0, eod = 0;
      long long begun = 0;
      unsigned long page = 0;
      const std::string nums = line.substr(2, tab1 - 2);
      if (std::sscanf(nums.c_str(), "%u %lld %u %lu %u %u", &number, &begun, &finished, &page, &screen, &eod) != 6 ||
          number == 0) {
        return false;
      }
      Entry e;
      e.number = static_cast<uint16_t>(number);
      e.begun = begun;
      e.finished = finished != 0;
      e.page = static_cast<uint32_t>(page);
      e.screen = static_cast<uint16_t>(screen);
      e.endOfDay = eod != 0;
      e.summary = line.substr(tab1 + 1, tab2 == std::string::npos ? std::string::npos : tab2 - tab1 - 1);
      if (tab2 != std::string::npos) e.endOfDayTitle = line.substr(tab2 + 1);
      idx.entries.push_back(std::move(e));
    }
  }
  if (!header) return false;
  if (!idx.entries.empty() && !idx.find(idx.current)) idx.current = idx.entries.back().number;
  return true;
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

// "Reading 2 · begun 13 Dec · Day 12 · Dunmere"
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

}  // namespace hwreadings
