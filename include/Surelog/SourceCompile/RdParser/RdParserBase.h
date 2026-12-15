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

/*
 * File:   RdParserBase.h
 *
 * Runtime of the generated recursive-descent parsers (SvRdParser,
 * VhdlRdParser).  They read the token stream of the ANTLR lexer and build
 * the parse tree the ANTLR-generated parser would build -- the same
 * `<Grammar>::<Rule>Context` classes, children, start/stop tokens and
 * parent links -- so every listener and tree walker runs unchanged.
 *
 * The parser only has to be right on VALID input: at the first syntax
 * error it gives up (parse() returns nullptr) and the caller re-parses the
 * file with ANTLR, which owns error messages and recovery -- unless it asks
 * for parseRecovering(), which reports the failure points itself and
 * recovers by deleting the failing statement and parsing again.
 *
 * Hardening: no ANTLR prediction.  A decision is LL(1) or, when the
 * alternatives share a first token, a bounded speculation over the
 * candidates in order, with rule invocations memoised (packrat), so a parse
 * is linear in the input.  The recursion depth is bounded by the stack
 * actually available: past it the parse stops with tooDeep() set instead of
 * overflowing the stack.
 */

#ifndef SURELOG_RDPARSERBASE_H
#define SURELOG_RDPARSERBASE_H
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace antlr4 {
class ParserRuleContext;
class Token;
class TokenStream;
namespace tree {
class ParseTree;
}
}  // namespace antlr4

namespace SURELOG::rd {

// Index of the lowest set bit of a non-zero value.
inline size_t lowestBit(uint64_t bits) {
#if defined(_MSC_VER)
  unsigned long index = 0;
  _BitScanForward64(&index, bits);
  return static_cast<size_t>(index);
#else
  return static_cast<size_t>(__builtin_ctzll(bits));
#endif
}

// What may follow a rule invocation inside the calling rule: a token set,
// and whether the rest of the calling rule can be empty (then whatever
// follows the caller may follow too).
struct RdSite {
  uint32_t follow;
  bool reachesEnd;
};

class RdParserBase {
 public:
  static constexpr uint32_t kNoSite = ~uint32_t{0};

  virtual ~RdParserBase();
  RdParserBase(const RdParserBase&) = delete;
  RdParserBase& operator=(const RdParserBase&) = delete;

  // The parse stopped because the input nests deeper than the stack allows.
  bool tooDeep() const { return m_tooDeep; }
  // The token where the (non-speculative) parse failed, or nullptr.
  antlr4::Token* failureToken() const;
  // Statistics: speculations run, memo entries.
  uint64_t speculations() const { return m_speculations; }
  uint64_t continuations() const { return m_continuations; }
  // Parses redone with a longer continuation horizon.
  uint64_t retries() const { return m_retries; }
  uint64_t probes() const { return m_probes; }
  size_t memoSize() const { return m_memo.size(); }

  // Overrides the stack budget, in bytes (tests).
  void setStackBudget(size_t bytes) { m_stackBudgetOverride = bytes; }

  // ---- error recovery (parseRecovering() of the generated parsers)
  // The token types that bound the statement a recovery deletes: a
  // statement end (deleted with the statement) and the block keywords
  // (`begin`, `end...`: never deleted unless the failure is on one).
  // `keepStatementEnds`: a deletion stops before a statement end instead of
  // taking it (the preprocessor's newlines, which carry the line numbers).
  void setRecoveryTokens(std::vector<size_t> statementEnds,
                         std::vector<size_t> blockKeywords,
                         bool keepStatementEnds = false) {
    m_stmtEnds = std::move(statementEnds);
    m_blockKeywords = std::move(blockKeywords);
    m_keepStmtEnds = keepStatementEnds;
  }
  // The tokens parseRecovering() failed at, in source order: one per
  // syntax error.
  const std::vector<antlr4::Token*>& syntaxErrors() const {
    return m_syntaxErrors;
  }
  // The tokens the recovery deleted, in source order: what they would
  // have reported from the tree (an undefined macro) is reported from here.
  std::vector<antlr4::Token*> deletedTokens() const;
  // The message of a syntax error at `t`: "unexpected '<text>'", with a
  // newline, return or tab in the text escaped as ANTLR shows them, or
  // "unexpected end of file".
  static std::string syntaxErrorMessage(antlr4::Token* t);

 protected:
  RdParserBase(antlr4::TokenStream* tokens,
               const std::vector<std::vector<size_t>>& sets,
               const std::vector<RdSite>& sites, size_t tokenCapacity);

  // After a failed parse: deletes the tokens of the statement around the
  // failure, from the last statement end or block keyword before it to the
  // next statement end (included) or block keyword (excluded); the failing
  // token alone when that range is empty.  False when nothing can be
  // deleted (the failure is at the end of the input, after a boundary).
  //
  // A CASCADE (cascadeFailure()) is a failure within kCascadeTokens tokens
  // of where the previous recovery resumed, when that recovery cut a
  // construct short (its deletion did not end at a statement end) or the
  // failure is on the resume token itself: the debris of the previous
  // error, not a new one.  A new statement after a clean deletion that
  // fails is a new error.  It is not reported, and its deletion goes up to
  // the next statement end, block keywords included, so that the rest of a
  // broken construct goes in one round instead of one per token.
  bool deleteAroundFailure(bool cascade);
  bool cascadeFailure() const;
  static constexpr size_t kCascadeTokens = 3;
  // The stream index of the first token after the last deletion.
  size_t m_resumeIndex = ~size_t{0};
  // Whether the last deletion ended at a statement end.
  bool m_resumeClean = false;
  // Recovery rounds parse without the prediction cache: a cached "no
  // alternative" fails at the decision without consuming what the decision
  // read, which would put the failure on the first token of the statement.
  bool m_noPredCache = false;
  // Where the last parse failed (see m_consumedEnd), ~0 if it did not.
  size_t failurePos() const;
  // Records the failure of the last parse; false if there is none.
  bool recordSyntaxError();
  // Sorts syntaxErrors() by position, without duplicates.
  void sortSyntaxErrors();
  std::vector<antlr4::Token*> m_syntaxErrors;
  std::vector<size_t> m_stmtEnds;
  bool m_keepStmtEnds = false;
  std::vector<size_t> m_blockKeywords;
  // Indices in the token stream of the tokens deleted by the recovery.
  std::unordered_set<size_t> m_deleted;

  // Resets the state; false if there are no tokens.
  // A retry keeps the memo entries no horizon hit went into: they are the
  // same whatever the horizon.
  bool beginParse(bool retry = false);
  // Drops every token but the final EOF.
  void keepOnlyEof();

  // ---- tokens (on the default channel only)
  // Every token type read is recorded in m_look (the furthest one): what a
  // prediction depends on, for the prediction cache.
  size_t LA(size_t k) const {
    const size_t i = m_pos + k - 1;
    if (i > m_look) m_look = i;
    return i < m_types.size() ? m_types[i] : m_types.back();
  }
  size_t typeAt(size_t pos) const {
    if (pos > m_look) m_look = pos;
    return pos < m_types.size() ? m_types[pos] : m_types.back();
  }
  antlr4::Token* tokAt(size_t pos) const {
    return pos < m_toks.size() ? m_toks[pos] : m_toks.back();
  }
  antlr4::Token* prevTok() const {
    return m_pos == 0 ? nullptr : m_toks[m_pos - 1];
  }

  // ---- token sets
  bool inSet(uint32_t set, size_t type) const {
    const size_t bit = type == kEofType ? 0 : type;
    if (bit >= m_capacity) return false;
    return (m_setWords[set * m_words + bit / 64] >> (bit % 64)) & 1U;
  }
  // Can `la` follow the current decision?  `localSet` is what follows it in
  // the rule; when the rest of the rule may be empty, what may follow this
  // invocation of the rule: the follow set of the real invocation stack
  // (exact LL(1) follow), speculating or not.
  bool followOk(size_t la, uint32_t localSet, bool reachesEnd) const {
    if (inSet(localSet, la)) return true;
    return reachesEnd && inDynSet(m_frames.back().follow, la);
  }

  // ---- matching
  bool match(size_t type, antlr4::ParserRuleContext* ctx);
  // EOF as one token of a set: matched like match(), but (as ANTLR's set
  // match) without setting m_matchedEOF.
  bool matchEofInSet(antlr4::ParserRuleContext* ctx);
  bool fail();
  // A failure decided at the token at `pos` (see fail()).
  bool failAt(size_t pos) {
    if (m_failPos == ~size_t{0} || pos > m_failPos) m_failPos = pos;
    return false;
  }
  bool isTimeUnit() const;

  // ---- tree building (build mode only)
  template <class Ctx>
  Ctx* newCtx(antlr4::ParserRuleContext* parent, uint32_t site) {
    Ctx* ctx = new Ctx(parent, site == kNoSite ? ~size_t{0} : size_t{site});
    own(ctx);
    return ctx;
  }
  template <class Label, class Base>
  Label* relabel(Base* base, antlr4::ParserRuleContext* parent) {
    Label* ctx = new Label(base);
    own(ctx);
    replaceLastChild(parent, ctx);
    return ctx;
  }
  antlr4::ParserRuleContext* startRule(antlr4::ParserRuleContext* ctx,
                                       antlr4::ParserRuleContext* parent);
  void endRule(antlr4::ParserRuleContext* ctx);
  antlr4::ParserRuleContext* startRecursion(antlr4::ParserRuleContext* ctx);
  antlr4::ParserRuleContext* pushRecursion(antlr4::ParserRuleContext* prev,
                                           antlr4::ParserRuleContext* ctx);
  void endRecursion(antlr4::ParserRuleContext* ctx,
                    antlr4::ParserRuleContext* parent);

  // One rule invocation: its follow set on the invocation stack, the memo
  // lookup while speculating (keyed by rule, position, precedence and that
  // follow set, which is all a rule's parse depends on), the stack check.
  // What a computation read (see m_look).
  struct LookMark {
    size_t look;
    uint64_t textPreds;
  };
  class RuleFrame {
   public:
    RuleFrame(RdParserBase* parser, size_t rule, int prec, uint32_t site);
    ~RuleFrame();
    bool done() const { return m_done; }
    bool result() const { return m_result; }
    bool finish(bool ok);

   private:
    RdParserBase* const m_parser;
    uint64_t m_key = 0;
    uint64_t m_key2 = 0;
    size_t m_start = 0;
    bool m_done = false;
    bool m_result = false;
    bool m_pushed = false;
    uint64_t m_truncations = 0;
    uint64_t m_hits = 0;
    LookMark m_look{0, 0};
    size_t m_index = 0;
    size_t m_savedLowWater = 0;
    uint64_t m_ctx = 0;
  };

  static constexpr size_t kEofType = ~size_t{0};

  std::vector<antlr4::Token*> m_toks;
  std::vector<size_t> m_types;
  size_t m_pos = 0;
  bool m_build = true;
  bool m_abort = false;
  bool m_tooDeep = false;
  bool m_matchedEOF = false;
  uint64_t m_speculations = 0;
  size_t m_failPos = ~size_t{0};
  // One past the furthest token any parse path consumed (speculative or
  // not): the first token nothing could consume.  A failure decided by a
  // follow set or a cached prediction does not go through fail(), so this
  // is where the input stops making sense when fail() saw earlier.
  size_t m_consumedEnd = 0;
  antlr4::ParserRuleContext* m_root = nullptr;
  // The rule invocations on the stack: call site, dynamic follow set (an
  // id into m_dynWords) and precedence.  The bottom one is the start rule's
  // (no site, the empty follow set).
  struct Frame {
    uint32_t site;
    uint32_t follow;
    int prec;
    uint64_t ctx;  // hash of the sites and precedences of the stack
  };
  std::vector<Frame> m_frames;
  // The context of a computation that went down to (and continued past)
  // the frames at indices top - k + 1 .. top, `top` being a frame not on
  // the stack yet when (site, prec) are given: those frames' call sites and
  // precedences, and what the frame below them gives a continuation (its
  // follow set, precedence, and whether it is the bottom).  All such a
  // computation reads of the stack, so the key of its memo entry: a rule
  // inside nested parentheses would otherwise be keyed by the WHOLE stack,
  // and recomputed for every combination of the alternatives around it.
  uint64_t localContext(size_t k, uint32_t site, int prec, bool pending) const;
  // While checking a continuation: the token index where the check stops
  // with success (match() fails there and sets m_stop, which makes every
  // rule up to the check fail without being memoised).
  bool m_stop = false;
  // Decisions of the tree being built that a horizon hit went into.
  uint64_t m_buildHits = 0;
  // Two-token static prediction (SURELOG_RDPARSER_NOLL2 turns it off).
  bool m_ll2 = true;
  size_t m_horizon = ~size_t{0};
  size_t m_horizonTokens = 32;
  uint64_t m_continuations = 0;
  uint64_t m_retries = 0;
  uint64_t m_probes = 0;       // bounded-lookahead predictions
  int m_checkDepth = 0;        // continuation checks in progress
  uint64_t m_horizonHits = 0;  // continuation checks that reached the horizon
  // Continuation checks cut short by an enclosing check's horizon.
  uint64_t m_truncations = 0;
  // The lowest stack size a continuation check popped down to, since the
  // innermost rule invocation started.
  size_t m_lowWater = ~size_t{0};
  Frame popFrameForContinuation();
  // SURELOG_RDPARSER_TRACE: logs the continuation checks to stderr.
  bool m_trace = false;
  void trace(size_t pos, int nv, const int* viable, const size_t* ends, int k,
             bool ok) const;

  // Memo entries keyed by the local context of the frames their
  // computation popped (see localContext()): the region is the top k frames
  // of the stack.  A mask entry at (base, k2 | bit 58) lists the k stored.
  bool memoFindLocal(uint64_t base, uint64_t k2, int64_t* value,
                     size_t* k) const {
    uint64_t look = 0;
    const int64_t* mask = m_memo.find({base, k2 | (uint64_t{1} << 58)}, &look);
    if (mask == nullptr) return false;
    for (uint64_t bits = static_cast<uint64_t>(*mask); bits != 0;
         bits &= bits - 1) {
      const size_t kk = lowestBit(bits);
      if (kk > m_frames.size()) break;
      const int64_t* v = m_memo.find(
          {base ^ localContext(kk, 0, 0, false), k2 | (uint64_t{1} << 57)},
          &look);
      if (v != nullptr) {
        *value = *v;
        *k = kk;
        mergeLook(look);
        return true;
      }
    }
    return false;
  }
  // False when k is too large for the mask: the caller keys by the whole
  // context instead.
  bool memoStoreLocal(uint64_t base, uint64_t k2, size_t k, int64_t value,
                      uint64_t look) {
    if (k >= 63) return false;
    m_memo.emplace(
        {base ^ localContext(k, 0, 0, false), k2 | (uint64_t{1} << 57)}, value,
        look);
    const std::pair<uint64_t, uint64_t> mkey{base, k2 | (uint64_t{1} << 58)};
    uint64_t mlook = 0;
    const int64_t* mask = m_memo.find(mkey, &mlook);
    if (mask == nullptr)
      m_memo.emplace(mkey, int64_t{1} << k, 0);
    else
      const_cast<int64_t&>(*mask) |= int64_t{1} << k;
    return true;
  }

  // The memo table, for the continuation checks of the generated parser.
  // A hit replays what the entry read.
  bool memoFind(const std::pair<uint64_t, uint64_t>& key,
                int64_t* value) const {
    uint64_t look = 0;
    const int64_t* v = m_memo.find(key, &look);
    if (v == nullptr) return false;
    *value = *v;
    mergeLook(look);
    return true;
  }
  // `look` from beginLook().
  void memoStore(const std::pair<uint64_t, uint64_t>& key, int64_t value,
                 uint64_t look) {
    m_memo.emplace(key, value, look);
  }

  // ---- what a computation read: the furthest token, and (bit 63) whether
  // a predicate read more than token types.  A region is opened by
  // beginLook() at the current position and closed by endLook(), which
  // returns it and folds it into the enclosing one.
  LookMark beginLook() const {
    LookMark m{m_look, m_textPreds};
    m_look = m_pos;
    return m;
  }
  uint64_t regionLook(const LookMark& m) const {
    return uint64_t{m_look} |
           (m_textPreds != m.textPreds ? uint64_t{1} << 63 : 0);
  }
  void endLook(const LookMark& m) const {
    if (m.look > m_look) m_look = m.look;
  }
  void mergeLook(uint64_t look) const {
    if (look >> 63) ++m_textPreds;
    const size_t l = static_cast<size_t>(look & ~(uint64_t{1} << 63));
    if (l > m_look) m_look = l;
  }
  mutable size_t m_look = 0;
  mutable uint64_t m_textPreds = 0;

  // ---- the prediction cache: a decision that depended on nothing but the
  // token types it read (and the follow / precedence of the invocation) is
  // the same wherever those types recur -- ANTLR's DFA, in effect.
  struct PredEntry {
    uint32_t len;
    int32_t result;
    size_t off;
  };
  bool predFind(uint64_t key, int* result) const;
  void predStore(uint64_t key, size_t len, int result);
  bool m_predOn = true;

  bool inDynSet(uint32_t id, size_t type) const {
    const size_t bit = type == kEofType ? 0 : type;
    if (bit >= m_capacity) return false;
    return (m_sh->dynWords[id * m_words + bit / 64] >> (bit % 64)) & 1U;
  }

 private:
  void own(antlr4::tree::ParseTree* node);
  void replaceLastChild(antlr4::ParserRuleContext* parent,
                        antlr4::ParserRuleContext* ctx);
  bool stackExhausted() const;
  // The follow set of an invocation at `site` from a caller whose follow
  // set is `callerFollow`.
  uint32_t followOfCall(uint32_t site, uint32_t callerFollow);
  uint32_t internDynSet(const uint64_t* words);

  // The memo table: open addressing with linear probing over one flat
  // array (no allocation per entry).  An entry is never overwritten (the
  // first result stored for a key is kept), as with unordered_map::emplace.
  class FlatMemo {
   public:
    using Key = std::pair<uint64_t, uint64_t>;
    // The value, and in *look what the entry's computation read (see
    // RdParserBase::m_look).
    const int64_t* find(const Key& k, uint64_t* look) const {
      if (m_slots.empty()) return nullptr;
      for (size_t i = index(k);; i = (i + 1) & m_mask) {
        const Slot& s = m_slots[i];
        if (s.k2 == kEmpty) return nullptr;
        if (s.k1 == k.first && s.k2 == k.second) {
          *look = s.look;
          return &s.v;
        }
      }
    }
    void emplace(const Key& k, int64_t v, uint64_t look) {
      if ((m_size + 1) * 2 > m_slots.size()) grow();
      for (size_t i = index(k);; i = (i + 1) & m_mask) {
        Slot& s = m_slots[i];
        if (s.k2 == kEmpty) {
          s = Slot{k.first, k.second, v, look};
          ++m_size;
          return;
        }
        if (s.k1 == k.first && s.k2 == k.second) return;
      }
    }
    size_t size() const { return m_size; }
    void clear() {
      m_slots.clear();
      m_mask = 0;
      m_size = 0;
    }
    // Keeps the entries for which keep(key, value) is true, in a table
    // sized for them (a sparse large table would keep missing in cache).
    template <class F>
    void filter(F keep) {
      std::vector<Slot> old;
      old.swap(m_slots);
      size_t kept = 0;
      for (const Slot& s : old) {
        if (s.k2 != kEmpty && keep(Key{s.k1, s.k2}, s.v)) ++kept;
      }
      size_t n = 512;
      while (n < kept * 4) n *= 2;
      if (n > old.size() && !old.empty()) n = old.size();
      m_size = 0;
      m_mask = n - 1;
      m_slots.assign(n, Slot{0, kEmpty, 0, 0});
      for (const Slot& s : old) {
        if (s.k2 != kEmpty && keep(Key{s.k1, s.k2}, s.v))
          emplace(Key{s.k1, s.k2}, s.v, s.look);
      }
    }

   private:
    static constexpr uint64_t kEmpty = ~uint64_t{0};
    struct Slot {
      uint64_t k1;
      uint64_t k2;
      int64_t v;
      uint64_t look;
    };
    size_t index(const Key& k) const {
      uint64_t h = (k.first ^ (k.second * 0x9E3779B97F4A7C15ULL)) *
                   0xBF58476D1CE4E5B9ULL;
      return static_cast<size_t>(h ^ (h >> 31)) & m_mask;
    }
    void grow() {
      std::vector<Slot> old;
      old.swap(m_slots);
      const size_t n = old.empty() ? 512 : old.size() * 2;
      m_slots.assign(n, Slot{0, kEmpty, 0, 0});
      m_mask = n - 1;
      m_size = 0;
      for (const Slot& s : old) {
        if (s.k2 != kEmpty) emplace(Key{s.k1, s.k2}, s.v, s.look);
      }
    }
    std::vector<Slot> m_slots;
    size_t m_mask = 0;
    size_t m_size = 0;
  };
  struct SetKeyHash {
    size_t operator()(const std::vector<uint64_t>& k) const {
      uint64_t h = 1469598103934665603ULL;
      for (uint64_t w : k) h = (h ^ w) * 1099511628211ULL;
      return static_cast<size_t>(h);
    }
  };

  antlr4::TokenStream* const m_tokens;
  const std::vector<RdSite>& m_sites;
  const size_t m_capacity;
  const size_t m_words;
  const uint64_t* m_setWords = nullptr;  // shared, per grammar
  FlatMemo m_memo;
  // Above this many entries, a build-mode rule entry drops the entries for
  // the positions the parse has passed (see trimMemo()).
  size_t m_memoLimit = size_t{1} << 15;
  void trimMemo();
  // Shared by the parsers of one grammar on one thread, file after file:
  // the dynamic follow sets (so that their ids are stable) and the
  // prediction cache, keyed by them.
  struct Shared {
    std::vector<uint64_t> dynWords;  // dynamic follow sets, m_words each
    std::unordered_map<std::vector<uint64_t>, uint32_t, SetKeyHash> dynIds;
    std::unordered_map<uint64_t, uint32_t> callFollow;  // (site, caller)
    std::unordered_map<uint64_t, std::vector<PredEntry>> pred;
    std::vector<size_t> predTypes;
  };
  static Shared* sharedFor(const void* grammar);
  Shared* const m_sh;
  std::vector<std::unique_ptr<antlr4::tree::ParseTree>> m_arena;
  uintptr_t m_stackLow = 0;  // lowest usable stack address
  size_t m_stackBudgetOverride = 0;
};

}  // namespace SURELOG::rd

#endif  // SURELOG_RDPARSERBASE_H
