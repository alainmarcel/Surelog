/*
 Copyright 2026 Alain Dargelas

 Licensed under the Apache License, Version 2.0 (the "License");
 you may not use this file except in compliance with the License.
 You may obtain a copy of the License at

 http://www.apache.org/licenses/LICENSE-2.0

 Unless required by applicable law or agreed to in writing, software
 distributed under the License is distributed on an "AS IS" BASIS,
 WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 See the License for the specific language governing permissions and
 limitations under the License.
 */

// Cygwin (MSYS2's runtime) declares pthread_getattr_np only for
// _GNU_SOURCE, which strict -std=c++NN leaves undefined; it must precede
// every system header.
#if defined(__CYGWIN__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "Surelog/SourceCompile/RdParser/RdParserBase.h"

#include <antlr4-runtime.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__) || defined(__APPLE__) || defined(__CYGWIN__)
#include <pthread.h>
#endif

namespace SURELOG::rd {

namespace {
// The bit words of a grammar's token sets, computed once per grammar.
const std::vector<uint64_t>& setWords(
    const std::vector<std::vector<size_t>>& sets, size_t words) {
  static std::mutex mutex;
  static std::map<const void*, std::vector<uint64_t>> cache;
  std::scoped_lock<std::mutex> lock(mutex);
  auto it = cache.find(&sets);
  if (it != cache.end()) return it->second;
  std::vector<uint64_t> bits(sets.size() * words, 0);
  for (size_t s = 0; s < sets.size(); ++s) {
    for (size_t type : sets[s]) {
      const size_t bit = (type == antlr4::Token::EOF) ? 0 : type;
      bits[s * words + bit / 64] |= uint64_t{1} << (bit % 64);
    }
  }
  return cache.emplace(&sets, std::move(bits)).first->second;
}

// Address below which the current thread's stack must not grow, keeping a
// safety margin for the frames the parse does not count (listeners called
// later run on a fresh stack; this is only the parse itself).
// The lowest address of the calling thread's stack, 0 when the platform
// does not say.  A thread's stack does not move, so it is read once per
// thread (on the Linux main thread pthread_getattr_np parses
// /proc/self/maps).
uintptr_t threadStackLow() {
  thread_local uintptr_t low = 0;
  thread_local bool known = false;
  if (known) return low;
  known = true;
#if defined(_WIN32)
  // The whole reserve (the executables link with a 64MB stack); the guard
  // pages at its bottom are inside the margin kept below.
  ULONG_PTR lowLimit = 0;
  ULONG_PTR highLimit = 0;
  GetCurrentThreadStackLimits(&lowLimit, &highLimit);
  low = static_cast<uintptr_t>(lowLimit);
#elif defined(__APPLE__)
  const pthread_t self = pthread_self();
  const uintptr_t top =
      reinterpret_cast<uintptr_t>(pthread_get_stackaddr_np(self));
  const size_t size = pthread_get_stacksize_np(self);
  if (top > size) low = top - size;
#elif defined(__linux__) || defined(__CYGWIN__)
  pthread_attr_t attr;
  if (pthread_getattr_np(pthread_self(), &attr) == 0) {
    void* addr = nullptr;
    size_t size = 0;
    if (pthread_attr_getstack(&attr, &addr, &size) == 0 && addr != nullptr)
      low = reinterpret_cast<uintptr_t>(addr);
    pthread_attr_destroy(&attr);
  }
#endif
  return low;
}

uintptr_t stackLowLimit(size_t overrideBudget) {
  char probe = 0;
  const uintptr_t here = reinterpret_cast<uintptr_t>(&probe);
  constexpr size_t kMargin = 256 * 1024;
  if (overrideBudget != 0) return here - overrideBudget;
  size_t available = 1024 * 1024;  // conservative default
  const uintptr_t low = threadStackLow();
  if (low != 0 && here > low) available = here - low;
  if (available <= 2 * kMargin) return here - available / 2;
  return here - (available - kMargin);
}
}  // namespace

RdParserBase::Shared* RdParserBase::sharedFor(const void* grammar) {
  thread_local std::map<const void*, std::unique_ptr<Shared>> shared;
  std::unique_ptr<Shared>& p = shared[grammar];
  if (!p) p = std::make_unique<Shared>();
  return p.get();
}

RdParserBase::RdParserBase(antlr4::TokenStream* tokens,
                           const std::vector<std::vector<size_t>>& sets,
                           const std::vector<RdSite>& sites,
                           size_t tokenCapacity)
    : m_tokens(tokens),
      m_sites(sites),
      m_capacity(tokenCapacity),
      m_words((tokenCapacity + 63) / 64),
      m_sh(sharedFor(&sets)) {
  m_setWords = setWords(sets, m_words).data();
}

RdParserBase::~RdParserBase() = default;

bool RdParserBase::beginParse(bool retry) {
  m_toks.clear();
  m_types.clear();
  const size_t n = m_tokens->size();
  for (size_t i = 0; i < n; ++i) {
    antlr4::Token* t = m_tokens->get(i);
    if (t->getChannel() != antlr4::Token::DEFAULT_CHANNEL) continue;
    if (!m_deleted.empty() && m_deleted.count(t->getTokenIndex()) != 0)
      continue;
    m_toks.push_back(t);
    m_types.push_back(t->getType());
    if (t->getType() == antlr4::Token::EOF) break;
  }
  if (m_toks.empty() || m_types.back() != antlr4::Token::EOF) return false;
  m_pos = 0;
  m_build = true;
  m_abort = false;
  m_stop = false;
  m_ll2 = std::getenv("SURELOG_RDPARSER_NOLL2") == nullptr;
  m_tooDeep = false;
  m_matchedEOF = false;
  m_failPos = ~size_t{0};
  m_consumedEnd = 0;
  m_horizonHits = 0;
  m_buildHits = 0;
  m_checkDepth = 0;
  m_root = nullptr;
  if (retry) {
    // Rule entries carry the hit flag in bit 63, probe entries in bit 4
    // (16), check entries in bit 2 (4); the second half of a key says
    // which: bit 61 a check, bit 60 or 59 a probe, else a rule.
    m_memo.filter([](const FlatMemo::Key& key, int64_t value) {
      const uint64_t k2 = key.second;
      const uint64_t v = static_cast<uint64_t>(value);
      bool hit;
      if ((k2 >> 61) == 1)
        hit = (v & 4) != 0;
      else if ((k2 >> 59) != 0 && (k2 >> 61) == 0)
        hit = (v & 16) != 0;
      else
        hit = (v >> 63) != 0;
      return !hit;
    });
  } else {
    m_memo.clear();
  }
  m_memoLimit = size_t{1} << 15;
  // The cache keeps what earlier files taught it, up to a bound.
  if (m_sh->predTypes.size() > (size_t{1} << 22)) {
    m_sh->pred.clear();
    m_sh->predTypes.clear();
  }
  m_predOn =
      !m_noPredCache && std::getenv("SURELOG_RDPARSER_NOPREDCACHE") == nullptr;
  m_look = 0;
  m_textPreds = 0;
  m_frames.clear();
  m_horizon = ~size_t{0};
  m_truncations = 0;
  m_lowWater = ~size_t{0};
  m_trace = std::getenv("SURELOG_RDPARSER_TRACE") != nullptr;
  m_horizonTokens = 32;
  if (const char* h = std::getenv("SURELOG_RDPARSER_HORIZON"))
    m_horizonTokens = std::strtoul(h, nullptr, 10);
  if (m_sh->dynWords.empty()) {
    const std::vector<uint64_t> empty(m_words, 0);
    internDynSet(empty.data());  // id 0: what follows the start rule
  }
  m_frames.push_back(Frame{kNoSite, 0, 0, 0});
  m_arena.clear();
  m_stackLow = stackLowLimit(m_stackBudgetOverride);
  return true;
}

void RdParserBase::trace(size_t pos, int nv, const int* viable,
                         const size_t* ends, int k, bool ok) const {
  std::string line = "RDTRACE at '" + tokAt(pos)->getText() + "'@" +
                     std::to_string(tokAt(pos)->getLine()) + ":" +
                     std::to_string(tokAt(pos)->getCharPositionInLine()) +
                     " build=" + std::to_string(m_build) +
                     " horizon=" + std::to_string(m_horizon) + " viable:";
  for (int i = 0; i < nv; ++i) {
    line += " " + std::to_string(viable[i]) + "->'" +
            tokAt(ends[i])->getText() + "'";
  }
  line += " checked " + std::to_string(viable[k]) + (ok ? " ok" : " FAILED");
  fprintf(stderr, "%s\n", line.c_str());
}

RdParserBase::Frame RdParserBase::popFrameForContinuation() {
  Frame f = m_frames.back();
  m_frames.pop_back();
  if (m_frames.size() < m_lowWater) m_lowWater = m_frames.size();
  return f;
}

void RdParserBase::keepOnlyEof() {
  m_toks.erase(m_toks.begin(), m_toks.end() - 1);
  m_types.erase(m_types.begin(), m_types.end() - 1);
}

size_t RdParserBase::failurePos() const {
  if (m_failPos == ~size_t{0}) return ~size_t{0};
  return std::max(m_failPos, m_consumedEnd);
}

antlr4::Token* RdParserBase::failureToken() const {
  const size_t pos = failurePos();
  if (pos == ~size_t{0} || m_toks.empty()) return nullptr;
  return tokAt(pos);
}

std::string RdParserBase::syntaxErrorMessage(antlr4::Token* t) {
  if (t->getType() == antlr4::Token::EOF) return "unexpected end of file";
  std::string msg = "unexpected '";
  for (char ch : t->getText()) {
    switch (ch) {
      case '\n':
        msg += "\\n";
        break;
      case '\r':
        msg += "\\r";
        break;
      case '\t':
        msg += "\\t";
        break;
      default:
        msg += ch;
    }
  }
  msg += "'";
  return msg;
}

std::vector<antlr4::Token*> RdParserBase::deletedTokens() const {
  std::vector<size_t> indices(m_deleted.begin(), m_deleted.end());
  std::sort(indices.begin(), indices.end());
  std::vector<antlr4::Token*> tokens;
  tokens.reserve(indices.size());
  for (size_t i : indices) tokens.push_back(m_tokens->get(i));
  return tokens;
}

bool RdParserBase::recordSyntaxError() {
  antlr4::Token* t = failureToken();
  if (t == nullptr) return false;
  m_syntaxErrors.push_back(t);
  return true;
}

void RdParserBase::sortSyntaxErrors() {
  std::sort(m_syntaxErrors.begin(), m_syntaxErrors.end(),
            [](antlr4::Token* a, antlr4::Token* b) {
              return a->getTokenIndex() < b->getTokenIndex();
            });
  m_syntaxErrors.erase(
      std::unique(m_syntaxErrors.begin(), m_syntaxErrors.end()),
      m_syntaxErrors.end());
}

bool RdParserBase::cascadeFailure() const {
  if (m_resumeIndex == ~size_t{0} || failurePos() == ~size_t{0}) return false;
  // The position of the resume token in this parse's token list.
  const auto it = std::lower_bound(m_toks.begin(), m_toks.end(), m_resumeIndex,
                                   [](antlr4::Token* t, size_t index) {
                                     return t->getTokenIndex() < index;
                                   });
  const size_t resume = static_cast<size_t>(it - m_toks.begin());
  const size_t f = failurePos();
  if (f < resume || f - resume >= kCascadeTokens) return false;
  return !m_resumeClean || f == resume;
}

bool RdParserBase::deleteAroundFailure(bool cascade) {
  if (failurePos() == ~size_t{0} || m_toks.empty()) return false;
  const size_t eof = m_toks.size() - 1;  // the EOF token
  const size_t f = std::min(failurePos(), eof);
  auto in = [this](const std::vector<size_t>& types, size_t pos) {
    return std::find(types.begin(), types.end(), m_types[pos]) != types.end();
  };
  auto boundary = [&](size_t pos) {
    return in(m_stmtEnds, pos) || in(m_blockKeywords, pos);
  };
  size_t from = f;
  size_t to = f;
  // Whether a deletion ending at a statement end takes it.
  const bool takeEnd = !m_keepStmtEnds;
  if (cascade) {
    while (to != eof && !in(m_stmtEnds, to)) ++to;
    if (to != eof && takeEnd) ++to;
  } else {
    while (from > 0 && !boundary(from - 1)) --from;
    if (f != eof && !in(m_blockKeywords, f) &&
        (takeEnd || !in(m_stmtEnds, f))) {
      while (to != eof && !boundary(to)) ++to;
      if (to != eof && in(m_stmtEnds, to) && takeEnd) ++to;
    }
  }
  if (to == from) {
    if (f == eof) return false;
    to = f + 1;
  }
  for (size_t i = from; i < to; ++i)
    m_deleted.insert(m_toks[i]->getTokenIndex());
  m_resumeIndex = m_toks[to]->getTokenIndex();
  m_resumeClean =
      to > from && (takeEnd ? in(m_stmtEnds, to - 1) : in(m_stmtEnds, to));
  return true;
}

uint32_t RdParserBase::internDynSet(const uint64_t* words) {
  std::vector<uint64_t> key(words, words + m_words);
  auto it = m_sh->dynIds.find(key);
  if (it != m_sh->dynIds.end()) return it->second;
  const uint32_t id = static_cast<uint32_t>(m_sh->dynWords.size() / m_words);
  m_sh->dynWords.insert(m_sh->dynWords.end(), key.begin(), key.end());
  m_sh->dynIds.emplace(std::move(key), id);
  return id;
}

uint32_t RdParserBase::followOfCall(uint32_t site, uint32_t callerFollow) {
  const RdSite& s = m_sites[site];
  const uint64_t key =
      (uint64_t{site} << 32) | (s.reachesEnd ? callerFollow : 0xFFFFFFFFU);
  auto it = m_sh->callFollow.find(key);
  if (it != m_sh->callFollow.end()) return it->second;
  std::vector<uint64_t> words(m_setWords + s.follow * m_words,
                              m_setWords + (s.follow + 1) * m_words);
  if (s.reachesEnd) {
    for (size_t i = 0; i < m_words; ++i)
      words[i] |= m_sh->dynWords[callerFollow * m_words + i];
  }
  const uint32_t id = internDynSet(words.data());
  m_sh->callFollow.emplace(key, id);
  return id;
}

bool RdParserBase::fail() {
  // The furthest position any attempt failed at, speculative or not: where
  // the input stops making sense.
  if (m_failPos == ~size_t{0} || m_pos > m_failPos) m_failPos = m_pos;
  return false;
}

bool RdParserBase::match(size_t type, antlr4::ParserRuleContext* ctx) {
  if (m_abort || m_stop) return false;
  if (m_pos >= m_horizon) {
    m_stop = true;
    return false;
  }
  if (LA(1) != type) return fail();
  if (m_build) {
    auto* node = new antlr4::tree::TerminalNodeImpl(m_toks[m_pos]);
    own(node);
    ctx->addChild(node);
  }
  if (type == antlr4::Token::EOF) {
    if (m_build) m_matchedEOF = true;
  } else {
    ++m_pos;
    if (m_pos > m_consumedEnd) m_consumedEnd = m_pos;
  }
  return true;
}

bool RdParserBase::matchEofInSet(antlr4::ParserRuleContext* ctx) {
  const bool matched = m_matchedEOF;
  const bool ok = match(antlr4::Token::EOF, ctx);
  m_matchedEOF = matched;
  return ok;
}

bool RdParserBase::predFind(uint64_t key, int* result) const {
  auto it = m_sh->pred.find(key);
  if (it == m_sh->pred.end()) return false;
  const std::vector<PredEntry>& entries = it->second;
  const auto hit =
      std::find_if(entries.begin(), entries.end(), [this](const PredEntry& e) {
        return m_pos + e.len <= m_types.size() &&
               std::memcmp(&m_sh->predTypes[e.off], &m_types[m_pos],
                           e.len * sizeof(size_t)) == 0;
      });
  if (hit == entries.end()) return false;
  if (m_pos + hit->len - 1 > m_look) m_look = m_pos + hit->len - 1;
  *result = hit->result;
  return true;
}

void RdParserBase::predStore(uint64_t key, size_t len, int result) {
  std::vector<PredEntry>& v = m_sh->pred[key];
  if (v.size() >= 16) return;
  v.push_back(
      PredEntry{static_cast<uint32_t>(len), result, m_sh->predTypes.size()});
  m_sh->predTypes.insert(m_sh->predTypes.end(), m_types.begin() + m_pos,
                         m_types.begin() + m_pos + len);
}

bool RdParserBase::isTimeUnit() const {
  ++m_textPreds;
  const antlr4::Token* prev = prevTok();
  const antlr4::Token* cur = tokAt(m_pos);
  if (prev == nullptr || cur == nullptr) return false;
  return cur->getStartIndex() == prev->getStopIndex() + 1;
}

void RdParserBase::own(antlr4::tree::ParseTree* node) {
  m_arena.emplace_back(node);
}

void RdParserBase::replaceLastChild(antlr4::ParserRuleContext* parent,
                                    antlr4::ParserRuleContext* ctx) {
  if (parent == nullptr) {
    m_root = ctx;
    return;
  }
  parent->removeLastChild();
  parent->addChild(ctx);
}

antlr4::ParserRuleContext* RdParserBase::startRule(
    antlr4::ParserRuleContext* ctx, antlr4::ParserRuleContext* parent) {
  ctx->start = tokAt(m_pos);
  if (parent != nullptr) {
    parent->addChild(ctx);
  } else {
    m_root = ctx;
  }
  return ctx;
}

void RdParserBase::endRule(antlr4::ParserRuleContext* ctx) {
  ctx->stop = m_matchedEOF ? tokAt(m_pos) : prevTok();
}

antlr4::ParserRuleContext* RdParserBase::startRecursion(
    antlr4::ParserRuleContext* ctx) {
  ctx->start = tokAt(m_pos);
  return ctx;
}

antlr4::ParserRuleContext* RdParserBase::pushRecursion(
    antlr4::ParserRuleContext* prev, antlr4::ParserRuleContext* ctx) {
  prev->parent = ctx;
  prev->stop = prevTok();
  ctx->start = prev->start;
  ctx->addChild(prev);
  return ctx;
}

void RdParserBase::endRecursion(antlr4::ParserRuleContext* ctx,
                                antlr4::ParserRuleContext* parent) {
  ctx->stop = prevTok();
  ctx->parent = parent;
  if (parent != nullptr) {
    parent->addChild(ctx);
  } else {
    m_root = ctx;
  }
}

bool RdParserBase::stackExhausted() const {
  char probe = 0;
  return reinterpret_cast<uintptr_t>(&probe) < m_stackLow;
}

uint64_t RdParserBase::localContext(size_t k, uint32_t site, int prec,
                                    bool pending) const {
  // Frames top - k + 1 .. top; with `pending`, top is the frame about to be
  // pushed, (site, prec), and the others are the last k - 1 of the stack.
  const size_t n = m_frames.size() + (pending ? 1 : 0);
  const size_t first = n - k;  // index of the first frame of the region
  uint64_t h = 0x8CB92BA72F3D8DD7ULL;
  if (first > 0) {
    const Frame& below = m_frames[first - 1];
    h ^= (uint64_t{below.follow} << 1 | (below.site == kNoSite ? 1 : 0)) *
             0x9E3779B97F4A7C15ULL ^
         (uint64_t(below.prec & 0xff) * 0xC2B2AE3D27D4EB4FULL);
  }
  for (size_t i = first; i < n; ++i) {
    const bool own = pending && i == n - 1;
    const uint32_t s = own ? site : m_frames[i].site;
    const int p = own ? prec : m_frames[i].prec;
    h = (h ^ (uint64_t{s} * 0x9E3779B97F4A7C15ULL) ^
         (uint64_t(p & 0xff) << 56)) *
            0xBF58476D1CE4E5B9ULL +
        0x94D049BB133111EBULL;
  }
  return h ^ (uint64_t{k} * 0xD6E8FEB86659FD93ULL);
}

void RdParserBase::trimMemo() {
  // The build-mode parse never goes back: an entry for a position behind it
  // is never looked up again (but by a retry, which recomputes it).  Every
  // key holds its position in the low 40 bits of its second word.  Keeping
  // the table small keeps it in cache: a large file otherwise spends most
  // of its time missing in a table of a million entries.
  const uint64_t pos = m_pos;
  m_memo.filter([pos](const FlatMemo::Key& key, int64_t) {
    return (key.second & ((uint64_t{1} << 40) - 1)) >= pos;
  });
  if (m_memo.size() * 2 > m_memoLimit) m_memoLimit = m_memo.size() * 2;
}

RdParserBase::RuleFrame::RuleFrame(RdParserBase* parser, size_t rule, int prec,
                                   uint32_t site)
    : m_parser(parser), m_start(parser->m_pos) {
  if (parser->m_abort || parser->m_stop) {
    m_done = true;
    return;
  }
  const uint32_t follow =
      site == kNoSite
          ? 0
          : parser->followOfCall(site, parser->m_frames.back().follow);
  // The invocation's context: the call sites and precedences on the stack.
  const uint64_t ctx =
      (parser->m_frames.back().ctx ^ (uint64_t{site} * 0x9E3779B97F4A7C15ULL) ^
       (uint64_t(prec & 0xff) << 56)) *
          0xBF58476D1CE4E5B9ULL +
      0x94D049BB133111EBULL;
  m_ctx = ctx;
  if (parser->m_build && parser->m_memo.size() > parser->m_memoLimit)
    parser->trimMemo();
  if (!parser->m_build) {
    m_key = (uint64_t{rule} << 40) | (uint64_t(prec & 0xff) << 32) | follow;
    m_key2 = m_start;
    // An entry is (end + 1, 0 for a failure) and, above bit 32, the lowest
    // stack size a continuation check inside reached: replayed on a hit, as
    // is a truncation by the horizon of an enclosing check.
    bool truncated = false;
    bool byContext = false;
    size_t localLow = ~size_t{0};  // the low water of a local-context hit
    uint64_t look = 0;
    const int64_t* it = parser->m_memo.find({m_key, m_key2}, &look);
    if (it == nullptr) {
      // Entries that depended on the frames below this one: under the
      // context of as many frames as they reached (see localContext()).
      uint64_t mlook = 0;
      localLow = ~size_t{0};
      if (const int64_t* mask = parser->m_memo.find(
              {m_key, m_key2 | (uint64_t{1} << 58)}, &mlook)) {
        for (uint64_t bits = static_cast<uint64_t>(*mask);
             bits != 0 && it == nullptr; bits &= bits - 1) {
          const size_t k = lowestBit(bits);
          if (k > parser->m_frames.size() + 1) break;
          it = parser->m_memo.find(
              {parser->localContext(k, site, prec, true) ^ uint64_t{rule},
               m_start | (uint64_t{1} << 63) | (uint64_t{1} << 58)},
              &look);
          if (it != nullptr) localLow = parser->m_frames.size() + 1 - k;
        }
      }
      if (it == nullptr)
        it = parser->m_memo.find(
            {ctx ^ uint64_t{rule}, m_start | (uint64_t{1} << 63)}, &look);
      byContext = true;
    }
    if (it == nullptr && parser->m_horizon != ~size_t{0}) {
      it = parser->m_memo.find(
          {ctx ^ uint64_t{rule} ^ (parser->m_horizon * 0xD6E8FEB86659FD93ULL),
           m_start | (uint64_t{3} << 62)},
          &look);
      truncated = it != nullptr;
      byContext = true;
    }
    if (it != nullptr) {
      m_done = true;
      parser->mergeLook(look);
      const uint64_t v = static_cast<uint64_t>(*it);
      const uint64_t end1 = v & 0xffffffffULL;
      const size_t low = localLow != ~size_t{0}
                             ? localLow
                             : static_cast<size_t>((v >> 32) & 0x7fffffffULL);
      if (byContext && low < parser->m_lowWater) parser->m_lowWater = low;
      if (truncated) ++parser->m_truncations;
      if (v >> 63) ++parser->m_horizonHits;
      if (end1 != 0) {
        parser->m_pos = static_cast<size_t>(end1 - 1);
        m_result = true;
      }
      return;
    }
  }
  if (parser->stackExhausted()) {
    parser->m_abort = true;
    parser->m_tooDeep = true;
    m_done = true;
    return;
  }
  parser->m_frames.push_back(Frame{site, follow, prec, ctx});
  m_pushed = true;
  m_truncations = parser->m_truncations;
  m_hits = parser->m_horizonHits;
  m_index = parser->m_frames.size() - 1;
  m_savedLowWater = parser->m_lowWater;
  parser->m_lowWater = ~size_t{0};
  m_look = parser->beginLook();
}

RdParserBase::RuleFrame::~RuleFrame() {
  if (m_pushed) {
    m_parser->endLook(m_look);
    m_parser->m_frames.pop_back();
    if (m_savedLowWater < m_parser->m_lowWater)
      m_parser->m_lowWater = m_savedLowWater;
  }
}

bool RdParserBase::RuleFrame::finish(bool ok) {
  if (m_parser->m_abort || m_parser->m_stop) return false;
  // Memoised by (rule, position, precedence, follow set) -- all the parse
  // depends on -- unless a decision inside was resolved by a continuation
  // check that went on past the end of this rule into its callers, or this
  // runs inside a continuation check: then by (rule, position, context), the
  // context being the whole invocation stack.  When a check inside was cut
  // short by an enclosing check's horizon, the horizon is part of the key.
  if (!m_parser->m_build) {
    const uint64_t low = m_parser->m_lowWater < 0x7fffffffULL
                             ? m_parser->m_lowWater
                             : 0x7fffffffULL;
    const int64_t end = static_cast<int64_t>(
        (ok ? static_cast<uint64_t>(m_parser->m_pos) + 1 : 0) | (low << 32) |
        (m_parser->m_horizonHits != m_hits ? uint64_t{1} << 63 : 0));
    const uint64_t rule = m_key >> 40;
    const uint64_t look = m_parser->regionLook(m_look);
    if (m_parser->m_truncations != m_truncations) {
      m_parser->m_memo.emplace(
          std::make_pair(
              m_ctx ^ rule ^ (m_parser->m_horizon * 0xD6E8FEB86659FD93ULL),
              m_start | (uint64_t{3} << 62)),
          end, look);
    } else if (m_parser->m_lowWater > m_index && m_parser->m_checkDepth == 0) {
      m_parser->m_memo.emplace(std::make_pair(m_key, m_key2), end, look);
    } else if (m_parser->m_lowWater <= m_index &&
               m_index + 1 - m_parser->m_lowWater < 63) {
      // Under the context of the frames the computation went down to.
      const size_t k = m_index + 1 - m_parser->m_lowWater;
      m_parser->m_memo.emplace(
          std::make_pair(m_parser->localContext(k, 0, 0, false) ^ rule,
                         m_start | (uint64_t{1} << 63) | (uint64_t{1} << 58)),
          end, look);
      const std::pair<uint64_t, uint64_t> mkey{m_key,
                                               m_key2 | (uint64_t{1} << 58)};
      uint64_t mlook = 0;
      const int64_t* mask = m_parser->m_memo.find(mkey, &mlook);
      const int64_t bits = (mask ? *mask : 0) | (int64_t{1} << k);
      if (mask == nullptr)
        m_parser->m_memo.emplace(mkey, bits, 0);
      else
        const_cast<int64_t&>(*mask) = bits;
    } else {
      m_parser->m_memo.emplace(
          std::make_pair(m_ctx ^ rule, m_start | (uint64_t{1} << 63)), end,
          look);
    }
  }
  return ok;
}

}  // namespace SURELOG::rd
