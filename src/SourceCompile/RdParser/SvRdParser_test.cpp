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

#include <antlr4-runtime.h>
#include <gtest/gtest.h>
#include <parser/SV3_1aLexer.h>
#include <parser/SV3_1aParser.h>

// The probe's sampling profiler (SURELOG_RDPROBE_PROF) is a Linux tool.
#if defined(__linux__)
#define SURELOG_RDPROBE_PROFILER 1
#include <dlfcn.h>
#include <execinfo.h>
#include <signal.h>
#include <sys/time.h>
#endif

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "SourceCompile/RdParser/SvRdParser.h"
#include "Surelog/SourceCompile/RdParser/RdTreeCompare.h"

namespace SURELOG {
namespace {

struct Lexed {
  explicit Lexed(const std::string& text)
      : input(text), lexer(&input), tokens(&lexer) {
    lexer.sverilog = true;
    lexer.removeErrorListeners();
    tokens.fill();
  }
  antlr4::ANTLRInputStream input;
  SV3_1aLexer lexer;
  antlr4::CommonTokenStream tokens;
};

// Parses `text` with both parsers and returns the first difference ("" when
// the trees are the same).
std::string compareWithAntlr(const std::string& text) {
  Lexed lexed(text);
  SV3_1aParser antlrParser(&lexed.tokens);
  antlrParser.removeErrorListeners();
  antlr4::tree::ParseTree* expected = antlrParser.top_level_rule();
  if (antlrParser.getNumberOfSyntaxErrors() > 0) return "antlr: syntax error";
  rd::SvRdParser rdParser(&lexed.tokens);
  antlr4::tree::ParseTree* actual = rdParser.parse();
  if (actual == nullptr) {
    antlr4::Token* t = rdParser.failureToken();
    return "rd: declined at " +
           (t ? std::to_string(t->getLine()) + ":" +
                    std::to_string(t->getCharPositionInLine()) + " '" +
                    t->getText() + "'"
              : std::string("?"));
  }
  antlr4::Token* where = nullptr;
  std::string d = rd::compareParseTrees(expected, actual,
                                        antlrParser.getRuleNames(), &where);
  if (!d.empty() && where != nullptr)
    d += " at " + std::to_string(where->getLine()) + ":" +
         std::to_string(where->getCharPositionInLine());
  return d;
}

double secondsToParse(const std::string& text, bool* parsed,
                      bool* tooDeep = nullptr) {
  Lexed lexed(text);
  const auto start = std::chrono::steady_clock::now();
  rd::SvRdParser rdParser(&lexed.tokens);
  *parsed = rdParser.parse() != nullptr;
  if (tooDeep != nullptr) *tooDeep = rdParser.tooDeep();
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
      .count();
}

// The syntax errors parseRecovering() reports, as "line:column 'text'".
std::vector<std::string> recoveredErrors(const std::string& text, bool* parsed,
                                         std::string* treeText = nullptr) {
  Lexed lexed(text);
  rd::SvRdParser rdParser(&lexed.tokens);
  rdParser.setRecoveryTokens(
      {SV3_1aParser::SEMICOLON},
      {SV3_1aParser::BEGIN, SV3_1aParser::END, SV3_1aParser::ENDMODULE});
  antlr4::tree::ParseTree* tree = rdParser.parseRecovering();
  *parsed = tree != nullptr;
  if (tree != nullptr && treeText != nullptr) *treeText = tree->getText();
  std::vector<std::string> errors;
  for (antlr4::Token* t : rdParser.syntaxErrors()) {
    errors.push_back(std::to_string(t->getLine()) + ":" +
                     std::to_string(t->getCharPositionInLine()) + " '" +
                     t->getText() + "'");
  }
  return errors;
}

TEST(SvRdParserTest, RecoveryReportsEachErrorWhereItIs) {
  bool parsed = false;
  std::string text;
  const std::vector<std::string> errors = recoveredErrors(
      "module a;\n"
      "  assign x = ;\n"  // no operand
      "endmodule\n"
      "module b;\n"
      "  wire w\n"  // no ';'
      "  assign y = 1;\n"
      "  always begin z = 1 end\n"  // no ';' before end
      "endmodule\n"
      "module c; endmodule\n",
      &parsed, &text);
  EXPECT_EQ(errors, (std::vector<std::string>{"2:13 ';'", "6:2 'assign'",
                                              "7:21 'end'"}));
  // The rest of the file is kept: the three modules, without the deleted
  // statements.
  EXPECT_TRUE(parsed);
  EXPECT_NE(text.find("modulea;endmodule"), std::string::npos) << text;
  EXPECT_NE(text.find("alwaysbeginend"), std::string::npos) << text;
  EXPECT_NE(text.find("modulec;endmodule"), std::string::npos) << text;
}

TEST(SvRdParserTest, RecoveryReportsConsecutiveBadStatements) {
  // Each statement is a new error, though it fails 2 tokens after the
  // previous recovery.  Twice: the second parse starts with the prediction
  // cache the first one filled, which must not move the failure points.
  for (int pass = 0; pass < 2; ++pass) {
    bool parsed = true;
    EXPECT_EQ(recoveredErrors("example line 10;\nexample line 11;\n"
                              "module a; endmodule\nexample line 12;\n",
                              &parsed),
              (std::vector<std::string>{"1:13 '10'", "2:13 '11'", "4:13 '12'"}))
        << "pass " << pass;
    EXPECT_TRUE(parsed);
  }
}

TEST(SvRdParserTest, RecoveryOnValidInputIsTheParse) {
  const std::string src =
      "module m(input a, output b); assign b = a; endmodule";
  bool parsed = false;
  EXPECT_TRUE(recoveredErrors(src, &parsed).empty());
  EXPECT_TRUE(parsed);
  EXPECT_EQ(compareWithAntlr(src), "");
}

TEST(SvRdParserTest, RecoveryAtEndOfFile) {
  // No `endmodule`: nothing can be deleted to make it valid.
  bool parsed = true;
  EXPECT_EQ(recoveredErrors("module a;\n  wire w;\n", &parsed),
            (std::vector<std::string>{"3:0 '<EOF>'"}));
  EXPECT_FALSE(parsed);
}

TEST(SvRdParserTest, ModulesPortsAssigns) {
  EXPECT_EQ(compareWithAntlr("module top(); endmodule"), "");
  EXPECT_EQ(compareWithAntlr("module top(input a, output b); assign b = a; "
                             "endmodule"),
            "");
  EXPECT_EQ(compareWithAntlr("module m #(parameter W = 8) (input logic [W-1:0] "
                             "a, output logic [W-1:0] y); assign y = ~a; "
                             "endmodule"),
            "");
  EXPECT_EQ(compareWithAntlr("module top(); wire w; sub u(.a(w), .b()); "
                             "endmodule"),
            "");
}

TEST(SvRdParserTest, AlwaysBlocks) {
  EXPECT_EQ(compareWithAntlr(
                "module m(input clk, rst, d, output reg q);\n"
                "always @(posedge clk or posedge rst)\n"
                "  if (rst) q <= 0; else q <= d;\n"
                "always_comb begin case (d) 1'b0: q = 1; default: q = 0; "
                "endcase end\n"
                "endmodule"),
            "");
}

TEST(SvRdParserTest, Expressions) {
  EXPECT_EQ(compareWithAntlr("module m; assign a = b + c * d - e; endmodule"),
            "");
  EXPECT_EQ(compareWithAntlr("module m; assign a = b ? c : d ? e : f; "
                             "endmodule"),
            "");
  EXPECT_EQ(compareWithAntlr("module m; assign a = !b && (c || d) & ~e; "
                             "endmodule"),
            "");
  EXPECT_EQ(compareWithAntlr("module m; assign a = {b, c[3:0], {2{d}}}; "
                             "endmodule"),
            "");
  EXPECT_EQ(compareWithAntlr("module m; assign a = f(b, c) + $clog2(W); "
                             "endmodule"),
            "");
  EXPECT_EQ(compareWithAntlr("module m; assign a = W'(b) + logic'(c); "
                             "endmodule"),
            "");
  EXPECT_EQ(compareWithAntlr("module m; initial x <= #1 y - 1; endmodule"), "");
}

TEST(SvRdParserTest, ClassesAndPackages) {
  EXPECT_EQ(compareWithAntlr("package p; typedef logic [3:0] t; endpackage"),
            "");
  EXPECT_EQ(
      compareWithAntlr("class C #(type T = int); T x; function new(); x = 0; "
                       "endfunction endclass\n"
                       "class D; typedef C #(int) ci_t; endclass"),
      "");
}

TEST(SvRdParserTest, DeepNestingIsAnErrorNotACrash) {
  // 200k nested parentheses: far deeper than the stack allows.
  const int depth = 200000;
  std::string text = "module m; assign a = ";
  text.append(depth, '(');
  text += "b";
  text.append(depth, ')');
  text += "; endmodule";
  bool parsed = true;
  bool tooDeep = false;
  const double seconds = secondsToParse(text, &parsed, &tooDeep);
  EXPECT_FALSE(parsed);
  EXPECT_TRUE(tooDeep);
  EXPECT_LT(seconds, 10.0);
}

TEST(SvRdParserTest, LongConditionalChainIsLinear) {
  std::string text = "module m; assign a = ";
  for (int i = 0; i < 2000; ++i)
    text += "s" + std::to_string(i) + " ? v" + std::to_string(i) + " : ";
  text += "z; endmodule";
  bool parsed = false;
  const double seconds = secondsToParse(text, &parsed);
  EXPECT_TRUE(parsed);
  EXPECT_LT(seconds, 2.0);
}

TEST(SvRdParserTest, NestedParenthesesAreLinear) {
  // `(((w0[2:0] | w1[2:0]) | w2[2:0]) ...)`: each '(' may open a cast, and
  // each `[2:0]` is one more bit select or a part select.  Memo entries
  // keyed by the whole stack recomputed the inner levels for every
  // combination of the outer ones (YosysOpenSparc t2.v: 15 levels, 15 GB).
  std::string e = "w0[2:0]";
  for (int i = 1; i <= 30; ++i) {
    e.insert(0, "(");
    e.append(" | w").append(std::to_string(i)).append("[2:0])");
  }
  const std::string text = "module m; assign e = (|" + e + "); endmodule";
  bool parsed = false;
  const double seconds = secondsToParse(text, &parsed);
  EXPECT_TRUE(parsed);
  EXPECT_LT(seconds, 2.0);
}

TEST(SvRdParserTest, DanglingElseChainIsLinear) {
  std::string text = "module m; always_comb begin\n";
  for (int i = 0; i < 1000; ++i) text += "if (c" + std::to_string(i) + ") ";
  text += "x = 1; else x = 0;\nend endmodule";
  bool parsed = false;
  const double seconds = secondsToParse(text, &parsed);
  EXPECT_TRUE(parsed);
  EXPECT_LT(seconds, 2.0);
}

TEST(SvRdParserTest, ManyParameterizedTypedefsAreLinear) {
  // UVM's `typedef C #(T) name;` used to make ANTLR scan to end of file.
  std::string text = "class C #(type T = int); endclass\n";
  for (int i = 0; i < 5000; ++i)
    text += "typedef C #(int) t" + std::to_string(i) + ";\n";
  bool parsed = false;
  const double seconds = secondsToParse(text, &parsed);
  EXPECT_TRUE(parsed);
  EXPECT_LT(seconds, 2.0);
}

// Every element of the concatenation is an ambiguity (a bare identifier
// then a select, or a hierarchical identifier) resolved by a continuation
// check; checks must not make the enclosing rules unmemoisable.
TEST(SvRdParserTest, LongConcatenationIsLinear) {
  auto text = [](int n) {
    std::string t = "module m; x u(.p({";
    for (int i = 0; i < n; ++i) t += "a[" + std::to_string(i) + "], ";
    return t + "b})); endmodule";
  };
  EXPECT_EQ(compareWithAntlr(text(50)), "");
  bool parsed = false;
  const double small = secondsToParse(text(200), &parsed);
  EXPECT_TRUE(parsed);
  const double large = secondsToParse(text(2000), &parsed);
  EXPECT_TRUE(parsed);
  EXPECT_LT(large, 30 * small + 0.5);
}

// Each comma of the argument list is a decision whose continuation check
// runs the later commas' decisions: exponential in the horizon unless the
// checks are memoised.
TEST(SvRdParserTest, LongArgumentListIsFast) {
  std::string text = "module m; initial n = $sscanf(l, \"%s\"";
  for (int i = 0; i < 300; ++i) text += ", a" + std::to_string(i);
  text += "); endmodule";
  EXPECT_EQ(compareWithAntlr(text), "");
  bool parsed = false;
  EXPECT_LT(secondsToParse(text, &parsed), 2.0);
  EXPECT_TRUE(parsed);
}

// The prediction cache reuses a decision wherever the same token types
// recur; a time unit is told apart by the token TEXT positions (`#10ns` vs
// `#10 ns`), which the cache must not reuse across.
TEST(SvRdParserTest, PredictionCacheRespectsTimeUnits) {
  std::string text = "module m;\n";
  for (int i = 0; i < 8; ++i) {
    text += "  initial #10ns a" + std::to_string(i) + " = 1;\n";
    text += "  initial #10 ns = " + std::to_string(i) + ";\n";
  }
  text += "endmodule\n";
  EXPECT_EQ(compareWithAntlr(text), "");
}

// One decision repeated 20000 times: answered by the prediction cache after
// the first, so linear and fast.
TEST(SvRdParserTest, ManyInstancesAreFast) {
  std::string small = "module top;\n";
  for (int i = 0; i < 50; ++i)
    small += "  bb u" + std::to_string(i) + " ();\n  wire w" +
             std::to_string(i) + ";\n  bb #(" + std::to_string(i) + ") v" +
             std::to_string(i) + " (.a(w" + std::to_string(i) + "));\n";
  small += "endmodule\n";
  EXPECT_EQ(compareWithAntlr(small), "");
  std::string text = "module top;\n";
  for (int i = 0; i < 20000; ++i)
    text += "  bb u" + std::to_string(i) + " ();\n";
  text += "endmodule\n";
  bool parsed = false;
  EXPECT_LT(secondsToParse(text, &parsed), 2.0);
  EXPECT_TRUE(parsed);
}

TEST(SvRdParserTest, GarbageDoesNotCrash) {
  const char* inputs[] = {"",       ")",
                          "module", "module m; assign = ; endmodule",
                          "class",  "endmodule endmodule",
                          "(((((",  "#(#(#("};
  for (const char* in : inputs) {
    bool parsed = false;
    secondsToParse(in, &parsed);
  }
  bool parsed = false;
  secondsToParse("", &parsed);
  EXPECT_TRUE(parsed);  // an empty file is a valid source_text
}

}  // namespace
}  // namespace SURELOG

namespace SURELOG {
namespace {
// Development probe: SURELOG_RDPROBE="<sv text>" bin/SvRdParser_test
// --gtest_filter=*Probe* prints the first difference with ANTLR.
// SURELOG_RDPROBE_PROF=<file>: a sampling profile of the RD parse, as raw
// backtraces (offsets into this binary), for scripts/rdprof.py.
#if SURELOG_RDPROBE_PROFILER
constexpr int kMaxSamples = 200000;
constexpr int kDepth = 48;
void* g_samples[kMaxSamples][kDepth];
int g_sampleDepth[kMaxSamples];
volatile int g_nsamples = 0;
void onProf(int) {
  const int n = g_nsamples;
  if (n >= kMaxSamples) return;
  g_sampleDepth[n] = backtrace(g_samples[n], kDepth);
  g_nsamples = n + 1;
}

void writeProfile(const char* path) {
  Dl_info info;
  dladdr(reinterpret_cast<void*>(&onProf), &info);
  const uintptr_t base = reinterpret_cast<uintptr_t>(info.dli_fbase);
  std::ofstream out(path);
  for (int i = 0; i < g_nsamples; ++i) {
    for (int d = 2; d < g_sampleDepth[i]; ++d)
      out << std::hex << (reinterpret_cast<uintptr_t>(g_samples[i][d]) - base)
          << ' ';
    out << '\n';
  }
}
#endif

TEST(SvRdParserTest, Probe) {
  std::string fileText;
  if (const char* f = std::getenv("SURELOG_RDPROBE_FILE")) {
    std::ifstream in(f);
    std::stringstream ss;
    ss << in.rdbuf();
    fileText = ss.str();
  }
  const char* text =
      fileText.empty() ? std::getenv("SURELOG_RDPROBE") : fileText.c_str();
  if (text == nullptr) GTEST_SKIP();
  if (std::getenv("SURELOG_RDPROBE_STATS") != nullptr) {
    Lexed lexed(text);
    rd::SvRdParser rdParser(&lexed.tokens);
#if SURELOG_RDPROBE_PROFILER
    const char* prof = std::getenv("SURELOG_RDPROBE_PROF");
#else
    const char* prof = nullptr;
#endif
    if (prof != nullptr) {
#if SURELOG_RDPROBE_PROFILER
      signal(SIGPROF, onProf);
      itimerval tv{{0, 500}, {0, 500}};
      setitimer(ITIMER_PROF, &tv, nullptr);
#endif
    }
    const auto start = std::chrono::steady_clock::now();
    bool ok = rdParser.parse() != nullptr;
    if (const char* rep = std::getenv("SURELOG_RDPROBE_REPEAT")) {
      for (long i = 1; i < std::strtol(rep, nullptr, 10); ++i) {
        rd::SvRdParser again(&lexed.tokens);
        ok = again.parse() != nullptr;
      }
    }
#if SURELOG_RDPROBE_PROFILER
    if (prof != nullptr) {
      itimerval off{{0, 0}, {0, 0}};
      setitimer(ITIMER_PROF, &off, nullptr);
      writeProfile(prof);
    }
#endif
    std::cout << "STATS: ok=" << ok << " spec=" << rdParser.speculations()
              << " cont=" << rdParser.continuations()
              << " probes=" << rdParser.probes()
              << " retries=" << rdParser.retries()
              << " memo=" << rdParser.memoSize() << " fail="
              << (rdParser.failureToken() ? rdParser.failureToken()->getLine()
                                          : 0)
              << "/" << lexed.tokens.get(lexed.tokens.size() - 1)->getLine()
              << " s="
              << std::chrono::duration<double>(
                     std::chrono::steady_clock::now() - start)
                     .count()
              << std::endl;
    return;
  }
  std::cout << "PROBE: " << compareWithAntlr(text) << std::endl;
  if (std::getenv("SURELOG_RDPROBE_TREES") != nullptr) {
    Lexed lexed(text);
    SV3_1aParser antlrParser(&lexed.tokens);
    antlrParser.removeErrorListeners();
    std::cout << "ANTLR: "
              << antlrParser.top_level_rule()->toStringTree(&antlrParser)
              << std::endl;
    rd::SvRdParser rdParser(&lexed.tokens);
    if (auto* t = rdParser.parse())
      std::cout << "RD:    " << t->toStringTree(&antlrParser) << std::endl;
  }
}
}  // namespace
}  // namespace SURELOG
