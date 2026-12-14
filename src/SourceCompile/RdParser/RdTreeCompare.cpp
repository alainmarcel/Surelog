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

#include "Surelog/SourceCompile/RdParser/RdTreeCompare.h"

#include <antlr4-runtime.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <typeinfo>
#include <utility>

namespace SURELOG::rd {

namespace {
std::string tokenText(const antlr4::Token* t) {
  if (t == nullptr) return "<null>";
  return "#" + std::to_string(t->getTokenIndex()) + "@" +
         std::to_string(t->getLine()) + ":" +
         std::to_string(t->getCharPositionInLine());
}

long tokenIndex(const antlr4::Token* t) {
  return t == nullptr ? -1 : static_cast<long>(t->getTokenIndex());
}

std::string ruleName(const antlr4::ParserRuleContext* ctx,
                     const std::vector<std::string>& names) {
  const size_t r = ctx->getRuleIndex();
  std::string name = r < names.size() ? names[r] : std::to_string(r);
  return name;
}
// The rule path from the root to `node`: the last few levels.
std::string pathOf(antlr4::tree::ParseTree* node,
                   const std::vector<std::string>& names) {
  std::vector<std::string> path;
  for (antlr4::tree::ParseTree* n = node; n != nullptr; n = n->parent) {
    if (auto* ctx = dynamic_cast<antlr4::ParserRuleContext*>(n))
      path.push_back(ruleName(ctx, names));
  }
  std::string out;
  const size_t keep = 8;
  for (size_t i = std::min(path.size(), keep); i-- > 0;) {
    out += path[i];
    if (i) out += ">";
  }
  return out;
}
}  // namespace

namespace {
std::string compareImpl(antlr4::tree::ParseTree* expected,
                        antlr4::tree::ParseTree* actual,
                        const std::vector<std::string>& ruleNames,
                        antlr4::Token** where, antlr4::tree::ParseTree** at) {
  std::vector<std::pair<antlr4::tree::ParseTree*, antlr4::tree::ParseTree*>>
      stack{{expected, actual}};
  *where = nullptr;
  while (!stack.empty()) {
    auto [e, a] = stack.back();
    stack.pop_back();
    *at = e;
    if (e == nullptr || a == nullptr) {
      if (e != a) return "one tree is empty";
      continue;
    }
    auto* et = dynamic_cast<antlr4::tree::TerminalNode*>(e);
    auto* at = dynamic_cast<antlr4::tree::TerminalNode*>(a);
    if (et != nullptr || at != nullptr) {
      if (et == nullptr || at == nullptr) {
        auto* ctx =
            dynamic_cast<antlr4::ParserRuleContext*>(et == nullptr ? e : a);
        *where = et != nullptr ? et->getSymbol() : at->getSymbol();
        return std::string("terminal vs rule ") +
               (ctx ? ruleName(ctx, ruleNames) : "?") +
               (et != nullptr ? " (rd has the rule)" : " (rd has the token)");
      }
      if (tokenIndex(et->getSymbol()) != tokenIndex(at->getSymbol())) {
        *where = et->getSymbol();
        return "terminal " + tokenText(et->getSymbol()) + " vs " +
               tokenText(at->getSymbol());
      }
      continue;
    }
    auto* ec = dynamic_cast<antlr4::ParserRuleContext*>(e);
    auto* ac = dynamic_cast<antlr4::ParserRuleContext*>(a);
    if (ec == nullptr || ac == nullptr) return "unknown node kind";
    *where = ec->getStart();
    const std::string en = ruleName(ec, ruleNames);
    if (ec->getRuleIndex() != ac->getRuleIndex() ||
        typeid(*ec) != typeid(*ac)) {
      return "rule " + en + " (" + typeid(*ec).name() + ") vs " +
             ruleName(ac, ruleNames) + " (" + typeid(*ac).name() + ")";
    }
    if (tokenIndex(ec->getStart()) != tokenIndex(ac->getStart()) ||
        tokenIndex(ec->getStop()) != tokenIndex(ac->getStop())) {
      return "rule " + en + " span " + tokenText(ec->getStart()) + ".." +
             tokenText(ec->getStop()) + " vs " + tokenText(ac->getStart()) +
             ".." + tokenText(ac->getStop());
    }
    if (ec->children.size() != ac->children.size()) {
      std::string kids;
      for (auto* c : ec->children) {
        if (auto* r = dynamic_cast<antlr4::ParserRuleContext*>(c)) {
          kids += " " + ruleName(r, ruleNames);
        } else {
          kids += " '" + c->getText() + "'";
        }
      }
      kids += " / rd:";
      for (auto* c : ac->children) {
        if (auto* r = dynamic_cast<antlr4::ParserRuleContext*>(c)) {
          kids += " " + ruleName(r, ruleNames);
        } else {
          kids += " '" + c->getText() + "'";
        }
      }
      std::string msg = "rule " + en;
      msg.append(" children ")
          .append(std::to_string(ec->children.size()))
          .append(" vs ")
          .append(std::to_string(ac->children.size()))
          .append(":")
          .append(kids);
      return msg;
    }
    if (ec->parent != nullptr && ac->parent != nullptr) {
      auto* ep = dynamic_cast<antlr4::ParserRuleContext*>(ec->parent);
      auto* ap = dynamic_cast<antlr4::ParserRuleContext*>(ac->parent);
      if ((ep == nullptr) != (ap == nullptr) ||
          (ep != nullptr && ep->getRuleIndex() != ap->getRuleIndex())) {
        return "rule " + en + " parent link differs";
      }
    }
    for (size_t i = ec->children.size(); i-- > 0;) {
      if (ac->children[i]->parent != ac)
        return "rule " + en + " child parent link";
      stack.emplace_back(ec->children[i], ac->children[i]);
    }
  }
  return "";
}
}  // namespace

std::string compareParseTrees(antlr4::tree::ParseTree* expected,
                              antlr4::tree::ParseTree* actual,
                              const std::vector<std::string>& ruleNames,
                              antlr4::Token** where) {
  antlr4::tree::ParseTree* at = nullptr;
  std::string diff = compareImpl(expected, actual, ruleNames, where, &at);
  if (!diff.empty() && at != nullptr && at->parent != nullptr)
    diff += " [in " + pathOf(at->parent, ruleNames) + "]";
  return diff;
}

void rdLog(std::string_view line) {
  static std::mutex mutex;
  std::scoped_lock<std::mutex> lock(mutex);
  const char* path = std::getenv("SURELOG_RDPARSER_LOG");
  FILE* out = stderr;
  if (path != nullptr && *path != '\0') {
    out = std::fopen(path, "a");
    if (out == nullptr) out = stderr;
  }
  std::fwrite(line.data(), 1, line.size(), out);
  std::fputc('\n', out);
  if (out != stderr) std::fclose(out);
}

}  // namespace SURELOG::rd
