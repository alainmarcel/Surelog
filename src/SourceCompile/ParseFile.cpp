/*
  Copyright 2019 Alain Dargelas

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
 * File:   ParseFile.cpp
 * Author: alain
 *
 * Created on February 24, 2017, 10:03 PM
 */

#include "Surelog/SourceCompile/ParseFile.h"

#include <antlr4-runtime.h>
#include <parser/SV3_1aLexer.h>
#include <parser/SV3_1aParser.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "SourceCompile/RdParser/SvRdParser.h"
#include "Surelog/Cache/ParseCache.h"
#include "Surelog/CommandLine/CommandLineParser.h"
#include "Surelog/Common/FileSystem.h"
#include "Surelog/Common/PathId.h"
#include "Surelog/Common/SymbolId.h"
#include "Surelog/Design/FileContent.h"
#include "Surelog/ErrorReporting/Error.h"
#include "Surelog/ErrorReporting/ErrorContainer.h"
#include "Surelog/ErrorReporting/ErrorDefinition.h"
#include "Surelog/ErrorReporting/Location.h"
#include "Surelog/Package/Precompiled.h"
#include "Surelog/SourceCompile/AntlrParserErrorListener.h"
#include "Surelog/SourceCompile/AntlrParserHandler.h"
#include "Surelog/SourceCompile/CompileSourceFile.h"
#include "Surelog/SourceCompile/IncludeFileInfo.h"
#include "Surelog/SourceCompile/PreprocessFile.h"
#include "Surelog/SourceCompile/RdParser/RdTreeCompare.h"
#include "Surelog/SourceCompile/SV3_1aTreeShapeListener.h"
#include "Surelog/SourceCompile/SymbolTable.h"
#include "Surelog/Utils/StringUtils.h"
#include "Surelog/Utils/Timer.h"

namespace SURELOG {
namespace {
// IEEE 1364-2005 keywords (Annex B), all of which stay keywords in a 1364
// `begin_keywords` region; every other keyword the lexer knows is
// SystemVerilog-only.
const std::set<std::string_view>& verilog2005Keywords() {
  static const std::set<std::string_view> kw = {"always",
                                                "and",
                                                "assign",
                                                "automatic",
                                                "begin",
                                                "buf",
                                                "bufif0",
                                                "bufif1",
                                                "case",
                                                "casex",
                                                "casez",
                                                "cell",
                                                "cmos",
                                                "config",
                                                "deassign",
                                                "default",
                                                "defparam",
                                                "design",
                                                "disable",
                                                "edge",
                                                "else",
                                                "end",
                                                "endcase",
                                                "endconfig",
                                                "endfunction",
                                                "endgenerate",
                                                "endmodule",
                                                "endprimitive",
                                                "endspecify",
                                                "endtable",
                                                "endtask",
                                                "event",
                                                "for",
                                                "force",
                                                "forever",
                                                "fork",
                                                "function",
                                                "generate",
                                                "genvar",
                                                "highz0",
                                                "highz1",
                                                "if",
                                                "ifnone",
                                                "incdir",
                                                "include",
                                                "initial",
                                                "inout",
                                                "input",
                                                "instance",
                                                "integer",
                                                "join",
                                                "large",
                                                "liblist",
                                                "library",
                                                "localparam",
                                                "macromodule",
                                                "medium",
                                                "module",
                                                "nand",
                                                "negedge",
                                                "nmos",
                                                "nor",
                                                "noshowcancelled",
                                                "not",
                                                "notif0",
                                                "notif1",
                                                "or",
                                                "output",
                                                "parameter",
                                                "pmos",
                                                "posedge",
                                                "primitive",
                                                "pull0",
                                                "pull1",
                                                "pulldown",
                                                "pullup",
                                                "pulsestyle_onevent",
                                                "pulsestyle_ondetect",
                                                "rcmos",
                                                "real",
                                                "realtime",
                                                "reg",
                                                "release",
                                                "repeat",
                                                "rnmos",
                                                "rpmos",
                                                "rtran",
                                                "rtranif0",
                                                "rtranif1",
                                                "scalared",
                                                "showcancelled",
                                                "signed",
                                                "small",
                                                "specify",
                                                "specparam",
                                                "strong0",
                                                "strong1",
                                                "supply0",
                                                "supply1",
                                                "table",
                                                "task",
                                                "time",
                                                "tran",
                                                "tranif0",
                                                "tranif1",
                                                "tri",
                                                "tri0",
                                                "tri1",
                                                "triand",
                                                "trior",
                                                "trireg",
                                                "unsigned",
                                                "use",
                                                "uwire",
                                                "vectored",
                                                "wait",
                                                "wand",
                                                "weak0",
                                                "weak1",
                                                "while",
                                                "wire",
                                                "wor",
                                                "xnor",
                                                "xor"};
  return kw;
}
const std::set<std::string_view>& configKeywords() {
  static const std::set<std::string_view> kw = {
      "cell",    "config",   "design",  "endconfig", "incdir",
      "include", "instance", "liblist", "library",   "use"};
  return kw;
}
}  // namespace

namespace {
// `if (..) X else Y` -- in if_generate_construct and conditional_statement --
// is the dangling-else decision `( ELSE ... | {LA(1) != ELSE}? )`.  The LRM
// binds an `else` to the nearest `if`, so the answer is fixed by the next
// token, but ANTLR's prediction does not know that: when the `if` is nested
// in another `if` that has no `else`, both alternatives stay viable through
// the WHOLE else body (up to 1434 tokens on black-parrot), and the predicate
// is only evaluated after that lookahead.  Answer these two decisions from
// LA(1) and leave every other decision to ANTLR.
//
// The same holds for the `?` of a conditional operator in `expression` and
// `constant_expression`.  At each `?` the precedence loop decides whether to
// continue (the conditional alternative) or to exit, and both stay viable
// to the end of a right-associative chain `a ? b : c ? d : ...` until the
// precedence predicate settles it -- so every `?` of a chain scanned the
// rest of it.  Nothing else in those loops starts with `?`, so with LA(1)
// == QMARK the answer is the conditional alternative's predicate,
// precpred(ctx, K).
//
// Casts make several decisions scan a whole bracketed group.  `(e)` and
// `$f(..)` are also how a cast's type starts (`(W)'(x)`, `$bits(t)'(x)`), so
// at a `(` or `$` the parser cannot tell a parenthesised expression or a
// system call from a cast before it reaches the token after the group, and
// a call's `f(args)` stays ambiguous with an empty select through the whole
// argument list.  Those decisions are answered by matching the brackets
// directly: no `'` after the group means no cast.  Anything unusual -- a
// `'` after the group, an unbalanced group, an enclosing rule that could
// take the next token itself -- is left to ANTLR.
class SV3_1aParserATNSimulator : public antlr4::atn::ParserATNSimulator {
 public:
  SV3_1aParserATNSimulator(antlr4::Parser* parser,
                           antlr4::atn::ParserATNSimulator* base,
                           const antlr4::atn::ParserATNSimulatorOptions& opts)
      : antlr4::atn::ParserATNSimulator(parser, parser->getATN(),
                                        base->decisionToDFA,
                                        base->getSharedContextCache(), opts),
        m_elseDecisions(elseDecisions(parser->getATN())),
        m_conditionalDecisions(conditionalDecisions(parser->getATN())),
        m_groupDecisions(groupDecisions(parser->getATN())) {}

  size_t adaptivePredict(antlr4::TokenStream* input, size_t decision,
                         antlr4::ParserRuleContext* outerContext) override {
    for (size_t d : m_elseDecisions) {
      if (d == decision) return input->LA(1) == SV3_1aParser::ELSE ? 1 : 2;
    }
    for (const auto& [d, precedence] : m_conditionalDecisions) {
      if (d == decision && input->LA(1) == SV3_1aParser::QMARK) {
        if (!parser->precpred(outerContext, precedence)) return 2;
        if (!enclosingRuleTakes(outerContext, SV3_1aParser::QMARK)) return 1;
        break;
      }
    }
    if (const size_t alt = predictGroup(input, decision, outerContext))
      return alt;
    if (const size_t alt = predictByLookahead(input, decision, outerContext))
      return alt;
    return antlr4::atn::ParserATNSimulator::adaptivePredict(input, decision,
                                                            outerContext);
  }

 private:
  // The two decisions, found in the ATN once: a two-alternative decision in
  // one of the two rules whose first alternative starts with ELSE.
  static const std::vector<size_t>& elseDecisions(const antlr4::atn::ATN& atn) {
    static const std::vector<size_t> decisions = [&atn]() {
      std::vector<size_t> found;
      for (size_t d = 0; d < atn.decisionToState.size(); ++d) {
        const antlr4::atn::DecisionState* ds = atn.decisionToState[d];
        if (ds->ruleIndex != SV3_1aParser::RuleIf_generate_construct &&
            ds->ruleIndex != SV3_1aParser::RuleConditional_statement)
          continue;
        if (ds->transitions.size() != 2) continue;
        if (atn.nextTokens(ds->transitions[0]->target)
                .contains(static_cast<size_t>(SV3_1aParser::ELSE)))
          found.push_back(d);
      }
      return found;
    }();
    return decisions;
  }

  // The precedence-loop decision of `expression` and `constant_expression`
  // (alt 1 enters the loop, alt 2 exits it), each with the precedence of the
  // one loop alternative that can start with QMARK.  A rule whose loop has
  // no such alternative, or more than one, is left to ANTLR.
  static const std::vector<std::pair<size_t, int>>& conditionalDecisions(
      const antlr4::atn::ATN& atn) {
    static const std::vector<std::pair<size_t, int>> decisions = [&atn]() {
      using antlr4::atn::ATNState;
      using antlr4::atn::ATNStateType;
      using antlr4::atn::DecisionState;
      using antlr4::atn::PrecedencePredicateTransition;
      using antlr4::atn::StarLoopEntryState;
      std::vector<std::pair<size_t, int>> found;
      for (size_t d = 0; d < atn.decisionToState.size(); ++d) {
        const DecisionState* ds = atn.decisionToState[d];
        if (ds->ruleIndex != SV3_1aParser::RuleExpression &&
            ds->ruleIndex != SV3_1aParser::RuleConstant_expression)
          continue;
        if (ds->getStateType() != ATNStateType::STAR_LOOP_ENTRY ||
            !static_cast<const StarLoopEntryState*>(ds)->isPrecedenceDecision ||
            ds->transitions.size() != 2)
          continue;
        const ATNState* block = ds->transitions[0]->target;
        if (block->getStateType() != ATNStateType::STAR_BLOCK_START) continue;
        int precedence = -1;
        int matches = 0;
        for (const auto& alt : block->transitions) {
          const ATNState* s = alt->target;
          if (s->transitions.size() != 1 ||
              !PrecedencePredicateTransition::is(*s->transitions[0]))
            continue;
          const auto* pred = static_cast<const PrecedencePredicateTransition*>(
              s->transitions[0].get());
          if (atn.nextTokens(pred->target)
                  .contains(static_cast<size_t>(SV3_1aParser::QMARK))) {
            precedence = pred->getPrecedence();
            ++matches;
          }
        }
        if (matches == 1) found.emplace_back(d, precedence);
      }
      return found;
    }();
    return decisions;
  }

  // Whether a rule enclosing `ctx` can consume `token` right after it, as
  // `x matches P ? a : b` does with the `?` (the pattern's expression must
  // END before the `?`).  Walks the invocation stack: at each level, what
  // can follow the call before the caller's rule ends.  For QMARK, reaching
  // the precedence loop of expression / constant_expression does not count:
  // that `?` is the same conditional operator, an ambiguity ANTLR resolves
  // to alternative 1 as well.
  bool enclosingRuleTakes(antlr4::RuleContext* ctx, size_t token) {
    const antlr4::atn::ATN& atn = parser->getATN();
    while (ctx != nullptr && !ctx->isEmpty()) {
      const antlr4::atn::ATNState* invoking = atn.states[ctx->invokingState];
      const auto* call = static_cast<const antlr4::atn::RuleTransition*>(
          invoking->transitions[0].get());
      const int follow = followFlags(call->followState, token);
      if (follow & kTakes) return true;
      if (!(follow & kMayEnd)) return false;
      ctx = static_cast<antlr4::RuleContext*>(ctx->parent);
    }
    return false;
  }

  static constexpr int kTakes = 1;
  static constexpr int kMayEnd = 2;

  // Within the rule of `start`: can `token` be matched next (kTakes), and
  // can the rule end -- or, for QMARK, reach a conditional precedence loop --
  // without consuming a token (kMayEnd)?  Cached, shared by all parsers.
  int followFlags(const antlr4::atn::ATNState* start, size_t token) {
    using antlr4::atn::ATN;
    using antlr4::atn::ATNState;
    using antlr4::atn::ATNStateType;
    using antlr4::atn::RuleTransition;
    using antlr4::atn::TransitionType;
    static std::mutex mutex;
    static std::map<std::pair<const ATNState*, size_t>, int> cache;
    std::scoped_lock<std::mutex> lock(mutex);
    if (auto it = cache.find({start, token}); it != cache.end())
      return it->second;
    const ATN& atn = parser->getATN();
    int flags = 0;
    std::vector<const ATNState*> stack{start};
    std::set<const ATNState*> seen{start};
    auto push = [&](const ATNState* s) {
      if (seen.insert(s).second) stack.push_back(s);
    };
    while (!stack.empty()) {
      const ATNState* s = stack.back();
      stack.pop_back();
      if (s->getStateType() == ATNStateType::RULE_STOP) {
        flags |= kMayEnd;
        continue;
      }
      bool loop = false;
      if (token == SV3_1aParser::QMARK) {
        for (const auto& [d, precedence] : m_conditionalDecisions) {
          if (atn.decisionToState[d] == s) loop = true;
        }
      }
      if (loop) {
        flags |= kMayEnd;
        continue;
      }
      for (const auto& t : s->transitions) {
        if (t->getTransitionType() == TransitionType::RULE) {
          const auto* call = static_cast<const RuleTransition*>(t.get());
          const antlr4::misc::IntervalSet first = atn.nextTokens(call->target);
          if (first.contains(token)) flags |= kTakes;
          if (first.contains(antlr4::Token::EPSILON)) push(call->followState);
        } else if (t->isEpsilon()) {
          push(t->target);
        } else if (t->matches(token, antlr4::Token::MIN_USER_TOKEN_TYPE,
                              atn.maxTokenType)) {
          flags |= kTakes;
        }
      }
    }
    cache.emplace(std::make_pair(start, token), flags);
    return flags;
  }

  // The decisions answered by matching a bracketed group, found in the ATN
  // once.  Alternative numbers are 1-based; 0 means not found.
  struct GroupDecisions {
    static constexpr size_t kNone = ~size_t{0};
    // constant_primary at `(`: `( ce )` (cpParen) or a constant_cast; at `$`:
    // a `$name(..)` call (cpCall), a `$name(..)'` cast or a lone `$`.
    size_t constantPrimary = kNone;
    size_t cpParen = 0;
    size_t cpCall = 0;
    // primary at `(`: `( e : e : e )` (pParen) or a cast.
    size_t primary = kNone;
    size_t pParen = 0;
    // expression at `(`: `( e )` (eParen), a primary (cast or min:typ:max),
    // `( lvalue op= e )` or `( e matches .. )`; eStop holds the tokens that
    // tell the last two apart at the group's top level.
    size_t expression = kNone;
    size_t eParen = 0;
    antlr4::misc::IntervalSet eStop;
    // subroutine_call / complex_func_call: `( args )` (alternative 1) or an
    // empty select.
    std::vector<size_t> callArgs;
    antlr4::misc::IntervalSet identifierFirst;
  };

  static const GroupDecisions& groupDecisions(const antlr4::atn::ATN& atn) {
    static const GroupDecisions decisions = [&atn]() {
      using antlr4::atn::ATNState;
      using antlr4::atn::ATNStateType;
      using antlr4::atn::RuleTransition;
      using antlr4::atn::Transition;
      using antlr4::atn::TransitionType;
      const size_t paren = SV3_1aParser::OPEN_PARENS;
      const size_t dollar = SV3_1aParser::DOLLAR;
      // The first token or rule transition from `s`, past epsilons, actions
      // and predicates.
      auto step = [](const ATNState* s) -> const Transition* {
        for (int k = 0; k < 16 && s != nullptr; ++k) {
          if (s->transitions.size() != 1) return nullptr;
          const Transition* t = s->transitions[0].get();
          if (!t->isEpsilon() || t->getTransitionType() == TransitionType::RULE)
            return t;
          s = t->target;
        }
        return nullptr;
      };
      auto isRule = [](const Transition* t, size_t rule) {
        return t != nullptr && t->getTransitionType() == TransitionType::RULE &&
               t->target->ruleIndex == rule;
      };
      auto isToken = [&atn](const Transition* t, size_t token) {
        return t != nullptr && !t->isEpsilon() &&
               t->getTransitionType() != TransitionType::RULE &&
               t->label().size() == 1 &&
               t->matches(token, antlr4::Token::MIN_USER_TOKEN_TYPE,
                          atn.maxTokenType);
      };
      // After a rule call: the transition that follows it.
      auto after = [&step](const Transition* t) -> const Transition* {
        return step(static_cast<const RuleTransition*>(t)->followState);
      };
      GroupDecisions g;
      g.identifierFirst =
          atn.nextTokens(atn.ruleToStartState[SV3_1aParser::RuleIdentifier]);
      for (size_t d = 0; d < atn.decisionToState.size(); ++d) {
        const ATNState* ds = atn.decisionToState[d];
        if (ds->getStateType() != ATNStateType::BLOCK_START) continue;
        const size_t nalt = ds->transitions.size();
        // The alternatives whose first token can be `token`.
        auto altsWith = [&](size_t token) {
          std::vector<size_t> alts;
          for (size_t a = 0; a < nalt; ++a) {
            if (atn.nextTokens(ds->transitions[a]->target).contains(token))
              alts.push_back(a + 1);
          }
          return alts;
        };
        auto first = [&](size_t alt) {
          return step(ds->transitions[alt - 1]->target);
        };
        switch (ds->ruleIndex) {
          case SV3_1aParser::RuleConstant_primary:
          case SV3_1aParser::RulePrimary: {
            const bool constant =
                ds->ruleIndex == SV3_1aParser::RuleConstant_primary;
            const size_t castRule = constant ? SV3_1aParser::RuleConstant_cast
                                             : SV3_1aParser::RuleCast;
            const std::vector<size_t> p = altsWith(paren);
            if (p.size() != 2) break;
            size_t parenAlt = 0;
            size_t castAlt = 0;
            for (size_t a : p) {
              if (isRule(first(a), castRule)) castAlt = a;
              if (isToken(first(a), paren)) parenAlt = a;
            }
            if (castAlt == 0 || parenAlt == 0) break;
            if (!constant) {
              g.primary = d;
              g.pParen = parenAlt;
              break;
            }
            size_t callAlt = 0;
            size_t lone = 0;
            const std::vector<size_t> withDollar = altsWith(dollar);
            for (size_t a : withDollar) {
              if (isRule(first(a), SV3_1aParser::RuleSubroutine_call))
                callAlt = a;
              if (isRule(first(a), SV3_1aParser::RuleDollar_keyword)) lone = a;
            }
            if (withDollar.size() != 3 || callAlt == 0 || lone == 0 ||
                std::find(withDollar.begin(), withDollar.end(), castAlt) ==
                    withDollar.end())
              break;
            g.constantPrimary = d;
            g.cpParen = parenAlt;
            g.cpCall = callAlt;
            break;
          }
          case SV3_1aParser::RuleExpression: {
            const std::vector<size_t> p = altsWith(paren);
            size_t parenAlt = 0;
            size_t primaryAlt = 0;
            antlr4::misc::IntervalSet stop;
            bool ok = true;
            for (size_t a : p) {
              const Transition* t = first(a);
              if (isRule(t, SV3_1aParser::RulePrimary)) {
                primaryAlt = a;
                continue;
              }
              // `( <rule> X ..`: X tells it apart, unless X is the `)` of
              // `( expression )`.
              const Transition* inner =
                  isToken(t, paren) ? step(t->target) : nullptr;
              const Transition* x =
                  inner != nullptr &&
                          inner->getTransitionType() == TransitionType::RULE
                      ? after(inner)
                      : nullptr;
              if (x == nullptr || x->isEpsilon() ||
                  x->getTransitionType() == TransitionType::RULE) {
                ok = false;
              } else if (isRule(inner, SV3_1aParser::RuleExpression) &&
                         isToken(x, SV3_1aParser::CLOSE_PARENS)) {
                parenAlt = a;
              } else {
                stop.addAll(x->label());
              }
            }
            if (!ok || parenAlt == 0 || primaryAlt == 0) break;
            g.expression = d;
            g.eParen = parenAlt;
            g.eStop = stop;
            break;
          }
          case SV3_1aParser::RuleSubroutine_call:
          case SV3_1aParser::RuleComplex_func_call:
            if (nalt == 2 && isToken(first(1), paren) &&
                !atn.nextTokens(ds->transitions[1]->target).contains(paren))
              g.callArgs.push_back(d);
            break;
          default:
            break;
        }
      }
      return g;
    }();
    return decisions;
  }

  // The bracketed group opening at stream index `open`: the type of the
  // first token after it, and what its top level holds.  False when the
  // group does not close.
  struct Group {
    size_t next = 0;
    int qmarks = 0;
    int colons = 0;
    bool stop = false;
  };
  static size_t onChannel(antlr4::TokenStream* input, size_t i) {
    const size_t size = input->size();
    while (i < size &&
           input->get(i)->getChannel() != antlr4::Token::DEFAULT_CHANNEL)
      ++i;
    return i;
  }
  static size_t typeAt(antlr4::TokenStream* input, size_t i) {
    return i < input->size() ? input->get(i)->getType() : antlr4::Token::EOF;
  }
  bool scanGroup(antlr4::TokenStream* input, size_t open, Group& g) const {
    std::vector<size_t> closers;
    const size_t size = input->size();
    for (size_t i = open; i < size; ++i) {
      const antlr4::Token* tok = input->get(i);
      if (tok->getChannel() != antlr4::Token::DEFAULT_CHANNEL) continue;
      const size_t type = tok->getType();
      switch (type) {
        case SV3_1aParser::OPEN_PARENS:
          closers.push_back(SV3_1aParser::CLOSE_PARENS);
          break;
        case SV3_1aParser::OPEN_PARENS_STAR:
          closers.push_back(SV3_1aParser::STAR_CLOSE_PARENS);
          break;
        case SV3_1aParser::OPEN_BRACKET:
        case SV3_1aParser::CONSECUTIVE_REP:
        case SV3_1aParser::NON_CONSECUTIVE_REP:
        case SV3_1aParser::GOTO_REP:
          closers.push_back(SV3_1aParser::CLOSE_BRACKET);
          break;
        case SV3_1aParser::OPEN_CURLY:
          closers.push_back(SV3_1aParser::CLOSE_CURLY);
          break;
        case SV3_1aParser::CLOSE_PARENS:
        case SV3_1aParser::STAR_CLOSE_PARENS:
        case SV3_1aParser::CLOSE_BRACKET:
        case SV3_1aParser::CLOSE_CURLY:
          if (closers.empty() || closers.back() != type) return false;
          closers.pop_back();
          if (closers.empty()) {
            g.next = typeAt(input, onChannel(input, i + 1));
            return true;
          }
          break;
        case antlr4::Token::EOF:
          return false;
        default:
          if (closers.size() != 1) break;
          if (type == SV3_1aParser::QMARK) ++g.qmarks;
          if (type == SV3_1aParser::COLON) ++g.colons;
          if (m_groupDecisions.eStop.contains(type)) g.stop = true;
          break;
      }
    }
    return false;
  }

  // The alternative a group decision takes here, or 0 to ask ANTLR.
  size_t predictGroup(antlr4::TokenStream* input, size_t decision,
                      antlr4::ParserRuleContext* ctx) {
    const GroupDecisions& g = m_groupDecisions;
    const size_t la1 = input->LA(1);
    if (la1 == SV3_1aParser::OPEN_PARENS) {
      if (decision == g.constantPrimary || decision == g.primary ||
          decision == g.expression) {
        Group group;
        if (!scanGroup(input, input->index(), group) ||
            group.next == SV3_1aParser::TICK)
          return 0;
        if (decision == g.constantPrimary) return g.cpParen;
        if (decision == g.primary) return g.pParen;
        // A top-level `:` not paired with a `?` is min:typ:max.
        if (group.stop || group.colons != group.qmarks) return 0;
        return g.eParen;
      }
      for (size_t d : g.callArgs) {
        if (d == decision) {
          return enclosingRuleTakes(ctx, SV3_1aParser::OPEN_PARENS) ? 0 : 1;
        }
      }
      return 0;
    }
    if (la1 == SV3_1aParser::DOLLAR && decision == g.constantPrimary) {
      // `$name ..`: a call, unless the system task is a cast's type
      // (`$name(..)'(x)`) or the `$` stands alone before an identifier.
      const size_t la2 = input->LA(2);
      if (!g.identifierFirst.contains(la2)) return 0;
      size_t i = onChannel(input, input->index() + 1);
      if (typeAt(input, i) == SV3_1aParser::Simple_identifier) {
        i = onChannel(input, i + 1);
        while (typeAt(input, i) == SV3_1aParser::DOLLAR) {
          const size_t n = onChannel(input, i + 1);
          if (typeAt(input, n) != SV3_1aParser::Simple_identifier) break;
          i = onChannel(input, n + 1);
        }
        size_t next = typeAt(input, i);
        if (next == SV3_1aParser::OPEN_PARENS) {
          Group group;
          if (!scanGroup(input, i, group)) return 0;
          next = group.next;
        }
        if (next == SV3_1aParser::TICK) return 0;
      }
      return enclosingRuleTakes(ctx, la2) ? 0 : g.cpCall;
    }
    return 0;
  }

  // Two decisions that ANTLR answers slowly although a token or two settle
  // them (profiled on the bundled UVM, 100k lines: 7 s of a 15 s parse):
  //
  // * data_type at `#` after a type name.  Without context (SLL) `#` could
  //   also be a net delay after the type (`wire T #(5) w;`), and both
  //   readings then match the rest of the file token for token: at every
  //   `typedef C #(T) name;` prediction scanned to the end of the file
  //   (204k tokens on UVM), so a quadratic cost.
  // * primary at an identifier.  A bare identifier is both a primary_literal
  //   and a complex_func_call with an empty select: a true ambiguity, which
  //   LL resolves to the first alternative but only after a full-context
  //   prediction that is never cached -- at every identifier of every
  //   expression.
  //
  // Both are answered, at any token, by simulating the decision's rule (with
  // the rules it calls) over the next k tokens, k <= 2.  Each alternative
  // either consumes all k tokens inside the rule, or ends the rule after j < k
  // of them, leaving token j+1 to the callers -- which enclosingRuleTakes()
  // checks on the real invocation stack.  The answer is ANTLR's own:
  //  - one alternative consumes the tokens and no ending one can go on: it
  //    is the only viable alternative;
  //  - none consumes them and the ones that can go on all end after the same
  //    j tokens: they are at the same state with the same stack and the same
  //    input, an ambiguity, which ANTLR resolves to the minimum alternative.
  // Anything else -- a predicate on the way, an alternative that both ends
  // and consumes, two ending depths, deep recursion -- is left to ANTLR.
  struct LookaheadAlt {
    bool consumes = false;            // matches all k tokens inside the rule
    bool endsAt[2] = {false, false};  // rule ends after j tokens
    bool uncertain = false;           // a predicate, or too deep: ask ANTLR
  };

  using Stack = std::vector<const antlr4::atn::ATNState*>;

  // Configurations reachable from (s, stack) without consuming a token that
  // sit on a token transition; `ended` when the decision's rule can end.
  void lookaheadClosure(
      const antlr4::atn::ATNState* s, const Stack& stack,
      std::vector<std::pair<const antlr4::atn::ATNState*, Stack>>& out,
      std::set<std::pair<const antlr4::atn::ATNState*, Stack>>& seen,
      bool& ended, bool& uncertain) {
    using antlr4::atn::ATNStateType;
    using antlr4::atn::RuleTransition;
    using antlr4::atn::TransitionType;
    if (uncertain) return;
    if (stack.size() > 32) {
      uncertain = true;
      return;
    }
    if (!seen.emplace(s, stack).second) return;
    if (s->getStateType() == ATNStateType::RULE_STOP) {
      if (stack.empty()) {
        ended = true;
      } else {
        Stack up(stack.begin(), stack.end() - 1);
        lookaheadClosure(stack.back(), up, out, seen, ended, uncertain);
      }
      return;
    }
    bool consumer = false;
    for (const auto& t : s->transitions) {
      switch (t->getTransitionType()) {
        case TransitionType::RULE: {
          Stack down(stack);
          down.push_back(
              static_cast<const RuleTransition*>(t.get())->followState);
          lookaheadClosure(t->target, down, out, seen, ended, uncertain);
          break;
        }
        case TransitionType::PREDICATE:
        case TransitionType::PRECEDENCE:
          uncertain = true;
          return;
        default:
          if (t->isEpsilon()) {
            lookaheadClosure(t->target, stack, out, seen, ended, uncertain);
          } else {
            consumer = true;
          }
      }
    }
    if (consumer) out.emplace_back(s, stack);
  }

  LookaheadAlt analyzeAlt(const antlr4::atn::ATNState* start,
                          const size_t* tokens, size_t k) {
    const antlr4::atn::ATN& atn = parser->getATN();
    LookaheadAlt r;
    std::vector<std::pair<const antlr4::atn::ATNState*, Stack>> configs;
    {
      std::set<std::pair<const antlr4::atn::ATNState*, Stack>> seen;
      bool ended = false;
      lookaheadClosure(start, {}, configs, seen, ended, r.uncertain);
      r.endsAt[0] = ended;
    }
    for (size_t i = 0; i < k && !r.uncertain; ++i) {
      std::vector<std::pair<const antlr4::atn::ATNState*, Stack>> next;
      std::set<std::pair<const antlr4::atn::ATNState*, Stack>> seen;
      bool ended = false;
      for (const auto& [s, stack] : configs) {
        for (const auto& t : s->transitions) {
          if (!t->isEpsilon() &&
              t->matches(tokens[i], antlr4::Token::MIN_USER_TOKEN_TYPE,
                         atn.maxTokenType)) {
            lookaheadClosure(t->target, stack, next, seen, ended, r.uncertain);
          }
        }
      }
      if (i + 1 < k) r.endsAt[i + 1] = ended;
      configs.swap(next);
      if (i + 1 == k) r.consumes = !configs.empty() || ended;
    }
    return r;
  }

  size_t predictByLookahead(antlr4::TokenStream* input, size_t decision,
                            antlr4::ParserRuleContext* ctx) {
    const antlr4::atn::ATN& atn = parser->getATN();
    const antlr4::atn::DecisionState* ds = atn.decisionToState[decision];
    size_t tokens[2] = {input->LA(1), input->LA(2)};
    if (ds->ruleIndex != SV3_1aParser::RuleData_type &&
        ds->ruleIndex != SV3_1aParser::RulePrimary)
      return 0;
    if (tokens[0] == antlr4::Token::EOF) return 0;
    const size_t k = (tokens[1] == antlr4::Token::EOF) ? 1 : 2;

    std::vector<LookaheadAlt> alts;
    {
      static std::mutex mutex;
      static std::map<std::tuple<size_t, size_t, size_t>,
                      std::vector<LookaheadAlt>>
          cache;
      const auto key =
          std::make_tuple(decision, tokens[0], k == 2 ? tokens[1] : 0);
      std::scoped_lock<std::mutex> lock(mutex);
      auto it = cache.find(key);
      if (it == cache.end()) {
        std::vector<LookaheadAlt> computed;
        computed.reserve(ds->transitions.size());
        for (const auto& t : ds->transitions)
          computed.push_back(analyzeAlt(t->target, tokens, k));
        it = cache.emplace(key, std::move(computed)).first;
      }
      alts = it->second;
    }

    size_t consumer = 0;
    size_t consumers = 0;
    for (size_t a = 0; a < alts.size(); ++a) {
      if (alts[a].uncertain) return 0;
      if (alts[a].consumes) {
        ++consumers;
        consumer = a + 1;
      }
    }
    // The ending alternatives that the callers can continue, per depth.
    size_t endDepth = k;  // k: none
    size_t endMin = 0;
    for (size_t j = 0; j < k; ++j) {
      size_t first = 0;
      bool alsoConsumes = false;
      for (size_t a = 0; a < alts.size(); ++a) {
        if (!alts[a].endsAt[j]) continue;
        if (alts[a].consumes) alsoConsumes = true;
        if (first == 0) first = a + 1;
      }
      // Ending here is dead unless a caller can take the next token.
      if (first == 0 || !enclosingRuleTakes(ctx, tokens[j])) continue;
      if (alsoConsumes) return 0;   // ends and consumes: not settled
      if (endDepth != k) return 0;  // two ending depths
      endDepth = j;
      endMin = first;
    }
    if (consumers == 1 && endDepth == k) return consumer;
    if (consumers == 0 && endDepth != k) return endMin;
    return 0;
  }

  const std::vector<size_t>& m_elseDecisions;
  const std::vector<std::pair<size_t, int>>& m_conditionalDecisions;
  const GroupDecisions& m_groupDecisions;
};
}  // namespace

ParseFile::ParseFile(PathId fileId, SymbolTable* symbolTable,
                     ErrorContainer* errors)
    : m_fileId(fileId),
      m_compileSourceFile(nullptr),
      m_compilationUnit(nullptr),
      m_library(nullptr),
      m_antlrParserHandler(nullptr),
      m_listener(nullptr),
      m_usingCachedVersion(false),
      m_keepParserHandler(false),
      m_fileContent(nullptr),
      debug_AstModel(false),
      m_parent(nullptr),
      m_offsetLine(0),
      m_symbolTable(symbolTable),
      m_errors(errors) {
  debug_AstModel = false;
}

ParseFile::ParseFile(PathId fileId, CompileSourceFile* csf,
                     CompilationUnit* compilationUnit, Library* library,
                     PathId ppFileId, bool keepParserHandler)
    : m_fileId(fileId),
      m_ppFileId(ppFileId),
      m_compileSourceFile(csf),
      m_compilationUnit(compilationUnit),
      m_library(library),
      m_antlrParserHandler(nullptr),
      m_listener(nullptr),
      m_usingCachedVersion(false),
      m_keepParserHandler(keepParserHandler),
      m_fileContent(nullptr),
      debug_AstModel(false),
      m_parent(nullptr),
      m_offsetLine(0),
      m_symbolTable(nullptr),
      m_errors(nullptr) {
  debug_AstModel =
      m_compileSourceFile->getCommandLineParser()->getDebugAstModel();
}

ParseFile::ParseFile(CompileSourceFile* compileSourceFile, ParseFile* parent,
                     PathId chunkFileId, uint32_t offsetLine)
    : m_fileId(parent->m_fileId),
      m_ppFileId(chunkFileId),
      m_compileSourceFile(compileSourceFile),
      m_compilationUnit(parent->m_compilationUnit),
      m_library(parent->m_library),
      m_antlrParserHandler(nullptr),
      m_listener(nullptr),
      m_usingCachedVersion(false),
      m_keepParserHandler(parent->m_keepParserHandler),
      m_fileContent(parent->m_fileContent),
      debug_AstModel(false),
      m_parent(parent),
      m_offsetLine(offsetLine),
      m_symbolTable(nullptr),
      m_errors(nullptr) {
  parent->m_children.push_back(this);
}

ParseFile::ParseFile(std::string_view text, CompileSourceFile* csf,
                     CompilationUnit* compilationUnit, Library* library)
    : m_compileSourceFile(csf),
      m_compilationUnit(compilationUnit),
      m_library(library),
      m_antlrParserHandler(nullptr),
      m_listener(nullptr),
      m_usingCachedVersion(false),
      m_keepParserHandler(false),
      m_fileContent(nullptr),
      debug_AstModel(false),
      m_parent(nullptr),
      m_offsetLine(0),
      m_symbolTable(csf->getSymbolTable()),
      m_errors(csf->getErrorContainer()),
      m_sourceText(text) {
  debug_AstModel =
      m_compileSourceFile->getCommandLineParser()->getDebugAstModel();
}

ParseFile::~ParseFile() {
  if (!m_keepParserHandler) delete m_antlrParserHandler;
  delete m_listener;
}

SymbolTable* ParseFile::getSymbolTable() {
  return m_symbolTable ? m_symbolTable : m_compileSourceFile->getSymbolTable();
}

ErrorContainer* ParseFile::getErrorContainer() {
  return m_errors ? m_errors : m_compileSourceFile->getErrorContainer();
}

SymbolId ParseFile::registerSymbol(std::string_view symbol) {
  return getCompileSourceFile()->getSymbolTable()->registerSymbol(symbol);
}

SymbolId ParseFile::getId(std::string_view symbol) const {
  return getCompileSourceFile()->getSymbolTable()->getId(symbol);
}

std::string_view ParseFile::getSymbol(SymbolId id) const {
  return getCompileSourceFile()->getSymbolTable()->getSymbol(id);
}

void ParseFile::addError(Error& error) {
  getCompileSourceFile()->getErrorContainer()->addError(error);
}

void ParseFile::buildLineInfoCache_() {
  PreprocessFile* pp = getCompileSourceFile()->getPreprocessor();
  if (!pp) return;
  auto const& infos = pp->getIncludeFileInfo();
  if (!infos.empty()) {
    fileInfoCache.resize(pp->getSumLineCount() + 10);
    lineInfoCache.resize(pp->getSumLineCount() + 10);
    lineInfoCache[0] = 1;
    fileInfoCache[0] = m_fileId;
    for (uint32_t lineItr = 1; lineItr < pp->getSumLineCount() + 10;
         lineItr++) {
      fileInfoCache[lineItr] = m_fileId;
      lineInfoCache[lineItr] = lineItr;
      bool inRange = false;
      uint32_t indexOpeningRange = 0;
      uint32_t index = infos.size() - 1;
      while (true) {
        if ((lineItr >= infos[index].m_originalStartLine) &&
            (infos[index].m_action == IncludeFileInfo::Action::POP)) {
          fileInfoCache[lineItr] = infos[index].m_sectionFileId;
          uint32_t l = infos[index].m_sectionStartLine +
                       (lineItr - infos[index].m_originalStartLine);
          lineInfoCache[lineItr] = l;
          break;
        }
        if (infos[index].m_action == IncludeFileInfo::Action::POP) {
          if (!inRange) {
            inRange = true;
            indexOpeningRange = infos[index].m_indexOpening;
          }
        } else {
          if (inRange) {
            if (index == indexOpeningRange) inRange = false;
          }
        }
        if ((lineItr >= infos[index].m_originalStartLine) &&
            (infos[index].m_action == IncludeFileInfo::Action::PUSH) &&
            (infos[index].m_indexClosing > -1) &&
            (lineItr <
             infos[infos[index].m_indexClosing].m_originalStartLine)) {
          fileInfoCache[lineItr] = infos[index].m_sectionFileId;
          uint32_t l = infos[index].m_sectionStartLine +
                       (lineItr - infos[index].m_originalStartLine);
          lineInfoCache[lineItr] = l;
          break;
        }
        if (index == 0) break;
        index--;
      }
    }
  }
}

PathId ParseFile::getFileId(uint32_t line) {
  if (!getCompileSourceFile()) {
    return m_fileId;
  }
  PreprocessFile* pp = getCompileSourceFile()->getPreprocessor();
  if (!pp) return BadPathId;
  auto& infos = pp->getIncludeFileInfo();
  if (!infos.empty()) {
    if (!fileInfoCache.empty()) {
      if (line > fileInfoCache.size()) {
        SymbolId fileId = registerSymbol("CACHE OUT OF BOUND");
        Location ppfile(fileId);
        Error err(ErrorDefinition::PA_INTERNAL_WARNING, ppfile);
        addError(err);
        return m_fileId;
      }
      return fileInfoCache[line];
    }
    buildLineInfoCache_();
    if (line > fileInfoCache.size()) {
      SymbolId fileId = registerSymbol("CACHE OUT OF BOUND");
      Location ppfile(fileId);
      Error err(ErrorDefinition::PA_INTERNAL_WARNING, ppfile);
      addError(err);
      return m_fileId;
    }
    return fileInfoCache[line];
  } else {
    return m_fileId;
  }
}

uint32_t ParseFile::getLineNb(uint32_t line) {
  if (!getCompileSourceFile()) return line;
  PreprocessFile* pp = getCompileSourceFile()->getPreprocessor();
  if (!pp) return 0;
  auto& infos = pp->getIncludeFileInfo();
  if (!infos.empty()) {
    if (!lineInfoCache.empty()) {
      if (line > lineInfoCache.size()) {
        SymbolId fileId = registerSymbol("CACHE OUT OF BOUND");
        Location ppfile(fileId);
        Error err(ErrorDefinition::PA_INTERNAL_WARNING, ppfile);
        addError(err);
        return line;
      }
      return lineInfoCache[line];
    }
    buildLineInfoCache_();
    if (line > lineInfoCache.size()) {
      SymbolId fileId = registerSymbol("CACHE OUT OF BOUND");
      Location ppfile(fileId);
      Error err(ErrorDefinition::PA_INTERNAL_WARNING, ppfile);
      addError(err);
      return line;
    }
    return lineInfoCache[line];
  } else {
    return line;
  }
}

namespace {
// The recursive-descent parser by default; -nordparser / -rdparser-check, or
// SURELOG_RDPARSER=off|check (see CommandLineParser::rdParserMode()).
CommandLineParser::RdParserMode rdParserMode(const CommandLineParser* clp) {
  return clp->rdParserMode();
}
}  // namespace

std::string ParseFile::rdLocation_(PathId fileId, uint32_t lineOffset,
                                   const antlr4::Token* token) {
  FileSystem* const fileSystem = FileSystem::getInstance();
  std::string where(fileSystem->toPath(fileId));
  if (token == nullptr) return where;
  const uint32_t line = static_cast<uint32_t>(token->getLine()) + lineOffset;
  PathId orig = getFileId(line);
  StrAppend(&where, ":", line, " (",
            orig ? fileSystem->toPath(orig) : std::string("?"), ":",
            getLineNb(line), ")");
  return where;
}

bool ParseFile::parseOneFile_(PathId fileId, uint32_t lineOffset) {
  FileSystem* const fileSystem = FileSystem::getInstance();
  CommandLineParser* clp = getCompileSourceFile()->getCommandLineParser();
  PreprocessFile* pp = getCompileSourceFile()->getPreprocessor();
  Timer tmr;
  m_antlrParserHandler = new AntlrParserHandler();
  m_antlrParserHandler->m_clearAntlrCache = clp->lowMem();
  if (m_sourceText.empty()) {
    std::istream& stream = fileSystem->openForRead(fileId);
    if (!stream.good()) {
      Location ppfile(fileId);
      Error err(ErrorDefinition::PA_CANNOT_OPEN_FILE, ppfile);
      addError(err);
      return false;
    }
    m_antlrParserHandler->m_inputStream = new antlr4::ANTLRInputStream(stream);
    fileSystem->close(stream);
  } else {
    m_antlrParserHandler->m_inputStream =
        new antlr4::ANTLRInputStream(m_sourceText);
  }

  m_antlrParserHandler->m_errorListener = new AntlrParserErrorListener(
      this, false, lineOffset, fileId, clp->printExtraPpLineInfo());
  m_antlrParserHandler->m_lexer =
      new SV3_1aLexer(m_antlrParserHandler->m_inputStream);
  VerilogVersion version = VerilogVersion::SystemVerilog;
  if (pp) version = pp->getVerilogVersion();
  // `begin_keywords "1364-..."` (IEEE 1800-2017 22.14): the SystemVerilog-
  // only keywords, and with "-noconfig" / 1995 the library-map ones, are
  // identifiers.  Retyped after lexing, not by lexer predicates, which
  // would slow every file down.
  bool v1364 = false;
  bool noconfig = false;
  if (version != VerilogVersion::NoVersion) {
    switch (version) {
      case VerilogVersion::NoVersion:
        break;
      case VerilogVersion::Verilog1995:
        m_antlrParserHandler->m_lexer->sverilog = false;
        v1364 = true;
        noconfig = true;
        break;
      case VerilogVersion::Verilog2001NoConfig:
        m_antlrParserHandler->m_lexer->sverilog = false;
        v1364 = true;
        noconfig = true;
        break;
      case VerilogVersion::Verilog2001:
        m_antlrParserHandler->m_lexer->sverilog = false;
        v1364 = true;
        break;
      case VerilogVersion::Verilog2005:
        m_antlrParserHandler->m_lexer->sverilog = false;
        v1364 = true;
        break;
      case VerilogVersion::SVerilog2005:
        m_antlrParserHandler->m_lexer->sverilog = true;
        break;
      case VerilogVersion::Verilog2009:
        m_antlrParserHandler->m_lexer->sverilog = true;
        break;
      case VerilogVersion::SystemVerilog:
        m_antlrParserHandler->m_lexer->sverilog = true;
        break;
    }
  } else {
    std::string_view type = std::get<1>(
        fileSystem->getType(fileId, getCompileSourceFile()->getSymbolTable()));
    m_antlrParserHandler->m_lexer->sverilog =
        (type == ".sv") || clp->fullSVMode() || clp->isSVFile(fileId);
  }

  m_antlrParserHandler->m_lexer->removeErrorListeners();
  m_antlrParserHandler->m_lexer->addErrorListener(
      m_antlrParserHandler->m_errorListener);
  m_antlrParserHandler->m_tokens =
      new antlr4::CommonTokenStream(m_antlrParserHandler->m_lexer);
  m_antlrParserHandler->m_tokens->fill();
  if (v1364 || noconfig) retypeKeywordsAsIdentifiers(v1364, noconfig);

  if (getCompileSourceFile()->getCommandLineParser()->profile()) {
    // m_profileInfo += "Tokenizer: " + std::to_string (tmr.elapsed_rounded
    // ())
    // + " " + fileName + "\n";
    tmr.reset();
  }

  const CommandLineParser::RdParserMode rdMode = rdParserMode(clp);
  if (rdMode == CommandLineParser::RdParserMode::On) {
    // The recursive-descent parser.  It reports the syntax errors itself,
    // at the token where the parse failed, and recovers by deleting the
    // failing statement: ANTLR's parser does not run.
    Timer rdTmr;
    auto* rdParser = new rd::SvRdParser(m_antlrParserHandler->m_tokens);
    rdParser->setRecoveryTokens(
        {SV3_1aParser::SEMICOLON},
        {SV3_1aParser::BEGIN,        SV3_1aParser::END,
         SV3_1aParser::ENDMODULE,    SV3_1aParser::ENDINTERFACE,
         SV3_1aParser::ENDPROGRAM,   SV3_1aParser::ENDCLASS,
         SV3_1aParser::ENDPACKAGE,   SV3_1aParser::ENDCHECKER,
         SV3_1aParser::ENDCONFIG,    SV3_1aParser::ENDFUNCTION,
         SV3_1aParser::ENDTASK,      SV3_1aParser::ENDPROPERTY,
         SV3_1aParser::ENDSEQUENCE,  SV3_1aParser::ENDGROUP,
         SV3_1aParser::ENDGENERATE,  SV3_1aParser::ENDCASE,
         SV3_1aParser::ENDPRIMITIVE, SV3_1aParser::ENDTABLE,
         SV3_1aParser::ENDCLOCKING,  SV3_1aParser::ENDSPECIFY,
         SV3_1aParser::JOIN,         SV3_1aParser::JOIN_ANY,
         SV3_1aParser::JOIN_NONE});
    antlr4::tree::ParseTree* tree = rdParser->parseRecovering();
    for (antlr4::Token* t : rdParser->syntaxErrors()) {
      const std::string msg = t->getType() == antlr4::Token::EOF
                                  ? std::string("unexpected end of file")
                                  : StrCat("unexpected '", t->getText(), "'");
      m_antlrParserHandler->m_errorListener->syntaxError(
          nullptr, t, t->getLine(), t->getCharPositionInLine(), msg, nullptr);
    }
    // An undefined macro the recovery deleted is not in the tree, where the
    // listener reports it: reported here, as the listener does.
    for (antlr4::Token* t : rdParser->deletedTokens()) {
      if (t->getType() != SV3_1aParser::SURELOG_MACRO_NOT_DEFINED) continue;
      std::string name = t->getText();
      // SURELOG_MACRO_NOT_DEFINED:<name>!!!
      if (name.size() < 29) continue;
      name = name.substr(26, name.size() - 29);
      const uint32_t line = static_cast<uint32_t>(t->getLine());
      Location loc(getFileId(line), getLineNb(line), 0, registerSymbol(name));
      Error err(ErrorDefinition::PA_UNKOWN_MACRO, loc);
      addError(err);
    }
    if (std::getenv("SURELOG_RDPARSER_LOG") != nullptr) {
      rd::rdLog(StrCat(
          "RDPARSE ",
          tree != nullptr       ? "OK "
          : rdParser->tooDeep() ? "DEEP "
                                : "INVALID ",
          rdLocation_(fileId, lineOffset,
                      tree != nullptr ? nullptr : rdParser->failureToken()),
          " errors=", rdParser->syntaxErrors().size(),
          " rd=", rdTmr.elapsed()));
    }
    if (tree == nullptr && rdParser->tooDeep()) {
      // Nested deeper than the stack allows: ANTLR would overflow it.  A
      // syntax error, and the file stands as empty.
      if (antlr4::Token* t = rdParser->failureToken()) {
        const uint32_t line = static_cast<uint32_t>(t->getLine()) + lineOffset;
        Location loc(getFileId(line), getLineNb(line),
                     static_cast<uint16_t>(t->getCharPositionInLine()),
                     registerSymbol("nesting too deep for the parser"));
        Error err(ErrorDefinition::PA_SYNTAX_ERROR, loc);
        addError(err);
      }
    }
    // No deletion made the input valid (or it is too deep): the errors are
    // reported, and the file stands as empty.
    if (tree == nullptr) tree = rdParser->parseEmpty();
    m_antlrParserHandler->m_rdParser = rdParser;
    m_antlrParserHandler->m_tree = tree;
    return true;
  }

  Timer antlrTmr;
  // Simulator options showed up in Antlr when also ANTLRCPP_VERSION was
  // first defined, so testing with ifdef helps us to decide to use options.
#ifdef ANTLRCPP_VERSION
  antlr4::atn::ParserATNSimulatorOptions options;
  options.setPredictionContextMergeCacheOptions(
      antlr4::atn::PredictionContextMergeCacheOptions()
          .setMaxSize(10000)
          .setClearEveryN(100));

  m_antlrParserHandler->m_parser =
      new SV3_1aParser(m_antlrParserHandler->m_tokens, options);
  {
    // Replaces (and deletes) the generated simulator; same DFA cache.
    antlr4::Parser* parser = m_antlrParserHandler->m_parser;
    parser->setInterpreter(new SV3_1aParserATNSimulator(
        parser, parser->getInterpreter<antlr4::atn::ParserATNSimulator>(),
        options));
  }
#else
  m_antlrParserHandler->m_parser =
      new SV3_1aParser(m_antlrParserHandler->m_tokens);
#endif

  if (getCompileSourceFile()->getCommandLineParser()->profile()) {
    m_antlrParserHandler->m_parser->setProfile(true);
  }
  m_antlrParserHandler->m_parser
      ->getInterpreter<antlr4::atn::ParserATNSimulator>()
      ->setPredictionMode(antlr4::atn::PredictionMode::SLL);
  m_antlrParserHandler->m_parser->removeErrorListeners();
  m_antlrParserHandler->m_parser->setErrorHandler(
      std::make_shared<antlr4::BailErrorStrategy>());

  try {
    m_antlrParserHandler->m_tree =
        m_antlrParserHandler->m_parser->top_level_rule();

    if (getCompileSourceFile()->getCommandLineParser()->profile()) {
      StrAppend(&m_profileInfo,
                "SLL Parsing: ", StringUtils::to_string(tmr.elapsed_rounded()),
                "s ", fileSystem->toPath(fileId), "\n");
      tmr.reset();
      profileParser();
    }
  } catch (antlr4::ParseCancellationException& pex) {
    m_antlrParserHandler->m_tokens->reset();
    m_antlrParserHandler->m_parser->reset();
    m_antlrParserHandler->m_parser->removeErrorListeners();
    if (getCompileSourceFile()->getCommandLineParser()->profile()) {
      m_antlrParserHandler->m_parser->setProfile(true);
    }
    m_antlrParserHandler->m_parser->setErrorHandler(
        std::make_shared<antlr4::DefaultErrorStrategy>());
    m_antlrParserHandler->m_parser->addErrorListener(
        m_antlrParserHandler->m_errorListener);
    m_antlrParserHandler->m_parser
        ->getInterpreter<antlr4::atn::ParserATNSimulator>()
        ->setPredictionMode(antlr4::atn::PredictionMode::LL);
    m_antlrParserHandler->m_tree =
        m_antlrParserHandler->m_parser->top_level_rule();

    if (getCompileSourceFile()->getCommandLineParser()->profile()) {
      StrAppend(&m_profileInfo,
                "LL  Parsing: ", StringUtils::to_string(tmr.elapsed_rounded()),
                "s ", fileSystem->toPath(fileId), "\n");
      tmr.reset();
      profileParser();
    }
  }
  if (rdMode == CommandLineParser::RdParserMode::Check) {
    checkRdParser_(fileId, lineOffset, antlrTmr.elapsed());
  }
  /* Failed attempt to minimize memory usage:
     m_antlrParserHandler->m_parser->getInterpreter<antlr4::atn::ParserATNSimulator>()->clearDFA();
     SV3_1aParser::_sharedContextCache.clear();
  */
  return true;
}

void ParseFile::checkRdParser_(PathId fileId, uint32_t lineOffset,
                               double antlrSeconds) {
  Timer rdTmr;
  rd::SvRdParser rdParser(m_antlrParserHandler->m_tokens);
  antlr4::tree::ParseTree* tree = rdParser.parse();
  const double rdSeconds = rdTmr.elapsed();
  const bool antlrErrors =
      m_antlrParserHandler->m_parser->getNumberOfSyntaxErrors() > 0;
  std::string status;
  std::string detail;
  antlr4::Token* where = nullptr;
  if (tree == nullptr) {
    where = rdParser.failureToken();
    status =
        antlrErrors ? "BOTH_REJECT" : (rdParser.tooDeep() ? "DEEP" : "DECLINE");
  } else if (antlrErrors) {
    status = "ANTLR_REJECT";
  } else {
    detail = rd::compareParseTrees(
        m_antlrParserHandler->m_tree, tree,
        m_antlrParserHandler->m_parser->getRuleNames(), &where);
    status = detail.empty() ? "SAME" : "DIFF";
  }
  rd::rdLog(StrCat(
      "RDCHECK ", status, " ", rdLocation_(fileId, lineOffset, where),
      " antlr=", antlrSeconds, " rd=", rdSeconds,
      " retries=", rdParser.retries(), detail.empty() ? "" : " : ", detail));
  // SURELOG_RDPARSER_DUMP=<dir>: the text of each DIFF / DECLINE file (or
  // of every file with SURELOG_RDPARSER_DUMPALL), for the unit-test probe.
  if (const char* dir = std::getenv("SURELOG_RDPARSER_DUMP")) {
    FileSystem* const fileSystem = FileSystem::getInstance();
    if (status == "DIFF" || status == "DECLINE" ||
        std::getenv("SURELOG_RDPARSER_DUMPALL") != nullptr) {
      static std::atomic<int> counter{0};
      const std::string name = StrCat(
          dir, "/", counter++, "_",
          std::filesystem::path(fileSystem->toPath(fileId)).filename().string(),
          ".", status);
      std::ofstream out(name);
      out << m_antlrParserHandler->m_inputStream->toString();
    }
  }
}

void ParseFile::profileParser() {
  // Core dumps
  /*
  for (auto iterator =
  m_antlrParserHandler->m_parser->getParseInfo().getDecisionInfo().begin();
       iterator !=
  m_antlrParserHandler->m_parser->getParseInfo().getDecisionInfo().end();
  iterator++) { antlr4::atn::DecisionInfo& decisionInfo = *iterator;
    antlr4::atn::DecisionState* ds =
        m_antlrParserHandler->m_parser->getATN().getDecisionState(decisionInfo.decision);
    std::string rule =
  m_antlrParserHandler->m_parser->getRuleNames()[ds->ruleIndex]; if
  (decisionInfo.timeInPrediction > 0) { std::cout << std::left << std::setw(35)
  << std::setfill(' ') << rule; std::cout << std::left << std::setw(15) <<
  std::setfill(' ')
                << decisionInfo.timeInPrediction;
      std::cout << std::left << std::setw(15) << std::setfill(' ')
                << decisionInfo.invocations;
      std::cout << std::left << std::setw(15) << std::setfill(' ')
                << decisionInfo.SLL_TotalLook;
      std::cout << std::left << std::setw(15) << std::setfill(' ')
                << decisionInfo.SLL_MaxLook;
      std::cout << std::left << std::setw(15) << std::setfill(' ')
                << decisionInfo.ambiguities.size();
      std::cout << std::left << std::setw(15) << std::setfill(' ')
                << decisionInfo.errors.size();
      std::cout << std::endl;
    }
  }
  */
}

std::string ParseFile::getProfileInfo() const {
  std::string profile;
  profile = m_profileInfo;
  for (const ParseFile* child : m_children) {
    profile += child->m_profileInfo;
  }
  return profile;
}

bool ParseFile::parse() {
  FileSystem* const fileSystem = FileSystem::getInstance();
  CommandLineParser* clp = getCompileSourceFile()->getCommandLineParser();
  Precompiled* prec = Precompiled::getSingleton();
  bool precompiled = prec->isFilePrecompiled(m_ppFileId, getSymbolTable());

  if (m_children.empty()) {
    ParseCache cache(this);

    if (cache.restore()) {
      m_usingCachedVersion = true;
      if (debug_AstModel && !precompiled)
        std::cout << m_fileContent->printObjects();
      if (clp->debugCache()) {
        std::cout << "PARSER CACHE USED FOR: "
                  << fileSystem->toPath(getFileId(0)) << std::endl;
      }
      return true;
    }
  } else {
    bool ok = true;
    for (ParseFile* child : m_children) {
      ParseCache cache(child);

      if (cache.restore()) {
        child->m_fileContent->setParent(m_fileContent);
        m_usingCachedVersion = true;
        if (debug_AstModel && !precompiled)
          std::cout << child->m_fileContent->printObjects();
      } else {
        ok = false;
      }
    }
    if (ok) {
      if (clp->debugCache()) {
        std::cout << "PARSER CACHE USED FOR: "
                  << fileSystem->toPath(getFileId(0)) << std::endl;
      }
      return true;
    }
  }

  // This is not a parent Parser object
  if (m_children.empty()) {
    // std::cout << std::endl << "Parsing " << getSymbol(m_ppFileId) << "
    // Line: " << m_offsetLine << std::endl << std::flush;

    parseOneFile_(m_ppFileId, m_offsetLine);

    // m_listener = new SV3_1aTreeShapeListener (this,
    // m_antlrParserHandler->m_tokens, m_offsetLine);
    // tree::ParseTreeWalker::DEFAULT.walk (m_listener,
    // m_antlrParserHandler->m_tree); std::cout << std::endl << "End Parsing "
    // << getSymbol(m_ppFileId) << " Line: " << m_offsetLine << std::endl <<
    // std::flush;
  }

  // This is either a parent Parser object of this Parser object has no parent
  if (!m_children.empty() || (m_parent == nullptr)) {
    if ((m_parent == nullptr) && (m_children.empty())) {
      Timer tmr;

      m_listener = new SV3_1aTreeShapeListener(
          this, m_antlrParserHandler->m_tokens, m_offsetLine);
      antlr4::tree::ParseTreeWalker::DEFAULT.walk(m_listener,
                                                  m_antlrParserHandler->m_tree);

      if (debug_AstModel && !precompiled)
        std::cout << m_fileContent->printObjects();

      if (clp->profile()) {
        // m_profileInfo += "AST Walking: " + std::to_string
        // (tmr.elapsed_rounded ()) + "\n";
        tmr.reset();
      }

      ParseCache cache(this);
      if (clp->link()) return true;
      if (!cache.save()) {
        return false;
      }

      if (clp->profile()) {
        m_profileInfo +=
            "Cache saving: " + std::to_string(tmr.elapsed_rounded()) + "s\n";
        std::cout << "Cache saving: " + std::to_string(tmr.elapsed_rounded()) +
                         "s\n"
                  << std::flush;
        tmr.reset();
      }
    }

    if (!m_children.empty()) {
      for (ParseFile* child : m_children) {
        if (child->m_antlrParserHandler) {
          // Only visit the chunks that got re-parsed
          // TODO: Incrementally regenerate the FileContent
          child->m_fileContent->setParent(m_fileContent);
          child->m_listener = new SV3_1aTreeShapeListener(
              child, child->m_antlrParserHandler->m_tokens,
              child->m_offsetLine);

          Timer tmr;
          antlr4::tree::ParseTreeWalker::DEFAULT.walk(
              child->m_listener, child->m_antlrParserHandler->m_tree);

          if (clp->profile()) {
            // m_profileInfo += "For file " + getSymbol
            // (child->m_ppFileId) + ", AST Walking took" +
            // std::to_string (tmr.elapsed_rounded ()) + "\n";
            tmr.reset();
          }

          if (debug_AstModel && !precompiled)
            std::cout << child->m_fileContent->printObjects();

          ParseCache cache(child);
          if (clp->link()) return true;
          if (!cache.save()) {
            return false;
          }
        }
      }
    }
  }
  return true;
}
void ParseFile::retypeKeywordsAsIdentifiers(bool v1364, bool noconfig) {
  const antlr4::dfa::Vocabulary& vocab =
      m_antlrParserHandler->m_lexer->getVocabulary();
  for (antlr4::Token* t : m_antlrParserHandler->m_tokens->getTokens()) {
    const size_t type = t->getType();
    if (type == antlr4::Token::EOF) continue;
    std::string_view lit = vocab.getLiteralName(type);
    // Keyword tokens have a quoted lowercase literal: 'int'.
    if (lit.size() < 3 || lit.front() != '\'' || lit.back() != '\'') continue;
    lit = lit.substr(1, lit.size() - 2);
    if (lit.empty() || !std::islower(static_cast<unsigned char>(lit[0])))
      continue;
    bool word = true;
    for (char c : lit)
      if (!std::islower(static_cast<unsigned char>(c)) &&
          !std::isdigit(static_cast<unsigned char>(c)) && c != '_')
        word = false;
    if (!word) continue;
    const bool svOnly = verilog2005Keywords().count(lit) == 0;
    const bool config = configKeywords().count(lit) != 0;
    if ((v1364 && svOnly) || (noconfig && config))
      if (auto* ct = dynamic_cast<antlr4::WritableToken*>(t))
        ct->setType(SV3_1aLexer::Simple_identifier);
  }
}

}  // namespace SURELOG
