/**
 * @file bin_reader.hpp
 * @brief Little-endian & LEB128 binary reader + HWB2 v0.2 internal data structures.
 * Zero exceptions, zero RTTI, zero story knowledge.
 */
#ifndef HERNESWAY_INTERNAL_BIN_READER_HPP
#define HERNESWAY_INTERNAL_BIN_READER_HPP

#include "hw_alloc.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace hernesway::detail {

inline constexpr uint16_t NO_ID_U16 = 0xffffu;
inline constexpr uint32_t NO_ID_U32 = 0xffffffffu;

inline constexpr uint8_t BLOCK_FLAG_RAW = 0x80u;

enum class BlockKind : uint8_t {
  Node         = 0,
  SharedProg   = 1,
  SharedEffect = 2,
  EffectBlock  = 3,
  M2Formula    = 4,
  Selector     = 5,
  Text         = 6,
  SharedSpan   = 7,
};

enum class Op : uint8_t {
  Flag = 0, Counter = 1, Item = 2, Constant = 3,
  Day = 4, Clock = 5, Place = 6, Once = 7,
  Eq = 8, Ne = 9, Lt = 10, Le = 11, Gt = 12, Ge = 13,
  And = 14, Or = 15, Not = 16,
  DayWindow = 17, ClockWindow = 18,
};

enum class EffectOp : uint8_t {
  Flag = 0, AddCounter = 1, Register = 2, Give = 3,
  TakeOne = 4, TakeAll = 5, Once = 6, Advance = 7,
  Time = 8, Day = 9, Place = 10, Weather = 11,
  StartDeadline = 12, StopDeadline = 13,
  PushReturn = 14, PopReturn = 15,
  Journal = 16, Complete = 17,
};

struct BinReader {
  const uint8_t* data = nullptr;
  size_t         len  = 0;
  size_t         pos  = 0;
  bool           err  = false;

  size_t rem() const noexcept {
    return pos <= len ? (len - pos) : 0;
  }

  bool need(size_t n) noexcept {
    if (n > rem()) { err = true; return false; }
    return true;
  }

  bool checkCount(size_t count, size_t minElemBytes, size_t maxAllowed = SIZE_MAX) noexcept {
    if (err || count > maxAllowed) { err = true; return false; }
    if (minElemBytes > 0 && count > rem() / minElemBytes) { err = true; return false; }
    return true;
  }

  uint8_t u8() {
    if (!need(1)) return 0;
    return data[pos++];
  }

  uint16_t u16() {
    if (!need(2)) return 0;
    uint16_t v = uint16_t(data[pos]) | (uint16_t(data[pos + 1]) << 8);
    pos += 2;
    return v;
  }

  int16_t i16() { return int16_t(u16()); }

  uint32_t u32() {
    if (!need(4)) return 0;
    uint32_t v = uint32_t(data[pos]) | (uint32_t(data[pos + 1]) << 8) |
                 (uint32_t(data[pos + 2]) << 16) | (uint32_t(data[pos + 3]) << 24);
    pos += 4;
    return v;
  }

  int32_t i32() { return int32_t(u32()); }

  uint64_t u64() {
    uint64_t lo = u32();
    uint64_t hi = u32();
    return lo | (hi << 32);
  }

  void skip(size_t n) {
    if (need(n)) pos += n;
  }

  void copyBytes(uint8_t* dst, size_t n) {
    if (!need(n)) return;
    std::memcpy(dst, data + pos, n);
    pos += n;
  }

  HwStr str16() {
    uint16_t n = u16();
    if (!need(n)) return {};
    HwStr s(reinterpret_cast<const char*>(data + pos), n);
    pos += n;
    return s;
  }

  HwStr str32() {
    uint32_t n = u32();
    if (!need(n)) return {};
    HwStr s(reinterpret_cast<const char*>(data + pos), n);
    pos += n;
    return s;
  }

  uint32_t varu() {
    uint32_t shift = 0;
    uint32_t res = 0;
    for (int i = 0; i < 5; ++i) {
      if (!need(1)) return 0;
      uint8_t b = data[pos++];
      res |= uint32_t(b & 0x7fu) << shift;
      if ((b & 0x80u) == 0) return res;
      shift += 7;
    }
    err = true;
    return 0;
  }

  int32_t vars() {
    uint32_t u = varu();
    return int32_t((u >> 1) ^ -int32_t(u & 1u));
  }
};

struct Target {
  uint8_t  kind       = 0;  // 0=Node, 1=Selector, 2=Return, 3=Pending
  uint8_t  resumeKind = 0;  // when kind==3
  uint16_t segId      = 0;  // Amendment A1: u16 everywhere
  uint32_t id         = 0;
};

struct Instruction {
  int32_t a  = 0;
  int32_t b  = 0;
  Op      op = Op::Constant;
};

using Program = HwVec<Instruction>;

struct Effect {
  uint32_t when  = NO_ID_U32;
  uint32_t id    = 0;
  uint32_t value = 0;
  int32_t  minV  = 0;
  int32_t  maxV  = 0;
  Target   target;
  uint16_t bank  = 0;
  EffectOp op    = EffectOp::Complete;
  bool     flagV = false;
};

struct Span {
  bool     isSlot = false;
  uint32_t ref    = 0;
  uint32_t when   = NO_ID_U32;
};

struct M4ChoiceMeta {
  bool     present       = false;
  int32_t  oldOrigCid    = -1;
  int16_t  directKind    = -1;
  int16_t  soleKind      = -1;
  uint8_t  flags         = 0;
  int16_t  destPlaceId   = -1;
  uint16_t unseenScopeId = NO_ID_U16;
};

struct Choice {
  uint32_t              cid         = 0;
  uint16_t              group       = 0;
  int16_t               order       = 0;
  uint32_t              visible     = NO_ID_U32;
  uint32_t              available   = NO_ID_U32;
  uint16_t              source      = NO_ID_U16;
  uint16_t              destination = NO_ID_U16;
  Target                target;
  M4ChoiceMeta          m4;
  HwVec<uint32_t> label;
  HwVec<int32_t>  effects;
};

struct CastMember {
  uint16_t person = 0;
  uint32_t when   = NO_ID_U32;
};

struct M5Binding {
  uint16_t tid        = 0;
  int32_t  visProg    = -1;
  uint16_t pos        = 0;
  int32_t  oldOrigCid = -1;
};

struct NodeRecord {
  uint32_t nid = 0;
  uint8_t  kind = 0;
  uint8_t  headerMode = 0;
  uint16_t headerLabelId = 0;
  uint16_t endPlaceId = NO_ID_U16;
  uint32_t origin = NO_ID_U32;

  uint32_t hdrDay = 0, hdrClock = 0, hdrPlace = 0, hdrWeather = 0, hdrBand = 0, hdrTitle = 0;

  bool     hasNext = false;
  Target   next;
  bool     hasAfterPub = false;
  Target   afterPub;
  uint32_t afterPubWhen = NO_ID_U32;
  bool     hasChoiceClock = false;
  uint32_t choiceClockVal = 0;
  uint32_t choiceClockWhen = NO_ID_U32;
  bool     hasRecord = false;
  uint16_t recordBank = 0;
  uint32_t recordId = 0;
  uint16_t m1Segment = 0;
  uint16_t m4Segment = 0;
  bool     hasM6 = false;
  uint16_t m6At = 0;
  uint16_t m6BlockId = 0;

  HwVec<int32_t>                       entry;
  HwVec<uint32_t>                      presentation;
  HwVec<CastMember>                    cast;
  HwVec<M5Binding>                     m5;
  HwVec<Choice>                        choices;
  HwVec<std::pair<uint32_t, Span>>     privateSpans;
  HwVec<std::pair<uint32_t, Effect>>   privateEffects;
  HwVec<std::pair<uint32_t, Program>>  privateProgs;
};

struct SelectorRule {
  uint32_t when          = NO_ID_U32;
  int16_t  order         = 0;
  uint32_t unseenOnceKey = NO_ID_U32;
  Target   target;
};

struct Selector {
  uint32_t            sid               = 0;
  bool                preferUnseenFirst = false;
  uint16_t            unseenStartIdx    = 0;
  HwVec<SelectorRule> rules;
};

inline Target readTargetFixed(BinReader& r) {
  Target t;
  t.kind = r.u8();
  t.resumeKind = r.u8();
  t.segId = r.u16();
  t.id = r.u32();
  return t;
}

inline Target readTarget(BinReader& r) {
  Target t;
  uint8_t tag = r.u8();
  t.kind = tag & 3u;
  if (t.kind == 3) {
    t.resumeKind = (tag >> 2) & 3u;
    t.segId = r.u16();
    t.id = (t.resumeKind == 2) ? 0 : r.varu();
  } else if (t.kind == 2) {
    t.segId = 0;
    t.id = 0;
  } else {
    t.segId = r.u16();
    t.id = r.varu();
  }
  return t;
}

inline void readProgramInto(BinReader& r, HwVec<Instruction>& out) {
  uint32_t n = r.varu();
  size_t base = out.size();
  out.resize(base + n);
  for (uint32_t i = 0; i < n && !r.err; ++i) {
    Instruction& ins = out[base + i];
    ins.op = static_cast<Op>(r.u8());
    if (ins.op == Op::Flag || ins.op == Op::Counter || ins.op == Op::Item) {
      ins.a = int32_t(r.varu());
    } else if (ins.op == Op::Constant) {
      ins.a = r.vars();
    } else if (ins.op == Op::Once) {
      ins.a = int32_t(r.u8());
      ins.b = int32_t(r.varu());
    } else if (ins.op == Op::DayWindow || ins.op == Op::ClockWindow) {
      ins.a = r.vars();
      ins.b = r.vars();
    }
  }
}

inline Program readProgram(BinReader& r) {
  Program p;
  readProgramInto(r, p);
  return p;
}

inline Effect readEffect(BinReader& r) {
  Effect ef;
  uint8_t tag = r.u8();
  ef.op = static_cast<EffectOp>(tag & 0x7fu);
  if ((tag & 0x80u) != 0) ef.when = r.varu();
  switch (ef.op) {
    case EffectOp::Flag:
      ef.id = r.varu();
      ef.flagV = r.u8() != 0;
      break;
    case EffectOp::AddCounter:
      ef.id = r.varu();
      ef.value = r.varu();
      ef.minV = r.vars();
      ef.maxV = r.vars();
      break;
    case EffectOp::Register:
      ef.id = r.varu();
      ef.value = r.varu();
      break;
    case EffectOp::Give:
      ef.id = r.varu();
      ef.minV = r.vars(); // count
      break;
    case EffectOp::TakeOne:
    case EffectOp::TakeAll:
    case EffectOp::Weather:
    case EffectOp::StartDeadline:
    case EffectOp::StopDeadline:
    case EffectOp::Journal:
      ef.id = r.varu();
      break;
    case EffectOp::Once:
      ef.bank = r.u8();
      ef.id = r.varu();
      ef.flagV = r.u8() != 0;
      break;
    case EffectOp::Advance:
      ef.value = r.varu();
      ef.flagV = r.u8() != 0; // clamp
      break;
    case EffectOp::Time:
    case EffectOp::Day:
    case EffectOp::Place:
      ef.value = r.varu();
      break;
    case EffectOp::PushReturn:
      ef.target = readTarget(r);
      break;
    case EffectOp::PopReturn:
    case EffectOp::Complete:
      break;
  }
  return ef;
}

inline Span readSpan(BinReader& r) {
  Span sp;
  uint8_t flags = r.u8();
  sp.isSlot = (flags & 1u) != 0;
  sp.ref = r.varu();
  if ((flags & 2u) != 0) sp.when = r.varu();
  if ((flags & 4u) != 0) {
    uint32_t n = r.varu();
    r.skip(size_t(n) * 6u);
  }
  return sp;
}

inline Choice readChoice(BinReader& r) {
  Choice c;
  c.cid = r.varu();
  uint8_t opt = r.u8();
  c.group = uint16_t(r.varu());
  c.order = int16_t(r.vars());
  if ((opt & 1u) != 0) c.visible = r.varu();
  if ((opt & 2u) != 0) c.available = r.varu();
  if ((opt & 4u) != 0) c.source = uint16_t(r.varu());
  if ((opt & 8u) != 0) c.destination = uint16_t(r.varu());
  c.target = readTarget(r);
  if ((opt & 16u) != 0) {
    c.m4.present = true;
    c.m4.oldOrigCid = r.vars();
    c.m4.directKind = int16_t(r.vars());
    c.m4.soleKind = int16_t(r.vars());
    c.m4.flags = r.u8();
    c.m4.destPlaceId = int16_t(r.vars());
    uint32_t u = r.varu();
    c.m4.unseenScopeId = (u == 0) ? NO_ID_U16 : uint16_t(u - 1);
  }
  uint32_t lLen = r.varu();
  if (!r.checkCount(lLen, 1u, 4096u)) return c;
  c.label.reserve(lLen);
  for (uint32_t i = 0; i < lLen && !r.err; ++i) c.label.push_back(r.varu());
  if ((opt & 32u) != 0) {
    uint32_t eLen = r.varu();
    if (!r.checkCount(eLen, 1u, 65536u)) return c;
    c.effects.reserve(eLen);
    for (uint32_t i = 0; i < eLen && !r.err; ++i) c.effects.push_back(r.vars());
  }
  return c;
}

inline Selector readSelector(BinReader& r) {
  Selector s;
  s.sid = r.varu();
  s.preferUnseenFirst = r.u8() != 0;
  if (s.preferUnseenFirst) s.unseenStartIdx = uint16_t(r.varu());
  uint32_t n = r.varu();
  if (!r.checkCount(n, 2u, 16384u)) return s;
  s.rules.reserve(n);
  for (uint32_t i = 0; i < n && !r.err; ++i) {
    SelectorRule rule;
    uint8_t ropt = r.u8();
    if ((ropt & 1u) != 0) rule.when = r.varu();
    rule.order = int16_t(r.vars());
    if ((ropt & 2u) != 0) rule.unseenOnceKey = r.varu();
    rule.target = readTarget(r);
    s.rules.push_back(rule);
  }
  return s;
}

inline NodeRecord readNodeRecord(BinReader& r) {
  NodeRecord n;
  n.nid = r.varu();
  n.kind = r.u8();
  n.headerMode = r.u8();
  n.headerLabelId = uint16_t(r.varu());
  uint32_t ep = r.varu();
  n.endPlaceId = (ep == 0) ? NO_ID_U16 : uint16_t(ep - 1);
  uint32_t orig = r.varu();
  n.origin = (orig == 0) ? NO_ID_U32 : (orig - 1);

  n.hdrDay = r.varu();
  n.hdrClock = r.varu();
  n.hdrPlace = r.varu();
  n.hdrWeather = r.varu();
  n.hdrBand = r.varu();
  n.hdrTitle = r.varu();

  uint8_t opt = r.u8();
  if ((opt & 1u) != 0) { n.hasNext = true; n.next = readTarget(r); }
  if ((opt & 2u) != 0) { n.hasAfterPub = true; n.afterPub = readTarget(r); }
  if ((opt & 4u) != 0) n.afterPubWhen = r.varu();
  if ((opt & 8u) != 0) {
    n.hasChoiceClock = true;
    n.choiceClockVal = r.varu();
    uint32_t w = r.varu();
    n.choiceClockWhen = (w == 0) ? NO_ID_U32 : (w - 1);
  }
  if ((opt & 16u) != 0) {
    n.hasRecord = true;
    n.recordBank = r.u8();
    n.recordId = r.varu();
  }
  if ((opt & 32u) != 0) n.m1Segment = r.u16();
  if ((opt & 64u) != 0) n.m4Segment = r.u16();
  if ((opt & 128u) != 0) {
    n.hasM6 = true;
    n.m6At = uint16_t(r.varu());
    n.m6BlockId = uint16_t(r.varu());
  }

  uint32_t entLen = r.varu();
  if (!r.checkCount(entLen, 1u, 65536u)) return n;
  n.entry.reserve(entLen);
  for (uint32_t i = 0; i < entLen && !r.err; ++i) n.entry.push_back(r.vars());

  uint32_t presLen = r.varu();
  if (!r.checkCount(presLen, 1u, 65536u)) return n;
  n.presentation.reserve(presLen);
  for (uint32_t i = 0; i < presLen && !r.err; ++i) n.presentation.push_back(r.varu());

  uint32_t castLen = r.varu();
  if (!r.checkCount(castLen, 2u, 4096u)) return n;
  n.cast.reserve(castLen);
  for (uint32_t i = 0; i < castLen && !r.err; ++i) {
    CastMember cm;
    cm.person = uint16_t(r.varu());
    uint32_t w = r.varu();
    cm.when = (w == 0) ? NO_ID_U32 : (w - 1);
    n.cast.push_back(cm);
  }

  uint32_t m5Len = r.varu();
  if (!r.checkCount(m5Len, 4u, 4096u)) return n;
  n.m5.reserve(m5Len);
  for (uint32_t i = 0; i < m5Len && !r.err; ++i) {
    M5Binding b;
    b.tid = uint16_t(r.varu());
    b.visProg = r.vars();
    b.pos = uint16_t(r.varu());
    b.oldOrigCid = r.vars();
    n.m5.push_back(b);
  }

  uint32_t chLen = r.varu();
  if (!r.checkCount(chLen, 3u, 4096u)) return n;
  n.choices.reserve(chLen);
  for (uint32_t i = 0; i < chLen && !r.err; ++i) n.choices.push_back(readChoice(r));

  uint32_t spLen = r.varu();
  if (!r.checkCount(spLen, 2u, 4096u)) return n;
  n.privateSpans.reserve(spLen);
  for (uint32_t i = 0; i < spLen && !r.err; ++i) {
    uint32_t spId = r.varu();
    n.privateSpans.push_back({spId, readSpan(r)});
  }

  uint32_t peLen = r.varu();
  if (!r.checkCount(peLen, 2u, 4096u)) return n;
  n.privateEffects.reserve(peLen);
  for (uint32_t i = 0; i < peLen && !r.err; ++i) {
    uint32_t eid = r.varu();
    n.privateEffects.push_back({eid, readEffect(r)});
  }

  uint32_t ppLen = r.varu();
  if (!r.checkCount(ppLen, 2u, 4096u)) return n;
  n.privateProgs.reserve(ppLen);
  for (uint32_t i = 0; i < ppLen && !r.err; ++i) {
    uint32_t pid = r.varu();
    n.privateProgs.push_back({pid, readProgram(r)});
  }

  return n;
}

inline void skipSpan(BinReader& r) {
  uint8_t flags = r.u8();
  r.varu();
  if ((flags & 2u) != 0) r.varu();
  if ((flags & 4u) != 0) {
    uint32_t n = r.varu();
    r.skip(size_t(n) * 6u);
  }
}

inline void skipTarget(BinReader& r) {
  uint8_t kind = r.u8();
  if (kind == 0 || kind == 1) {
    r.u16();
    r.varu();
  } else if (kind == 3) {
    r.u8();
    r.u16();
    r.varu();
  }
}

inline void skipChoice(BinReader& r) {
  r.varu();
  uint8_t opt = r.u8();
  r.varu();
  r.vars();
  if ((opt & 1u) != 0) r.varu();
  if ((opt & 2u) != 0) r.varu();
  if ((opt & 4u) != 0) r.varu();
  if ((opt & 8u) != 0) r.varu();
  skipTarget(r);
  if ((opt & 16u) != 0) {
    r.vars();
    r.vars();
    r.vars();
    r.u8();
    r.vars();
    r.varu();
  }
  uint32_t lLen = r.varu();
  for (uint32_t i = 0; i < lLen && !r.err; ++i) r.varu();
  if ((opt & 32u) != 0) {
    uint32_t eLen = r.varu();
    for (uint32_t i = 0; i < eLen && !r.err; ++i) r.vars();
  }
}

inline void skipProgram(BinReader& r) {
  uint32_t instCnt = r.varu();
  for (uint32_t k = 0; k < instCnt && !r.err; ++k) {
    Op op = static_cast<Op>(r.u8());
    if (op == Op::Flag || op == Op::Counter || op == Op::Item) r.varu();
    else if (op == Op::Constant) r.vars();
    else if (op == Op::Once) { r.u8(); r.varu(); }
    else if (op == Op::DayWindow || op == Op::ClockWindow) { r.vars(); r.vars(); }
  }
}

inline uint32_t skipNodeRecord(BinReader& r) {
  uint32_t nid = r.varu();
  r.u8(); r.u8();
  r.varu(); r.varu(); r.varu();
  r.varu(); r.varu(); r.varu(); r.varu(); r.varu(); r.varu();
  uint8_t opt = r.u8();
  if ((opt & 1u) != 0) skipTarget(r);
  if ((opt & 2u) != 0) skipTarget(r);
  if ((opt & 4u) != 0) r.varu();
  if ((opt & 8u) != 0) { r.varu(); r.varu(); }
  if ((opt & 16u) != 0) { r.u8(); r.varu(); }
  if ((opt & 32u) != 0) r.u16();
  if ((opt & 64u) != 0) r.u16();
  if ((opt & 128u) != 0) { r.varu(); r.varu(); }
  uint32_t entLen = r.varu();
  for (uint32_t i = 0; i < entLen && !r.err; ++i) r.vars();
  uint32_t presLen = r.varu();
  for (uint32_t i = 0; i < presLen && !r.err; ++i) r.varu();
  uint32_t castLen = r.varu();
  for (uint32_t i = 0; i < castLen && !r.err; ++i) { r.varu(); r.varu(); }
  uint32_t m5Len = r.varu();
  for (uint32_t i = 0; i < m5Len && !r.err; ++i) { r.varu(); r.vars(); r.varu(); r.vars(); }
  uint32_t chLen = r.varu();
  for (uint32_t i = 0; i < chLen && !r.err; ++i) skipChoice(r);
  uint32_t spLen = r.varu();
  for (uint32_t i = 0; i < spLen && !r.err; ++i) { r.varu(); skipSpan(r); }
  uint32_t peLen = r.varu();
  for (uint32_t i = 0; i < peLen && !r.err; ++i) { r.varu(); (void)readEffect(r); }
  uint32_t ppLen = r.varu();
  for (uint32_t i = 0; i < ppLen && !r.err; ++i) { r.varu(); skipProgram(r); }
  return nid;
}

}  // namespace hernesway::detail

#endif  // HERNESWAY_INTERNAL_BIN_READER_HPP
