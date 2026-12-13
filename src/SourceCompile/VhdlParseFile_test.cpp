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

#include "Surelog/SourceCompile/VhdlParseFile.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Surelog/CommandLine/CommandLineParser.h"
#include "Surelog/Common/FileSystem.h"
#include "Surelog/Common/PathId.h"
#include "Surelog/Common/PlatformFileSystem.h"
#include "Surelog/ErrorReporting/Error.h"
#include "Surelog/ErrorReporting/ErrorContainer.h"
#include "Surelog/ErrorReporting/ErrorDefinition.h"
#include "Surelog/SourceCompile/SymbolTable.h"
#include "Surelog/Utils/StringUtils.h"

namespace SURELOG {

namespace fs = std::filesystem;

namespace {
class TestFileSystem : public PlatformFileSystem {
 public:
  explicit TestFileSystem(const fs::path& wd) : PlatformFileSystem(wd) {
    FileSystem::setInstance(this);
  }
};

struct ParseResult {
  bool ok = false;
  uint32_t syntaxErrors = 0;
  uint32_t reportedSyntax = 0;
};

ParseResult parseText(std::string_view text) {
  const fs::path dir = testing::TempDir();
  const fs::path file =
      dir /
      StrCat(testing::UnitTest::GetInstance()->current_test_info()->name(), "-",
             std::chrono::steady_clock::now().time_since_epoch().count(),
             ".vhd");
  std::unique_ptr<TestFileSystem> fileSystem(new TestFileSystem(dir));
  std::unique_ptr<SymbolTable> symbols(new SymbolTable);
  std::unique_ptr<ErrorContainer> errors(new ErrorContainer(symbols.get()));
  // Messages are formatted against a command line; the definitions are what
  // the error statistics count by.
  std::unique_ptr<CommandLineParser> clp(
      new CommandLineParser(errors.get(), symbols.get()));
  errors->registerCmdLine(clp.get());
  ErrorDefinition::init();
  const PathId fileId = fileSystem->toPathId(file.string(), symbols.get());
  EXPECT_TRUE(fileSystem->writeContent(fileId, text));

  ParseResult r;
  VhdlParseFile parser(fileId, symbols.get(), errors.get());
  r.ok = parser.parse();
  r.syntaxErrors = parser.getSyntaxErrorCount();
  r.reportedSyntax = errors->getErrorStats().nbSyntax;
  EXPECT_NE(parser.getTree(), nullptr);
  fileSystem->remove(fileId);
  return r;
}
}  // namespace

TEST(VhdlParseFile, ToolDirectives) {
  // Conditional analysis: the text left out is blanked, line for line.
  const std::string src =
      "a\n`if TOOL_TYPE = \"SIMULATION\" then\nb\n`elsif VHDL_VERSION >= "
      "\"2008\" and not (TOOL_NAME = \"x\") then\nc\n`else\nd\n`end if\ne\n";
  const std::string out = VhdlParseFile::applyToolDirectives(src);
  EXPECT_EQ(out.size(), src.size());
  EXPECT_EQ(std::count(out.begin(), out.end(), '\n'),
            std::count(src.begin(), src.end(), '\n'));
  std::string kept;
  for (char c : out)
    if (c != ' ' && c != '\n') kept.push_back(c);
  EXPECT_EQ(kept, "ace");
  // Nested, in a branch that is not taken.
  EXPECT_EQ(VhdlParseFile::applyToolDirectives(
                "`if TOOL_NAME = \"none\" then\n`if VHDL_VERSION = "
                "\"2019\" then\nx\n`end\n`else\ny\n`end\n")
                .find('x'),
            std::string::npos);
  EXPECT_EQ(VhdlParseFile::applyToolDirectives("no directive"), "no directive");
}

TEST(VhdlParseFile, TranslateOff) {
  // GhdlGna issue578 generics.vhdl: the region may start and end mid-line.
  const std::string src =
      "constant synthesis : boolean := true -- synthesis translate_off\n"
      "  and false -- synthesis translate_on\n;\n";
  const std::string out = VhdlParseFile::applyTranslateOff(src);
  EXPECT_EQ(out.size(), src.size());
  EXPECT_EQ(std::count(out.begin(), out.end(), '\n'), 3);
  EXPECT_EQ(out.find("false"), std::string::npos);
  EXPECT_NE(out.find(":= true"), std::string::npos);
  EXPECT_NE(out.find(';'), std::string::npos);
  // Every prefix, any case; rtl_synthesis off/on (IEEE 1076.6).
  for (const char* p :
       {"-- pragma translate_off\nx\n-- pragma translate_on\ny",
        "--SYNOPSYS Translate_Off\nx\n--synopsys translate_on\ny",
        "-- rtl_synthesis off\nx\n-- rtl_synthesis on\ny"}) {
    const std::string o = VhdlParseFile::applyTranslateOff(p);
    EXPECT_EQ(o.find('x'), std::string::npos) << p;
    EXPECT_NE(o.find('y'), std::string::npos) << p;
  }
  // Not a comment: `--` inside a string or a character literal.
  const std::string lit =
      "s := \"-- synthesis translate_off\"; c := '-'; d := '-';\nx\n";
  EXPECT_EQ(VhdlParseFile::applyTranslateOff(lit), lit);
  // A tick after a name is an attribute, not a character literal.
  const std::string attr =
      "a := t'high; -- pragma translate_off\nb\n-- pragma translate_on\n";
  EXPECT_EQ(VhdlParseFile::applyTranslateOff(attr).find('b'),
            std::string::npos);
  // An ordinary comment and text without a pragma are untouched.
  EXPECT_EQ(VhdlParseFile::applyTranslateOff("a -- translate_off\nb"),
            "a -- translate_off\nb");
  // An unterminated region runs to the end of the file.
  EXPECT_EQ(VhdlParseFile::applyTranslateOff("a\n-- pragma translate_off\nb\nc")
                .find_first_of("bc"),
            std::string::npos);
}

TEST(VhdlParseFile, ToolDirectiveMessages) {
  // `warning and `error report their string only in text that is analyzed,
  // at any depth of nesting.
  const std::string src =
      "`warning \"top\"\n"                                  // 1
      "`if TOOL_NAME = \"none\" then\n"                     // 2
      "  `error \"not taken\"\n"                            // 3
      "  `if VHDL_VERSION = \"2019\" then\n"                // 4
      "    `warning \"nested, not taken\"\n"                // 5
      "  `end if\n"                                         // 6
      "`elsif TOOL_TYPE = \"SYNTHESIS\" then\n"             // 7
      "  `if VHDL_VERSION = \"2019\" then\n"                // 8
      "    `WARNING \"say \"\"hi\"\" -- not a comment\"\n"  // 9
      "  `else\n"                                           // 10
      "    `error \"nested else, not taken\"\n"             // 11
      "  `end if\n"                                         // 12
      "  `error \"taken\" -- a comment\n"                   // 13
      "`else\n"                                             // 14
      "  `warning \"else, not taken\"\n"                    // 15
      "`end if\n"                                           // 16
      "x\n";
  std::vector<VhdlParseFile::DirectiveMessage> messages;
  const std::string out =
      VhdlParseFile::applyToolDirectives(src, {}, &messages);
  ASSERT_EQ(messages.size(), 3u);
  EXPECT_EQ(messages[0].line, 1u);
  EXPECT_EQ(messages[0].column, 0u);
  EXPECT_FALSE(messages[0].error);
  EXPECT_EQ(messages[0].text, "top");
  EXPECT_EQ(messages[1].line, 9u);
  EXPECT_EQ(messages[1].column, 4u);
  EXPECT_FALSE(messages[1].error);
  EXPECT_EQ(messages[1].text, "say \"hi\" -- not a comment");
  EXPECT_EQ(messages[2].line, 13u);
  EXPECT_EQ(messages[2].column, 2u);
  EXPECT_TRUE(messages[2].error);
  EXPECT_EQ(messages[2].text, "taken");
  // The directives themselves are blanked, line for line.
  EXPECT_EQ(out.size(), src.size());
  std::string kept;
  for (char c : out)
    if (c != ' ' && c != '\n') kept.push_back(c);
  EXPECT_EQ(kept, "x");
}

TEST(VhdlParseFile, CondIdentifiers) {
  // The standard identifiers, in any case.
  EXPECT_EQ(VhdlParseFile::condIdentifierValue("TOOL_VERSION"),
            CommandLineParser::getVersionNumber());
  EXPECT_FALSE(VhdlParseFile::condIdentifierValue("tool_version").empty());
  EXPECT_EQ(VhdlParseFile::condIdentifierValue("Tool_Type"), "SYNTHESIS");
  EXPECT_EQ(VhdlParseFile::condIdentifierValue("TOOL_EDITION"), "");
  EXPECT_EQ(VhdlParseFile::condIdentifierValue("UNDEFINED_NAME"), "");
  const std::string version =
      StrCat("`if TOOL_VERSION = \"", CommandLineParser::getVersionNumber(),
             "\" then\nv\n`end if\n");
  EXPECT_NE(VhdlParseFile::applyToolDirectives(version).find('v'),
            std::string::npos);

  // A user identifier, and an override of a standard one: keys are
  // lowercase, the names in the text are any case.
  VhdlParseFile::CondIdentifiers user{{"my_cfg", "fast"},
                                      {"tool_type", "SIMULATION"}};
  EXPECT_EQ(VhdlParseFile::condIdentifierValue("MY_CFG", user), "fast");
  EXPECT_EQ(VhdlParseFile::condIdentifierValue("TOOL_TYPE", user),
            "SIMULATION");
  EXPECT_EQ(VhdlParseFile::condIdentifierValue("TOOL_NAME", user), "Surelog");
  const std::string src =
      "`if TOOL_TYPE = \"SIMULATION\" then\ns\n`else\ny\n`end if\n"
      "`if My_Cfg = \"fast\" then\nf\n`end if\n";
  auto kept = [](const std::string& out) {
    std::string k;
    for (char c : out)
      if (c != ' ' && c != '\n') k.push_back(c);
    return k;
  };
  EXPECT_EQ(kept(VhdlParseFile::applyToolDirectives(src)), "y");
  EXPECT_EQ(kept(VhdlParseFile::applyToolDirectives(src, user)), "sf");
  // Values compare as strings, case and all.
  user["tool_type"] = "simulation";
  EXPECT_EQ(kept(VhdlParseFile::applyToolDirectives(src, user)), "yf");
}

TEST(VhdlParseFile, ErrorDirectiveFailsAnalysis) {
  const fs::path dir = testing::TempDir();
  std::unique_ptr<TestFileSystem> fileSystem(new TestFileSystem(dir));
  std::unique_ptr<SymbolTable> symbols(new SymbolTable);
  std::unique_ptr<ErrorContainer> errors(new ErrorContainer(symbols.get()));
  std::unique_ptr<CommandLineParser> clp(
      new CommandLineParser(errors.get(), symbols.get()));
  errors->registerCmdLine(clp.get());
  ErrorDefinition::init();
  auto parse = [&](std::string_view text,
                   const VhdlParseFile::CondIdentifiers& user) {
    const fs::path file =
        dir /
        StrCat("ErrorDirective-",
               std::chrono::steady_clock::now().time_since_epoch().count(),
               ".vhd");
    const PathId fileId = fileSystem->toPathId(file.string(), symbols.get());
    EXPECT_TRUE(fileSystem->writeContent(fileId, text));
    VhdlParseFile parser(fileId, symbols.get(), errors.get());
    parser.setCondIdentifiers(user);
    const bool ok = parser.parse();
    const bool analyzed = parser.getTree() != nullptr;
    fileSystem->remove(fileId);
    return std::make_pair(ok, analyzed);
  };
  const std::string_view text =
      "`if TOOL_TYPE = \"SIMULATION\" then\n"
      "`warning \"simulation only\"\n"
      "`else\n"
      "`error \"synthesis is not supported\"\n"
      "`end if\n"
      "entity e is end entity;\n";
  // TOOL_TYPE is SYNTHESIS: the `error fails the analysis.
  EXPECT_EQ(parse(text, {}), std::make_pair(false, false));
  ErrorContainer::Stats st = errors->getErrorStats();
  EXPECT_EQ(st.nbError, 1);
  EXPECT_EQ(st.nbWarning, 0);
  EXPECT_EQ(st.nbSyntax, 0);
  // TOOL_TYPE overridden: only the `warning.
  EXPECT_EQ(parse(text, {{"tool_type", "SIMULATION"}}),
            std::make_pair(true, true));
  st = errors->getErrorStats();
  EXPECT_EQ(st.nbError, 1);
  EXPECT_EQ(st.nbWarning, 1);
  bool found = false;
  for (const Error& e : errors->getErrors())
    if (e.getType() == ErrorDefinition::PA_VHDL_WARNING_DIRECTIVE) {
      found = true;
      EXPECT_EQ(symbols->getSymbol(e.getLocations().front().m_object),
                "simulation only");
      EXPECT_EQ(e.getLocations().front().m_line, 2u);
    }
  EXPECT_TRUE(found);
  // The syntax errors of a file an `error fails are still reported.
  EXPECT_EQ(parse("`error \"stop\"\nentity e is end;;\n", {}),
            std::make_pair(false, false));
  st = errors->getErrorStats();
  EXPECT_EQ(st.nbError, 2);
  EXPECT_EQ(st.nbSyntax, 1);
}

TEST(VhdlParseFileTest, Latin1IsConvertedToUtf8) {
  EXPECT_EQ(VhdlParseFile::toUtf8("abc"), "abc");
  EXPECT_EQ(VhdlParseFile::toUtf8("\xA9 2008"), "\xC2\xA9 2008");  // (c)
  EXPECT_EQ(VhdlParseFile::toUtf8("\xC2\xA9"), "\xC2\xA9");  // already UTF-8
}

TEST(VhdlParseFileTest, ParsesVhdl2019) {
  const ParseResult r = parseText(R"(
library ieee;
use ieee.std_logic_1164.all;

package bus_pkg is
  type bus_t is record
    req  : std_logic;
    data : std_logic_vector(7 downto 0);
    ack  : std_logic;
  end record;
  view master of bus_t is          -- 2019 mode view
    req, data : out;
    ack       : in;
  end view;
  alias slave is master'converse;
  type empty_t is record           -- 2019 empty record
  end record;
  function f(x : integer) return rv of integer;  -- 2019 return identifier
end package;

package body bus_pkg is
  function f(x : integer) return rv of integer is
  begin
    return 1 when x > 0 else 0;    -- 2019 conditional return
  end function;
end package body;

library ieee;
use ieee.std_logic_1164.all;
use work.bus_pkg.all;

entity counter is
  generic (
    W : natural := 8;              -- 2019 trailing semicolon
  );
  port (
    clk : in std_logic;
    b   : view master;             -- 2019 mode-view port
    q   : out std_logic_vector(W - 1 downto 0)
  );
end entity;

architecture rtl of counter is
  signal cnt : std_logic_vector(W - 1 downto 0);
begin
  process (clk)
  begin
    if rising_edge(clk) then
      blk : block                  -- 2019 sequential block
        variable v : integer := 0;
      begin
        v := v + 1;
      end block blk;
    end if;
  end process;
  q <= cnt;
end architecture;
)");
  EXPECT_TRUE(r.ok);
  EXPECT_EQ(r.syntaxErrors, 0);
  EXPECT_EQ(r.reportedSyntax, 0);
}

TEST(VhdlParseFileTest, PslWordsAreIdentifiers) {
  // Outside of a PSL construct every PSL word is an ordinary identifier,
  // and so are the four VHDL-2008 reserved for PSL.
  const ParseResult r = parseText(R"(
entity clock is
  port ( always, never, eventually : in bit;
         before, abort, within : in bit_vector(3 downto 0);
         cover, assume, restrict, fairness, strong : out bit );
end entity;
architecture default of clock is
  signal next_a, next_e, next_event, next_event_a, next_event_e : bit;
  signal sync_abort, async_abort, inherit, vprop, vmode : bit;
  signal assume_guarantee, restrict_guarantee : bit;
  signal property, sequence, vunit : bit;
  signal prev, stable, rose, fell, onehot, onehot0 : bit;
  constant inf : integer := 3;
  type t is (clock, before);
  function until_now (abort : bit) return bit is
    variable cover : bit := abort;
  begin
    return cover;
  end function;
begin
  cover <= always and never;
  assume <= before(0) when abort'length = 4 else within(inf);
  restrict <= until_now(abort => eventually);
  strong <= '1' when before = "0000" else '0';
  cover : process (always)
    variable default : character := '!';
  begin
    fairness <= next_a xor next_event;
    assert always = '1' report "always" severity note;
    assert default = '!' or default = '{' or default = '}';
  end process cover;
  assert never = '0' report "never";
  assert (always and never) = '0' severity warning;
  postponed assert always'event or never = '1';
  property <= sequence and vunit;
  vprop <= prev or stable or rose or fell or onehot or onehot0;
end architecture default;
)");
  EXPECT_TRUE(r.ok);
  EXPECT_EQ(r.syntaxErrors, 0);
}

TEST(VhdlParseFileTest, ParsesPsl) {
  // Declarations in the declarative and the statement part, every
  // directive, labelled or not, and the temporal and SERE operators.
  const ParseResult r = parseText(R"(
entity e is
  port ( clk, rst, req, ack, busy, a, b, c : in bit;
         d : in bit_vector(3 downto 0) );
  default clock is rising_edge(clk);
begin
  assert always (req -> next ack);
  cover {req; ack};
end entity;
architecture rtl of e is
  default clock is rising_edge(clk);
  sequence s_req is {req; busy[*2]};
  sequence s_par (boolean x; sequence y) is {x; y};
  property p_ack is always (req -> next ack);
  property p_par (boolean x, y) is always {x} |=> {y};
begin
  default Clock is clk'event and clk = '1';
  property p_late is never {req; ack; req};
  a01 : assert always (req -> next ack);
  a02 : assert always (req -> next[2] (ack)) abort rst;
  a03 : assert never {req; ack};
  a04 : assert always {req; busy[*1 to inf]} |=> {ack} @ falling_edge(clk);
  a05 : assume always req -> (busy until_ ack);
  a06 : assert always (req -> eventually! ack) sync_abort rst = '1'
        @rising_edge(clk);
  a07 : assert p_ack report "p_ack failed" severity error;
  a08 : assert always s_par(req, s_req) |-> stable(d) and prev(d, 2) = d;
  a09 : assert always (a -> next (b before a)) async_abort c;
  a10 : assert always (a -> next_e[3 to 5] (b));
  a11 : assert always ((a and d = x"4") -> next_event_a(c)[1 to 3](b));
  a12 : assert always (a -> next_event(b)(c)) and (b -> next_a![1 to 2] (c));
  a13 : assert always a <-> b;
  a14 : assert always (a -> (b until! c)) or (a -> (b before!_ c));
  a15 : assert always {a; b[->2 to 3]; c[=1]; {b : c} | {b && c}} |-> rose(a);
  a16 : assert (always a -> {b within {c; c}}!) @ rising_edge(clk);
  a17 : assert never (a = '1')[*3];
  a18 : assert always {a} |=> {not b[*]; b[+]; [*2]; {a} & {b}};
  c01 : cover {req; [*]; ack} report "covered";
  cover s_req;
  r01 : restrict {rst; not rst[+]}[*1];
  assume_guarantee always not (a and b);
  restrict_guarantee {rst};
  fairness req;
  strong fairness req, ack;
  blk : block
    property p_blk is always a;
  begin
    assume p_blk;
  end block;
  gen : for i in 0 to 3 generate
    g01 : assert always d(i) -> next not d(i);
  end generate;
  v01 : assert req = '1' report "plain" severity note;
end architecture;
)");
  EXPECT_TRUE(r.ok);
  EXPECT_EQ(r.syntaxErrors, 0);
}

TEST(VhdlParseFileTest, ParsesPslVerificationUnits) {
  const ParseResult r = parseText(R"(
library ieee;
use ieee.std_logic_1164.all;
vunit v0 {
  sequence s (boolean x) is {x; x};
}
vunit v1 (e(rtl)) {
  inherit v0;
  signal cnt : natural;
  default clock is rising_edge(clk);
  count : process (clk) begin
    if rising_edge(clk) then cnt <= cnt + 1; end if;
  end process;
  a1 : assert always cnt < 10 abort rst;
  assume always s(req) |=> ack;
}
vprop vp (e) {
  cover {req};
}
vmode vm {
  inherit v0, v1;
}
)");
  EXPECT_TRUE(r.ok);
  EXPECT_EQ(r.syntaxErrors, 0);
}

TEST(VhdlParseFileTest, PslSyntaxErrorsAreReported) {
  // A PSL operator is none of VHDL's: outside of a property it is an error.
  for (const char* stmt :
       {"b <= a -> a;", "p : process begin assert always a; end process;",
        "assert always (a -> );", "cover {a; };", "b <= {a};",
        "assert a until;"}) {
    const ParseResult r = parseText(StrCat(R"(
entity e is
  port ( a : in bit; b : out bit );
end entity;
architecture rtl of e is
begin
  )",
                                           stmt, R"(
end architecture;
)"));
    EXPECT_FALSE(r.ok) << stmt;
    EXPECT_GT(r.syntaxErrors, 0) << stmt;
  }
}

TEST(VhdlParseFileTest, ReportsSyntaxErrors) {
  const ParseResult r = parseText(R"(
entity e is
  port ( a : in bit );
end entity;
architecture rtl of e is
begin
  b <= a and ;
end architecture;
)");
  EXPECT_FALSE(r.ok);
  EXPECT_GT(r.syntaxErrors, 0);
  EXPECT_EQ(r.reportedSyntax, r.syntaxErrors);
}

}  // namespace SURELOG
