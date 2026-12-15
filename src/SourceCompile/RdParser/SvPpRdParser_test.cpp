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

#include "SourceCompile/RdParser/SvPpRdParser.h"

#include <antlr4-runtime.h>
#include <gtest/gtest.h>
#include <parser/SV3_1aPpLexer.h>
#include <parser/SV3_1aPpParser.h>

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
  SV3_1aPpLexer lexer;
  antlr4::CommonTokenStream tokens;
};

// Preprocessor text parsed by both parsers: the first difference, "" when
// the trees are the same.
std::string compareWithAntlr(const std::string& text) {
  Lexed lexed(text);
  SV3_1aPpParser antlrParser(&lexed.tokens);
  antlrParser.removeErrorListeners();
  antlr4::tree::ParseTree* expected = antlrParser.top_level_rule();
  if (antlrParser.getNumberOfSyntaxErrors() > 0) return "antlr: syntax error";
  rd::SvPpRdParser rdParser(&lexed.tokens);
  antlr4::tree::ParseTree* actual = rdParser.parse();
  if (actual == nullptr) return "rd: declined";
  antlr4::Token* where = nullptr;
  return rd::compareParseTrees(expected, actual, antlrParser.getRuleNames(),
                               &where);
}

// The syntax errors parseRecovering() reports, as "line:column message".
std::vector<std::string> recoveredErrors(const std::string& text, bool* parsed,
                                         std::string* treeText = nullptr) {
  Lexed lexed(text);
  rd::SvPpRdParser rdParser(&lexed.tokens);
  rdParser.setRecoveryTokens({SV3_1aPpParser::CR}, {},
                             /*keepStatementEnds=*/true);
  antlr4::tree::ParseTree* tree = rdParser.parseRecovering();
  *parsed = tree != nullptr;
  if (tree != nullptr && treeText != nullptr) *treeText = tree->getText();
  std::vector<std::string> errors;
  for (antlr4::Token* t : rdParser.syntaxErrors()) {
    errors.push_back(std::to_string(t->getLine()) + ":" +
                     std::to_string(t->getCharPositionInLine()) + " " +
                     rd::RdParserBase::syntaxErrorMessage(t));
  }
  return errors;
}

TEST(SvPpRdParserTest, TreesMatchAntlr) {
  const char* const cases[] = {
      "module m;\nendmodule\n",
      "`define W 8\n`define ADD(a, b = 1) ((a) + (b))\nwire [`W-1:0] x = "
      "`ADD(y);\n",
      "`ifdef A\n  a;\n`elsif B\n  b;\n`else\n  c;\n`endif\n",
      "`ifndef GUARD\n`define GUARD\n`include \"f.svh\"\n`endif\n",
      "`define M(x) \\\n  x; \\\n  y;\nm `M(1)\n",
      "`timescale 1ns/1ps\n`celldefine\n`endcelldefine\n"
      "`default_nettype none\n`resetall\n",
      "`line 3 \"a.v\" 0\n`pragma protect begin\n// c\n/* d */ \"s\"\n",
      "`define S(x) `\"x`\"\n`define J(a,b) a``b\n`undef S\n`undefineall\n",
      // A macro body ending in a backslash-newline at the end of the file
      // matches EOF in a token set: the stop tokens stay before it.
      "`define M(x) \\\n   x; \\\n   endtask \\\n",
  };
  for (const char* text : cases) {
    EXPECT_EQ(compareWithAntlr(text), "") << text;
  }
}

TEST(SvPpRdParserTest, RecoveryReportsEachErrorWhereItIs) {
  bool parsed = false;
  std::string treeText;
  const std::vector<std::string> errors = recoveredErrors(
      "`celldefine x\n"
      "module m;\n"
      "`line 3 \"a.v\"\n"
      "endmodule\n",
      &parsed, &treeText);
  EXPECT_TRUE(parsed);
  // The failing lines are deleted, not their newlines: the lines after them
  // keep their numbers.
  EXPECT_EQ(treeText, "\nmodule m;\n\nendmodule\n<EOF>");
  // The newline is shown escaped, as ANTLR shows it.
  EXPECT_EQ(errors, (std::vector<std::string>{"1:12 unexpected 'x'",
                                              "3:13 unexpected '\\n'"}));
}

TEST(SvPpRdParserTest, RecoveryOnValidInputIsTheParse) {
  bool parsed = false;
  EXPECT_TRUE(
      recoveredErrors("`define A 1\nmodule m;\nendmodule\n", &parsed).empty());
  EXPECT_TRUE(parsed);
}

}  // namespace
}  // namespace SURELOG
