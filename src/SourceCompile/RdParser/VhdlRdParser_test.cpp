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

#include "SourceCompile/RdParser/VhdlRdParser.h"

#include <antlr4-runtime.h>
#include <gtest/gtest.h>
#include <parser/VhdlLexer.h>
#include <parser/VhdlParser.h>

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "Surelog/SourceCompile/RdParser/RdTreeCompare.h"

namespace SURELOG {
namespace {

struct Lexed {
  explicit Lexed(const std::string& text)
      : input(text), lexer(&input), tokens(&lexer) {
    lexer.removeErrorListeners();
    tokens.fill();
  }
  antlr4::ANTLRInputStream input;
  VhdlLexer lexer;
  antlr4::CommonTokenStream tokens;
};

std::string compareWithAntlr(const std::string& text) {
  Lexed lexed(text);
  VhdlParser antlrParser(&lexed.tokens);
  antlrParser.removeErrorListeners();
  antlr4::tree::ParseTree* expected = antlrParser.design_file();
  if (antlrParser.getNumberOfSyntaxErrors() > 0) return "antlr: syntax error";
  rd::VhdlRdParser rdParser(&lexed.tokens);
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
  return rd::compareParseTrees(expected, actual, antlrParser.getRuleNames(),
                               &where);
}

TEST(VhdlRdParserTest, EntityArchitecture) {
  EXPECT_EQ(
      compareWithAntlr("library ieee;\nuse ieee.std_logic_1164.all;\n"
                       "entity counter is\n"
                       "  generic (W : natural := 8);\n"
                       "  port (clk, rst : in std_logic;\n"
                       "        q : out std_logic_vector(W - 1 downto 0));\n"
                       "end entity;\n"
                       "architecture rtl of counter is\n"
                       "  signal r : unsigned(W - 1 downto 0);\n"
                       "begin\n"
                       "  process (clk) begin\n"
                       "    if rising_edge(clk) then\n"
                       "      if rst = '1' then r <= (others => '0');\n"
                       "      else r <= r + 1; end if;\n"
                       "    end if;\n"
                       "  end process;\n"
                       "  q <= std_logic_vector(r);\n"
                       "end architecture;\n"),
      "");
}

TEST(VhdlRdParserTest, RecoveryReportsEachErrorWhereItIs) {
  Lexed lexed(
      "entity e is\n"
      "  port (a : in bit; y : out bit);\n"
      "end entity;\n"
      "architecture rtl of e is\n"
      "  signal s : bit\n"  // no ';'
      "begin\n"
      "  y <= a and ;\n"  // no operand
      "end architecture;\n");
  rd::VhdlRdParser rdParser(&lexed.tokens);
  rdParser.setRecoveryTokens(
      {VhdlParser::SEMI},
      {VhdlParser::KW_BEGIN, VhdlParser::KW_END, VhdlParser::KW_IS});
  antlr4::tree::ParseTree* tree = rdParser.parseRecovering();
  std::vector<std::string> errors;
  for (antlr4::Token* t : rdParser.syntaxErrors()) {
    errors.push_back(std::to_string(t->getLine()) + ":" +
                     std::to_string(t->getCharPositionInLine()) + " '" +
                     t->getText() + "'");
  }
  EXPECT_EQ(errors, (std::vector<std::string>{"6:0 'begin'", "7:13 ';'"}));
  ASSERT_NE(tree, nullptr);
  EXPECT_NE(tree->getText().find("entitye"), std::string::npos);
}

TEST(VhdlRdParserTest, PackagesAndSubprograms) {
  EXPECT_EQ(compareWithAntlr("package p is\n"
                             "  type state_t is (idle, run, done);\n"
                             "  function f(x : integer) return integer;\n"
                             "end package;\n"
                             "package body p is\n"
                             "  function f(x : integer) return integer is\n"
                             "  begin return x * 2 + 1; end function;\n"
                             "end package body;\n"),
            "");
}

TEST(VhdlRdParserTest, ConcurrentStatements) {
  EXPECT_EQ(compareWithAntlr(
                "entity e is port (a, b : in bit; y : out bit); end;\n"
                "architecture a of e is begin\n"
                "  y <= a and b when a = '1' else not b;\n"
                "  g: for i in 0 to 3 generate begin end generate;\n"
                "  u: entity work.e port map (a => a, b => b, y => open);\n"
                "end;\n"),
            "");
}

TEST(VhdlRdParserTest, DeepNestingIsAnErrorNotACrash) {
  const int depth = 200000;
  std::string text = "package p is constant c : integer := ";
  text.append(depth, '(');
  text += "1";
  text.append(depth, ')');
  text += "; end;";
  Lexed lexed(text);
  rd::VhdlRdParser rdParser(&lexed.tokens);
  const auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(rdParser.parse(), nullptr);
  EXPECT_TRUE(rdParser.tooDeep());
  EXPECT_NE(rdParser.parseEmpty(), nullptr);
  EXPECT_LT(
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
          .count(),
      10.0);
}

TEST(VhdlRdParserTest, Probe) {
  // SURELOG_RDPROBE=<text>, or SURELOG_RDPROBE_FILE=<path>; with
  // SURELOG_RDPROBE_STATS, the parse time (SURELOG_RDPROBE_REPEAT times)
  // instead of the comparison with ANTLR.
  std::string fileText;
  const char* text = std::getenv("SURELOG_RDPROBE");
  if (const char* file = std::getenv("SURELOG_RDPROBE_FILE")) {
    std::ifstream in(file);
    std::stringstream ss;
    ss << in.rdbuf();
    fileText = ss.str();
    text = fileText.c_str();
  }
  if (text == nullptr) GTEST_SKIP();
  if (std::getenv("SURELOG_RDPROBE_STATS") != nullptr) {
    Lexed lexed(text);
    long repeat = 1;
    if (const char* r = std::getenv("SURELOG_RDPROBE_REPEAT"))
      repeat = std::strtol(r, nullptr, 10);
    const auto start = std::chrono::steady_clock::now();
    bool ok = false;
    for (long i = 0; i < repeat; ++i) {
      rd::VhdlRdParser rdParser(&lexed.tokens);
      ok = rdParser.parse() != nullptr;
      if (i + 1 == repeat)
        std::cout << "STATS: ok=" << ok << " spec=" << rdParser.speculations()
                  << " cont=" << rdParser.continuations()
                  << " probes=" << rdParser.probes()
                  << " memo=" << rdParser.memoSize();
    }
    const double rd =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
            .count();
    const auto astart = std::chrono::steady_clock::now();
    for (long i = 0; i < repeat; ++i) {
      lexed.tokens.seek(0);
      VhdlParser antlrParser(&lexed.tokens);
      antlrParser.removeErrorListeners();
      antlrParser.design_file();
    }
    std::cout << " s=" << rd << " antlr="
              << std::chrono::duration<double>(
                     std::chrono::steady_clock::now() - astart)
                     .count()
              << std::endl;
    return;
  }
  std::cout << "PROBE: " << compareWithAntlr(text) << std::endl;
  if (std::getenv("SURELOG_RDPROBE_TREES") != nullptr) {
    Lexed lexed(text);
    VhdlParser antlrParser(&lexed.tokens);
    antlrParser.removeErrorListeners();
    std::cout << "ANTLR: "
              << antlrParser.design_file()->toStringTree(&antlrParser)
              << std::endl;
    rd::VhdlRdParser rdParser(&lexed.tokens);
    if (auto* t = rdParser.parse())
      std::cout << "RD:    " << t->toStringTree(&antlrParser) << std::endl;
  }
}

}  // namespace
}  // namespace SURELOG
