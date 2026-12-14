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

#include "Surelog/DesignCompile/VhdlUhdmBuilder.h"

#include <gtest/gtest.h>
#include <uhdm/UhdmListener.h>
#include <uhdm/uhdm.h>
#include <uhdm/vpi_user.h>

#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "Surelog/API/Surelog.h"
#include "Surelog/CommandLine/CommandLineParser.h"
#include "Surelog/Common/FileSystem.h"
#include "Surelog/Common/PlatformFileSystem.h"
#include "Surelog/ErrorReporting/Error.h"
#include "Surelog/ErrorReporting/ErrorContainer.h"
#include "Surelog/ErrorReporting/ErrorDefinition.h"
#include "Surelog/SourceCompile/SymbolTable.h"
#include "Surelog/Utils/StringUtils.h"

namespace SURELOG {

namespace fs = std::filesystem;
using namespace UHDM;  // NOLINT

namespace {

class TestFileSystem : public PlatformFileSystem {
 public:
  explicit TestFileSystem(const fs::path& wd) : PlatformFileSystem(wd) {
    FileSystem::setInstance(this);
  }
  // Where the precompiled libraries are looked for, instead of next to the
  // test program.
  void setPrecompiledDir(const fs::path& dir) { m_precompiledDir = dir; }
  PathId getPrecompiledDir(PathId programId,
                           SymbolTable* symbolTable) override {
    if (m_precompiledDir.empty())
      return PlatformFileSystem::getPrecompiledDir(programId, symbolTable);
    return toPathId(m_precompiledDir.string(), symbolTable);
  }

 private:
  fs::path m_precompiledDir;
};

// Compiles VHDL sources and keeps the compiler alive for the checks.
class VhdlDesign {
 public:
  explicit VhdlDesign(const std::vector<std::string_view>& sources)
      : VhdlDesign(named(sources)) {}

  struct Options {
    // A compiled library, installed as pkg/<library>/<library>.uhdm where
    // Surelog looks for precompiled libraries.
    std::string precompiledLibrary;
    fs::path precompiledUhdm;
    // Sources installed there too: pkg/<path> and its text
    // (std/reflection.vhdl).
    std::vector<std::pair<std::string, std::string>> precompiledSources;
    std::vector<std::string> args;
    // A directory an earlier design compiled into (-sepcomp, then -link):
    // used again, and left in place.
    fs::path dir;
  };

  // Sources with their file names: the extension picks the language.
  // `libraryMap` is written to lib.map and passed with -map: a source in a
  // subdirectory is then only written, the map is what loads it.  One
  // constructor: a second one makes VhdlDesign d({{...}}) ambiguous with
  // the (deleted) copy constructor under g++-9.
  explicit VhdlDesign(
      const std::vector<std::pair<std::string, std::string_view>>& sources,
      std::string_view libraryMap = {}, const Options& options = {}) {
    const fs::path dir = !options.dir.empty()
                             ? options.dir
                             : fs::path(testing::TempDir()) /
                                   StrCat(testing::UnitTest::GetInstance()
                                              ->current_test_info()
                                              ->name(),
                                          "-",
                                          std::chrono::steady_clock::now()
                                              .time_since_epoch()
                                              .count());
    fs::create_directories(dir);
    m_dir = dir;
    m_keepDir = !options.dir.empty();
    m_uhdm = dir / "out" / "slpp_all" / "surelog.uhdm";
    if (!options.precompiledLibrary.empty()) {
      const fs::path lib = dir / "pkg" / options.precompiledLibrary;
      fs::create_directories(lib);
      fs::copy_file(options.precompiledUhdm,
                    lib / (options.precompiledLibrary + ".uhdm"));
    }
    for (const auto& [path, text] : options.precompiledSources) {
      fs::create_directories((dir / "pkg" / path).parent_path());
      std::ofstream(dir / "pkg" / path) << text;
    }
    const bool installs = !options.precompiledLibrary.empty() ||
                          !options.precompiledSources.empty();
    m_fileSystem = std::make_unique<TestFileSystem>(dir);
    if (installs) m_fileSystem->setPrecompiledDir(dir / "pkg");
    m_symbols = std::make_unique<SymbolTable>();
    m_errors = std::make_unique<ErrorContainer>(m_symbols.get());
    m_clp =
        std::make_unique<CommandLineParser>(m_errors.get(), m_symbols.get());
    std::vector<std::string> args{
        "surelog",   "-parse", "-nobuiltin",          "-nocache",
        "-nostdout", "-o",     (dir / "out").string()};
    // The precompiled libraries of the build (bin/pkg) are not the test's:
    // only a library the test installs is looked for.
    if (!installs) args.push_back("-noprecompiledcache");
    for (const std::string& a : options.args) args.push_back(a);
    if (!libraryMap.empty()) {
      std::ofstream(dir / "lib.map") << libraryMap;
      args.push_back("-map");
      args.push_back((dir / "lib.map").string());
    }
    for (const auto& [name, text] : sources) {
      // An option among the sources: positional (--work=<lib>).
      if (name.rfind('-', 0) == 0) {
        args.push_back(name);
        continue;
      }
      const fs::path file = dir / name;
      fs::create_directories(file.parent_path());
      std::ofstream(file) << text;
      if (libraryMap.empty() || name.find('/') == std::string::npos)
        args.push_back(file.string());
    }
    std::vector<const char*> argv;
    argv.reserve(args.size());
    for (const std::string& a : args) argv.push_back(a.c_str());
    EXPECT_TRUE(m_clp->parseCommandLine(argv.size(), argv.data()));
    m_compiler = start_compiler(m_clp.get());
    if (m_compiler)
      m_design = UhdmDesignFromVpiHandle(get_uhdm_design(m_compiler));
  }
  // The directory of the design goes with it: one per design, thousands
  // per run, left in the temporary directory they fill otherwise.
  ~VhdlDesign() {
    shutdown_compiler(m_compiler);
    if (m_keepDir) return;
    std::error_code ec;
    fs::remove_all(m_dir, ec);
  }
  const fs::path& dir() const { return m_dir; }

  design* get() const { return m_design; }
  // The UHDM database the compilation wrote.
  const fs::path& uhdm() const { return m_uhdm; }
  uint32_t errors() const {
    ErrorContainer::Stats st = m_errors->getErrorStats();
    return st.nbError + st.nbFatal + st.nbSyntax;
  }
  // The reports of `type`, by the symbol each names.
  std::vector<std::string> reports(ErrorDefinition::ErrorType type) const {
    std::vector<std::string> out;
    for (const Error& e : m_errors->getErrors())
      if (e.getType() == type && !e.getLocations().empty())
        out.emplace_back(
            m_symbols->getSymbol(e.getLocations().front().m_object));
    return out;
  }

 private:
  static std::vector<std::pair<std::string, std::string_view>> named(
      const std::vector<std::string_view>& sources) {
    std::vector<std::pair<std::string, std::string_view>> v;
    for (size_t i = 0; i < sources.size(); i++)
      v.emplace_back(StrCat("f", i, ".vhd"), sources[i]);
    return v;
  }

  fs::path m_dir;
  bool m_keepDir = false;
  fs::path m_uhdm;
  std::unique_ptr<TestFileSystem> m_fileSystem;
  std::unique_ptr<SymbolTable> m_symbols;
  std::unique_ptr<ErrorContainer> m_errors;
  std::unique_ptr<CommandLineParser> m_clp;
  scompiler* m_compiler = nullptr;
  design* m_design = nullptr;
};

template <class T, class V>
T* findNamed(const V* vec, std::string_view name) {
  if (vec == nullptr) return nullptr;
  for (auto* o : *vec)
    if (o->VpiName() == name) return static_cast<T*>(o);
  return nullptr;
}

int64_t constValue(const any* e) {
  const constant* c = any_cast<const constant*>(e);
  if (c == nullptr) return -1;
  std::string_view v = c->VpiValue();
  return std::stoll(std::string(v.substr(v.find(':') + 1)));
}

constexpr std::string_view kCounter = R"(
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
entity counter is
  generic (WIDTH : natural := 8);
  port (clk, rst : in std_logic;
        q        : out std_logic_vector(WIDTH-1 downto 0));
end entity;
architecture rtl of counter is
  signal cnt : unsigned(WIDTH-1 downto 0);
begin
  process(clk, rst)
  begin
    if rst = '1' then
      cnt <= (others => '0');
    elsif rising_edge(clk) then
      cnt <= cnt + 1;
    end if;
  end process;
  q <= std_logic_vector(cnt);
end architecture;
)";

constexpr std::string_view kTop = R"(
library ieee;
use ieee.std_logic_1164.all;
entity top is
  port (clk, rst : in std_logic; o : out std_logic_vector(11 downto 0));
end entity;
architecture rtl of top is
begin
  g : for i in 0 to 2 generate
    u : entity work.counter generic map (WIDTH => 4)
        port map (clk => clk, rst => rst, q => o(4*i+3 downto 4*i));
  end generate;
end architecture;
)";

TEST(VhdlUhdmBuilder, Definitions) {
  VhdlDesign d(std::vector<std::string_view>{kCounter, kTop});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  module_inst* counter =
      findNamed<module_inst>(d.get()->AllModules(), "work@counter");
  ASSERT_NE(counter, nullptr);
  EXPECT_EQ(counter->VpiLanguage(), vpiVhdlLanguage);
  EXPECT_EQ(counter->VpiArchitectureName(), "rtl");
  ASSERT_NE(counter->Ports(), nullptr);
  ASSERT_EQ(counter->Ports()->size(), 3);
  EXPECT_EQ(counter->Ports()->at(0)->VpiDirection(), vpiInput);
  EXPECT_EQ(counter->Ports()->at(2)->VpiDirection(), vpiOutput);
  // The default generic sizes the definition.
  ASSERT_NE(counter->Param_assigns(), nullptr);
  EXPECT_EQ(constValue(counter->Param_assigns()->at(0)->Rhs()), 8);

  // process(clk, rst): an always waiting on the OR of its sensitivity list.
  ASSERT_NE(counter->Process(), nullptr);
  ASSERT_EQ(counter->Process()->size(), 1);
  const always* a = any_cast<const always*>(counter->Process()->at(0));
  ASSERT_NE(a, nullptr);
  const event_control* ec = any_cast<const event_control*>(a->Stmt());
  ASSERT_NE(ec, nullptr);
  const operation* sens = any_cast<const operation*>(ec->VpiCondition());
  ASSERT_NE(sens, nullptr);
  EXPECT_EQ(sens->VpiOpType(), vpiEventOrOp);
  EXPECT_EQ(sens->Operands()->size(), 2);

  // q <= std_logic_vector(cnt): a continuous assignment of a cast.
  ASSERT_NE(counter->Cont_assigns(), nullptr);
  const operation* cast =
      any_cast<const operation*>(counter->Cont_assigns()->at(0)->Rhs());
  ASSERT_NE(cast, nullptr);
  EXPECT_EQ(cast->VpiOpType(), vpiCastOp);

  // The top's definition refers to its instance.
  module_inst* top = findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(top, nullptr);
  ASSERT_NE(top->Gen_scope_arrays(), nullptr);
  EXPECT_EQ(top->Gen_scope_arrays()->size(), 3);
}

TEST(VhdlUhdmBuilder, Elaboration) {
  VhdlDesign d(std::vector<std::string_view>{kCounter, kTop});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  ASSERT_EQ(d.get()->TopModules()->size(), 1);  // counter is instantiated
  module_inst* top = d.get()->TopModules()->at(0);
  EXPECT_EQ(top->VpiName(), "work@top");
  EXPECT_TRUE(top->VpiTopModule());
  ASSERT_NE(top->Gen_scope_arrays(), nullptr);
  ASSERT_EQ(top->Gen_scope_arrays()->size(), 3);
  for (int64_t i = 0; i < 3; i++) {
    gen_scope_array* ga = top->Gen_scope_arrays()->at(i);
    EXPECT_EQ(ga->VpiName(), StrCat("g[", i, "]"));
    gen_scope* gs = ga->Gen_scopes()->at(0);
    // The generate parameter carries the iteration's value.
    EXPECT_EQ(constValue(gs->Param_assigns()->at(0)->Rhs()), i);
    ASSERT_NE(gs->Modules(), nullptr);
    module_inst* u = gs->Modules()->at(0);
    EXPECT_EQ(u->VpiName(), "u");
    EXPECT_EQ(u->VpiDefName(), "work@counter");
    EXPECT_EQ(u->VpiFullName(), StrCat("work@top.g[", i, "].u"));
    // The actual generic overrides the default and sizes the instance.
    param_assign* pa = u->Param_assigns()->at(0);
    EXPECT_TRUE(pa->VpiOverriden());
    EXPECT_EQ(constValue(pa->Rhs()), 4);
    port* q = findNamed<port>(u->Ports(), "q");
    ASSERT_NE(q, nullptr);
    const part_select* hc = any_cast<const part_select*>(q->High_conn());
    ASSERT_NE(hc, nullptr);
    EXPECT_EQ(constValue(hc->Left_range()), 4 * i + 3);
    EXPECT_EQ(constValue(hc->Right_range()), 4 * i);
    const ref_typespec* rt = q->Typespec();
    ASSERT_NE(rt, nullptr);
    const logic_typespec* lt =
        any_cast<const logic_typespec*>(rt->Actual_typespec());
    ASSERT_NE(lt, nullptr);
    ASSERT_NE(lt->Ranges(), nullptr);
    EXPECT_EQ(constValue(lt->Ranges()->at(0)->Left_expr()), 3);
  }
}

TEST(VhdlUhdmBuilder, PackagesAndStatements) {
  VhdlDesign d(std::vector<std::string_view>{R"(
library ieee;
use ieee.std_logic_1164.all;
package p is
  constant N : integer := 3;
  type state_t is (IDLE, RUN, DONE);
  function inc(x : integer) return integer;
end package;
package body p is
  function inc(x : integer) return integer is
  begin
    return x + 1;
  end function;
end package body;
)",
                                             R"(
library ieee;
use ieee.std_logic_1164.all;
use work.p.all;
entity fsm is
  port (clk : in std_logic; sel : in std_logic_vector(1 downto 0);
        y, z : out std_logic; count : out integer);
end entity;
architecture rtl of fsm is
  signal st : state_t;
begin
  y <= '1' when st = RUN else '0';
  with sel select z <= '0' when "00", '1' when others;
  count <= inc(N);
  process(all)
    variable v : integer;
  begin
    v := 0;
    for k in 0 to N - 1 loop
      v := v + k;
    end loop;
    case st is
      when IDLE => null;
      when others => null;
    end case;
  end process;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  package* p = findNamed<package>(d.get()->AllPackages(), "p");
  ASSERT_NE(p, nullptr);
  ASSERT_NE(p->Task_funcs(), nullptr);
  function* inc = findNamed<function>(p->Task_funcs(), "inc");
  ASSERT_NE(inc, nullptr);
  EXPECT_NE(inc->Stmt(), nullptr);  // the body completes the declaration

  module_inst* fsm = d.get()->TopModules()->at(0);
  ASSERT_NE(fsm->Cont_assigns(), nullptr);
  ASSERT_EQ(fsm->Cont_assigns()->size(), 2);
  // y <= '1' when c else '0': a conditional operator.
  const operation* cond =
      any_cast<const operation*>(fsm->Cont_assigns()->at(0)->Rhs());
  ASSERT_NE(cond, nullptr);
  EXPECT_EQ(cond->VpiOpType(), vpiConditionOp);
  const operation* eq = any_cast<const operation*>(cond->Operands()->at(0));
  ASSERT_NE(eq, nullptr);
  const ref_obj* run = any_cast<const ref_obj*>(eq->Operands()->at(1));
  ASSERT_NE(run, nullptr);
  EXPECT_NE(any_cast<const enum_const*>(run->Actual_group()), nullptr);
  // count <= inc(N): a call bound to the package function, N folded.
  const func_call* fc =
      any_cast<const func_call*>(fsm->Cont_assigns()->at(1)->Rhs());
  ASSERT_NE(fc, nullptr);
  EXPECT_EQ(fc->Function(), inc);

  // The selected assignment and the process(all) are always_comb processes.
  ASSERT_NE(fsm->Process(), nullptr);
  ASSERT_EQ(fsm->Process()->size(), 2);
  const always* sel = any_cast<const always*>(fsm->Process()->at(0));
  ASSERT_NE(sel, nullptr);
  EXPECT_EQ(sel->VpiAlwaysType(), vpiAlwaysComb);
  EXPECT_NE(any_cast<const case_stmt*>(sel->Stmt()), nullptr);
  const always* proc = any_cast<const always*>(fsm->Process()->at(1));
  ASSERT_NE(proc, nullptr);
  EXPECT_EQ(proc->VpiAlwaysType(), vpiAlwaysComb);
  const begin* b = any_cast<const begin*>(proc->Stmt());
  ASSERT_NE(b, nullptr);
  ASSERT_NE(b->Variables(), nullptr);
  EXPECT_EQ(b->Variables()->at(0)->VpiName(), "v");
  ASSERT_EQ(b->Stmts()->size(), 3);
  const for_stmt* loop = any_cast<const for_stmt*>(b->Stmts()->at(1));
  ASSERT_NE(loop, nullptr);
  ASSERT_NE(loop->Loop_range(), nullptr);
  const range* lr = any_cast<const range*>(loop->Loop_range());
  ASSERT_NE(lr, nullptr);
  EXPECT_EQ(constValue(lr->Right_expr()), 2);  // N - 1, folded
  const case_stmt* cs = any_cast<const case_stmt*>(b->Stmts()->at(2));
  ASSERT_NE(cs, nullptr);
  EXPECT_EQ(cs->Case_items()->size(), 2);
}

TEST(VhdlUhdmBuilder, MixedSvInstantiatesVhdl) {
  VhdlDesign d({{"vreg.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
entity vreg is
  generic (W : natural := 4);
  port (clk : in std_logic; d : in std_logic_vector(W - 1 downto 0);
        q : out std_logic_vector(W - 1 downto 0));
end entity;
architecture rtl of vreg is
begin
  process(clk) begin
    if rising_edge(clk) then q <= d; end if;
  end process;
end architecture;
)"},
                {"top.sv", R"(
module sv_top(input logic clk, input logic [7:0] d, output logic [7:0] q,
              input logic [3:0] d4, output logic [3:0] q4);
  vreg #(.W(8)) u_named (.clk(clk), .d(d), .q(q));
  vreg u_pos (clk, d4, q4);
endmodule
)"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  // Only the SystemVerilog top: the entity is bound, not a top of its own.
  ASSERT_NE(d.get()->TopModules(), nullptr);
  ASSERT_EQ(d.get()->TopModules()->size(), 1);
  module_inst* top = d.get()->TopModules()->at(0);
  EXPECT_EQ(top->VpiName(), "work@sv_top");
  ASSERT_NE(top->Modules(), nullptr);
  ASSERT_EQ(top->Modules()->size(), 2);
  const int64_t widths[] = {8, 4};
  for (size_t k = 0; k < 2; k++) {
    module_inst* u = top->Modules()->at(k);
    EXPECT_EQ(u->VpiLanguage(), vpiVhdlLanguage);
    EXPECT_EQ(u->VpiDefName(), "work@vreg");
    EXPECT_EQ(u->VpiParent(), top);
    EXPECT_EQ(constValue(u->Param_assigns()->at(0)->Rhs()), widths[k]);
    ASSERT_NE(u->Ports(), nullptr);
    ASSERT_EQ(u->Ports()->size(), 3);
    for (port* p : *u->Ports()) {
      // The SystemVerilog actual, connected to the VHDL port.
      const ref_obj* hc = any_cast<const ref_obj*>(p->High_conn());
      ASSERT_NE(hc, nullptr);
      const logic_net* actual = any_cast<const logic_net*>(hc->Actual_group());
      ASSERT_NE(actual, nullptr);
      EXPECT_NE(actual->VpiFullName().find("work@sv_top."), std::string::npos);
    }
    port* q = findNamed<port>(u->Ports(), "q");
    const logic_typespec* lt =
        any_cast<const logic_typespec*>(q->Typespec()->Actual_typespec());
    ASSERT_NE(lt, nullptr);
    EXPECT_EQ(constValue(lt->Ranges()->at(0)->Left_expr()), widths[k] - 1);
  }
  // The definition does not keep the positional instance as a UDP.
  for (const module_inst* m : *d.get()->AllModules()) {
    if (m->VpiDefName() != "work@sv_top" || !m->Primitives()) continue;
    for (const primitive* p : *m->Primitives())
      EXPECT_EQ(any_cast<const udp*>(p), nullptr) << p->VpiName();
  }
}

std::string lower(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = static_cast<char>(std::tolower((unsigned char)c));
  return out;
}

// The value a module instance gives one of its parameters.
const param_assign* findNamedLhs(const VectorOfparam_assign* pas,
                                 std::string_view name) {
  for (const param_assign* pa : *pas)
    if (pa->Lhs() && pa->Lhs()->VpiName() == name) return pa;
  return nullptr;
}

int64_t paramValue(const module_inst* m, std::string_view name) {
  if (m == nullptr || m->Param_assigns() == nullptr) return -1;
  for (const param_assign* pa : *m->Param_assigns())
    if (pa->Lhs() && pa->Lhs()->VpiName() == name) return constValue(pa->Rhs());
  return -1;
}

TEST(VhdlUhdmBuilder, MixedVhdlInstantiatesSv) {
  // SystemVerilog top -> VHDL entity -> SystemVerilog modules: by component
  // with named and positional generics computed from the entity's own
  // generic, in a for-generate by direct entity instantiation, and a module
  // with a generate of its own children.
  VhdlDesign d(std::vector<std::pair<std::string, std::string_view>>{
      {"sv_lib.sv", R"(// SystemVerilog modules instantiated from VHDL.
module sv_reg #(parameter int W = 4) (
  input  logic         clk,
  input  logic [W-1:0] d,
  output logic [W-1:0] q
);
  always_ff @(posedge clk) q <= d;
endmodule

// A module with a child: its whole subtree moves under the VHDL instance.
module sv_pipe #(parameter int W = 4, parameter int DEPTH = 2) (
  input  logic         clk,
  input  logic [W-1:0] d,
  output logic [W-1:0] q
);
  logic [W-1:0] s [DEPTH+1];
  assign s[0] = d;
  for (genvar i = 0; i < DEPTH; i++) begin : stage
    sv_reg #(.W(W)) r (.clk(clk), .d(s[i]), .q(s[i+1]));
  end
  assign q = s[DEPTH];
endmodule

module sv_inv (input logic a, output logic y);
  assign y = ~a;
endmodule
)"},
      {"vtop.vhd", R"(library ieee;
use ieee.std_logic_1164.all;

-- VHDL instantiating SystemVerilog: by component (named and positional
-- generics), in a for-generate, and by direct entity instantiation.
entity vtop is
  generic (N : natural := 3);
  port (clk : in std_logic;
        a   : in std_logic;
        d   : in std_logic_vector(2*N - 1 downto 0);
        q   : out std_logic_vector(2*N - 1 downto 0);
        p   : out std_logic_vector(2*N - 1 downto 0);
        y   : out std_logic_vector(1 downto 0));
end entity;

architecture rtl of vtop is
  component sv_reg is
    generic (W : integer);
    port (clk : in std_logic;
          d   : in std_logic_vector(W - 1 downto 0);
          q   : out std_logic_vector(W - 1 downto 0));
  end component;
  component SV_PIPE is
    generic (W : integer; DEPTH : integer);
    port (clk : in std_logic;
          d   : in std_logic_vector(W - 1 downto 0);
          q   : out std_logic_vector(W - 1 downto 0));
  end component;
begin
  u_reg : sv_reg generic map (W => 2*N) port map (clk => clk, d => d, q => q);
  u_pipe : SV_PIPE generic map (2*N, 3) port map (clk, d, p);
  g : for i in 0 to 1 generate
    u_inv : entity work.sv_inv port map (a, y(i));
  end generate;
end architecture;
)"},
      {"top.sv",
       R"(// The SystemVerilog top: sv_reg is also instantiated from here, with its own
// parameter value, next to the VHDL entity.
module top (input logic clk, input logic a, input logic [5:0] d,
            output logic [5:0] q, output logic [5:0] p, output logic [1:0] y,
            output logic [3:0] r);
  vtop u_vhdl (.clk(clk), .a(a), .d(d), .q(q), .p(p), .y(y));
  sv_reg u_sv (.clk(clk), .d(d[3:0]), .q(r));
endmodule
)"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  const std::string bind = StrCat("work@", VhdlUhdmBuilder::kSvBindModule);
  for (const VectorOfmodule_inst* v :
       {d.get()->TopModules(), d.get()->AllModules()})
    for (const module_inst* m : *v) EXPECT_NE(m->VpiDefName(), bind);
  EXPECT_EQ(d.get()->VpiName(), "work@top");

  ASSERT_EQ(d.get()->TopModules()->size(), 1);
  const module_inst* top = d.get()->TopModules()->at(0);
  const module_inst* vtop = findNamed<module_inst>(top->Modules(), "u_vhdl");
  ASSERT_NE(vtop, nullptr);
  EXPECT_EQ(vtop->VpiLanguage(), vpiVhdlLanguage);

  // Generics folded through the VHDL hierarchy: W => 2*N with N = 3.
  const module_inst* reg = findNamed<module_inst>(vtop->Modules(), "u_reg");
  ASSERT_NE(reg, nullptr);
  EXPECT_EQ(reg->VpiDefName(), "work@sv_reg");
  EXPECT_EQ(reg->VpiFullName(), "work@top.u_vhdl.u_reg");
  EXPECT_EQ(reg->VpiParent(), vtop);
  EXPECT_EQ(paramValue(reg, "W"), 6);
  ASSERT_NE(reg->Ports(), nullptr);
  for (const port* p : *reg->Ports()) {
    // Connected to the VHDL port of the same name.
    const ref_obj* hc = any_cast<const ref_obj*>(p->High_conn());
    ASSERT_NE(hc, nullptr) << p->VpiName();
    EXPECT_EQ(lower(hc->VpiName()), lower(p->VpiName()));
  }

  // Positional generics, and the module's own generate, renamed.
  const module_inst* pipe = findNamed<module_inst>(vtop->Modules(), "u_pipe");
  ASSERT_NE(pipe, nullptr);
  EXPECT_EQ(paramValue(pipe, "W"), 6);
  EXPECT_EQ(paramValue(pipe, "DEPTH"), 3);
  ASSERT_NE(pipe->Gen_scope_arrays(), nullptr);
  ASSERT_EQ(pipe->Gen_scope_arrays()->size(), 3);
  const gen_scope* stage = pipe->Gen_scope_arrays()->at(2)->Gen_scopes()->at(0);
  ASSERT_NE(stage->Modules(), nullptr);
  const module_inst* r = stage->Modules()->at(0);
  EXPECT_EQ(r->VpiFullName(), "work@top.u_vhdl.u_pipe.stage[2].r");
  EXPECT_EQ(paramValue(r, "W"), 6);

  // Direct entity instantiation in a for-generate, ports by position.
  ASSERT_NE(vtop->Gen_scope_arrays(), nullptr);
  for (const gen_scope_array* ga : *vtop->Gen_scope_arrays()) {
    const gen_scope* gs = ga->Gen_scopes()->at(0);
    ASSERT_NE(gs->Modules(), nullptr) << ga->VpiName();
    const module_inst* inv = gs->Modules()->at(0);
    EXPECT_EQ(inv->VpiDefName(), "work@sv_inv");
    EXPECT_EQ(inv->VpiFullName(), StrCat(gs->VpiFullName(), ".u_inv"));
    const port* a = findNamed<port>(inv->Ports(), "a");
    ASSERT_NE(a, nullptr);
    ASSERT_NE(a->High_conn(), nullptr);
    EXPECT_EQ(a->High_conn()->VpiName(), "a");
  }

  // The same module instantiated from SystemVerilog keeps its own value.
  const module_inst* sv = findNamed<module_inst>(top->Modules(), "u_sv");
  ASSERT_NE(sv, nullptr);
  EXPECT_EQ(paramValue(sv, "W"), 4);
}

TEST(VhdlUhdmBuilder, SvPositionalOverrideOfVhdlGenerics) {
  // A SystemVerilog instance of a VHDL entity with a POSITIONAL parameter
  // list: the values go to the entity's generics in declaration order, as
  // the named form gives them by name, and a defparam still overrides them.
  // They were dropped: the entity has no SystemVerilog definition to take
  // the order from.
  VhdlDesign d(
      std::vector<std::pair<std::string, std::string_view>>{{"core.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
entity core is
  generic (W : natural := 3; K : natural := 1);
  port (a : in std_logic_vector(W - 1 downto 0);
        y : out std_logic_vector(W - 1 downto 0));
end entity;
architecture rtl of core is
begin
  y <= a;
end architecture;
)"},
                                                            {"top.sv", R"(
module top (input logic [4:0] a, output logic [3:0] y1, y2, y3, y5,
            output logic [4:0] y4);
  core #(.W(4))     u1 (.a(a[3:0]), .y(y1));
  core #(4, 2)      u2 (a[3:0], y2);
  core #(4)         u3 (a[3:0], y3);
  core #(4)         u4 (a, y4);
  defparam u4.W = 5;  // a defparam beats a positional value
  core #(4, 2)      u5 (a[3:0], y5);
  defparam u5.K = 7;
endmodule
)"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  ASSERT_EQ(d.get()->TopModules()->size(), 1);
  const module_inst* top = d.get()->TopModules()->at(0);
  auto param = [&](std::string_view inst, std::string_view name) {
    const module_inst* m = findNamed<module_inst>(top->Modules(), inst);
    if (m == nullptr || m->Param_assigns() == nullptr) return int64_t{-1};
    for (const param_assign* pa : *m->Param_assigns())
      if (pa->Lhs() && lower(pa->Lhs()->VpiName()) == name)
        return constValue(pa->Rhs());
    return int64_t{-1};
  };
  EXPECT_EQ(param("u1", "w"), 4);
  EXPECT_EQ(param("u1", "k"), 1);
  EXPECT_EQ(param("u2", "w"), 4);
  EXPECT_EQ(param("u2", "k"), 2);
  EXPECT_EQ(param("u3", "w"), 4);
  EXPECT_EQ(param("u3", "k"), 1);
  EXPECT_EQ(param("u4", "w"), 5);
  EXPECT_EQ(param("u4", "k"), 1);
  EXPECT_EQ(param("u5", "w"), 4);
  EXPECT_EQ(param("u5", "k"), 7);
}

TEST(VhdlUhdmBuilder, ComponentDefaultsGiveSvModuleParameters) {
  // A component bound to a SystemVerilog module by default binding: a
  // generic the instance leaves unassociated has the component's default
  // (LRM 6.5.6.2, 7.3.3), an explicit actual beats it, and a generic with no
  // default in the component leaves the module's own.  Also through a
  // configuration's map that reads the component's generic left at its
  // default.
  VhdlDesign d(
      std::vector<std::pair<std::string, std::string_view>>{{"core.sv", R"(
module add_sv #(parameter int W = 4, parameter int K = 1)
               (input logic [W-1:0] a, output logic [W-1:0] y);
  assign y = a + W'(K);
endmodule
module bnd_sv #(parameter int W = 4) (input logic [7:0] a,
                                      output logic [7:0] y);
  assign y = a + 8'(W);
endmodule
)"},
                                                            {"top.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
entity top is
  port (a : in std_logic_vector(6 downto 0);
        y1, y2 : out std_logic_vector(6 downto 0);
        y3 : out std_logic_vector(4 downto 0);
        b : in std_logic_vector(7 downto 0);
        y4 : out std_logic_vector(7 downto 0));
end entity;
architecture rtl of top is
  component add_sv is
    generic (W : integer := 7; K : integer);
    port (a : in std_logic_vector(W - 1 downto 0);
          y : out std_logic_vector(W - 1 downto 0));
  end component;
  component leaf_c is
    generic (n : integer := 9);
    port (a : in std_logic_vector(7 downto 0);
          y : out std_logic_vector(7 downto 0));
  end component;
  for u4 : leaf_c use entity work.bnd_sv generic map (W => n);
begin
  u1 : add_sv port map (a => a, y => y1);
  u2 : add_sv generic map (K => 3) port map (a => a, y => y2);
  u3 : add_sv generic map (W => 5) port map (a => a(4 downto 0), y => y3);
  u4 : leaf_c port map (a => b, y => y4);
end architecture;
)"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  const module_inst* top = nullptr;
  for (const module_inst* m : *d.get()->TopModules())
    if (m->VpiName() == "work@top") top = m;
  ASSERT_NE(top, nullptr);
  auto param = [&](std::string_view inst, std::string_view name) {
    return paramValue(findNamed<module_inst>(top->Modules(), inst), name);
  };
  EXPECT_EQ(param("u1", "W"), 7);  // the component's default
  EXPECT_EQ(param("u1", "K"), 1);  // no default there: the module's own
  EXPECT_EQ(param("u2", "W"), 7);
  EXPECT_EQ(param("u2", "K"), 3);
  EXPECT_EQ(param("u3", "W"), 5);  // the actual beats the default
  EXPECT_EQ(param("u4", "W"), 9);  // the binding reads the default
}

TEST(VhdlUhdmBuilder, MixedVhdlInstantiatesUdp) {
  // A Verilog UDP instantiated from VHDL: by component with positional
  // ports, and by direct entity instantiation with named ports out of order.
  VhdlDesign d(
      std::vector<std::pair<std::string, std::string_view>>{{"mux.v", R"(
primitive mux2 (y, s, a, b);
  output y;
  input s, a, b;
  table
    0 0 ? : 0;
    0 1 ? : 1;
    1 ? 0 : 0;
    1 ? 1 : 1;
  endtable
endprimitive
)"},
                                                            {"top.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
entity top is
  port (s, a, b : in std_logic; y1, y2 : out std_logic);
end entity;
architecture rtl of top is
  component mux2 is
    port (y : out std_logic; s, a, b : in std_logic);
  end component;
begin
  u1 : mux2 port map (y1, s, a, b);
  u2 : entity work.mux2 port map (b => b, a => a, y => y2, s => s);
end architecture;
)"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  ASSERT_EQ(d.get()->TopModules()->size(), 1);
  const module_inst* top = d.get()->TopModules()->at(0);
  EXPECT_EQ(top->VpiFullName(), "work@top");
  for (const VectorOfmodule_inst* v :
       {d.get()->TopModules(), d.get()->AllModules()})
    for (const module_inst* m : *v)
      EXPECT_NE(m->VpiDefName(),
                StrCat("work@", VhdlUhdmBuilder::kSvBindModule));
  ASSERT_NE(top->Primitives(), nullptr);
  ASSERT_EQ(top->Primitives()->size(), 2);
  for (const primitive* p : *top->Primitives()) {
    ASSERT_EQ(p->UhdmType(), uhdmudp);
    EXPECT_EQ(p->VpiDefName(), "work@mux2");
    EXPECT_EQ(p->VpiFullName(), StrCat("work@top.", p->VpiName()));
    EXPECT_EQ(p->VpiParent(), top);
    ASSERT_NE(p->Prim_terms(), nullptr);
    ASSERT_EQ(p->Prim_terms()->size(), 4);
    const std::string out = p->VpiName() == "u1" ? "y1" : "y2";
    const std::vector<std::string> want{out, "s", "a", "b"};
    for (int32_t i = 0; i < 4; ++i) {
      const prim_term* pt = p->Prim_terms()->at(i);
      EXPECT_EQ(pt->VpiTermIndex(), i);
      EXPECT_EQ(pt->VpiDirection(), i == 0 ? vpiOutput : vpiInput);
      ASSERT_NE(pt->Expr(), nullptr);
      EXPECT_EQ(lower(pt->Expr()->VpiName()), want[i]);
    }
  }
}

TEST(VhdlUhdmBuilder, ConfigurationGivesSvModuleParameters) {
  // A configuration binds component instances to a SystemVerilog module
  // with a generic map of its own (LRM 7.3.2.2): a literal, an actual that
  // reads the component's generic, and, through a nested block
  // configuration, an instance one level down.  The binding's map alone
  // gives the module's parameters.
  VhdlDesign d(
      std::vector<std::pair<std::string, std::string_view>>{{"leaf.sv", R"(
module lf_sv #(parameter int W = 4) (input logic [7:0] a,
                                     output logic [7:0] y);
  assign y = a + 8'(W);
endmodule
)"},
                                                            {"top.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
entity cmid is
  port (a : in std_logic_vector(7 downto 0);
        y : out std_logic_vector(7 downto 0));
end entity;
architecture rtl of cmid is
  component leaf_c is
    port (a : in std_logic_vector(7 downto 0);
          y : out std_logic_vector(7 downto 0));
  end component;
begin
  u_s : leaf_c port map (a => a, y => y);
end architecture;

library ieee;
use ieee.std_logic_1164.all;
entity top is
  port (a : in std_logic_vector(7 downto 0);
        y1, y2, y3 : out std_logic_vector(7 downto 0));
end entity;
architecture rtl of top is
  component leaf_c is
    port (a : in std_logic_vector(7 downto 0);
          y : out std_logic_vector(7 downto 0));
  end component;
  component leaf_g is
    generic (n : integer := 2);
    port (a : in std_logic_vector(7 downto 0);
          y : out std_logic_vector(7 downto 0));
  end component;
  component mid_c is
    port (a : in std_logic_vector(7 downto 0);
          y : out std_logic_vector(7 downto 0));
  end component;
begin
  u_s : leaf_c port map (a => a, y => y1);
  u_g : leaf_g generic map (n => 3) port map (a => a, y => y2);
  u_m : mid_c port map (a => a, y => y3);
end architecture;

configuration top_cfg of top is
  for rtl
    for u_s : leaf_c
      use entity work.lf_sv generic map (W => 6);
    end for;
    for u_g : leaf_g
      use entity work.lf_sv generic map (W => n + 0);
    end for;
    for u_m : mid_c
      use entity work.cmid;
      for rtl
        for u_s : leaf_c
          use entity work.lf_sv generic map (W => 7);
        end for;
      end for;
    end for;
  end for;
end configuration;
)"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = nullptr;
  for (const module_inst* m : *d.get()->TopModules())
    if (m->VpiName() == "work@top") top = m;
  ASSERT_NE(top, nullptr);
  const module_inst* s = findNamed<module_inst>(top->Modules(), "u_s");
  ASSERT_NE(s, nullptr);
  EXPECT_EQ(s->VpiDefName(), "work@lf_sv");
  EXPECT_EQ(paramValue(s, "W"), 6);
  const module_inst* g = findNamed<module_inst>(top->Modules(), "u_g");
  ASSERT_NE(g, nullptr);
  EXPECT_EQ(g->VpiDefName(), "work@lf_sv");
  EXPECT_EQ(paramValue(g, "W"), 3);
  const module_inst* m = findNamed<module_inst>(top->Modules(), "u_m");
  ASSERT_NE(m, nullptr);
  const module_inst* ms = findNamed<module_inst>(m->Modules(), "u_s");
  ASSERT_NE(ms, nullptr);
  EXPECT_EQ(ms->VpiDefName(), "work@lf_sv");
  EXPECT_EQ(ms->VpiFullName(), "work@top.u_m.u_s");
  EXPECT_EQ(paramValue(ms, "W"), 7);
}

TEST(VhdlUhdmBuilder, IndividualAssociationOfSvPorts) {
  // Ports of a SystemVerilog module associated piece by piece (LRM 6.5.7.1)
  // from VHDL, by component and by direct entity instantiation: each port
  // is connected to the concatenation of its pieces' actuals, in the order
  // of the port's own range -- descending, ascending, or bit by bit.
  VhdlDesign d(
      std::vector<std::pair<std::string, std::string_view>>{{"core.sv", R"(
module mul_sv (input logic [15:0] d, output logic [15:0] y);
  assign y = d[15:8] * d[7:0];
endmodule
module asc_sv (input logic [0:3] d, output logic [0:3] y);
  assign y = ~d;
endmodule
)"},
                                                            {"top.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
entity top is
  port (d : in std_logic_vector(15 downto 0);
        y : out std_logic_vector(15 downto 0);
        e : in std_logic_vector(3 downto 0);
        z : out std_logic_vector(3 downto 0));
end entity;
architecture rtl of top is
  component mul_sv is
    port (d : in std_logic_vector(15 downto 0);
          y : out std_logic_vector(15 downto 0));
  end component;
  signal hi, lo, yh, yl : std_logic_vector(7 downto 0);
begin
  hi <= d(15 downto 8);
  lo <= d(7 downto 0);
  u : mul_sv port map (d(7 downto 0) => lo, d(15 downto 8) => hi,
                       y(15 downto 8) => yh, y(7 downto 0) => yl);
  y <= yh & yl;
  v : entity work.asc_sv port map (d(2 to 3) => e(1 downto 0),
                                   d(0) => e(3), d(1) => e(2),
                                   y(0 to 1) => z(3 downto 2),
                                   y(2 to 3) => z(1 downto 0));
end architecture;
)"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = nullptr;
  for (const module_inst* m : *d.get()->TopModules())
    if (m->VpiName() == "work@top") top = m;
  ASSERT_NE(top, nullptr);
  // The operands of the concatenation a port is connected to, as text.
  auto pieces = [](const module_inst* m, std::string_view name) {
    std::vector<std::string> out;
    const port* p = findNamed<port>(m->Ports(), name);
    if (p == nullptr) return out;
    const operation* op = any_cast<const operation*>(p->High_conn());
    if (op == nullptr || op->VpiOpType() != vpiConcatOp || !op->Operands())
      return out;
    for (const any* x : *op->Operands()) {
      std::string t(x->VpiName());
      if (const bit_select* bs = any_cast<const bit_select*>(x)) {
        int64_t i = 0;
        if (const constant* k = any_cast<const constant*>(bs->VpiIndex()))
          i = std::stoll(
              std::string(k->VpiValue().substr(k->VpiValue().find(':') + 1)));
        t += StrCat("(", i, ")");
      } else if (any_cast<const part_select*>(x)) {
        t += "()";
      }
      out.push_back(t);
    }
    return out;
  };
  const module_inst* u = findNamed<module_inst>(top->Modules(), "u");
  ASSERT_NE(u, nullptr);
  EXPECT_EQ(u->VpiDefName(), "work@mul_sv");
  EXPECT_EQ(pieces(u, "d"), (std::vector<std::string>{"hi", "lo"}));
  EXPECT_EQ(pieces(u, "y"), (std::vector<std::string>{"yh", "yl"}));
  const module_inst* v = findNamed<module_inst>(top->Modules(), "v");
  ASSERT_NE(v, nullptr);
  EXPECT_EQ(v->VpiDefName(), "work@asc_sv");
  EXPECT_EQ(pieces(v, "d"), (std::vector<std::string>{"e(3)", "e(2)", "e()"}));
  EXPECT_EQ(pieces(v, "y"), (std::vector<std::string>{"z()", "z()"}));
}

TEST(VhdlUhdmBuilder, IndividualAssociationOfSvInterfacePort) {
  // The interface port of a SystemVerilog module associated member by
  // member from VHDL (`m.op => op`, the members of an interface being the
  // elements of a record): the architecture gets an instance of the
  // interface, connected to the port, and an assignment per member, from
  // the actual to a member the module reads and to the actual from one it
  // writes.
  VhdlDesign d(
      std::vector<std::pair<std::string, std::string_view>>{{"core.sv", R"(
interface alu_if;
  logic [1:0] op;
  logic [7:0] a, b, y;
endinterface
module alu_ifc (alu_if m);
  always_comb
    case (m.op)
      2'd0: m.y = m.a + m.b;
      default: m.y = m.a ^ m.b;
    endcase
endmodule
)"},
                                                            {"top.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
entity top is
  port (op   : in  std_logic_vector(1 downto 0);
        a, b : in  std_logic_vector(7 downto 0);
        y    : out std_logic_vector(7 downto 0));
end entity;
architecture rtl of top is
begin
  u : entity work.alu_ifc
    port map (m.op => op, m.a => a, m.b => b, m.y => y);
end architecture;
)"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  // Each view: the assignments, as "<lhs> <- <rhs>".
  auto assigns = [](const module_inst* m) {
    std::set<std::string> out;
    if (m->Cont_assigns())
      for (const cont_assign* ca : *m->Cont_assigns())
        out.insert(StrCat(ca->Lhs()->VpiName(), " <- ", ca->Rhs()->VpiName()));
    return out;
  };
  const std::set<std::string> want{"u__m.op <- op", "u__m.a <- a",
                                   "u__m.b <- b", "y <- u__m.y"};
  const module_inst* top = nullptr;
  for (const module_inst* m : *d.get()->TopModules())
    if (m->VpiName() == "work@top") top = m;
  ASSERT_NE(top, nullptr);
  EXPECT_EQ(assigns(top), want);
  ASSERT_NE(top->Interfaces(), nullptr);
  ASSERT_EQ(top->Interfaces()->size(), 1);
  const interface_inst* inst = top->Interfaces()->at(0);
  EXPECT_EQ(inst->VpiName(), "u__m");
  EXPECT_EQ(inst->VpiFullName(), "work@top.u__m");
  EXPECT_EQ(inst->VpiDefName(), "work@alu_if");
  ASSERT_NE(inst->Variables(), nullptr);
  EXPECT_EQ(inst->Variables()->size(), 4);
  const module_inst* u = findNamed<module_inst>(top->Modules(), "u");
  ASSERT_NE(u, nullptr);
  const port* m = findNamed<port>(u->Ports(), "m");
  ASSERT_NE(m, nullptr);
  const ref_obj* hc = any_cast<const ref_obj*>(m->High_conn());
  ASSERT_NE(hc, nullptr);
  EXPECT_EQ(hc->Actual_group(), inst);
  // The members' references are bound to the instance's members.
  for (const cont_assign* ca : *top->Cont_assigns())
    for (const expr* x : {ca->Lhs(), ca->Rhs()})
      if (const hier_path* hp = any_cast<const hier_path*>(x)) {
        ASSERT_EQ(hp->Path_elems()->size(), 2);
        const ref_obj* tail = any_cast<const ref_obj*>(hp->Path_elems()->at(1));
        ASSERT_NE(tail, nullptr);
        ASSERT_NE(tail->Actual_group(), nullptr);
        EXPECT_EQ(tail->Actual_group()->VpiParent(), inst);
      }

  // The definition: the same assignments, and the reference to the
  // instance, by name.
  const module_inst* def = nullptr;
  for (const module_inst* x : *d.get()->AllModules())
    if (x->VpiDefName() == "work@top") def = x;
  ASSERT_NE(def, nullptr);
  EXPECT_EQ(assigns(def), want);
  ASSERT_NE(def->Ref_modules(), nullptr);
  const ref_module* rm = def->Ref_modules()->at(0);
  const port* dm = findNamed<port>(rm->Ports(), "m");
  ASSERT_NE(dm, nullptr);
  ASSERT_NE(dm->High_conn(), nullptr);
  EXPECT_EQ(dm->High_conn()->VpiName(), "u__m");
}

TEST(VhdlUhdmBuilder, SvPackageUsedFromVhdl) {
  // A SystemVerilog package named by a VHDL use clause (Questa's
  // -mixedsvvh): its parameters are VHDL constants of their values, sizing
  // the entity's ports and read in its declarations.  Before, the use
  // clause was ignored and the names were left unresolved, unreported.
  VhdlDesign d(
      std::vector<std::pair<std::string, std::string_view>>{{"pkg.sv", R"(
package sv_cfg_pkg;
  localparam int DW  = 6;
  localparam int KEY = 37;
endpackage
)"},
                                                            {"top.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
use work.sv_cfg_pkg.all;
entity top is
  port (a : in  std_logic_vector(DW - 1 downto 0);
        y : out std_logic_vector(DW - 1 downto 0));
end entity;
architecture rtl of top is
  constant K2 : integer := work.sv_cfg_pkg.KEY + 1;
begin
  y <= a;
end architecture;
)"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  const module_inst* top = nullptr;
  for (const module_inst* m : *d.get()->TopModules())
    if (m->VpiName() == "work@top") top = m;
  ASSERT_NE(top, nullptr);
  EXPECT_EQ(paramValue(top, "k2"), 38);
  const logic_net* a = findNamed<logic_net>(top->Nets(), "a");
  ASSERT_NE(a, nullptr);
  ASSERT_NE(a->Typespec(), nullptr);
  const logic_typespec* ts =
      any_cast<const logic_typespec*>(a->Typespec()->Actual_typespec());
  ASSERT_NE(ts, nullptr);
  ASSERT_NE(ts->Ranges(), nullptr);
  EXPECT_EQ(constValue(ts->Ranges()->at(0)->Left_expr()), 5);
}

TEST(VhdlUhdmBuilder, MixedGenericsRelayedFromSv) {
  // SystemVerilog gives a VHDL entity its generics, which the entity relays
  // to the SystemVerilog modules it instantiates: an integer from an
  // expression over a localparam, and a string.  Elaborated alone, the VHDL
  // design would request the leaves with the generic defaults.
  VhdlDesign d(
      std::vector<std::pair<std::string, std::string_view>>{{"leaf.sv", R"(
module add_sv #(parameter int W = 4)
               (input logic [W-1:0] a, b, output logic [W-1:0] s);
  assign s = a + b;
endmodule
module op_sv #(parameter string OP = "ADD")
              (input logic [7:0] a, b, output logic [7:0] y);
  if (OP == "SUB") begin : g_sub
    assign y = a - b;
  end else begin : g_add
    assign y = a + b;
  end
endmodule
)"},
                                                            {"vmid.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
entity vmid is
  generic (N : natural := 2; MODE : string := "ADD");
  port (a, b : in std_logic_vector(N downto 0);
        s : out std_logic_vector(N downto 0);
        c, d : in std_logic_vector(7 downto 0);
        y : out std_logic_vector(7 downto 0));
end entity;
architecture rtl of vmid is
  component add_sv is
    generic (W : integer := 4);
    port (a, b : in std_logic_vector(W - 1 downto 0);
          s : out std_logic_vector(W - 1 downto 0));
  end component;
  component op_sv is
    generic (OP : string := "ADD");
    port (a, b : in std_logic_vector(7 downto 0);
          y : out std_logic_vector(7 downto 0));
  end component;
begin
  u_add : add_sv generic map (W => N + 1) port map (a => a, b => b, s => s);
  u_op : op_sv generic map (OP => MODE) port map (a => c, b => d, y => y);
end architecture;
)"},
                                                            {"top.sv", R"(
module top (input logic [6:0] a, b, output logic [6:0] s,
            input logic [7:0] c, d, output logic [7:0] y);
  localparam int P = 3;
  vmid #(.N(2 * P), .MODE("SUB")) u_v (.*);
endmodule
)"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  ASSERT_EQ(d.get()->TopModules()->size(), 1);
  const module_inst* top = d.get()->TopModules()->at(0);
  const module_inst* v = findNamed<module_inst>(top->Modules(), "u_v");
  ASSERT_NE(v, nullptr);
  EXPECT_EQ(paramValue(v, "n"), 6);
  const module_inst* add = findNamed<module_inst>(v->Modules(), "u_add");
  ASSERT_NE(add, nullptr);
  EXPECT_EQ(add->VpiDefName(), "work@add_sv");
  EXPECT_EQ(paramValue(add, "W"), 7);
  const module_inst* op = findNamed<module_inst>(v->Modules(), "u_op");
  ASSERT_NE(op, nullptr);
  EXPECT_EQ(op->VpiDefName(), "work@op_sv");
  ASSERT_NE(op->Gen_scope_arrays(), nullptr);
  ASSERT_EQ(op->Gen_scope_arrays()->size(), 1);
  EXPECT_EQ(op->Gen_scope_arrays()->at(0)->VpiName(), "g_sub");
}

TEST(VhdlUhdmBuilder, MixedDefparamThroughVhdl) {
  // SystemVerilog defparams that name an object at or below a VHDL
  // instance: the parameter of an SV module under a VHDL level (in a
  // for-generate iteration too, spelled g[2]), next to an instance of the
  // same module SystemVerilog makes itself, and the generic of a VHDL
  // entity, directly and one SystemVerilog level down.
  VhdlDesign d(
      std::vector<std::pair<std::string, std::string_view>>{{"leaf.sv", R"(
module lf_sv #(parameter int W = 4) (input logic [7:0] a,
                                     output logic [7:0] y);
  assign y = a + 8'(W);
endmodule
)"},
                                                            {"vmid.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
entity vmid is
  port (a : in std_logic_vector(7 downto 0);
        y : out std_logic_vector(7 downto 0);
        b : in std_logic_vector(15 downto 0);
        z : out std_logic_vector(15 downto 0));
end entity;
architecture rtl of vmid is
  component lf_sv is
    port (a : in std_logic_vector(7 downto 0);
          y : out std_logic_vector(7 downto 0));
  end component;
begin
  u_s : lf_sv port map (a => a, y => y);
  g : for i in 0 to 1 generate
    u_g : lf_sv port map (a => b(8*i + 7 downto 8*i),
                          y => z(8*i + 7 downto 8*i));
  end generate;
end architecture;
)"},
                                                            {"kmul.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
entity kmul is
  generic (K : natural := 1);
  port (a : in std_logic_vector(7 downto 0);
        y : out std_logic_vector(7 downto 0));
end entity;
architecture rtl of kmul is
begin
  y <= a when K = 1 else not a;
end architecture;
)"},
                                                            {"top.sv", R"(
module kmid (input logic [7:0] a, output logic [7:0] y);
  kmul u_k (.a(a), .y(y));
endmodule
module top (input logic [7:0] a, output logic [7:0] y, w, k1, k2,
            input logic [15:0] b, output logic [15:0] z);
  lf_sv u_s (.a(a), .y(w));
  vmid u_v (.a(a), .y(y), .b(b), .z(z));
  kmul u_k (.a(a), .y(k1));
  kmid u_m (.a(a), .y(k2));
  defparam u_v.u_s.W = 6;
  defparam u_v.g[1].u_g.W = 9;
  defparam u_k.K = 5;
  defparam u_m.u_k.K = 3;
endmodule
)"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  EXPECT_TRUE(d.reports(ErrorDefinition::ELAB_UNMATCHED_DEFPARAM).empty());
  ASSERT_EQ(d.get()->TopModules()->size(), 1);
  const module_inst* top = d.get()->TopModules()->at(0);
  EXPECT_EQ(paramValue(findNamed<module_inst>(top->Modules(), "u_s"), "W"), 4);
  const module_inst* v = findNamed<module_inst>(top->Modules(), "u_v");
  ASSERT_NE(v, nullptr);
  EXPECT_EQ(paramValue(findNamed<module_inst>(v->Modules(), "u_s"), "W"), 6);
  ASSERT_NE(v->Gen_scope_arrays(), nullptr);
  ASSERT_EQ(v->Gen_scope_arrays()->size(), 2);
  for (int i = 0; i < 2; i++) {
    const gen_scope* gs = v->Gen_scope_arrays()->at(i)->Gen_scopes()->at(0);
    ASSERT_NE(gs->Modules(), nullptr);
    EXPECT_EQ(paramValue(gs->Modules()->at(0), "W"), i == 1 ? 9 : 4)
        << gs->VpiFullName();
  }
  EXPECT_EQ(paramValue(findNamed<module_inst>(top->Modules(), "u_k"), "k"), 5);
  const module_inst* m = findNamed<module_inst>(top->Modules(), "u_m");
  ASSERT_NE(m, nullptr);
  EXPECT_EQ(paramValue(findNamed<module_inst>(m->Modules(), "u_k"), "k"), 3);
}

TEST(VhdlUhdmBuilder, MixedDefparamNamingNothingInVhdl) {
  // A defparam into a VHDL instance that names no parameter there.
  VhdlDesign d(
      std::vector<std::pair<std::string, std::string_view>>{{"kmul.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
entity kmul is
  generic (K : natural := 1);
  port (a : in std_logic_vector(7 downto 0);
        y : out std_logic_vector(7 downto 0));
end entity;
architecture rtl of kmul is
begin
  y <= a when K = 1 else not a;
end architecture;
)"},
                                                            {"top.sv", R"(
module top (input logic [7:0] a, output logic [7:0] y);
  kmul u_k (.a(a), .y(y));
  defparam u_k.J = 5;
endmodule
)"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  EXPECT_EQ(d.reports(ErrorDefinition::ELAB_UNMATCHED_DEFPARAM),
            std::vector<std::string>{"work@top.u_k.J"});
}

TEST(VhdlUhdmBuilder, MixedBindOntoVhdl) {
  // A SystemVerilog bind onto a VHDL entity: the checker is added to every
  // instance of the entity, at any depth, with its parameter value and its
  // ports connected in the entity's scope -- to a port, to an internal
  // signal, and by .*.
  VhdlDesign d(
      std::vector<std::pair<std::string, std::string_view>>{{"vleaf.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
entity vleaf is
  port (a : in std_logic_vector(7 downto 0);
        y : out std_logic_vector(7 downto 0));
end entity;
architecture rtl of vleaf is
  signal t : std_logic_vector(7 downto 0);
begin
  t <= not a;
  y <= t;
end architecture;
)"},
                                                            {"top.sv", R"(
module t_chk #(parameter int N = 1) (input logic [7:0] a, t, y);
  always_comb assert (t == ~a);
endmodule
bind vleaf t_chk #(.N(3)) chk (.a(a), .t(t), .*);
module smid (input logic [7:0] a, output logic [7:0] y);
  vleaf u_l (.a(a), .y(y));
endmodule
module top (input logic [7:0] a, output logic [7:0] y, z);
  vleaf u_v (.a(a), .y(y));
  smid u_m (.a(a), .y(z));
endmodule
)"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  ASSERT_EQ(d.get()->TopModules()->size(), 1);
  const module_inst* top = d.get()->TopModules()->at(0);
  EXPECT_EQ(top->VpiName(), "work@top");
  const module_inst* m = findNamed<module_inst>(top->Modules(), "u_m");
  ASSERT_NE(m, nullptr);
  for (const module_inst* v : {findNamed<module_inst>(top->Modules(), "u_v"),
                               findNamed<module_inst>(m->Modules(), "u_l")}) {
    ASSERT_NE(v, nullptr);
    EXPECT_EQ(v->VpiLanguage(), vpiVhdlLanguage);
    const module_inst* chk = findNamed<module_inst>(v->Modules(), "chk");
    ASSERT_NE(chk, nullptr) << v->VpiFullName();
    EXPECT_EQ(chk->VpiDefName(), "work@t_chk");
    EXPECT_EQ(chk->VpiFullName(), StrCat(v->VpiFullName(), ".chk"));
    EXPECT_EQ(chk->VpiParent(), v);
    EXPECT_EQ(paramValue(chk, "N"), 3);
    ASSERT_NE(chk->Ports(), nullptr);
    ASSERT_EQ(chk->Ports()->size(), 3);
    for (const port* p : *chk->Ports()) {
      const ref_obj* hc = any_cast<const ref_obj*>(p->High_conn());
      ASSERT_NE(hc, nullptr) << p->VpiName();
      ASSERT_NE(hc->Actual_group(), nullptr) << p->VpiName();
      // The object of the entity's instance: a port, or the signal t.
      EXPECT_EQ(hc->Actual_group()->VpiName(), p->VpiName());
      EXPECT_EQ(any_cast<const nets*>(hc->Actual_group())->VpiFullName(),
                StrCat(v->VpiFullName(), ".", p->VpiName()));
    }
  }
}

TEST(VhdlUhdmBuilder, MixedBindOntoVhdlInstances) {
  // bind <entity>: <instances> (IEEE 1800 23.11): the checker is added to
  // the named instances of the entity only, at any depth; a name no
  // instance has is reported.
  VhdlDesign d(
      std::vector<std::pair<std::string, std::string_view>>{{"vleaf.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
entity vleaf is
  port (a : in std_logic_vector(7 downto 0);
        y : out std_logic_vector(7 downto 0));
end entity;
architecture rtl of vleaf is
begin
  y <= not a;
end architecture;
)"},
                                                            {"top.sv", R"(
module a_chk (input logic [7:0] a, y);
endmodule
bind vleaf: u_v, u_l, u_none a_chk chk (.a(a), .y(y));
module smid (input logic [7:0] a, output logic [7:0] y, z);
  vleaf u_l (.a(a), .y(y));
  vleaf u_k (.a(a), .y(z));
endmodule
module top (input logic [7:0] a, output logic [7:0] y, z, w, x);
  vleaf u_v (.a(a), .y(y));
  vleaf u_w (.a(a), .y(z));
  smid u_m (.a(a), .y(w), .z(x));
endmodule
)"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  const std::vector<std::string> unmatched =
      d.reports(ErrorDefinition::ELAB_UNMATCHED_BIND_INSTANCE);
  ASSERT_EQ(unmatched.size(), 1);
  EXPECT_NE(unmatched[0].find("vleaf:u_none"), std::string::npos);
  ASSERT_EQ(d.get()->TopModules()->size(), 1);
  const module_inst* top = d.get()->TopModules()->at(0);
  const module_inst* m = findNamed<module_inst>(top->Modules(), "u_m");
  ASSERT_NE(m, nullptr);
  // Bound into u_v and u_m.u_l, not into u_w nor u_m.u_k.
  for (const auto& [v, bound] :
       std::vector<std::pair<const module_inst*, bool>>{
           {findNamed<module_inst>(top->Modules(), "u_v"), true},
           {findNamed<module_inst>(top->Modules(), "u_w"), false},
           {findNamed<module_inst>(m->Modules(), "u_l"), true},
           {findNamed<module_inst>(m->Modules(), "u_k"), false}}) {
    ASSERT_NE(v, nullptr);
    const module_inst* chk = findNamed<module_inst>(v->Modules(), "chk");
    EXPECT_EQ(chk != nullptr, bound) << v->VpiFullName();
    if (chk == nullptr) continue;
    EXPECT_EQ(chk->VpiDefName(), "work@a_chk");
    EXPECT_EQ(chk->VpiFullName(), StrCat(v->VpiFullName(), ".chk"));
  }
}

TEST(VhdlUhdmBuilder, MixedBindActualsInEntityScope) {
  // The actuals of a bind onto a VHDL entity that are not names, read in
  // the entity's scope: a bit and a part select of a signal, a field of a
  // record, a bit of that field, a concatenation, literals and a constant.
  VhdlDesign d(
      std::vector<std::pair<std::string, std::string_view>>{{"vleaf.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
entity vleaf is
  port (a : in std_logic_vector(7 downto 0);
        y : out std_logic_vector(7 downto 0));
end entity;
architecture rtl of vleaf is
  type rec_t is record
    f : std_logic_vector(3 downto 0);
    g : std_logic;
  end record;
  constant C : std_logic_vector(3 downto 0) := "1010";
  signal t : std_logic_vector(7 downto 0);
  signal r : rec_t;
begin
  t <= not a;
  r.f <= a(3 downto 0);
  r.g <= a(7);
  y <= t;
end architecture;
)"},
                                                            {"top.sv", R"(
module e_chk (input logic b, input logic [3:0] lo, f, input logic fb,
              input logic [8:0] cat, input logic [3:0] k, input logic one,
              input logic [3:0] c);
endmodule
bind vleaf e_chk chk (.b(t[3]), .lo(a[3:0]), .f(r.f), .fb(r.f[1]),
                      .cat({t, r.g}), .k(4'h5), .one(1'b1), .c(C));
module top (input logic [7:0] a, output logic [7:0] y);
  vleaf u_v (.a(a), .y(y));
endmodule
)"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  ASSERT_EQ(d.get()->TopModules()->size(), 1);
  const module_inst* v =
      findNamed<module_inst>(d.get()->TopModules()->at(0)->Modules(), "u_v");
  ASSERT_NE(v, nullptr);
  const module_inst* chk = findNamed<module_inst>(v->Modules(), "chk");
  ASSERT_NE(chk, nullptr);
  ASSERT_NE(chk->Ports(), nullptr);
  auto conn = [&](std::string_view name) -> const any* {
    for (const port* p : *chk->Ports())
      if (p->VpiName() == name) return p->High_conn();
    return nullptr;
  };
  auto objectOf = [&](const any* x) -> std::string {
    const ref_obj* r = any_cast<const ref_obj*>(x);
    return (r && r->Actual_group()) ? std::string(r->Actual_group()->VpiName())
                                    : std::string();
  };
  const bit_select* b = any_cast<const bit_select*>(conn("b"));
  ASSERT_NE(b, nullptr);
  EXPECT_EQ(b->VpiName(), "t");
  ASSERT_NE(b->Actual_group(), nullptr);
  EXPECT_EQ(any_cast<const nets*>(b->Actual_group())->VpiFullName(),
            "work@top.u_v.t");
  EXPECT_EQ(constValue(b->VpiIndex()), 3);
  const part_select* lo = any_cast<const part_select*>(conn("lo"));
  ASSERT_NE(lo, nullptr);
  EXPECT_EQ(lo->VpiName(), "a");
  EXPECT_EQ(constValue(lo->Left_range()), 3);
  EXPECT_EQ(constValue(lo->Right_range()), 0);
  const hier_path* f = any_cast<const hier_path*>(conn("f"));
  ASSERT_NE(f, nullptr);
  ASSERT_EQ(f->Path_elems()->size(), 2);
  EXPECT_EQ(objectOf(f->Path_elems()->at(0)), "r");
  EXPECT_EQ(f->Path_elems()->at(1)->VpiName(), "f");
  const hier_path* fb = any_cast<const hier_path*>(conn("fb"));
  ASSERT_NE(fb, nullptr);
  ASSERT_EQ(fb->Path_elems()->size(), 2);
  const bit_select* fbs = any_cast<const bit_select*>(fb->Path_elems()->at(1));
  ASSERT_NE(fbs, nullptr);
  EXPECT_EQ(fbs->VpiName(), "f");
  EXPECT_EQ(constValue(fbs->VpiIndex()), 1);
  const operation* cat = any_cast<const operation*>(conn("cat"));
  ASSERT_NE(cat, nullptr);
  EXPECT_EQ(cat->VpiOpType(), vpiConcatOp);
  ASSERT_EQ(cat->Operands()->size(), 2);
  EXPECT_EQ(objectOf(cat->Operands()->at(0)), "t");
  EXPECT_EQ(any_cast<const hier_path*>(cat->Operands()->at(1))->VpiName(),
            "r.g");
  const constant* k = any_cast<const constant*>(conn("k"));
  ASSERT_NE(k, nullptr);
  EXPECT_EQ(k->VpiValue(), "BIN:0101");
  EXPECT_EQ(k->VpiSize(), 4);
  const constant* one = any_cast<const constant*>(conn("one"));
  ASSERT_NE(one, nullptr);
  EXPECT_EQ(one->VpiValue(), "BIN:1");
  EXPECT_EQ(objectOf(conn("c")), "c");
}

TEST(VhdlUhdmBuilder, DirectInstanceOfSvModuleByExtendedId) {
  // `entity work.\AluMid\` designates the SystemVerilog module of exactly
  // that name, as the component form does: never another module of the
  // same name in another case, which SystemVerilog elaboration found for
  // the request without case.
  VhdlDesign d(
      std::vector<std::pair<std::string, std::string_view>>{{"sv.sv", R"(
module AluMid #(parameter int W = 4) (input logic [W-1:0] a,
                                      output logic [W-1:0] y);
  assign y = ~a;
endmodule
module alumid (input logic [5:0] a, output logic [5:0] y);
  assign y = a;
endmodule
)"},
                                                            {"top.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
entity top is
  port (a : in std_logic_vector(5 downto 0);
        y1, y2, y3 : out std_logic_vector(5 downto 0));
end entity;
architecture rtl of top is
begin
  u1 : entity work.\AluMid\ generic map (W => 6) port map (a => a, y => y1);
  u2 : entity work.\alumid\ port map (a => a, y => y2);
  u3 : entity work.\ALUMID\ port map (a => a, y => y3);
end architecture;
)"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.reports(ErrorDefinition::ELAB_NO_MODULE_DEFINITION),
            std::vector<std::string>{"work.\\ALUMID\\"});
  const module_inst* top = nullptr;
  for (const module_inst* m : *d.get()->TopModules())
    if (m->VpiName() == "work@top") top = m;
  ASSERT_NE(top, nullptr);
  const module_inst* u1 = findNamed<module_inst>(top->Modules(), "u1");
  ASSERT_NE(u1, nullptr);
  EXPECT_EQ(u1->VpiDefName(), "work@AluMid");
  EXPECT_EQ(paramValue(u1, "W"), 6);
  ASSERT_NE(u1->Ports(), nullptr);
  EXPECT_EQ(u1->Ports()->size(), 2);
  const module_inst* u2 = findNamed<module_inst>(top->Modules(), "u2");
  ASSERT_NE(u2, nullptr);
  EXPECT_EQ(u2->VpiDefName(), "work@alumid");
  const module_inst* u3 = findNamed<module_inst>(top->Modules(), "u3");
  if (u3 != nullptr) {
    EXPECT_NE(u3->VpiDefName(), "work@AluMid");
    EXPECT_NE(u3->VpiDefName(), "work@alumid");
  }
}

TEST(VhdlUhdmBuilder, BindingPortMapToSvModule) {
  // A binding indication with a port map to a SystemVerilog module (LRM
  // 7.3.2.2): the map associates the module's ports with the component's,
  // which the instance associates with its actuals.  A module port given a
  // value takes it; one left out, or open, is unconnected, and so is a
  // component port the map does not name.  It was reported unsupported.
  VhdlDesign d(
      std::vector<std::pair<std::string, std::string_view>>{{"sv.sv", R"(
module sv_mod #(parameter int W = 4)
  (input logic [W-1:0] x, input logic [W-1:0] k, input logic en,
   output logic [W-1:0] y, output logic [W-1:0] z);
  assign y = en ? x + k : x;
  assign z = ~x;
endmodule
)"},
                                                            {"top.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
entity top is
  port (a : in std_logic_vector(7 downto 0);
        b, c : out std_logic_vector(7 downto 0);
        e : out std_logic_vector(3 downto 0));
end entity;
architecture rtl of top is
  component comp is
    generic (n : integer := 8);
    port (i : in std_logic_vector(7 downto 0);
          o, o2 : out std_logic_vector(7 downto 0));
  end component;
  component comp2 is
    port (i : in std_logic_vector(3 downto 0);
          o : out std_logic_vector(3 downto 0));
  end component;
  for w : comp2 use entity work.sv_mod port map (x => i, z => o);
begin
  u : comp port map (i => a, o => b, o2 => c);
  v : comp port map (a, c, open);
  w : comp2 port map (i => a(3 downto 0), o => e);
end architecture;
configuration cfg of top is
  for rtl
    for u : comp use entity work.sv_mod generic map (W => n)
      port map (x => i, y => o, k => x"05", en => '1', z => open);
    end for;
    for v : comp use entity work.sv_mod generic map (W => n)
      port map (y => o, x => i, en => '0');
    end for;
  end for;
end configuration;
)"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  EXPECT_TRUE(d.reports(ErrorDefinition::UHDM_UNSUPPORTED_STMT).empty());
  const module_inst* top = nullptr;
  for (const module_inst* m : *d.get()->TopModules())
    if (m->VpiName() == "work@top") top = m;
  ASSERT_NE(top, nullptr);
  // Each port's high connection: the actual's name, its constant value, or
  // "-" for none.  (The port map of w's binding is a configuration
  // specification's, and with no generic map of its own.)
  auto conns = [&](std::string_view inst) {
    std::map<std::string, std::string> out;
    const module_inst* m = findNamed<module_inst>(top->Modules(), inst);
    if (m == nullptr || m->Ports() == nullptr) return out;
    for (const port* p : *m->Ports()) {
      const any* hc = p->High_conn();
      std::string v = "-";
      if (const ref_obj* r = any_cast<const ref_obj*>(hc))
        v = std::string(r->VpiName());
      else if (const constant* c = any_cast<const constant*>(hc))
        v = std::string(c->VpiValue());
      else if (hc != nullptr)
        v = "?";
      out[std::string(p->VpiName())] = v;
    }
    return out;
  };
  using M = std::map<std::string, std::string>;
  EXPECT_EQ(conns("u"), (M{{"x", "a"},
                           {"k", "BIN:00000101"},
                           {"en", "BIN:1"},
                           {"y", "b"},
                           {"z", "-"}}));
  EXPECT_EQ(
      conns("v"),
      (M{{"x", "a"}, {"k", "-"}, {"en", "BIN:0"}, {"y", "c"}, {"z", "-"}}));
  EXPECT_EQ(conns("w"),
            (M{{"x", "a"}, {"k", "-"}, {"en", "-"}, {"y", "-"}, {"z", "e"}}));
  EXPECT_EQ(paramValue(findNamed<module_inst>(top->Modules(), "u"), "W"), 8);
  EXPECT_EQ(paramValue(findNamed<module_inst>(top->Modules(), "v"), "W"), 8);
  EXPECT_EQ(paramValue(findNamed<module_inst>(top->Modules(), "w"), "W"), 4);
}

TEST(VhdlUhdmBuilder, UseClauseOfUnknownPackage) {
  // A use clause whose prefix denotes no library unit is an error (LRM
  // 12.4): it was ignored, and a name the package was meant to supply
  // failed later or bound to something else.  A VHDL package, a
  // SystemVerilog package, an IEEE or std package, an instance of a generic
  // package, `use lib.all`, and `use work.u` of an entity, a configuration
  // or a context are all units; so is a standard unit of ieee or std that
  // is not precompiled.
  VhdlDesign d(
      std::vector<std::pair<std::string, std::string_view>>{{"mylib/q.vhd", R"(
package q is
  constant D : integer := 2;
end package;
)"},
                                                            {"svp.sv", R"(
package svp;
  parameter int K = 3;
endpackage
)"},
                                                            {"top.vhd", R"(
package p is
  constant C : integer := 1;
end package;
package gen is
  generic (width : natural);
  constant W : natural := width;
end package;
package gi is new work.gen generic map (width => 4);
context ctx is
  library ieee;
  use ieee.std_logic_1164.all;
end context;
entity leaf is
  port (a : in bit; y : out bit);
end entity;
architecture rtl of leaf is begin y <= a; end architecture;
configuration leaf_cfg of leaf is
  for rtl end for;
end configuration;
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
use std.textio.all;
use std.env.all;
use ieee.vital_timing.all;
use work.all;
use work.p.all;
use work.p.C;
use work.gi.all;
use work.svp.all;
use work.leaf;
use work.leaf_cfg;
use work.ctx;
use work.no_such_pkg.all;
use work.nothing;
use ieee.no_pkg.all;
library mylib;
use mylib.q.all;
use mylib.nope.all;
library vendor;
use vendor.vcomponents.all;
entity top is
  port (a : in std_logic; y : out std_logic);
end entity;
architecture rtl of top is
begin
  y <= a;
end architecture;
)"}},
      "library mylib mylib/*.vhd;\n");
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.reports(ErrorDefinition::ELAB_UNDEFINED_PACKAGE),
            (std::vector<std::string>{"work.no_such_pkg", "work.nothing",
                                      "mylib.nope"}));
  // A library no source provides a unit of: its sources are elsewhere.
  // (ieee is not precompiled here.)
  EXPECT_EQ(d.reports(ErrorDefinition::ELAB_UNDEFINED_LIBRARY_PACKAGE),
            (std::vector<std::string>{"ieee.no_pkg", "vendor.vcomponents"}));
}

TEST(VhdlUhdmBuilder, MixedExtendedIdentifiers) {
  // VHDL names SystemVerilog modules, ports and parameters by extended
  // identifiers, which designate them exactly: a mixed-case name, an
  // escaped SV name, and VHDL reserved words.
  VhdlDesign d(
      std::vector<std::pair<std::string, std::string_view>>{{"sv.sv", R"(
module AluMid #(parameter int Width = 2)
              (input logic [1:0] OpCode, input logic [7:0] DataA,
               output logic [7:0] Result);
  assign Result = DataA + 8'(OpCode) + 8'(Width);
endmodule
module \alu.mid (input logic [1:0] bus, input logic [7:0] in,
                 output logic [7:0] \signal );
  assign \signal = in + 8'(bus);
endmodule
)"},
                                                            {"top.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
entity top is
  port (op : in std_logic_vector(1 downto 0);
        a : in std_logic_vector(7 downto 0);
        y, z : out std_logic_vector(7 downto 0));
end entity;
architecture rtl of top is
  component \AluMid\ is
    generic (\Width\ : integer := 2);
    port (\OpCode\ : in std_logic_vector(1 downto 0);
          \DataA\ : in std_logic_vector(7 downto 0);
          \Result\ : out std_logic_vector(7 downto 0));
  end component;
  component \alu.mid\ is
    port (\bus\ : in std_logic_vector(1 downto 0);
          \in\ : in std_logic_vector(7 downto 0);
          \signal\ : out std_logic_vector(7 downto 0));
  end component;
begin
  u1 : \AluMid\ generic map (\Width\ => 5)
                port map (\OpCode\ => op, \DataA\ => a, \Result\ => y);
  u2 : \alu.mid\ port map (\bus\ => op, \in\ => a, \signal\ => z);
end architecture;
)"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  EXPECT_TRUE(d.reports(ErrorDefinition::ELAB_NO_MODULE_DEFINITION).empty());
  ASSERT_EQ(d.get()->TopModules()->size(), 1);
  const module_inst* top = d.get()->TopModules()->at(0);
  const module_inst* u1 = findNamed<module_inst>(top->Modules(), "u1");
  ASSERT_NE(u1, nullptr);
  EXPECT_EQ(u1->VpiDefName(), "work@AluMid");
  EXPECT_EQ(paramValue(u1, "Width"), 5);
  const module_inst* u2 = findNamed<module_inst>(top->Modules(), "u2");
  ASSERT_NE(u2, nullptr);
  EXPECT_EQ(u2->VpiDefName(), "work@alu.mid");
  const std::map<std::string, std::string> actuals{
      {"OpCode", "op"}, {"DataA", "a"}, {"Result", "y"},
      {"bus", "op"},    {"in", "a"},    {"signal", "z"}};
  for (const module_inst* u : {u1, u2}) {
    ASSERT_NE(u->Ports(), nullptr);
    ASSERT_EQ(u->Ports()->size(), 3);
    for (const port* p : *u->Ports()) {
      ASSERT_NE(p->High_conn(), nullptr) << p->VpiName();
      EXPECT_EQ(p->High_conn()->VpiName(),
                actuals.at(std::string(p->VpiName())));
    }
  }
}

TEST(VhdlUhdmBuilder, MixedSvImportsVhdlPackage) {
  // SystemVerilog imports a VHDL package (Questa's -mixedsvvh): its
  // constants size SystemVerilog ports, in the case SystemVerilog spells
  // them, and its record type is a packed struct there.
  VhdlDesign d(
      std::vector<std::pair<std::string, std::string_view>>{{"vpkg.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
package cfg_pkg is
  constant DW : natural := 6;
  constant KEY : natural := 37;
  type req_rec is record
    op : std_logic_vector(1 downto 0);
    a : std_logic_vector(7 downto 0);
  end record;
end package;
)"},
                                                            {"top.sv", R"(
import cfg_pkg::*;
module top (input logic [DW-1:0] a, output logic [DW-1:0] y,
            input logic [1:0] op, output logic [1:0] z);
  req_rec r;
  assign r.op = op;
  assign r.a = 8'(a);
  assign z = r.op;
  assign y = a + cfg_pkg::KEY;
endmodule
)"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  // The VHDL package stays in the model.
  bool vhdlPackage = false;
  for (const package* p : *d.get()->AllPackages())
    vhdlPackage |= p->VpiDefName() == "work@cfg_pkg" &&
                   p->VpiLanguage() == vpiVhdlLanguage;
  EXPECT_TRUE(vhdlPackage);
  ASSERT_EQ(d.get()->TopModules()->size(), 1);
  const module_inst* top = d.get()->TopModules()->at(0);
  const port* a = findNamed<port>(top->Ports(), "a");
  ASSERT_NE(a, nullptr);
  const logic_typespec* lt =
      any_cast<const logic_typespec*>(a->Typespec()->Actual_typespec());
  ASSERT_NE(lt, nullptr);
  ASSERT_NE(lt->Ranges(), nullptr);
  EXPECT_EQ(constValue(lt->Ranges()->at(0)->Left_expr()), 5);
  // r: a variable or a net, by how the model declares it.
  const ref_typespec* rts = nullptr;
  if (top->Variables())
    for (const variables* v : *top->Variables())
      if (v->VpiName() == "r") rts = v->Typespec();
  if (top->Nets())
    for (const nets* n : *top->Nets())
      if (n->VpiName() == "r") rts = n->Typespec();
  ASSERT_NE(rts, nullptr);
  const struct_typespec* st =
      any_cast<const struct_typespec*>(rts->Actual_typespec());
  ASSERT_NE(st, nullptr);
  ASSERT_NE(st->Members(), nullptr);
  ASSERT_EQ(st->Members()->size(), 2);
  EXPECT_EQ(st->Members()->at(0)->VpiName(), "op");
  EXPECT_EQ(st->Members()->at(1)->VpiName(), "a");
}

TEST(VhdlUhdmBuilder, MixedSvImportsVhdlPackageTypes) {
  // The VHDL package SystemVerilog imports mirrors an enumeration, arrays of
  // vectors and of records (unpacked), a ranged subtype, boolean, natural
  // and positive constants, and constants whose values elaboration folds: a
  // call of a function of the package, and aggregates.
  VhdlDesign d(
      std::vector<std::pair<std::string, std::string_view>>{{"vpkg.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
package cfg_pkg is
  type state_t is (IDLE, RUN, DONE);
  subtype byte_t is std_logic_vector(7 downto 0);
  type bytes_t is array (0 to 3) of byte_t;
  type rec_t is record
    a : std_logic_vector(3 downto 0);
    b : std_logic;
  end record;
  type recs_t is array (0 to 1) of rec_t;
  subtype small_t is integer range 0 to 15;
  constant EN : boolean := true;
  constant N : natural := 5;
  constant P : positive := 3;
  constant S : small_t := 9;
  constant ST : state_t := DONE;
  function f(x : integer) return integer;
  constant FW : integer := f(4);
  constant AG : std_logic_vector(7 downto 0) := (7 => '1', 0 => '1',
                                                 others => '0');
  constant TB : bytes_t := (x"01", x"02", x"03", x"04");
  constant TR : recs_t := ((x"5", '1'), (x"a", '0'));
end package;
package body cfg_pkg is
  function f(x : integer) return integer is
  begin
    return x * 3;
  end function;
end package body;
)"},
                                                            {"top.sv", R"(
import cfg_pkg::*;
module top (input logic [7:0] a, output logic [7:0] y);
  state_t s;
  bytes_t b;
  recs_t r;
  small_t k;
  localparam int VEN = EN;
  localparam int VN = N;
  localparam int VP = P;
  localparam int VS = S;
  localparam int VST = ST;
  localparam int VDONE = DONE;
  localparam int VFW = FW;
  localparam int VAG = AG;
  localparam int VTB = TB[1];
  localparam int VTR = TR[1].a;
  assign s = RUN;
  assign y = a;
endmodule
)"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  ASSERT_EQ(d.get()->TopModules()->size(), 1);
  const module_inst* top = d.get()->TopModules()->at(0);
  EXPECT_EQ(paramValue(top, "VEN"), 1);
  EXPECT_EQ(paramValue(top, "VN"), 5);
  EXPECT_EQ(paramValue(top, "VP"), 3);
  EXPECT_EQ(paramValue(top, "VS"), 9);
  EXPECT_EQ(paramValue(top, "VST"), 2);
  EXPECT_EQ(paramValue(top, "VDONE"), 2);
  EXPECT_EQ(paramValue(top, "VFW"), 12);
  // Vectors are binary constants.
  auto bits = [&](std::string_view name) -> std::string {
    for (const param_assign* pa : *top->Param_assigns())
      if (pa->Lhs()->VpiName() == name)
        if (const constant* c = any_cast<const constant*>(pa->Rhs()))
          return std::string(c->VpiValue());
    return "";
  };
  EXPECT_EQ(bits("VAG"), "BIN:10000001");
  EXPECT_EQ(bits("VTB"), "BIN:00000010");
  EXPECT_EQ(bits("VTR"), "BIN:1010");
  // The type of a variable or a net, by how the model declares it.
  auto typeOf = [&](std::string_view name) -> const typespec* {
    const ref_typespec* rts = nullptr;
    if (top->Variables())
      for (const variables* v : *top->Variables())
        if (v->VpiName() == name) rts = v->Typespec();
    if (top->Nets())
      for (const nets* n : *top->Nets())
        if (n->VpiName() == name) rts = n->Typespec();
    if (top->Array_nets())
      for (const array_net* n : *top->Array_nets())
        if (n->VpiName() == name) rts = n->Typespec();
    return rts ? rts->Actual_typespec() : nullptr;
  };
  const enum_typespec* et = any_cast<const enum_typespec*>(typeOf("s"));
  ASSERT_NE(et, nullptr);
  ASSERT_NE(et->Enum_consts(), nullptr);
  ASSERT_EQ(et->Enum_consts()->size(), 3);
  // Spelled as SystemVerilog spells them; IDLE, which it does not name,
  // as VHDL does.
  EXPECT_EQ(et->Enum_consts()->at(0)->VpiName(), "idle");
  EXPECT_EQ(et->Enum_consts()->at(1)->VpiName(), "RUN");
  EXPECT_EQ(et->Enum_consts()->at(2)->VpiName(), "DONE");
  // Unpacked arrays of a vector and of a packed struct.
  for (const auto& [name, elem] :
       std::vector<std::pair<std::string_view, UHDM_OBJECT_TYPE>>{
           {"b", uhdmlogic_typespec}, {"r", uhdmstruct_typespec}}) {
    const array_typespec* at = any_cast<const array_typespec*>(typeOf(name));
    ASSERT_NE(at, nullptr) << name;
    ASSERT_NE(at->Ranges(), nullptr) << name;
    ASSERT_EQ(at->Ranges()->size(), 1) << name;
    EXPECT_EQ(constValue(at->Ranges()->at(0)->Left_expr()), 0) << name;
    ASSERT_NE(at->Elem_typespec(), nullptr) << name;
    EXPECT_EQ(at->Elem_typespec()->Actual_typespec()->UhdmType(), elem) << name;
  }
  EXPECT_NE(any_cast<const int_typespec*>(typeOf("k")), nullptr);
}

TEST(VhdlUhdmBuilder, MixedSvImportsVhdlPackagePrecompiledCall) {
  // A constant of a VHDL package SystemVerilog imports, whose value is a
  // call of ieee.numeric_std's to_unsigned, restored from the precompiled
  // library: the mirror folds it as elaboration does.
  constexpr std::string_view kLibrary = R"(
package numeric_std is
  type unsigned is array (natural range <>) of bit;
  function to_unsigned (arg, size : natural) return unsigned;
end package;
package body numeric_std is
  function to_unsigned (arg, size : natural) return unsigned is
    variable r : unsigned(size - 1 downto 0);
  begin
    return r;
  end function;
end package body;
)";
  VhdlDesign lib({{"ieee/numeric_std.vhd", kLibrary}},
                 "library ieee ieee/*.vhd;\n");
  ASSERT_NE(lib.get(), nullptr);
  ASSERT_TRUE(fs::exists(lib.uhdm()));
  VhdlDesign::Options options;
  options.precompiledLibrary = "ieee";
  options.precompiledUhdm = lib.uhdm();
  VhdlDesign d({{"vpkg.vhd", R"(
library ieee;
use ieee.numeric_std.all;
package cfg_pkg is
  constant U : unsigned(7 downto 0) := to_unsigned(200, 8);
end package;
)"},
                {"top.sv", R"(
import cfg_pkg::*;
module top (input logic [7:0] a, output logic [7:0] y);
  localparam logic [7:0] VU = U;
  assign y = a;
endmodule
)"}},
               {}, options);
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  ASSERT_EQ(d.get()->TopModules()->size(), 1);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Param_assigns(), nullptr);
  const constant* vu = nullptr;
  for (const param_assign* pa : *top->Param_assigns())
    if (pa->Lhs()->VpiName() == "VU") vu = any_cast<const constant*>(pa->Rhs());
  ASSERT_NE(vu, nullptr);
  EXPECT_EQ(vu->VpiValue(), "BIN:11001000");
}

TEST(VhdlUhdmBuilder, SlicesAndRangeChoices) {
  // A slice of a record field and of an indexed element, and an aggregate
  // with a range choice.
  VhdlDesign d({R"(
library ieee;
use ieee.std_logic_1164.all;
entity t is
  port (i : in natural range 0 to 3;
        y, z : out std_logic_vector(3 downto 0);
        w : out std_logic_vector(7 downto 0));
end entity;
architecture rtl of t is
  type rec_t is record f : std_logic_vector(15 downto 0); g : std_logic; end record;
  type arr_t is array (0 to 3) of std_logic_vector(7 downto 0);
  signal r : rec_t;
  signal a : arr_t;
begin
  y <= r.f(3 downto 0);
  z <= a(i)(3 downto 0);
  w <= (7 downto 4 => '1', others => '0');
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  const module_inst* t = d.get()->TopModules()->at(0);
  ASSERT_NE(t->Cont_assigns(), nullptr);
  ASSERT_EQ(t->Cont_assigns()->size(), 3);

  // r.f(3 downto 0): the path ends with a part_select of f.
  const hier_path* hp =
      any_cast<const hier_path*>(t->Cont_assigns()->at(0)->Rhs());
  ASSERT_NE(hp, nullptr);
  EXPECT_EQ(hp->VpiName(), "r.f(3 downto 0)");
  ASSERT_EQ(hp->Path_elems()->size(), 2);
  const part_select* f = any_cast<const part_select*>(hp->Path_elems()->at(1));
  ASSERT_NE(f, nullptr);
  EXPECT_EQ(f->VpiName(), "f");
  EXPECT_EQ(f->VpiParent(), hp);
  EXPECT_EQ(constValue(f->Left_range()), 3);
  EXPECT_EQ(constValue(f->Right_range()), 0);

  // a(i)(3 downto 0): a var_select over [i, 3 downto 0].
  const var_select* vs =
      any_cast<const var_select*>(t->Cont_assigns()->at(1)->Rhs());
  ASSERT_NE(vs, nullptr);
  EXPECT_EQ(vs->VpiName(), "a");
  ASSERT_EQ(vs->Exprs()->size(), 2);
  EXPECT_EQ(vs->Exprs()->at(0)->VpiName(), "i");
  const part_select* ps = any_cast<const part_select*>(vs->Exprs()->at(1));
  ASSERT_NE(ps, nullptr);
  EXPECT_EQ(ps->VpiParent(), vs);
  EXPECT_EQ(constValue(ps->Left_range()), 3);

  // (7 downto 4 => '1', others => '0'): elements 4..7, then the default.
  const operation* op =
      any_cast<const operation*>(t->Cont_assigns()->at(2)->Rhs());
  ASSERT_NE(op, nullptr);
  EXPECT_EQ(op->VpiOpType(), vpiAssignmentPatternOp);
  ASSERT_EQ(op->Operands()->size(), 5);
  for (int i = 0; i < 4; ++i) {
    const tagged_pattern* tp =
        any_cast<const tagged_pattern*>(op->Operands()->at(i));
    ASSERT_NE(tp, nullptr);
    EXPECT_EQ(tp->VpiName(), std::to_string(4 + i));
  }
}

TEST(VhdlUhdmBuilder, StandardTypes) {
  // severity_level and the VHDL-2008 vectors of package STANDARD.
  VhdlDesign d({R"(
entity t is
  port (o : out integer);
end entity;
architecture rtl of t is
  constant lvl : severity_level := error;
  constant v : integer_vector(0 to 2) := (1, 2, 3);
  constant r : real_vector(1 to 2) := (1.0, 2.0);
begin
  o <= v(1);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  const module_inst* t = d.get()->TopModules()->at(0);
  const parameter* lvl = findNamed<parameter>(t->Parameters(), "lvl");
  ASSERT_NE(lvl, nullptr);
  const enum_typespec* et =
      any_cast<const enum_typespec*>(lvl->Typespec()->Actual_typespec());
  ASSERT_NE(et, nullptr);
  EXPECT_EQ(et->VpiName(), "severity_level");
  ASSERT_EQ(et->Enum_consts()->size(), 4);
  EXPECT_EQ(et->Enum_consts()->at(3)->VpiName(), "failure");
  EXPECT_EQ(paramValue(t, "lvl"), 2);
  for (const char* name : {"v", "r"}) {
    const parameter* p = findNamed<parameter>(t->Parameters(), name);
    ASSERT_NE(p, nullptr) << name;
    const array_typespec* at =
        any_cast<const array_typespec*>(p->Typespec()->Actual_typespec());
    ASSERT_NE(at, nullptr) << name;
    ASSERT_NE(at->Elem_typespec(), nullptr);
    EXPECT_EQ(at->Elem_typespec()->Actual_typespec()->VpiName(),
              std::string(name) == "v" ? "integer" : "real");
  }
}

TEST(VhdlUhdmBuilder, IntegerRangeWidths) {
  // A port or signal of a range-constrained integer is the vector of the
  // fewest bits covering its range; unconstrained integer stays 32-bit, and
  // the attributes still read the integer range (#4406).
  VhdlDesign d({R"(
entity t is
  port (i : in  natural range 0 to 3;
        s : in  integer range -4 to 3;
        n : in  natural;
        o : out integer);
end entity;
architecture rtl of t is
  subtype idx is integer range 7 downto 0;
  signal x : idx;
  signal w : integer range 0 to 256;
  constant h : integer := i'high;
begin
  x <= i;
  w <= x;
  o <= h + s + n + w;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  const module_inst* t = d.get()->TopModules()->at(0);
  struct Want {
    const char* name;
    int64_t left;
    bool sign;
  };
  for (const Want& w : {Want{"i", 1, false}, Want{"s", 2, true},
                        Want{"x", 2, false}, Want{"w", 8, false}}) {
    const logic_net* n = findNamed<logic_net>(t->Nets(), w.name);
    ASSERT_NE(n, nullptr) << w.name;
    const logic_typespec* lt =
        any_cast<const logic_typespec*>(n->Typespec()->Actual_typespec());
    ASSERT_NE(lt, nullptr) << w.name;
    EXPECT_EQ(lt->VpiSigned(), w.sign) << w.name;
    ASSERT_NE(lt->Ranges(), nullptr) << w.name;
    ASSERT_EQ(lt->Ranges()->size(), 1) << w.name;
    EXPECT_EQ(constValue(lt->Ranges()->at(0)->Left_expr()), w.left) << w.name;
    EXPECT_EQ(constValue(lt->Ranges()->at(0)->Right_expr()), 0) << w.name;
  }
  // The port carries the same type as its net.
  const port* pi = findNamed<port>(t->Ports(), "i");
  ASSERT_NE(pi, nullptr);
  ASSERT_NE(pi->Typespec(), nullptr);
  EXPECT_NE(any_cast<const logic_typespec*>(pi->Typespec()->Actual_typespec()),
            nullptr);
  EXPECT_NE(findNamed<integer_net>(t->Nets(), "n"), nullptr);
  EXPECT_EQ(paramValue(t, "h"), 3);
}

TEST(VhdlUhdmBuilder, InitialValuesOnNets) {
  // A signal's `:= v` and a port's default, of any mode, are the net's
  // initial value (vpiExpr), not a driver (uhdm2rtlil #2041).
  VhdlDesign d({R"(
library ieee;
use ieee.std_logic_1164.all;
entity t is
  port (a : in    std_logic := '0';
        o : out   std_logic := '1';
        b : inout std_logic_vector(3 downto 0) := (others => '0');
        n : out   std_logic);
end entity;
architecture rtl of t is
  signal s : std_logic := '1';
  signal u : std_logic;
  signal ch : character := '0';
begin
  n <= a and s and u and (ch ?= '0');
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  for (const module_inst* t : {d.get()->TopModules()->at(0)}) {
    for (const char* name : {"a", "o", "b", "s"}) {
      const nets* nt = findNamed<logic_net>(t->Nets(), name);
      ASSERT_NE(nt, nullptr) << name;
      ASSERT_NE(nt->Expr(), nullptr) << name;
      EXPECT_EQ(nt->Expr()->VpiParent(), nt) << name;
    }
    for (const char* name : {"n", "u"}) {
      const nets* nt = findNamed<logic_net>(t->Nets(), name);
      ASSERT_NE(nt, nullptr) << name;
      EXPECT_EQ(nt->Expr(), nullptr) << name;
    }
    const logic_net* o = findNamed<logic_net>(t->Nets(), "o");
    const constant* c = any_cast<const constant*>(o->Expr());
    ASSERT_NE(c, nullptr);
    EXPECT_EQ(c->VpiValue(), "BIN:1");
    // A character signal's initial value is the character's code.
    const nets* ch = nullptr;
    for (const nets* x : *t->Nets())
      if (x->VpiName() == "ch") ch = x;
    ASSERT_NE(ch, nullptr);
    const constant* cc = any_cast<const constant*>(ch->Expr());
    ASSERT_NE(cc, nullptr);
    EXPECT_EQ(cc->VpiValue(), "UINT:48");
    // No driver was added for the defaults: the only cont_assign is n's.
    size_t assigns = t->Cont_assigns() ? t->Cont_assigns()->size() : 0;
    EXPECT_LE(assigns, 1u);
  }
}

TEST(VhdlUhdmBuilder, ConstraintInferredFromInitialValue) {
  // VHDL-2019 (LRM 6.4.2.3): a signal of an unconstrained array type takes
  // its constraint from its initial value, from the index subtype's left
  // bound, ascending, as a constant does.
  VhdlDesign d({R"(
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
entity t is
  port (y : out std_logic);
end entity;
architecture rtl of t is
  signal s : unsigned := x"a5";
  signal w : std_logic_vector := "1001";
  signal g : unsigned := ('1', '0', '1');
begin
  y <= s(0) xor w(0) xor g(0);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  const module_inst* t = d.get()->TopModules()->at(0);
  for (auto [name, right] : std::vector<std::pair<const char*, int64_t>>{
           {"s", 7}, {"w", 3}, {"g", 2}}) {
    const logic_net* nt = findNamed<logic_net>(t->Nets(), name);
    ASSERT_NE(nt, nullptr) << name;
    ASSERT_NE(nt->Typespec(), nullptr) << name;
    const logic_typespec* lt =
        any_cast<const logic_typespec*>(nt->Typespec()->Actual_typespec());
    ASSERT_NE(lt, nullptr) << name;
    ASSERT_NE(lt->Ranges(), nullptr) << name;
    ASSERT_EQ(lt->Ranges()->size(), 1u) << name;
    EXPECT_EQ(constValue(lt->Ranges()->at(0)->Left_expr()), 0) << name;
    EXPECT_EQ(constValue(lt->Ranges()->at(0)->Right_expr()), right) << name;
  }
}

TEST(VhdlUhdmBuilder, OverloadAcrossScopes) {
  // An architecture's from_slv(x) overloads the package's from_slv(x, w)
  // instead of hiding it: its call of the two-argument form is bound to
  // the package's function, not to itself (nvc's issue1171).
  VhdlDesign d({R"(
package p is
  function from_slv(x : bit_vector; w : integer) return bit_vector;
end package;
package body p is
  function from_slv(x : bit_vector; w : integer) return bit_vector is
  begin
    return x(w - 1 downto 0);
  end function;
end package body;
use work.p.all;
entity t is
  port (i : in bit_vector(7 downto 0); o : out bit_vector(3 downto 0));
end entity;
architecture rtl of t is
  function from_slv(x : bit_vector) return bit_vector is
  begin
    return from_slv(x, 4);
  end function;
begin
  o <= from_slv(i);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  const module_inst* t = d.get()->TopModules()->at(0);
  const function* local = nullptr;
  if (t->Task_funcs())
    for (const task_func* tf : *t->Task_funcs())
      if (tf->VpiName() == "from_slv") local = any_cast<const function*>(tf);
  ASSERT_NE(local, nullptr);
  const return_stmt* rs = any_cast<const return_stmt*>(local->Stmt());
  if (rs == nullptr)
    if (const begin* b = any_cast<const begin*>(local->Stmt()))
      if (b->Stmts() && !b->Stmts()->empty())
        rs = any_cast<const return_stmt*>(b->Stmts()->back());
  ASSERT_NE(rs, nullptr);
  const func_call* fc = any_cast<const func_call*>(rs->VpiCondition());
  ASSERT_NE(fc, nullptr);
  ASSERT_NE(fc->Function(), nullptr);
  EXPECT_NE(fc->Function(), local);
  ASSERT_NE(fc->Function()->VpiParent(), nullptr);
  EXPECT_EQ(fc->Function()->VpiParent()->UhdmType(),
            UHDM_OBJECT_TYPE::uhdmpackage);
}

TEST(VhdlUhdmBuilder, CaseRangeChoices) {
  // Range choices form one `inside` operation per alternative, low bound
  // first; t'low / t'high are values.
  VhdlDesign d({R"(entity t is
  port (x : in integer range 0 to 15; y : out integer);
end entity;
architecture rtl of t is
begin
  process (x)
    variable m : severity_level := note;
  begin
    case x is
      when 1 to 5 | 9 => y <= 1;
      when 12 downto 10 => y <= 2;
      when others => y <= 0;
    end case;
    case m is
      when severity_level'low | severity_level'high => y <= 3;
      when others => null;
    end case;
  end process;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  const module_inst* t = d.get()->TopModules()->at(0);
  ASSERT_NE(t->Process(), nullptr);
  const always* a = any_cast<const always*>(t->Process()->at(0));
  ASSERT_NE(a, nullptr);
  std::vector<const case_stmt*> cases;
  std::function<void(const any*)> walk = [&](const any* o) {
    if (const case_stmt* c = any_cast<const case_stmt*>(o)) cases.push_back(c);
    if (const event_control* ec = any_cast<const event_control*>(o))
      walk(ec->Stmt());
    const VectorOfany* stmts = nullptr;
    if (const begin* b = any_cast<const begin*>(o)) stmts = b->Stmts();
    if (const named_begin* b = any_cast<const named_begin*>(o))
      stmts = b->Stmts();
    if (stmts)
      for (const any* st : *stmts) walk(st);
  };
  walk(a->Stmt());
  ASSERT_EQ(cases.size(), 2);
  // when 1 to 5 | 9  -> inside {[1:5], 9};  when 12 downto 10 -> {[10:12]}
  const std::vector<std::vector<std::vector<int64_t>>> want{{{1, 5}, {9}},
                                                            {{10, 12}}};
  for (size_t i = 0; i < want.size(); ++i) {
    const case_item* ci = cases[0]->Case_items()->at(i);
    ASSERT_NE(ci->VpiExprs(), nullptr);
    ASSERT_EQ(ci->VpiExprs()->size(), 1);
    const operation* in = any_cast<const operation*>(ci->VpiExprs()->at(0));
    ASSERT_NE(in, nullptr);
    EXPECT_EQ(in->VpiOpType(), vpiInsideOp);
    ASSERT_EQ(in->Operands()->size(), want[i].size());
    for (size_t j = 0; j < want[i].size(); ++j) {
      const operation* list = any_cast<const operation*>(in->Operands()->at(j));
      ASSERT_NE(list, nullptr);
      EXPECT_EQ(list->VpiOpType(), vpiListOp);
      ASSERT_EQ(list->Operands()->size(), want[i][j].size());
      for (size_t k = 0; k < want[i][j].size(); ++k)
        EXPECT_EQ(constValue(list->Operands()->at(k)), want[i][j][k]);
    }
  }
  // severity_level'low | severity_level'high: two values, note and failure.
  const case_item* ci = cases[1]->Case_items()->at(0);
  ASSERT_NE(ci->VpiExprs(), nullptr);
  ASSERT_EQ(ci->VpiExprs()->size(), 2);
  EXPECT_EQ(constValue(ci->VpiExprs()->at(0)), 0);
  EXPECT_EQ(constValue(ci->VpiExprs()->at(1)), 3);
}

TEST(VhdlUhdmBuilder, ConversionInCallArgs) {
  // A type conversion is a cast inside a call's actuals too (#4408).
  VhdlDesign d({R"(
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
entity c is
  port (a  : in  std_logic_vector(7 downto 0);
        sw : out std_logic_vector(11 downto 0));
end entity;
architecture rtl of c is
begin
  sw <= std_logic_vector(resize(signed(a), 12));
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  const module_inst* m = d.get()->TopModules()->at(0);
  const operation* outer =
      any_cast<const operation*>(m->Cont_assigns()->at(0)->Rhs());
  ASSERT_NE(outer, nullptr);
  EXPECT_EQ(outer->VpiOpType(), vpiCastOp);
  const func_call* resize =
      any_cast<const func_call*>(outer->Operands()->at(0));
  ASSERT_NE(resize, nullptr);
  EXPECT_EQ(resize->VpiName(), "resize");
  ASSERT_EQ(resize->Tf_call_args()->size(), 2);
  const operation* cast =
      any_cast<const operation*>(resize->Tf_call_args()->at(0));
  ASSERT_NE(cast, nullptr);
  EXPECT_EQ(cast->VpiOpType(), vpiCastOp);
  ASSERT_NE(cast->Typespec(), nullptr);
  EXPECT_EQ(cast->Typespec()->Actual_typespec()->VpiName(), "signed");
  ASSERT_EQ(cast->Operands()->size(), 1);
  EXPECT_EQ(cast->Operands()->at(0)->VpiName(), "a");
}

TEST(VhdlUhdmBuilder, AliasesAndFormalRanges) {
  // numeric_std's idioms: an alias re-ranging a formal, x'range of an
  // unconstrained formal, and a range choice whose bounds do not fold.
  VhdlDesign d({R"(
package p is
  function f(l : bit_vector) return bit_vector;
end package;
package body p is
  function f(l : bit_vector) return bit_vector is
    constant L_LEFT : integer := l'length - 1;
    alias xl : bit_vector(L_LEFT downto 0) is l;
    alias same is l;
    variable r : bit_vector(l'range);
  begin
    r := (L_LEFT downto 0 => '0');
    r(0) := same(0) xor xl(0);
    return r;
  end function;
end package body;
use work.p.all;
entity t is
  port (i : in bit_vector(3 downto 0); o : out bit_vector(3 downto 0));
end entity;
architecture rtl of t is
begin
  o <= f(i);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  const package* p = findNamed<package>(d.get()->AllPackages(), "p");
  ASSERT_NE(p, nullptr);
  const function* f = any_cast<const function*>(p->Task_funcs()->at(0));
  ASSERT_NE(f, nullptr);
  // The re-ranged alias of a constant formal is a constant of that range.
  const parameter* xl = findNamed<parameter>(f->Parameters(), "xl");
  ASSERT_NE(xl, nullptr);
  const param_assign* xa = nullptr;
  for (const param_assign* pa : *f->Param_assigns())
    if (pa->Lhs() == xl) xa = pa;
  ASSERT_NE(xa, nullptr);
  EXPECT_EQ(xa->Rhs()->VpiName(), "l");
  // r's range is l's, whatever its direction.
  const variables* r = findNamed<variables>(f->Variables(), "r");
  ASSERT_NE(r, nullptr);
  const VectorOfrange* rs = nullptr;
  if (auto bt = any_cast<const bit_typespec*>(r->Typespec()->Actual_typespec()))
    rs = bt->Ranges();
  ASSERT_NE(rs, nullptr);
  EXPECT_EQ(rs->at(0)->Left_expr()->VpiName(), "left");
  EXPECT_EQ(rs->at(0)->Right_expr()->VpiName(), "right");
  const VectorOfany* stmts = any_cast<const begin*>(f->Stmt())->Stmts();
  ASSERT_EQ(stmts->size(), 3);
  // (L_LEFT downto 0 => '0'): '0' replicated L_LEFT - 0 + 1 times.
  const operation* rep = any_cast<const operation*>(
      any_cast<const assignment*>(stmts->at(0))->Rhs());
  ASSERT_NE(rep, nullptr);
  EXPECT_EQ(rep->VpiOpType(), vpiMultiConcatOp);
  // A plain alias names the object it renames.
  const operation* x = any_cast<const operation*>(
      any_cast<const assignment*>(stmts->at(1))->Rhs());
  ASSERT_NE(x, nullptr);
  const bit_select* same = any_cast<const bit_select*>(x->Operands()->at(0));
  ASSERT_NE(same, nullptr);
  EXPECT_EQ(same->VpiName(), "l");
  EXPECT_EQ(x->Operands()->at(1)->VpiName(), "xl");
}

TEST(VhdlUhdmBuilder, LiteralsAtTheLimits) {
  // Literals that do not fit are reported, never expanded or thrown on.
  VhdlDesign d(std::vector<std::string_view>{R"(
entity lits is
end entity;
architecture a of lits is
  constant zero  : integer := 0e100000000000;
  constant based : integer := 16#F_F#e1;
  constant huge  : integer := 99999999999999999999;
  constant wide  : bit_vector(3 downto 0) := 32222222222sb"1";
  constant empty : string := d"";
  -- NvcRegress issue731: a decimal bit string wider than 64 bits.
  constant big   : bit_vector(186 downto 0) :=
    d"98234789237429847239487234982347239487239487238947492783";
  constant dzero : bit_vector(3 downto 0) := 4d"0";
begin
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 2);  // huge and wide
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@lits");
  ASSERT_NE(m, nullptr);
  ASSERT_NE(m->Param_assigns(), nullptr);
  std::map<std::string, const any*, std::less<>> rhs;
  for (const param_assign* pa : *m->Param_assigns())
    rhs.emplace(pa->Lhs()->VpiName(), pa->Rhs());
  EXPECT_EQ(constValue(rhs["zero"]), 0);
  EXPECT_EQ(constValue(rhs["based"]), 0xFF * 16);
  EXPECT_NE(any_cast<const unsupported_expr*>(rhs["huge"]), nullptr);
  EXPECT_NE(any_cast<const unsupported_expr*>(rhs["wide"]), nullptr);
  const constant* big = any_cast<const constant*>(rhs["big"]);
  ASSERT_NE(big, nullptr);
  EXPECT_EQ(big->VpiSize(), 187);
  EXPECT_EQ(big->VpiValue(),
            "BIN:1000000000110011110011110100101110010110101110101110010010011"
            "1110010010000001110100100011011011011000101111111100111011101011"
            "01011111100001110111010010110111101111010100000101001110101111");
  const constant* dz = any_cast<const constant*>(rhs["dzero"]);
  ASSERT_NE(dz, nullptr);
  EXPECT_EQ(dz->VpiValue(), "BIN:0000");
}

// A design unit is analyzed into the library of its file (the -map library
// mapping, `work` by default), and `use lib.pkg.all` names the package of
// that library: two libraries may each have a package of the same name.
TEST(VhdlUhdmBuilder, LibraryPackages) {
  VhdlDesign d({{"mylib/util.vhd", R"(
package util is
  constant K : integer := 5;
end package;
)"},
                {"work_util.vhd", R"(
package util is
  constant K : integer := 7;
end package;
)"},
                {"top.vhd", R"(
library mylib;
use mylib.util.all;
entity from_lib is
  port (y : out integer);
end entity;
architecture rtl of from_lib is
begin
  y <= K;
end architecture;

use work.util.all;
entity from_work is
  port (y : out integer);
end entity;
architecture rtl of from_work is
begin
  y <= K;
end architecture;
)"}},
               "library mylib mylib/*.vhd;\n");
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  std::map<std::string, std::string> libs;
  for (const package* p : *d.get()->AllPackages())
    if (p->VpiName() == "util")
      libs[std::string(p->VpiDefName())] = std::string(p->VpiLibrary());
  EXPECT_EQ(libs, (std::map<std::string, std::string>{{"mylib@util", "mylib"},
                                                      {"work@util", "work"}}));
  // Each architecture reads the constant of the package it used.
  for (const auto& [entity, lib, value] :
       {std::tuple<std::string, std::string, int64_t>{"work@from_lib",
                                                      "mylib@util", 5},
        {"work@from_work", "work@util", 7}}) {
    const module_inst* m =
        findNamed<module_inst>(d.get()->AllModules(), entity);
    ASSERT_NE(m, nullptr) << entity;
    ASSERT_NE(m->Cont_assigns(), nullptr) << entity;
    const cont_assign* ca = m->Cont_assigns()->front();
    const ref_obj* r = any_cast<const ref_obj*>(ca->Rhs());
    ASSERT_NE(r, nullptr) << entity;
    const parameter* k = any_cast<const parameter*>(r->Actual_group());
    ASSERT_NE(k, nullptr) << entity;
    const package* owner = any_cast<const package*>(k->VpiParent());
    ASSERT_NE(owner, nullptr) << entity;
    EXPECT_EQ(owner->VpiDefName(), lib) << entity;
    int64_t got = -1;
    if (owner->Param_assigns())
      for (const param_assign* pa : *owner->Param_assigns())
        if (pa->Lhs() == k) got = constValue(pa->Rhs());
    EXPECT_EQ(got, value) << entity;
  }
}

// std_logic_1164 declares the logic types the builder predefines.  Analyzed
// into `ieee`, its declarations are the predefined types, so the design and
// the package share one typespec: a logic vector, not an array of an
// enumeration of nine characters.
TEST(VhdlUhdmBuilder, IeeeLogicTypesArePredefined) {
  VhdlDesign d({{"ieee/std_logic_1164.vhd", R"(
package std_logic_1164 is
  type std_ulogic is ('U', 'X', '0', '1', 'Z', 'W', 'L', 'H', '-');
  type std_ulogic_vector is array (natural range <>) of std_ulogic;
  subtype std_logic is std_ulogic;
  subtype std_logic_vector is std_ulogic_vector;
  function is_one (s : std_ulogic) return boolean;
end package;
package body std_logic_1164 is
  function is_one (s : std_ulogic) return boolean is
  begin
    return s = '1';
  end function;
end package body;
)"},
                {"top.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
entity top is
  port (a : in std_logic_vector(3 downto 0);
        y : out std_logic);
end entity;
architecture rtl of top is
begin
  y <= '1' when is_one(a(0)) else '0';
end architecture;
)"}},
               "library ieee ieee/*.vhd;\n");
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const package* p =
      findNamed<package>(d.get()->AllPackages(), "std_logic_1164");
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(p->VpiDefName(), "ieee@std_logic_1164");
  // No enumeration of its own.
  if (p->Typespecs())
    for (const typespec* ts : *p->Typespecs())
      EXPECT_NE(ts->UhdmType(), uhdmenum_typespec) << ts->VpiName();
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  const port* a = findNamed<port>(m->Ports(), "a");
  ASSERT_NE(a, nullptr);
  ASSERT_NE(a->Typespec(), nullptr);
  const logic_typespec* lt =
      any_cast<const logic_typespec*>(a->Typespec()->Actual_typespec());
  ASSERT_NE(lt, nullptr);
  EXPECT_TRUE(lt->VpiVector() || (lt->Ranges() && !lt->Ranges()->empty()));
}

// Overloads of the same arity that differ only by the types of their
// formals (numeric_std's shift_left, resize, ...): each body completes its
// own declaration, and a call binds to the one its actuals fit.
TEST(VhdlUhdmBuilder, OverloadsByType) {
  VhdlDesign d(std::vector<std::string_view>{R"(
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
package ops is
  function twice (x : unsigned; n : natural) return unsigned;
  function twice (x : signed; n : natural) return signed;
  function twice (x : std_logic_vector; n : natural) return std_logic_vector;
  function neg (x : unsigned) return unsigned;
  function neg (x : signed) return signed;
end package;
package body ops is
  function twice (x : unsigned; n : natural) return unsigned is
  begin
    return shift_left(x, n);
  end function;
  function twice (x : signed; n : natural) return signed is
  begin
    return shift_left(x, n);
  end function;
  function twice (x : std_logic_vector; n : natural) return std_logic_vector is
  begin
    return x;
  end function;
  function neg (x : unsigned) return unsigned is
  begin
    return not x;
  end function;
  function neg (x : signed) return signed is
  begin
    return -x;
  end function;
end package body;
)",
                                             R"(
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
use work.ops.all;
entity top is
  port (a : in std_logic_vector(7 downto 0);
        u, s, v, nu, ns : out std_logic_vector(7 downto 0));
end entity;
architecture rtl of top is
  signal su : unsigned(7 downto 0);
begin
  su <= unsigned(a);
  u <= std_logic_vector(twice(su, 1));
  s <= std_logic_vector(twice(signed(a), 1));
  v <= twice(a, 1);
  -- One argument inside a conversion: parsed as a conversion function.
  nu <= std_logic_vector(neg(su));
  ns <= std_logic_vector(neg(signed(a)));
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const package* p = findNamed<package>(d.get()->AllPackages(), "ops");
  ASSERT_NE(p, nullptr);
  ASSERT_NE(p->Task_funcs(), nullptr);
  // The function each body built, by the type of its first formal.
  std::map<std::string, const function*> bodies;
  for (const task_func* tf : *p->Task_funcs())
    if (const function* f = any_cast<const function*>(tf))
      if (f->Io_decls() && !f->Io_decls()->empty() &&
          f->Io_decls()->front()->Typespec())
        bodies[StrCat(
            f->VpiName(), ":",
            f->Io_decls()->front()->Typespec()->Actual_typespec()->VpiName())] =
            f;
  ASSERT_EQ(bodies.size(), 5u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  ASSERT_NE(m->Cont_assigns(), nullptr);
  // Each output's call, found under its assignment.
  std::map<std::string, const function*> calls;
  for (const cont_assign* ca : *m->Cont_assigns()) {
    const std::string lhs(ca->Lhs()->VpiName());
    const any* x = ca->Rhs();
    if (const operation* op = any_cast<const operation*>(x))
      x = op->Operands()->front();  // std_logic_vector(...)
    if (const func_call* fc = any_cast<const func_call*>(x))
      calls[lhs] = fc->Function();
  }
  EXPECT_EQ(calls["u"], bodies["twice:unsigned"]);
  EXPECT_EQ(calls["s"], bodies["twice:signed"]);
  EXPECT_EQ(calls["v"], bodies["twice:std_logic_vector"]);
  EXPECT_EQ(calls["nu"], bodies["neg:unsigned"]);
  EXPECT_EQ(calls["ns"], bodies["neg:signed"]);
}

// A library compiled once (as PrecompileIEEE does for ieee) and installed
// in the precompiled directory: a design that names one of its packages
// without its sources restores it, and calls and constants bind to it.
TEST(VhdlUhdmBuilder, PrecompiledLibrary) {
  constexpr std::string_view kLibrary = R"(
package numeric_mini is
  constant WIDTH : natural := 6;
  function inc (x : unsigned) return unsigned;
  function inc (x : signed) return signed;
end package;
package body numeric_mini is
  function inc (x : unsigned) return unsigned is
  begin
    return x + 1;
  end function;
  function inc (x : signed) return signed is
  begin
    return x - 1;
  end function;
end package body;
)";
  constexpr std::string_view kTop = R"(
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
use ieee.numeric_mini.all;
entity top is
  port (a : in std_logic_vector(7 downto 0);
        y : out std_logic_vector(7 downto 0);
        k : out integer);
end entity;
architecture rtl of top is
begin
  y <= std_logic_vector(inc(signed(a)));
  k <= WIDTH;
end architecture;
)";
  VhdlDesign lib({{"ieee/numeric_mini.vhd", kLibrary}},
                 "library ieee ieee/*.vhd;\n");
  ASSERT_NE(lib.get(), nullptr);
  ASSERT_TRUE(fs::exists(lib.uhdm()));

  for (const bool allowed : {true, false}) {
    VhdlDesign::Options options;
    options.precompiledLibrary = "ieee";
    options.precompiledUhdm = lib.uhdm();
    if (!allowed) options.args.push_back("-noprecompiledcache");
    VhdlDesign d({{"top.vhd", kTop}}, {}, options);
    ASSERT_NE(d.get(), nullptr);
    EXPECT_EQ(d.errors(), 0u);
    const package* p =
        findNamed<package>(d.get()->AllPackages(), "numeric_mini");
    EXPECT_EQ(p != nullptr, allowed);
    const module_inst* m =
        findNamed<module_inst>(d.get()->AllModules(), "work@top");
    ASSERT_NE(m, nullptr);
    ASSERT_NE(m->Cont_assigns(), nullptr);
    const function* called = nullptr;
    const any* width = nullptr;
    for (const cont_assign* ca : *m->Cont_assigns()) {
      const any* x = ca->Rhs();
      if (const operation* op = any_cast<const operation*>(x))
        x = op->Operands()->front();  // std_logic_vector(...)
      if (const func_call* fc = any_cast<const func_call*>(x))
        called = fc->Function();
      if (const ref_obj* r = any_cast<const ref_obj*>(x))
        width = r->Actual_group();
    }
    if (!allowed) {
      EXPECT_EQ(called, nullptr);
      continue;
    }
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(p->VpiDefName(), "ieee@numeric_mini");
    EXPECT_EQ(p->VpiParent(), d.get());
    // The SIGNED overload, from the restored package.
    ASSERT_NE(called, nullptr);
    EXPECT_EQ(called->VpiParent(), p);
    ASSERT_NE(called->Io_decls(), nullptr);
    EXPECT_EQ(
        called->Io_decls()->front()->Typespec()->Actual_typespec()->VpiName(),
        "signed");
    // The constant, from the restored package.
    const parameter* k = any_cast<const parameter*>(width);
    ASSERT_NE(k, nullptr);
    EXPECT_EQ(k->VpiParent(), p);
  }
}

// A package body's declarations are its own (LRM 4.8): `use lits.all` does
// not see them, built from source or restored from a precompiled library.
// std_logic_1164's body declares `type MVL9plus is ('U', 'X', '0', ...)`;
// leaked, `rst = '0'` compared with that literal instead of std_ulogic's.
TEST(VhdlUhdmBuilder, BodyDeclarationsArePrivate) {
  constexpr std::string_view kPackage = R"(
library ieee;
use ieee.std_logic_1164.all;
package lits is
  constant ONE : std_logic := '1';
  function pass (x : std_logic) return std_logic;
end package;
package body lits is
  type tri is ('0', '1', 'Z');
  constant HIDDEN : tri := 'Z';
  function pass (x : std_logic) return std_logic is
  begin
    if HIDDEN = 'Z' then
      return x;
    end if;
    return '0';
  end function;
end package body;
)";
  auto top = [](std::string_view library) {
    return StrCat(R"(
library ieee;
use ieee.std_logic_1164.all;
)",
                  "use ", library, R"(.lits.all;
entity top is
  port (a : in std_logic;
        y : out std_logic);
end entity;
architecture rtl of top is
begin
  y <= pass(a) when a = '0' else ONE;
end architecture;
)");
  };
  // The literal `'0'` of the comparison in top.
  auto zeroOf = [](const VhdlDesign& d) -> const any* {
    const module_inst* m =
        findNamed<module_inst>(d.get()->AllModules(), "work@top");
    if (m == nullptr || m->Cont_assigns() == nullptr) return nullptr;
    const any* found = nullptr;
    std::function<void(const any*)> visit = [&](const any* x) {
      if (const operation* op = any_cast<const operation*>(x)) {
        if (op->VpiOpType() == vpiEqOp && op->Operands()->size() == 2)
          found = op->Operands()->back();
        else if (op->Operands())
          for (const any* o : *op->Operands()) visit(o);
      }
    };
    for (const cont_assign* ca : *m->Cont_assigns()) visit(ca->Rhs());
    return found;
  };

  {
    VhdlDesign d({{"lits.vhd", kPackage}, {"top.vhd", top("work")}});
    ASSERT_NE(d.get(), nullptr);
    EXPECT_EQ(d.errors(), 0u);
    const any* zero = zeroOf(d);
    ASSERT_NE(zero, nullptr);
    EXPECT_NE(any_cast<const constant*>(zero), nullptr) << zero->UhdmType();
  }

  VhdlDesign lib({{"ieee/lits.vhd", kPackage}}, "library ieee ieee/*.vhd;\n");
  ASSERT_NE(lib.get(), nullptr);
  ASSERT_TRUE(fs::exists(lib.uhdm()));
  VhdlDesign::Options options;
  options.precompiledLibrary = "ieee";
  options.precompiledUhdm = lib.uhdm();
  VhdlDesign d({{"top.vhd", top("ieee")}}, {}, options);
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(findNamed<package>(d.get()->AllPackages(), "lits"), nullptr);
  const any* zero = zeroOf(d);
  ASSERT_NE(zero, nullptr);
  EXPECT_NE(any_cast<const constant*>(zero), nullptr) << zero->UhdmType();
}

// The IEEE library the build precompiles (PrecompileIEEE): numeric_std's
// subprograms bind by the types of their actuals, with no IEEE source given.
TEST(VhdlUhdmBuilder, PrecompiledIeee) {
  const fs::path ieee =
      FileSystem::getProgramPath().parent_path() / "pkg" / "ieee" / "ieee.uhdm";
  if (!fs::exists(ieee)) GTEST_SKIP() << "no " << ieee << " (PrecompileIEEE)";
  VhdlDesign::Options options;
  options.precompiledLibrary = "ieee";
  options.precompiledUhdm = ieee;
  VhdlDesign d({{"top.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
entity top is
  port (a : in std_logic_vector(7 downto 0);
        n : in integer range 0 to 7;
        y : out std_logic_vector(7 downto 0);
        z : out std_logic_vector(11 downto 0);
        b : out std_logic);
end entity;
architecture rtl of top is
begin
  y <= std_logic_vector(shift_left(unsigned(a), n));
  z <= std_logic_vector(resize(signed(a), 12));
  b <= '1' when to_integer(unsigned(a)) = 200 else '0';
end architecture;
)"}},
               {}, options);
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  // Every call of the architecture, with the type of its first formal.
  std::map<std::string, std::string> calls;
  std::function<void(const any*)> visit = [&](const any* x) {
    if (x == nullptr) return;
    if (const func_call* fc = any_cast<const func_call*>(x)) {
      const function* f = fc->Function();
      std::string what = "unbound";
      if (f && f->Io_decls() && !f->Io_decls()->empty() &&
          f->Io_decls()->front()->Typespec())
        what = StrCat(
            any_cast<const package*>(f->VpiParent())
                ? any_cast<const package*>(f->VpiParent())->VpiDefName()
                : std::string_view("?"),
            ":",
            f->Io_decls()->front()->Typespec()->Actual_typespec()->VpiName());
      calls[std::string(fc->VpiName())] = what;
      if (fc->Tf_call_args())
        for (const any* a : *fc->Tf_call_args()) visit(a);
    } else if (const operation* op = any_cast<const operation*>(x)) {
      if (op->Operands())
        for (const any* o : *op->Operands()) visit(o);
    }
  };
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  ASSERT_NE(m->Cont_assigns(), nullptr);
  for (const cont_assign* ca : *m->Cont_assigns()) visit(ca->Rhs());
  EXPECT_EQ(calls["shift_left"], "ieee@numeric_std:unresolved_unsigned");
  EXPECT_EQ(calls["resize"], "ieee@numeric_std:unresolved_signed");
  EXPECT_EQ(calls["to_integer"], "ieee@numeric_std:unresolved_unsigned");
}

// A generate the definition cannot decide -- its condition, choice or range
// reads a generic with no default -- is decided by each instance, and is not
// an error of the definition (Neorv32's `if (AWIDTH > 0) generate`).  An
// instance that still cannot decide it reports it.
TEST(VhdlUhdmBuilder, GenerateOnGenericWithoutDefault) {
  constexpr std::string_view kLeaf = R"(
library ieee;
use ieee.std_logic_1164.all;
entity leaf is
  generic (AW : natural);
  port (a : in std_logic_vector(3 downto 0); y : out std_logic_vector(3 downto 0));
end entity;
architecture rtl of leaf is
begin
  big: if AW > 0 generate
    y <= a;
  else generate
    y <= not a;
  end generate;
  pick: case AW generate
    when 0 => begin end;
    when others => begin end;
  end generate;
  bits: for i in 0 to AW - 1 generate
  end generate;
end architecture;
)";
  constexpr std::string_view kTop = R"(
library ieee;
use ieee.std_logic_1164.all;
entity top is
  port (a : in std_logic_vector(3 downto 0);
        y0, y1 : out std_logic_vector(3 downto 0));
end entity;
architecture rtl of top is
begin
  u0: entity work.leaf generic map (AW => 0) port map (a, y0);
  u1: entity work.leaf generic map (AW => 3) port map (a, y1);
end architecture;
)";
  {
    VhdlDesign d({{"leaf.vhd", kLeaf}, {"top.vhd", kTop}});
    ASSERT_NE(d.get(), nullptr);
    EXPECT_EQ(d.errors(), 0u);
    ASSERT_NE(d.get()->TopModules(), nullptr);
    const module_inst* top = d.get()->TopModules()->at(0);
    ASSERT_NE(top->Modules(), nullptr);
    std::map<std::string, size_t> bits;
    for (const module_inst* u : *top->Modules()) {
      // The if-generate keeps one alternative, named by its label.
      ASSERT_NE(u->Gen_scope_arrays(), nullptr);
      EXPECT_NE(findNamed<gen_scope_array>(u->Gen_scope_arrays(), "big"),
                nullptr);
      size_t n = 0;
      for (const gen_scope_array* ga : *u->Gen_scope_arrays())
        if (std::string_view(ga->VpiName()).substr(0, 5) == "bits[") n++;
      bits[std::string(u->VpiName())] = n;
    }
    EXPECT_EQ(bits["u0"], 0u);
    EXPECT_EQ(bits["u1"], 3u);
  }
  {
    // Nothing gives AW a value: the entity is no root of a hierarchy (LRM
    // 14.2), only a definition.
    VhdlDesign d(std::vector<std::pair<std::string, std::string_view>>{
        {"leaf.vhd", kLeaf}});
    ASSERT_NE(d.get(), nullptr);
    EXPECT_EQ(d.errors(), 0u);
    EXPECT_NE(findNamed<module_inst>(d.get()->AllModules(), "work@leaf"),
              nullptr);
    EXPECT_TRUE(d.get()->TopModules() == nullptr ||
                d.get()->TopModules()->empty());
  }
  {
    // Asked for as the top, it is elaborated, and its generates reported.
    VhdlDesign::Options options;
    options.args = {"-top", "leaf"};
    VhdlDesign d(
        std::vector<std::pair<std::string, std::string_view>>{
            {"leaf.vhd", kLeaf}},
        {}, options);
    ASSERT_NE(d.get(), nullptr);
    EXPECT_GT(d.errors(), 0u);
  }
}

// The if-generate conditions of GHDL's gna/issue151, issue1655 and issue2544:
// an attribute of an unconstrained port, a boolean generic compared to TRUE,
// an integer generic compared to 0 with elsif / else alternatives.  Each
// instance decides them with its own actuals and keeps the alternative they
// select; the definition, whose generics have no default, keeps none and
// reports nothing.  An instance bound with no actual for such a generic
// (issue1655's endat_tb: a component without generics, bound by a
// configuration specification) is reported for that, at the binding, as
// GHDL does ("no actual for generic"); the generates it leaves undecided are
// not reported again.
TEST(VhdlUhdmBuilder, IfGenerateConditionsDecidedPerInstance) {
  constexpr std::string_view kWidth = R"(
library ieee;
use ieee.std_logic_1164.all;
entity width_sel is
  port (in_vec : in std_logic_vector; a : out integer);
end entity;
architecture rtl of width_sel is
begin
  narrow : if in_vec'length <= 2 generate
    a <= 2;
  end generate;
  wide : if in_vec'length > 2 generate
    a <= 3;
  end generate;
end architecture;
)";
  constexpr std::string_view kOpt = R"(
library ieee;
use ieee.std_logic_1164.all;
entity opt is
  generic (EN : boolean; N : natural);
  port (o, p : out integer);
end entity;
architecture rtl of opt is
begin
  on_g : if EN = TRUE generate
    o <= 1;
  end generate;
  off_g : if EN = FALSE generate
    o <= 0;
  end generate;
  dly : if N = 0 generate
    p <= 10;
  elsif N = 1 generate
    p <= 11;
  else generate
    p <= 12;
  end generate;
end architecture;
)";
  constexpr std::string_view kTop = R"(
library ieee;
use ieee.std_logic_1164.all;
entity top is
  port (v4 : in std_logic_vector(3 downto 0);
        v2 : in std_logic_vector(1 downto 0);
        a4, a2, o0, p0, o1, p1, o2, p2 : out integer);
end entity;
architecture rtl of top is
begin
  w4 : entity work.width_sel port map (in_vec => v4, a => a4);
  w2 : entity work.width_sel port map (in_vec => v2, a => a2);
  m0 : entity work.opt generic map (EN => TRUE, N => 0) port map (o0, p0);
  m1 : entity work.opt generic map (EN => FALSE, N => 1) port map (o1, p1);
  m2 : entity work.opt generic map (EN => TRUE, N => 5) port map (o2, p2);
end architecture;
)";
  // The labels of the generates an instance kept, each with the line of the
  // statement it holds (which alternative of `dly` was taken).
  auto kept = [](const module_inst* m) {
    std::map<std::string, int> out;
    if (m->Gen_scope_arrays() == nullptr) return out;
    for (const gen_scope_array* ga : *m->Gen_scope_arrays()) {
      int line = 0;
      if (ga->Gen_scopes() && !ga->Gen_scopes()->empty()) {
        const gen_scope* gs = ga->Gen_scopes()->front();
        if (gs->Cont_assigns() && !gs->Cont_assigns()->empty())
          line = gs->Cont_assigns()->front()->VpiLineNo();
      }
      out[std::string(ga->VpiName())] = line;
    }
    return out;
  };
  using Kept = std::map<std::string, int>;
  {
    VhdlDesign d({{"width.vhd", kWidth}, {"opt.vhd", kOpt}, {"top.vhd", kTop}});
    ASSERT_NE(d.get(), nullptr);
    EXPECT_EQ(d.errors(), 0u);
    // The definitions decide nothing: `opt` has no defaults, and the length
    // of `in_vec` is its actual's.
    const module_inst* def =
        findNamed<module_inst>(d.get()->AllModules(), "work@opt");
    ASSERT_NE(def, nullptr);
    EXPECT_TRUE(kept(def).empty());
    ASSERT_NE(d.get()->TopModules(), nullptr);
    ASSERT_EQ(d.get()->TopModules()->size(), 1u);
    const module_inst* top = d.get()->TopModules()->at(0);
    ASSERT_NE(top->Modules(), nullptr);
    std::map<std::string, Kept> inst;
    for (const module_inst* u : *top->Modules())
      inst[std::string(u->VpiName())] = kept(u);
    EXPECT_EQ(inst["w4"], (Kept{{"wide", 13}}));
    EXPECT_EQ(inst["w2"], (Kept{{"narrow", 10}}));
    EXPECT_EQ(inst["m0"], (Kept{{"on_g", 11}, {"dly", 17}}));
    EXPECT_EQ(inst["m1"], (Kept{{"off_g", 14}, {"dly", 19}}));
    EXPECT_EQ(inst["m2"], (Kept{{"on_g", 11}, {"dly", 21}}));
  }
  {
    constexpr std::string_view kUnbound = R"(
entity tb is
end entity;
architecture rtl of tb is
  component opt
    port (o, p : out integer);
  end component;
  for u : opt use entity work.opt(rtl);
  signal o, p : integer;
begin
  u : opt port map (o, p);
end architecture;
)";
    VhdlDesign d({{"opt.vhd", kOpt}, {"tb.vhd", kUnbound}});
    ASSERT_NE(d.get(), nullptr);
    EXPECT_EQ(d.reports(ErrorDefinition::ELAB_NO_GENERIC_ACTUAL),
              (std::vector<std::string>{"\"EN\" of entity \"opt\"",
                                        "\"N\" of entity \"opt\""}));
    EXPECT_TRUE(d.reports(ErrorDefinition::UHDM_UNSUPPORTED_STMT).empty());
    EXPECT_EQ(d.errors(), 2u);
  }
}

// LRM 6.5.6.2: a generic without a default must have an actual.  Reported at
// the instance, for the generics of the unit it instantiates, and for the
// entity a component is bound to, at the binding, as GHDL reports them (gna
// issue1655 repro, repro1).  The generates the generic leaves undecided are
// that error, not another one.
TEST(VhdlUhdmBuilder, NoActualForGeneric) {
  constexpr std::string_view kChild = R"(
entity child is
  generic (v : natural; w : natural := 3; type t;
           function f (x : integer) return integer is <>);
  port (i : in bit := '0'; o : out integer);
end entity;
architecture rtl of child is
begin
  g : if v > 5 generate
    o <= w;
  end generate;
end architecture;
)";
  auto run = [&](std::string_view top) {
    auto d = std::make_unique<VhdlDesign>(
        std::vector<std::pair<std::string, std::string_view>>{
            {"child.vhd", kChild}, {"top.vhd", top}});
    EXPECT_NE(d->get(), nullptr);
    EXPECT_TRUE(d->reports(ErrorDefinition::UHDM_UNSUPPORTED_STMT).empty());
    return d;
  };
  using R = std::vector<std::string>;
  {
    // An entity instantiation without v and t; then one with v open.
    auto d = run(R"(
entity top is
end entity;
architecture rtl of top is
  signal o0, o1 : integer;
begin
  u0 : entity work.child port map (o => o0);
  u1 : entity work.child generic map (v => open, t => bit) port map (o => o1);
end architecture;
)");
    R r = d->reports(ErrorDefinition::ELAB_NO_GENERIC_ACTUAL);
    std::sort(r.begin(), r.end());
    EXPECT_EQ(r, (R{"\"t\" of entity \"child\"", "\"v\" of entity \"child\"",
                    "\"v\" of entity \"child\""}));
    EXPECT_EQ(d->errors(), 3u);
  }
  {
    // A component that declares v without a default and is not given one:
    // the component's generic is reported, not the entity's again.  Its
    // other generics are given, by position.
    auto d = run(R"(
entity top is
end entity;
architecture rtl of top is
  component child is
    generic (v : natural; w : natural := 3; type t);
    port (i : in bit := '0'; o : out integer);
  end component;
  signal o0 : integer;
begin
  u0 : child generic map (w => 4, t => bit) port map (o => o0);
end architecture;
)");
    EXPECT_EQ(d->reports(ErrorDefinition::ELAB_NO_GENERIC_ACTUAL),
              (R{"\"v\" of component \"child\""}));
    EXPECT_EQ(d->errors(), 1u);
  }
  {
    // A design that gives every generic its actual: by position, by name in
    // another case, through a component's default, through a binding's
    // generic map; w left open or out, as its default allows; f by its
    // default, the box.
    auto d = run(R"(
entity top is
end entity;
architecture rtl of top is
  component child is
    generic (v : natural := 7; type t);
    port (i : in bit := '0'; o : out integer);
  end component;
  component other is
    generic (n : natural);
    port (o : out integer);
  end component;
  for u3 : other use entity work.child
    generic map (v => n, t => integer) port map (o => o);
  signal o0, o1, o2, o3 : integer;
begin
  u0 : entity work.child generic map (6, open, bit) port map (open, o0);
  u1 : entity work.child generic map (V => 1, T => bit) port map (o => o1);
  u2 : child generic map (t => bit) port map (o => o2);
  u3 : other generic map (n => 9) port map (o => o3);
end architecture;
)");
    EXPECT_TRUE(d->reports(ErrorDefinition::ELAB_NO_GENERIC_ACTUAL).empty());
    EXPECT_TRUE(d->reports(ErrorDefinition::ELAB_NO_FORMAL).empty());
    EXPECT_EQ(d->errors(), 0u);
  }
  {
    // Incremental binding (LRM 7.3.2.1, Ashenden figures 13-20 / 13-22):
    // the configuration specification binds the ports, the configuration
    // declaration gives the generics.  Not read, and not reported (the
    // generate the generics decide still is, as before).
    VhdlDesign d({{"child.vhd", kChild}, {"top.vhd", R"(
entity top is
end entity;
architecture rtl of top is
  component other is
    generic (n : natural := 1);
    port (o : out integer);
  end component;
  for u0 : other use entity work.child port map (o => o);
  signal o0 : integer;
begin
  u0 : other port map (o => o0);
end architecture;
configuration cfg of top is
  for rtl
    for u0 : other
      generic map (v => 6, t => bit);
    end for;
  end for;
end configuration;
)"}});
    ASSERT_NE(d.get(), nullptr);
    EXPECT_TRUE(d.reports(ErrorDefinition::ELAB_NO_GENERIC_ACTUAL).empty());
  }
}

// LRM 6.5.7.1: the formal of a named association is a generic, or a port, of
// the unit.  One that is not is reported (gna issue2544's tb-crash misspells
// num_delay_cycles), and what it leaves without an actual is that error, not
// another one.  Names are compared without case.
TEST(VhdlUhdmBuilder, NoFormalInMap) {
  constexpr std::string_view kDelay = R"(
entity dly is
  generic (NUM_DELAY_CYCLES : natural);
  port (i : in bit; o : out bit);
end entity;
architecture rtl of dly is
begin
  g0 : if NUM_DELAY_CYCLES = 0 generate
    o <= i;
  end generate;
end architecture;
)";
  auto run = [&](std::string_view top) {
    auto d = std::make_unique<VhdlDesign>(
        std::vector<std::pair<std::string, std::string_view>>{
            {"dly.vhd", kDelay}, {"top.vhd", top}});
    EXPECT_NE(d->get(), nullptr);
    EXPECT_TRUE(d->reports(ErrorDefinition::UHDM_UNSUPPORTED_STMT).empty());
    EXPECT_TRUE(d->reports(ErrorDefinition::ELAB_NO_GENERIC_ACTUAL).empty());
    return d;
  };
  using R = std::vector<std::string>;
  {
    auto d = run(R"(
entity top is
end entity;
architecture rtl of top is
  signal a, b : bit;
begin
  u0 : entity work.dly generic map (num_delay_cycle => 2)
       port map (i => a, o => b);
end architecture;
)");
    EXPECT_EQ(d->reports(ErrorDefinition::ELAB_NO_FORMAL),
              (R{"generic \"num_delay_cycle\" in entity \"dly\""}));
    EXPECT_EQ(d->errors(), 1u);
  }
  {
    // A port of an entity; a generic and a port of a component; a generic
    // of the entity in a configuration specification's map.
    auto d = run(R"(
entity top is
end entity;
architecture rtl of top is
  component dly is
    generic (NUM_DELAY_CYCLES : natural);
    port (i : in bit; o : out bit);
  end component;
  component dly2 is
    generic (n : natural);
    port (i : in bit; o : out bit);
  end component;
  for u2 : dly2 use entity work.dly generic map (cycles => n);
  signal a, b, c, e, f : bit;
begin
  u0 : entity work.dly generic map (1) port map (i => a, q => b);
  u1 : dly generic map (Num_Delay => 1) port map (i => a, oo => c);
  u2 : dly2 generic map (n => 1) port map (i => a, o => e);
end architecture;
)");
    R r = d->reports(ErrorDefinition::ELAB_NO_FORMAL);
    std::sort(r.begin(), r.end());
    EXPECT_EQ(r, (R{"generic \"Num_Delay\" in component \"dly\"",
                    "generic \"cycles\" in entity \"dly\"",
                    "port \"oo\" in component \"dly\"",
                    "port \"q\" in entity \"dly\""}));
    EXPECT_EQ(d->errors(), 4u);
  }
  {
    // The same names in other cases, by position, open: all formals.
    auto d = run(R"(
entity top is
end entity;
architecture rtl of top is
  component dly is
    generic (NUM_DELAY_CYCLES : natural);
    port (i : in bit; o : out bit);
  end component;
  signal a, b, c : bit;
begin
  u0 : entity work.dly generic map (Num_Delay_Cycles => 0)
       port map (I => a, O => b);
  u1 : dly generic map (1) port map (a, open);
  u2 : dly generic map (num_delay_cycles => 2) port map (i => a, o => c);
end architecture;
)");
    EXPECT_TRUE(d->reports(ErrorDefinition::ELAB_NO_FORMAL).empty());
    EXPECT_EQ(d->errors(), 0u);
  }
  {
    // Two entities of one name in two libraries (GHDL synth/issue3094): the
    // instance's may not be the one the builder keeps, and is not checked.
    VhdlDesign d({{"lib_a/ent.vhd", R"(
entity de is
  port (a : in bit; b : out bit);
end entity;
architecture rtl of de is
begin
  b <= not a;
end architecture;
)"},
                  {"lib_b/ent.vhd", R"(
entity de is
  port (x : in bit; y : out bit);
end entity;
architecture rtl of de is
begin
  y <= x;
end architecture;
)"},
                  {"top.vhd", R"(
library lib_a, lib_b;
entity top is
  port (i : in bit; o1, o2 : out bit);
end entity;
architecture rtl of top is
begin
  ua : entity lib_a.de port map (a => i, b => o1);
  ub : entity lib_b.de port map (x => i, y => o2);
end architecture;
)"}},
                 "library lib_a lib_a/*.vhd;\nlibrary lib_b lib_b/*.vhd;\n");
    ASSERT_NE(d.get(), nullptr);
    EXPECT_TRUE(d.reports(ErrorDefinition::ELAB_NO_FORMAL).empty());
  }
}

// GHDL gna/issue151: an entity with a port that is unconstrained and has no
// default cannot be at the top of a design (LRM 14.2).  It is no root of a
// hierarchy, as an entity with a generic without a default is not; asked
// for as the top, it is reported, as GHDL does, and elaborated, the
// generates its port leaves undecided not reported again.
TEST(VhdlUhdmBuilder, UnconstrainedPortAtTop) {
  constexpr std::string_view kTest = R"(
library ieee;
use ieee.std_logic_1164.all;
entity test is
  port (in_vec : in std_logic_vector; a : out natural);
end entity;
architecture rtl of test is
begin
  gen2 : if in_vec'length <= 2 generate
    a <= 2;
  end generate;
end architecture;
)";
  {
    VhdlDesign d(std::vector<std::pair<std::string, std::string_view>>{
        {"test.vhd", kTest}});
    ASSERT_NE(d.get(), nullptr);
    EXPECT_EQ(d.errors(), 0u);
    EXPECT_NE(findNamed<module_inst>(d.get()->AllModules(), "work@test"),
              nullptr);
    EXPECT_TRUE(d.get()->TopModules() == nullptr ||
                d.get()->TopModules()->empty());
  }
  {
    VhdlDesign::Options options;
    options.args = {"-top", "test"};
    VhdlDesign d(
        std::vector<std::pair<std::string, std::string_view>>{
            {"test.vhd", kTest}},
        {}, options);
    ASSERT_NE(d.get(), nullptr);
    EXPECT_EQ(d.reports(ErrorDefinition::ELAB_UNCONSTRAINED_TOP_PORT),
              (std::vector<std::string>{
                  "\"test\", whose port \"in_vec\" is unconstrained and has "
                  "no default value"}));
    EXPECT_TRUE(d.reports(ErrorDefinition::UHDM_UNSUPPORTED_STMT).empty());
    EXPECT_EQ(d.errors(), 1u);
    ASSERT_NE(d.get()->TopModules(), nullptr);
    EXPECT_EQ(d.get()->TopModules()->size(), 1u);
  }
  {
    // A default constrains it: a root.
    VhdlDesign d(std::vector<std::string_view>{R"(
library ieee;
use ieee.std_logic_1164.all;
entity test is
  port (in_vec : in std_logic_vector := "0000"; a : out natural);
end entity;
architecture rtl of test is
begin
  a <= in_vec'length;
end architecture;
)"});
    ASSERT_NE(d.get(), nullptr);
    EXPECT_EQ(d.errors(), 0u);
    ASSERT_NE(d.get()->TopModules(), nullptr);
    EXPECT_EQ(d.get()->TopModules()->size(), 1u);
  }
}

// An attribute name where a range or a subtype is expected (LRM 16.2):
// x'range(N) names the N-th index, x'subtype the subtype of x, x'element the
// element subtype of the array x.
TEST(VhdlUhdmBuilder, AttributeRangesAndSubtypes) {
  VhdlDesign d(std::vector<std::string_view>{R"(
library ieee;
use ieee.std_logic_1164.all;
package p is
  type t_slm is array (natural range <>, natural range <>) of std_logic;
  type t_slvv is array (natural range <>) of std_logic_vector(7 downto 0);
  function row (m : t_slm; r : natural) return std_logic_vector;
  function first (vv : t_slvv) return std_logic_vector;
end package;
package body p is
  function row (m : t_slm; r : natural) return std_logic_vector is
    variable res : std_logic_vector(m'range(2));
  begin
    for i in m'range(2) loop
      res(i) := m(r, i);
    end loop;
    return res;
  end function;
  function first (vv : t_slvv) return std_logic_vector is
    variable e : vv'element;
    variable idx : integer range vv'range;
    variable cp : vv'subtype;
  begin
    cp := vv;
    idx := vv'low;
    e := cp(idx);
    return e;
  end function;
end package body;
library ieee;
use ieee.std_logic_1164.all;
use work.p.all;
entity top is
  port (a : in std_logic_vector(7 downto 0);
        y, w : out std_logic_vector(7 downto 0));
end entity;
architecture rtl of top is
  signal m : t_slm(0 to 1, 5 downto 2);
  signal vv : t_slvv(0 to 1);
  signal s : a'subtype;
  signal u : std_logic_vector(m'range(2));
  signal v : std_logic_vector(m'range(1));
  signal r : std_logic_vector(m'reverse_range(2));
  signal e : vv'element;
begin
  s <= a;
  e <= s;
  y <= e;
  w <= first(vv);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  auto bounds = [&](std::string_view name) -> std::pair<int64_t, int64_t> {
    const net* n = findNamed<net>(m->Nets(), name);
    if (n == nullptr || n->Typespec() == nullptr) return {-1, -1};
    const logic_typespec* lt =
        any_cast<const logic_typespec*>(n->Typespec()->Actual_typespec());
    if (lt == nullptr || lt->Ranges() == nullptr) return {-2, -2};
    return {constValue(lt->Ranges()->at(0)->Left_expr()),
            constValue(lt->Ranges()->at(0)->Right_expr())};
  };
  using B = std::pair<int64_t, int64_t>;
  EXPECT_EQ(bounds("s"), B(7, 0));  // a'subtype
  EXPECT_EQ(bounds("u"), B(5, 2));  // the second index of m
  EXPECT_EQ(bounds("v"), B(0, 1));  // the first
  EXPECT_EQ(bounds("r"), B(2, 5));
  EXPECT_EQ(bounds("e"), B(7, 0));  // vv'element
}

// A block statement is a scope of its own; one with no generic or port
// clause was reported as unsupported, the grammar's header rule matching
// nothing too.
TEST(VhdlUhdmBuilder, BlockStatements) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity e is
  port (a, b : in bit; y, z : out bit);
end entity;
architecture rtl of e is
begin
  blk : block
    signal t : bit;
  begin
    t <= a and b;
    y <= t;
    inner : block is
      signal t : bit;
    begin
      t <= a or b;
      z <= t;
    end block inner;
  end block blk;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@e");
  ASSERT_NE(m, nullptr);
  const gen_scope_array* blk =
      findNamed<gen_scope_array>(m->Gen_scope_arrays(), "blk");
  ASSERT_NE(blk, nullptr);
  const gen_scope* gs = blk->Gen_scopes()->at(0);
  EXPECT_NE(findNamed<net>(gs->Nets(), "t"), nullptr);
  ASSERT_NE(gs->Cont_assigns(), nullptr);
  EXPECT_EQ(gs->Cont_assigns()->size(), 2u);
  const gen_scope_array* inner =
      findNamed<gen_scope_array>(gs->Gen_scope_arrays(), "inner");
  ASSERT_NE(inner, nullptr);
  EXPECT_EQ(inner->Gen_scopes()->at(0)->VpiFullName(), "work@e.blk.inner");

  // A block's own generics and ports: a generic is a constant of the
  // block, a port a signal of it, assigned from or to its actual.
  VhdlDesign g(std::vector<std::string_view>{R"(
entity e is
  port (a : in bit_vector(3 downto 0); y : out bit_vector(3 downto 0));
end entity;
architecture rtl of e is
begin
  blk : block
    generic (W : natural := 2);
    generic map (W => 4);
    port (i : in bit_vector(W - 1 downto 0);
          k : in bit_vector(3 downto 0) := "1010";
          o : out bit_vector(W - 1 downto 0));
    port map (i => a, o => y);
  begin
    o <= i xor k;
  end block;
end architecture;
)"});
  ASSERT_NE(g.get(), nullptr);
  EXPECT_EQ(g.errors(), 0u);
  const module_inst* gm =
      findNamed<module_inst>(g.get()->AllModules(), "work@e");
  ASSERT_NE(gm, nullptr);
  const gen_scope* bs =
      findNamed<gen_scope_array>(gm->Gen_scope_arrays(), "blk")
          ->Gen_scopes()
          ->at(0);
  ASSERT_NE(bs->Param_assigns(), nullptr);
  EXPECT_EQ(constValue(bs->Param_assigns()->at(0)->Rhs()), 4);
  ASSERT_NE(bs->Nets(), nullptr);
  EXPECT_EQ(bs->Nets()->size(), 3u);
  // i <= a, y <= o, k <= "1010", and the block's own statement.
  ASSERT_NE(bs->Cont_assigns(), nullptr);
  ASSERT_EQ(bs->Cont_assigns()->size(), 4u);
  auto names = [](const cont_assign* ca) {
    return StrCat(ca->Lhs()->VpiName(), "=", ca->Rhs()->VpiName());
  };
  EXPECT_EQ(names(bs->Cont_assigns()->at(0)), "i=a");
  EXPECT_EQ(names(bs->Cont_assigns()->at(1)), "y=o");
  EXPECT_EQ(bs->Cont_assigns()->at(2)->Lhs()->VpiName(), "k");
}

TEST(VhdlUhdmBuilder, PartialPortAssociation) {
  constexpr std::string_view kLeaf = R"(
library ieee;
use ieee.std_logic_1164.all;
entity leaf is
  port (bus_i : in  std_logic_vector(3 downto 0);
        up_i  : in  std_logic_vector(0 to 3);
        bus_o : out std_logic_vector(3 downto 0));
end entity;
architecture rtl of leaf is
begin
  bus_o <= bus_i and up_i;
end architecture;
)";
  auto top = [](std::string_view map) {
    return StrCat(R"(
library ieee;
use ieee.std_logic_1164.all;
entity top is
  port (a, b : in std_logic; c : in std_logic_vector(1 downto 0);
        p, q : out std_logic; r : out std_logic_vector(1 downto 0));
end entity;
architecture rtl of top is
begin
  u0 : entity work.leaf port map ()",
                  map, R"();
end architecture;
)");
  };
  const std::string good =
      top("bus_i(0) => a, bus_i(3) => b, bus_i(2 downto 1) => c, "
          "up_i(3) => b, up_i(1 to 2) => c, up_i(0) => a, "
          "bus_o(3) => p, bus_o(0) => q, bus_o(2 downto 1) => r");
  VhdlDesign d(std::vector<std::string_view>{kLeaf, good});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* u0 = d.get()->TopModules()->at(0)->Modules()->at(0);
  auto pieces = [&](std::string_view name) {
    std::string out;
    const port* p = findNamed<port>(u0->Ports(), name);
    const operation* op =
        p ? any_cast<const operation*>(p->High_conn()) : nullptr;
    if (op == nullptr || op->VpiOpType() != vpiConcatOp) return out;
    for (const any* o : *op->Operands()) out += StrCat(o->VpiName(), " ");
    return out;
  };
  EXPECT_EQ(pieces("bus_i"), "b c a ");  // 3, 2 downto 1, 0
  EXPECT_EQ(pieces("up_i"), "a c b ");   // 0, 1 to 2, 3
  EXPECT_EQ(pieces("bus_o"), "p r q ");

  // Bit 1 of bus_i is left out: not a whole port.
  const std::string gap =
      top("bus_i(0) => a, bus_i(3) => b, bus_i(2) => a, up_i => c & c, "
          "bus_o(3) => p, bus_o(0) => q, bus_o(2 downto 1) => r");
  VhdlDesign g(std::vector<std::string_view>{kLeaf, gap});
  ASSERT_NE(g.get(), nullptr);
  EXPECT_GT(g.errors(), 0u);
}

// An alias of an index, a slice or a record element is that selection
// wherever the whole alias is named, as a value or as a target.
TEST(VhdlUhdmBuilder, AliasOfSelection) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
  port (x : in bit_vector(7 downto 0);
        y : out bit_vector(7 downto 0); t : out bit);
end entity;
architecture rtl of top is
  alias x_low is x(3 downto 0);
  alias x_high : bit_vector(3 downto 0) is x(7 downto 4);
  alias x_top : bit is x(7);
  alias y_low is y(3 downto 0);
  alias y_high is y(7 downto 4);
begin
  y_low <= x_high;
  y_high <= x_low;
  t <= x_top;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  ASSERT_NE(m->Cont_assigns(), nullptr);
  ASSERT_EQ(m->Cont_assigns()->size(), 3u);
  auto slice = [](const any* e) -> std::string {
    if (const part_select* ps = any_cast<const part_select*>(e))
      return StrCat(ps->VpiName(), "[", constValue(ps->Left_range()), ":",
                    constValue(ps->Right_range()), "]");
    if (const bit_select* bs = any_cast<const bit_select*>(e))
      return StrCat(bs->VpiName(), "[", constValue(bs->VpiIndex()), "]");
    return "?";
  };
  const cont_assign* a0 = m->Cont_assigns()->at(0);
  EXPECT_EQ(slice(a0->Lhs()), "y[3:0]");
  EXPECT_EQ(slice(a0->Rhs()), "x[7:4]");
  const cont_assign* a1 = m->Cont_assigns()->at(1);
  EXPECT_EQ(slice(a1->Lhs()), "y[7:4]");
  EXPECT_EQ(slice(a1->Rhs()), "x[3:0]");
  EXPECT_EQ(slice(m->Cont_assigns()->at(2)->Rhs()), "x[7]");

  // A selection of an alias of a static slice is the same selection of the
  // object, at the same position counted from each one's left bound.
  VhdlDesign g(std::vector<std::string_view>{R"(
entity top is
  port (x : in bit_vector(15 downto 0); a, b : out bit;
        e : out bit_vector(1 downto 0); y : out bit_vector(3 downto 0));
end entity;
architecture rtl of top is
  alias hi : bit_vector(3 downto 0) is x(15 downto 12);
  alias up : bit_vector(0 to 3) is x(11 downto 8);
  alias yh : bit_vector(1 downto 0) is y(3 downto 2);
begin
  a <= hi(0);
  b <= up(0);
  e <= up(1 to 2);
  yh(1) <= hi(3);
end architecture;
)"});
  ASSERT_NE(g.get(), nullptr);
  EXPECT_EQ(g.errors(), 0u);
  const module_inst* gm =
      findNamed<module_inst>(g.get()->AllModules(), "work@top");
  ASSERT_NE(gm, nullptr);
  ASSERT_NE(gm->Cont_assigns(), nullptr);
  ASSERT_EQ(gm->Cont_assigns()->size(), 4u);
  EXPECT_EQ(slice(gm->Cont_assigns()->at(0)->Rhs()), "x[12]");
  EXPECT_EQ(slice(gm->Cont_assigns()->at(1)->Rhs()), "x[11]");
  EXPECT_EQ(slice(gm->Cont_assigns()->at(2)->Rhs()), "x[10:9]");
  EXPECT_EQ(slice(gm->Cont_assigns()->at(3)->Lhs()), "y[3]");
  EXPECT_EQ(slice(gm->Cont_assigns()->at(3)->Rhs()), "x[15]");

  // The bounds of such an alias are those it declares.
  VhdlDesign u(std::vector<std::string_view>{R"(
entity top is
  port (x : in bit_vector(7 downto 0); t : out bit);
end entity;
architecture rtl of top is
  alias x_high : bit_vector(3 downto 0) is x(7 downto 4);
begin
  t <= x_high(x_high'low);
end architecture;
)"});
  ASSERT_NE(u.get(), nullptr);
  EXPECT_EQ(u.errors(), 0u);
  const module_inst* um =
      findNamed<module_inst>(u.get()->AllModules(), "work@top");
  ASSERT_NE(um, nullptr);
  ASSERT_NE(um->Cont_assigns(), nullptr);
  EXPECT_EQ(slice(um->Cont_assigns()->at(0)->Rhs()), "x[4]");
}

TEST(VhdlUhdmBuilder, ArrayElementConstraint) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  type bv_array is array (natural range <>) of bit_vector;
  subtype word_array is bv_array(open)(7 downto 0);
end package;
use work.p.all;
entity top is
  port (a : in bit_vector(7 downto 0); y : out bit_vector(7 downto 0));
end entity;
architecture rtl of top is
  signal m : bv_array(0 to 3)(7 downto 0);
  signal w : word_array(1 downto 0);
begin
  m(0) <= a;
  w(1) <= m(0);
  y <= w(1);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  // "<array left>:<array right> of <element left>:<element right>"
  auto shape = [&](std::string_view name) -> std::string {
    const array_net* n = findNamed<array_net>(m->Array_nets(), name);
    const array_typespec* at =
        (n && n->Typespec())
            ? any_cast<const array_typespec*>(n->Typespec()->Actual_typespec())
            : nullptr;
    if (at == nullptr || at->Ranges() == nullptr || at->Ranges()->size() != 1 ||
        at->Elem_typespec() == nullptr)
      return "?";
    const bit_typespec* et =
        any_cast<const bit_typespec*>(at->Elem_typespec()->Actual_typespec());
    if (et == nullptr || et->Ranges() == nullptr || et->Ranges()->size() != 1)
      return "?";
    auto r = [](const range* x) {
      return StrCat(constValue(x->Left_expr()), ":",
                    constValue(x->Right_expr()));
    };
    return StrCat(r(at->Ranges()->at(0)), " of ", r(et->Ranges()->at(0)));
  };
  EXPECT_EQ(shape("m"), "0:3 of 7:0");
  EXPECT_EQ(shape("w"), "1:0 of 7:0");
}

// r.f(i): a path whose last element is the indexed field, bound to its
// record member, as SystemVerilog's r.f[i] is.  It was built as a select
// of the record itself, which lost the field.
TEST(VhdlUhdmBuilder, IndexedRecordField) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
  port (l : in bit; t : out bit);
end entity;
architecture rtl of top is
  type rec_t is record
    data : bit_vector(3 downto 0);
    keep : bit_vector(1 downto 0);
  end record;
  signal q : rec_t;
begin
  q.keep(1) <= l;
  t <= q.keep(1);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  ASSERT_NE(m->Cont_assigns(), nullptr);
  ASSERT_EQ(m->Cont_assigns()->size(), 2u);
  for (const any* side : {(const any*)m->Cont_assigns()->at(0)->Lhs(),
                          (const any*)m->Cont_assigns()->at(1)->Rhs()}) {
    const hier_path* hp = any_cast<const hier_path*>(side);
    ASSERT_NE(hp, nullptr);
    EXPECT_EQ(hp->VpiName(), "q.keep[1]");
    ASSERT_EQ(hp->Path_elems()->size(), 2u);
    EXPECT_EQ(hp->Path_elems()->at(0)->VpiName(), "q");
    const bit_select* bs = any_cast<const bit_select*>(hp->Path_elems()->at(1));
    ASSERT_NE(bs, nullptr);
    EXPECT_EQ(bs->VpiName(), "keep");
    EXPECT_EQ(constValue(bs->VpiIndex()), 1);
    const typespec_member* tm =
        any_cast<const typespec_member*>(bs->Actual_group());
    ASSERT_NE(tm, nullptr);
    EXPECT_EQ(tm->VpiName(), "keep");
  }
}

// A record constraint (LRM 6.3): rec(a(7 downto 0), b(3 downto 0)) is the
// record with those elements constrained, alone or as an array's element.
TEST(VhdlUhdmBuilder, RecordElementConstraint) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  type rec_t is record
    data : bit_vector;
    keep : bit_vector;
    last : bit;
  end record;
  type rec_arr is array (natural range <>) of rec_t;
  subtype rec8 is rec_t(data(7 downto 0), keep(0 downto 0));
end package;
use work.p.all;
entity top is
  port (a : in bit_vector(7 downto 0); y : out bit_vector(7 downto 0));
end entity;
architecture rtl of top is
  signal r : rec_t(data(7 downto 0), keep(3 downto 0));
  signal q : rec8;
  signal m : rec_arr(0 to 1)(data(15 downto 0), keep(open));
begin
  r.data <= a;
  q.data <= r.data;
  y <= q.data;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  // "<member>:<left>:<right> ..." for the constrained members.
  auto shape = [](const typespec* ts) -> std::string {
    const struct_typespec* st = any_cast<const struct_typespec*>(ts);
    if (st == nullptr || st->Members() == nullptr) return "?";
    std::string out;
    for (const typespec_member* tm : *st->Members()) {
      const bit_typespec* bt =
          tm->Typespec()
              ? any_cast<const bit_typespec*>(tm->Typespec()->Actual_typespec())
              : nullptr;
      if (bt == nullptr || bt->Ranges() == nullptr) continue;
      out += StrCat(tm->VpiName(), ":",
                    constValue(bt->Ranges()->at(0)->Left_expr()), ":",
                    constValue(bt->Ranges()->at(0)->Right_expr()), " ");
    }
    return out;
  };
  auto netShape = [&](std::string_view name) -> std::string {
    const net* n = findNamed<net>(m->Nets(), name);
    return (n && n->Typespec()) ? shape(n->Typespec()->Actual_typespec()) : "?";
  };
  EXPECT_EQ(netShape("r"), "data:7:0 keep:3:0 ");
  EXPECT_EQ(netShape("q"), "data:7:0 keep:0:0 ");
  const array_net* an = findNamed<array_net>(m->Array_nets(), "m");
  ASSERT_NE(an, nullptr);
  const array_typespec* at =
      any_cast<const array_typespec*>(an->Typespec()->Actual_typespec());
  ASSERT_NE(at, nullptr);
  ASSERT_NE(at->Elem_typespec(), nullptr);
  EXPECT_EQ(shape(at->Elem_typespec()->Actual_typespec()), "data:15:0 ");
}

TEST(VhdlUhdmBuilder, TypeMarkAsIndexRange) {
  // A type mark is a discrete range (LRM 5.3.2.2): the subtype's own range,
  // or the positions of an enumeration.
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
  port (a : in bit; y : out bit);
end entity;
architecture rtl of top is
  subtype idx is integer range 0 to 7;
  subtype cidx is character range 'a' to 'd';
  type color is (red, green, blue);
  subtype warm is color range red to green;
  subtype warm2 is warm;
  type u1 is array (integer range <>) of bit;
  type u3 is array (cidx range <>) of bit;
  type u4 is array (color range <>) of bit;
  subtype c1 is u1(idx);
  subtype c2 is bit_vector(idx);
  subtype c3 is u3(cidx);
  subtype c4 is u4(color);
  subtype c5 is u4(warm);
  type m1 is array (bit) of character;
  type m2 is array (std_ulogic, boolean) of bit;
  type m4 is array (cidx) of bit;
  type m5 is array (character) of bit;
  type m6 is array (warm2) of bit;
  type m7 is array (color range green to blue) of bit;
begin
  y <= a;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  // "<left>:<right> " per dimension.
  auto shape = [&](std::string_view name) -> std::string {
    const typespec* ts = findNamed<typespec>(m->Typespecs(), name);
    const VectorOfrange* rs = nullptr;
    if (auto at = any_cast<const array_typespec*>(ts)) rs = at->Ranges();
    if (auto bt = any_cast<const bit_typespec*>(ts)) rs = bt->Ranges();
    if (rs == nullptr) return "?";
    std::string out;
    for (const range* r : *rs)
      out += StrCat(constValue(r->Left_expr()), ":",
                    constValue(r->Right_expr()), " ");
    return out;
  };
  EXPECT_EQ(shape("c1"), "0:7 ");
  EXPECT_EQ(shape("c2"), "0:7 ");
  EXPECT_EQ(shape("c3"), "97:100 ");
  EXPECT_EQ(shape("c4"), "0:2 ");
  EXPECT_EQ(shape("c5"), "0:1 ");
  EXPECT_EQ(shape("m1"), "0:1 ");
  EXPECT_EQ(shape("m2"), "0:8 0:1 ");
  EXPECT_EQ(shape("m4"), "97:100 ");
  EXPECT_EQ(shape("m5"), "0:255 ");
  EXPECT_EQ(shape("m6"), "0:1 ");
  EXPECT_EQ(shape("m7"), "1:2 ");
}

TEST(VhdlUhdmBuilder, ConvertedFormalInPortMap) {
  // `f(port) => sig` on an output port (LRM 6.5.7.1): the port drives a net
  // of its own type and sig is f(net).
  VhdlDesign d(std::vector<std::string_view>{R"(
entity child is
  port (a : in bit_vector(3 downto 0); y : out bit_vector(3 downto 0));
end entity;
architecture rtl of child is
begin
  y <= a;
end architecture;
entity top is
  port (a : in bit_vector(3 downto 0); p, q : out bit_vector(3 downto 0));
end entity;
architecture rtl of top is
  type nibble is array (3 downto 0) of bit;
  signal r : nibble;
  function inv(x : bit_vector) return bit_vector is
  begin
    return not x;
  end function;
  component child is
    port (a : in bit_vector(3 downto 0); y : out bit_vector(3 downto 0));
  end component;
begin
  u1 : entity work.child port map (a => a, inv(y) => p);
  u2 : child port map (a => a, inv(y) => q);
  u3 : child port map (a => a, nibble(y) => r);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  ASSERT_EQ(d.get()->TopModules()->size(), 1);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Modules(), nullptr);
  ASSERT_NE(top->Cont_assigns(), nullptr);
  for (std::string_view label : {"u1", "u2", "u3"}) {
    const std::string name = StrCat(label, "__y");
    EXPECT_NE(findNamed<net>(top->Nets(), name), nullptr) << name;
    const module_inst* u = findNamed<module_inst>(top->Modules(), label);
    ASSERT_NE(u, nullptr);
    const port* y = findNamed<port>(u->Ports(), "y");
    ASSERT_NE(y, nullptr);
    const ref_obj* hc = any_cast<const ref_obj*>(y->High_conn());
    ASSERT_NE(hc, nullptr) << label;
    EXPECT_EQ(hc->VpiName(), name);
    // sig <= f(net)
    int found = 0;
    for (const cont_assign* ca : *top->Cont_assigns()) {
      const any* arg = nullptr;
      if (auto fc = any_cast<const func_call*>(ca->Rhs())) {
        EXPECT_EQ(fc->VpiName(), "inv");
        EXPECT_NE(fc->Function(), nullptr);
        if (fc->Tf_call_args() && fc->Tf_call_args()->size() == 1)
          arg = fc->Tf_call_args()->at(0);
      } else if (auto op = any_cast<const operation*>(ca->Rhs())) {
        if (op->VpiOpType() == vpiCastOp && op->Operands() &&
            op->Operands()->size() == 1)
          arg = op->Operands()->at(0);
      }
      if (arg && arg->VpiName() == name) found++;
    }
    EXPECT_EQ(found, 1) << label;
  }
}

TEST(VhdlUhdmBuilder, GenericPackageInstance) {
  // `package p is new g generic map (...)` (LRM 4.9): a package of its own
  // with the generics as parameters, as a library unit or inside a unit.
  VhdlDesign d(std::vector<std::string_view>{R"(
package gen is
  generic (width : natural := 4; depth : natural);
  subtype word is bit_vector(width - 1 downto 0);
  constant total : natural := width * depth;
  function ones return word;
end package;
package body gen is
  function ones return word is
  begin
    return (others => '1');
  end function;
end package body;

package g8 is new work.gen generic map (width => 8, depth => 2);

use work.g8.all;
entity top is
  port (a : in word; y : out word; z : out bit_vector(3 downto 0));
end entity;
architecture rtl of top is
  package g4 is new work.gen generic map (depth => 3);
  signal s : g4.word;
begin
  s <= g4.ones;
  z <= s;
  y <= a xor work.g8.ones;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  // The generic package itself declares nothing.
  EXPECT_EQ(findNamed<package>(d.get()->AllPackages(), "gen"), nullptr);
  auto check = [&](std::string_view name, int64_t total, int64_t left) {
    const package* pk = findNamed<package>(d.get()->AllPackages(), name);
    ASSERT_NE(pk, nullptr) << name;
    ASSERT_NE(pk->Param_assigns(), nullptr);
    int64_t found = -1;
    for (const param_assign* pa : *pk->Param_assigns())
      if (pa->Lhs() && pa->Lhs()->VpiName() == "total")
        found = constValue(pa->Rhs());
    EXPECT_EQ(found, total) << name;
    const bit_typespec* word = any_cast<const bit_typespec*>(
        findNamed<typespec>(pk->Typespecs(), "word"));
    ASSERT_NE(word, nullptr) << name;
    ASSERT_NE(word->Ranges(), nullptr);
    EXPECT_EQ(constValue(word->Ranges()->at(0)->Left_expr()), left) << name;
    EXPECT_NE(findNamed<task_func>(pk->Task_funcs(), "ones"), nullptr) << name;
  };
  check("g8", 16, 7);
  check("top.g4", 12, 3);
  // One package for the two views of top.
  int count = 0;
  for (const package* pk : *d.get()->AllPackages())
    if (pk->VpiName() == "top.g4") count++;
  EXPECT_EQ(count, 1);
}

TEST(VhdlUhdmBuilder, PackageSignal) {
  // A signal declared in a package (LRM 4.7) is a net of the package; a
  // name in a unit that uses the package is bound to it.
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  signal bus_s : bit_vector(3 downto 0);
  signal flag : bit;
end package;
use work.p.all;
entity top is
  port (a : in bit_vector(3 downto 0); y : out bit_vector(3 downto 0);
        f : out bit);
end entity;
architecture rtl of top is
begin
  bus_s <= a;
  flag <= a(0);
  y <= bus_s;
  f <= work.p.flag;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const package* pk = findNamed<package>(d.get()->AllPackages(), "p");
  ASSERT_NE(pk, nullptr);
  const net* bus = findNamed<net>(pk->Nets(), "bus_s");
  const net* flag = findNamed<net>(pk->Nets(), "flag");
  ASSERT_NE(bus, nullptr);
  ASSERT_NE(flag, nullptr);
  EXPECT_EQ(bus->VpiFullName(), "work@p.bus_s");
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  ASSERT_NE(m->Cont_assigns(), nullptr);
  ASSERT_EQ(m->Cont_assigns()->size(), 4u);
  auto actual = [](const any* e) -> const any* {
    const ref_obj* r = any_cast<const ref_obj*>(e);
    return r ? r->Actual_group() : nullptr;
  };
  EXPECT_EQ(actual(m->Cont_assigns()->at(0)->Lhs()), bus);
  EXPECT_EQ(actual(m->Cont_assigns()->at(1)->Lhs()), flag);
  EXPECT_EQ(actual(m->Cont_assigns()->at(2)->Rhs()), bus);
  EXPECT_EQ(actual(m->Cont_assigns()->at(3)->Rhs()), flag);
}

TEST(VhdlUhdmBuilder, RangeOfSelectedName) {
  // x'range where x selects into an object -- a record element, an array
  // element -- and on a scalar type.
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
  port (a : in bit_vector(7 downto 0); y : out bit_vector(7 downto 0));
end entity;
architecture rtl of top is
  type rec is record
    data : bit_vector(7 downto 0);
    keep : bit_vector(0 to 3);
  end record;
  type recs is array (0 to 1) of rec;
  signal r : rec;
  signal rs : recs;
  signal data : bit_vector(1 downto 0);
  signal c1 : bit_vector(r.data'range);
  signal c2 : bit_vector(rs(0).keep'range);
  signal c3 : bit_vector(r.keep'reverse_range);
  type t4 is array (natural'range) of bit;
  type t5 is array (r.data'range) of bit;
begin
  g : for i in r.keep'range generate
    y(i) <= a(i);
  end generate;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  auto bounds = [](const VectorOfrange* rs) -> std::string {
    if (rs == nullptr || rs->empty()) return "?";
    return StrCat(constValue(rs->at(0)->Left_expr()), ":",
                  constValue(rs->at(0)->Right_expr()));
  };
  auto netShape = [&](std::string_view name) -> std::string {
    const net* n = findNamed<net>(m->Nets(), name);
    const bit_typespec* bt =
        (n && n->Typespec())
            ? any_cast<const bit_typespec*>(n->Typespec()->Actual_typespec())
            : nullptr;
    return bt ? bounds(bt->Ranges()) : "?";
  };
  auto typeShape = [&](std::string_view name) -> std::string {
    const array_typespec* at = any_cast<const array_typespec*>(
        findNamed<typespec>(m->Typespecs(), name));
    return at ? bounds(at->Ranges()) : "?";
  };
  // `data` the signal is 1 downto 0: the record's element wins.
  EXPECT_EQ(netShape("c1"), "7:0");
  EXPECT_EQ(netShape("c2"), "0:3");
  EXPECT_EQ(netShape("c3"), "3:0");
  EXPECT_EQ(typeShape("t4"), "0:2147483647");
  EXPECT_EQ(typeShape("t5"), "7:0");
}

TEST(VhdlUhdmBuilder, NestedRecordConstraint) {
  // rec(field(inner(7 downto 0))): a constraint on an element of a record
  // element (LRM 6.3).
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  type inner_t is record
    a : bit_vector(3 downto 0);
    b : bit_vector;
  end record;
  type outer_t is record
    i : inner_t;
    k : bit_vector;
  end record;
  type top_t is record
    o : outer_t;
  end record;
end package;
use work.p.all;
entity top is
  generic (W : integer := 8);
  port (p1 : in outer_t(i(b(W - 1 downto 0)), k(1 downto 0));
        p2 : in top_t(o(i(b(0 to 2)))));
end entity;
architecture rtl of top is
begin
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  auto member = [](const typespec* ts,
                   std::string_view name) -> const typespec* {
    const struct_typespec* st = any_cast<const struct_typespec*>(ts);
    if (st == nullptr || st->Members() == nullptr) return nullptr;
    for (const typespec_member* tm : *st->Members())
      if (tm->VpiName() == name && tm->Typespec())
        return tm->Typespec()->Actual_typespec();
    return nullptr;
  };
  auto bounds = [](const typespec* ts) -> std::string {
    const bit_typespec* bt = any_cast<const bit_typespec*>(ts);
    if (bt == nullptr || bt->Ranges() == nullptr || bt->Ranges()->empty())
      return "?";
    return StrCat(constValue(bt->Ranges()->at(0)->Left_expr()), ":",
                  constValue(bt->Ranges()->at(0)->Right_expr()));
  };
  auto netType = [&](std::string_view name) -> const typespec* {
    const net* n = findNamed<net>(m->Nets(), name);
    return (n && n->Typespec()) ? n->Typespec()->Actual_typespec() : nullptr;
  };
  const typespec* p1 = netType("p1");
  EXPECT_EQ(bounds(member(member(p1, "i"), "b")), "7:0");
  EXPECT_EQ(bounds(member(member(p1, "i"), "a")), "3:0");
  EXPECT_EQ(bounds(member(p1, "k")), "1:0");
  const typespec* p2 = netType("p2");
  EXPECT_EQ(bounds(member(member(member(p2, "o"), "i"), "b")), "0:2");
}

TEST(VhdlUhdmBuilder, RecordConstraintFromRange) {
  // rec(field(x'range)): a record element constrained by the range of
  // another object, or by an index subtype.
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  type rec_t is record
    a : bit_vector;
    b : bit_vector;
  end record;
  subtype idx is natural range 0 to 5;
end package;
use work.p.all;
entity top is
  port (x : in bit_vector(7 downto 0); y : in bit_vector(0 to 2));
end entity;
architecture rtl of top is
  signal r1 : rec_t(a(x'range), b(y'reverse_range));
  signal r2 : rec_t(a(x'length - 1 downto 4), b(y'range));
  signal r3 : rec_t(a(idx));
begin
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  auto shape = [&](std::string_view name) -> std::string {
    const net* n = findNamed<net>(m->Nets(), name);
    const struct_typespec* st =
        (n && n->Typespec())
            ? any_cast<const struct_typespec*>(n->Typespec()->Actual_typespec())
            : nullptr;
    if (st == nullptr || st->Members() == nullptr) return "?";
    std::string out;
    for (const typespec_member* tm : *st->Members()) {
      const bit_typespec* bt =
          tm->Typespec()
              ? any_cast<const bit_typespec*>(tm->Typespec()->Actual_typespec())
              : nullptr;
      if (bt == nullptr || bt->Ranges() == nullptr) continue;
      out += StrCat(tm->VpiName(), ":",
                    constValue(bt->Ranges()->at(0)->Left_expr()), ":",
                    constValue(bt->Ranges()->at(0)->Right_expr()), " ");
    }
    return out;
  };
  EXPECT_EQ(shape("r1"), "a:7:0 b:2:0 ");
  EXPECT_EQ(shape("r2"), "a:7:4 b:0:2 ");
  EXPECT_EQ(shape("r3"), "a:0:5 ");
}

TEST(VhdlUhdmBuilder, AccessAndFileTypes) {
  // Access types (with an incomplete designated type), allocators, null,
  // .all, file types and objects, std.textio's line and text.
  VhdlDesign d(std::vector<std::string_view>{R"(
use std.textio.all;
entity top is
end entity;
architecture rtl of top is
  type node;
  type node_ptr is access node;
  type node is record
    v : integer;
    nxt : node_ptr;
  end record;
  type int_ptr is access integer;
  type int_file is file of integer;
  file f1 : int_file;
  file f2 : text open read_mode is "in.txt";
  procedure show(variable l : inout line; file f : text) is
  begin
    writeline(f, l);
  end procedure;
begin
  process
    variable p : int_ptr;
    variable n : node_ptr := null;
    variable l : line;
    variable i : integer;
  begin
    p := new integer'(3);
    n := new node;
    i := p.all + n.v;
    assert p /= null;
    wait;
  end process;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  const access_typespec* np =
      findNamed<access_typespec>(m->Typespecs(), "node_ptr");
  ASSERT_NE(np, nullptr);
  // The incomplete type was completed by the record.
  ASSERT_NE(np->Elem_typespec(), nullptr);
  EXPECT_NE(
      any_cast<const struct_typespec*>(np->Elem_typespec()->Actual_typespec()),
      nullptr);
  const file_typespec* ft =
      findNamed<file_typespec>(m->Typespecs(), "int_file");
  ASSERT_NE(ft, nullptr);
  ASSERT_NE(ft->Elem_typespec(), nullptr);
  EXPECT_NE(
      any_cast<const int_typespec*>(ft->Elem_typespec()->Actual_typespec()),
      nullptr);
  // A file object is a handle; its open information a $fopen.
  const chandle_var* f2 = findNamed<chandle_var>(m->Variables(), "f2");
  ASSERT_NE(f2, nullptr);
  const sys_func_call* open = any_cast<const sys_func_call*>(f2->Expr());
  ASSERT_NE(open, nullptr);
  EXPECT_EQ(open->VpiName(), "$fopen");
  ASSERT_NE(open->Tf_call_args(), nullptr);
  EXPECT_EQ(open->Tf_call_args()->size(), 2u);
  // The file formal.
  const task* show = findNamed<task>(m->Task_funcs(), "show");
  ASSERT_NE(show, nullptr);
  ASSERT_NE(show->Io_decls(), nullptr);
  ASSERT_EQ(show->Io_decls()->size(), 2u);
  EXPECT_EQ(show->Io_decls()->at(1)->VpiObjectClass(), vpiFileClass);
  // new, .all and null.
  struct Ops : public UhdmListener {
    std::map<int32_t, int> ops;
    int nulls = 0;
    void enterOperation(const operation* o) override { ops[o->VpiOpType()]++; }
    void enterConstant(const constant* c) override {
      if (c->VpiConstType() == vpiNullConst) nulls++;
    }
  } ops;
  ops.listenAny(m);
  EXPECT_GE(ops.ops[vpiVhdlNewOp], 2);
  EXPECT_GE(ops.ops[vpiVhdlDerefOp], 1);
  EXPECT_GE(ops.nulls, 2);
}

TEST(VhdlUhdmBuilder, RecordElementAssociation) {
  // rec.a => x, rec.b => y (LRM 6.5.7.1): the port is connected to the
  // actuals in the order of the record's elements, whatever the order of
  // the associations.
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  type rec_t is record
    a : bit;
    b : bit_vector(3 downto 0);
  end record;
end package;
use work.p.all;
entity sub is
  port (i : in rec_t; o : out rec_t);
end entity;
architecture rtl of sub is
begin
  o <= i;
end architecture;
use work.p.all;
entity top is
  port (x : in bit; y : in bit_vector(3 downto 0);
        ox : out bit; oy : out bit_vector(3 downto 0));
end entity;
architecture rtl of top is
begin
  u : entity work.sub port map (i.b => y, i.a => x, o.a => ox, o.b => oy);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* u = d.get()->TopModules()->at(0)->Modules()->at(0);
  auto actuals = [&](std::string_view name) -> std::string {
    const port* p = findNamed<port>(u->Ports(), name);
    const operation* op =
        p ? any_cast<const operation*>(p->High_conn()) : nullptr;
    if (op == nullptr || op->VpiOpType() != vpiConcatOp) return "?";
    std::string out;
    for (const any* o : *op->Operands()) out += StrCat(o->VpiName(), " ");
    return out;
  };
  EXPECT_EQ(actuals("i"), "x y ");
  EXPECT_EQ(actuals("o"), "ox oy ");
}

TEST(VhdlUhdmBuilder, DeferredConstant) {
  // A constant declared without a value in a package gets it from the
  // package body (LRM 6.4.2.2): it bounds a port and a generate loop.
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  constant zero : integer;
  constant three : integer;
end package;
package body p is
  constant zero : integer := 0;
  constant three : integer := zero + 3;
end package body;
use work.p.all;
entity top is
  port (a : in bit_vector(zero to three); b : out bit_vector(zero to three));
end entity;
architecture rtl of top is
begin
  g : for i in zero to three generate
    b(i) <= a(i);
  end generate;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const package* pk = findNamed<package>(d.get()->AllPackages(), "p");
  ASSERT_NE(pk, nullptr);
  // One constant of each name, deferred, with its value.
  ASSERT_NE(pk->Parameters(), nullptr);
  EXPECT_EQ(pk->Parameters()->size(), 2u);
  ASSERT_NE(pk->Param_assigns(), nullptr);
  ASSERT_EQ(pk->Param_assigns()->size(), 2u);
  const param_assign* three = pk->Param_assigns()->at(1);
  EXPECT_TRUE(any_cast<const parameter*>(three->Lhs())->VhpiIsDeferredP());
  EXPECT_EQ(constValue(three->Rhs()), 3);
  // The loop ran four times.
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Gen_scope_arrays(), nullptr);
  EXPECT_EQ(top->Gen_scope_arrays()->size(), 4u);
}

TEST(VhdlUhdmBuilder, ExternalName) {
  // << signal .top.u.s : bit >> (LRM 8.7): a hier_path marked as an
  // external name, its elements the labels of the pathname.
  VhdlDesign d(std::vector<std::string_view>{R"(
entity sub is
end entity;
architecture rtl of sub is
  signal s : bit_vector(3 downto 0);
begin
end architecture;
entity top is
  port (a : out bit_vector(3 downto 0); b : out bit_vector(3 downto 0));
end entity;
architecture rtl of top is
begin
  g : for i in 0 to 1 generate
    u : entity work.sub;
  end generate;
  a <= << signal .top.g(0).u.s : bit_vector(3 downto 0) >>;
  b <= << signal ^.g(1).u.s : bit_vector(3 downto 0) >>;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  struct Paths : public UhdmListener {
    std::map<std::string, const hier_path*> ext;
    void enterHier_path(const hier_path* h) override {
      if (h->VpiExternalName()) ext[std::string(h->VpiName())] = h;
    }
  } paths;
  ASSERT_NE(d.get()->TopModules(), nullptr);
  paths.listenAny(d.get()->TopModules()->at(0));
  ASSERT_EQ(paths.ext.size(), 2u);
  const hier_path* abs = paths.ext[".top.g(0).u.s"];
  ASSERT_NE(abs, nullptr);
  ASSERT_EQ(abs->Path_elems()->size(), 4u);
  EXPECT_EQ(abs->Path_elems()->at(0)->VpiName(), "top");
  EXPECT_NE(any_cast<const bit_select*>(abs->Path_elems()->at(1)), nullptr);
  EXPECT_EQ(abs->Path_elems()->at(3)->VpiName(), "s");
  ASSERT_NE(abs->Typespec(), nullptr);
  const hier_path* rel = paths.ext["^.g(1).u.s"];
  ASSERT_NE(rel, nullptr);
  ASSERT_EQ(rel->Path_elems()->size(), 4u);
  EXPECT_EQ(rel->Path_elems()->at(0)->VpiName(), "^");
}

TEST(VhdlUhdmBuilder, ExternalNameAsBlockPortActual) {
  // port map (<< signal .top.u.s : integer >>) on an inout block port: the
  // port is that signal (LRM 6.5.6.3), as an alias of the external name is,
  // so a read of the port is the external name (nvc sem/ename.vhd, #1220).
  VhdlDesign d(std::vector<std::string_view>{R"(
entity foo is
end entity;
architecture a of foo is
  signal s : integer := 7;
begin
end architecture;
entity top is
  port (o : out integer);
end entity;
architecture a of top is
begin
  u : entity work.foo;
  b1 : block is
    port (p : inout integer);
    port map (<< signal .top.u.s : integer >>);
  begin
    o <= p;
  end block;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  struct Assigns : public UhdmListener {
    std::vector<const cont_assign*> all;
    void enterCont_assign(const cont_assign* a) override { all.push_back(a); }
  } assigns;
  ASSERT_NE(d.get()->TopModules(), nullptr);
  assigns.listenAny(d.get()->TopModules()->at(0));
  const hier_path* rhs = nullptr;
  for (const cont_assign* a : assigns.all)
    if (const hier_path* h = any_cast<const hier_path*>(a->Rhs()))
      if (h->VpiExternalName()) rhs = h;
  ASSERT_NE(rhs, nullptr);
  ASSERT_NE(rhs->Path_elems(), nullptr);
  ASSERT_EQ(rhs->Path_elems()->size(), 3u);
  EXPECT_EQ(rhs->Path_elems()->at(2)->VpiName(), "s");
}

TEST(VhdlUhdmBuilder, GuardedBlock) {
  // block (cond): the implicit signal guard; t <= guarded w assigns while
  // guard is true.  A guarded assignment to a bus signal is reported.
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
  port (en, sel : in bit; a, b : in bit_vector(3 downto 0);
        q1, q2 : out bit_vector(3 downto 0));
end entity;
architecture rtl of top is
begin
  blk : block (en = '1')
  begin
    q1 <= guarded a;
    q2 <= guarded a when sel = '1' else b;
  end block;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Gen_scope_arrays(), nullptr);
  const gen_scope* gs = top->Gen_scope_arrays()->at(0)->Gen_scopes()->at(0);
  // guard, driven by the condition.
  EXPECT_NE(findNamed<net>(gs->Nets(), "guard"), nullptr);
  ASSERT_NE(gs->Cont_assigns(), nullptr);
  ASSERT_EQ(gs->Cont_assigns()->size(), 1u);
  EXPECT_EQ(gs->Cont_assigns()->at(0)->Lhs()->VpiName(), "guard");
  // One process for each guarded assignment, an if on guard.
  struct Ifs : public UhdmListener {
    std::set<uint32_t> guarded;  // by line: the listener leaves the scope
    void enterIf_stmt(const if_stmt* i) override {
      if (i->VpiCondition() && i->VpiCondition()->VpiName() == "guard")
        guarded.insert(i->VpiLineNo());
    }
  } ifs;
  ifs.listenAny(gs);
  EXPECT_EQ(ifs.guarded.size(), 2u);

  VhdlDesign bus(std::vector<std::string_view>{R"(
entity top is
  port (en : in bit; a : in bit);
end entity;
architecture rtl of top is
  signal s : bit bus;
begin
  blk : block (en = '1')
  begin
    s <= guarded a;
  end block;
end architecture;
)"});
  ASSERT_NE(bus.get(), nullptr);
  EXPECT_GT(bus.errors(), 0u);
}

TEST(VhdlUhdmBuilder, ExternalNameAliasAndSelection) {
  // An alias of an external name, and selections of one and of its alias.
  VhdlDesign d(std::vector<std::string_view>{R"(
entity sub is
end entity;
architecture rtl of sub is
  signal s : bit_vector(3 downto 0);
begin
end architecture;
entity top is
  port (a, b : out bit; c : out bit_vector(1 downto 0);
        e : out bit_vector(3 downto 0));
end entity;
architecture rtl of top is
  alias byte_t is bit_vector;
  alias es is << signal u.s : bit_vector(3 downto 0) >>;
  signal w : byte_t(3 downto 0);
begin
  u : entity work.sub;
  a <= << signal u.s : bit_vector(3 downto 0) >>(0);
  b <= es(1);
  c <= es(3 downto 2);
  e <= es;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  struct Paths : public UhdmListener {
    std::set<std::string> ext;
    void enterHier_path(const hier_path* h) override {
      if (h->VpiExternalName()) ext.insert(std::string(h->VpiName()));
    }
  } paths;
  ASSERT_NE(d.get()->TopModules(), nullptr);
  paths.listenAny(d.get()->TopModules()->at(0));
  EXPECT_EQ(paths.ext, (std::set<std::string>{"u.s", "u.s(0)", "u.s(1)",
                                              "u.s(3downto2)"}));
}

TEST(VhdlUhdmBuilder, ConfigurationSpecification) {
  // for u1 : gate use entity work.inv;  binds the instance to that entity
  // and architecture, not to an entity of the component's name.
  constexpr std::string_view kUnits = R"(
entity inv is
  port (a : in bit; y : out bit);
end entity;
architecture rtl of inv is
begin
  y <= not a;
end architecture;
entity buf is
  port (a : in bit; y : out bit);
end entity;
architecture one of buf is
begin
  y <= a;
end architecture;
)";
  VhdlDesign d(std::vector<std::string_view>{kUnits, R"(
entity top is
  port (x : in bit; y1, y2, y4 : out bit);
end entity;
architecture rtl of top is
  component gate is
    port (a : in bit; y : out bit);
  end component;
  for u1 : gate use entity work.inv;
  for u4 : gate use open;
  for others : gate use entity work.buf(one);
begin
  u1 : gate port map (a => x, y => y1);
  u2 : gate port map (a => x, y => y2);
  u4 : gate port map (a => x, y => y4);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = nullptr;
  for (const module_inst* m : *d.get()->TopModules())
    if (m->VpiName() == "work@top") top = m;
  ASSERT_NE(top, nullptr);
  ASSERT_NE(top->Modules(), nullptr);
  // u4 is unbound: no instance.
  ASSERT_EQ(top->Modules()->size(), 2u);
  EXPECT_EQ(top->Modules()->at(0)->VpiDefName(), "work@inv");
  EXPECT_EQ(top->Modules()->at(1)->VpiDefName(), "work@buf");

  // The binding's own port map renames the component's locals to the
  // entity's formals; the bound entity is not a top.
  VhdlDesign m(std::vector<std::string_view>{kUnits, R"(
entity top is
  port (x : in bit; y1 : out bit);
end entity;
architecture rtl of top is
  component gate is
    port (i : in bit; o : out bit);
  end component;
  for all : gate use entity work.inv port map (a => i, y => o);
begin
  u1 : gate port map (i => x, o => y1);
end architecture;
)"});
  ASSERT_NE(m.get(), nullptr);
  EXPECT_EQ(m.errors(), 0u);
  ASSERT_NE(m.get()->TopModules(), nullptr);
  const module_inst* mtop = nullptr;
  for (const module_inst* t : *m.get()->TopModules()) {
    EXPECT_NE(t->VpiName(), "work@inv");
    if (t->VpiName() == "work@top") mtop = t;
  }
  ASSERT_NE(mtop, nullptr);
  ASSERT_NE(mtop->Modules(), nullptr);
  ASSERT_EQ(mtop->Modules()->size(), 1u);
  const module_inst* u1 = mtop->Modules()->at(0);
  EXPECT_EQ(u1->VpiDefName(), "work@inv");
  ASSERT_NE(u1->Ports(), nullptr);
  ASSERT_EQ(u1->Ports()->size(), 2u);
  for (const port* pt : *u1->Ports()) {
    ASSERT_NE(pt->High_conn(), nullptr);
    EXPECT_EQ(pt->High_conn()->VpiName(), pt->VpiName() == "a" ? "x" : "y1");
  }

  // An expression in the binding's map is reported.
  VhdlDesign r(std::vector<std::string_view>{kUnits, R"(
entity top is
  port (x : in bit; y1 : out bit);
end entity;
architecture rtl of top is
  component gate is
    port (i : in bit; o : out bit);
  end component;
  for all : gate use entity work.inv port map (a => not i, y => o);
begin
  u1 : gate port map (i => x, o => y1);
end architecture;
)"});
  ASSERT_NE(r.get(), nullptr);
  EXPECT_GT(r.errors(), 0u);
}

TEST(VhdlUhdmBuilder, ConfigurationDeclaration) {
  // configuration c of e is for a ... end for; end;  binds the component
  // instances of that architecture, in its blocks too; an instance bound
  // to the configuration is its entity.
  VhdlDesign d(std::vector<std::string_view>{R"(
entity inv is
  port (a : in bit; y : out bit);
end entity;
architecture rtl of inv is
begin
  y <= not a;
end architecture;
entity buf is
  port (a : in bit; y : out bit);
end entity;
architecture one of buf is
begin
  y <= a;
end architecture;
entity pair is
  port (x : in bit; y1, y2 : out bit);
end entity;
architecture rtl of pair is
  component gate is
    port (i : in bit; o : out bit);
  end component;
begin
  u1 : gate port map (i => x, o => y1);
  b : block
  begin
    u2 : gate port map (i => x, o => y2);
  end block;
end architecture;
configuration pair_cfg of pair is
  for rtl
    for u1 : gate use entity work.inv port map (a => i, y => o); end for;
    for b
      for all : gate use entity work.buf(one) port map (a => i, y => o); end for;
    end for;
  end for;
end configuration;
entity top is
  port (x : in bit; y1, y2 : out bit);
end entity;
architecture rtl of top is
  component pair is
    port (x : in bit; y1, y2 : out bit);
  end component;
  for all : pair use configuration work.pair_cfg;
begin
  u : pair port map (x, y1, y2);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  struct Insts : public UhdmListener {
    std::map<std::string, std::string> def;
    void enterModule_inst(const module_inst* m) override {
      def[std::string(m->VpiFullName())] = m->VpiDefName();
    }
  } insts;
  ASSERT_NE(d.get()->TopModules(), nullptr);
  ASSERT_EQ(d.get()->TopModules()->size(), 1u);
  insts.listenAny(d.get()->TopModules()->at(0));
  EXPECT_EQ(insts.def["work@top.u"], "work@pair");
  EXPECT_EQ(insts.def["work@top.u.u1"], "work@inv");
  EXPECT_EQ(insts.def["work@top.u.b.u2"], "work@buf");
}

TEST(VhdlUhdmBuilder, GenericType) {
  // generic (type t): the type its actual denotes, on an entity and on a
  // package; p4.arr_t names a type of a package that is not used.
  VhdlDesign d(std::vector<std::string_view>{R"(
package gp is
  generic (type elem_t; n : natural := 2);
  type arr_t is array (0 to n - 1) of elem_t;
  function first (a : arr_t) return elem_t;
end package;
package body gp is
  function first (a : arr_t) return elem_t is
  begin
    return a(0);
  end function;
end package body;
entity dly is
  generic (type t);
  port (clk : in bit; d : in t; q : out t);
end entity;
architecture rtl of dly is
  signal r : t;
begin
  process (clk)
  begin
    if rising_edge(clk) then
      r <= d;
      q <= r;
    end if;
  end process;
end architecture;
entity top is
  port (clk : in bit; a : in bit_vector(7 downto 0); b : in bit;
        qa : out bit_vector(7 downto 0); qb : out bit;
        f : out bit_vector(3 downto 0));
end entity;
architecture rtl of top is
  package p4 is new work.gp generic map (elem_t => bit_vector(3 downto 0), n => 2);
  signal v : p4.arr_t;
begin
  u1 : entity work.dly generic map (t => bit_vector(7 downto 0)) port map (clk, a, qa);
  u2 : entity work.dly generic map (t => bit) port map (clk, b, qb);
  v(0) <= a(3 downto 0);
  v(1) <= a(7 downto 4);
  f <= p4.first(v);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  struct Widths : public UhdmListener {
    std::map<std::string, uint64_t> bits;
    void enterLogic_net(const logic_net* n) override {
      const typespec* ts =
          n->Typespec() ? n->Typespec()->Actual_typespec() : nullptr;
      const VectorOfrange* rs = nullptr;
      if (const logic_typespec* lt = any_cast<const logic_typespec*>(ts))
        rs = lt->Ranges();
      else if (const bit_typespec* bt = any_cast<const bit_typespec*>(ts))
        rs = bt->Ranges();
      uint64_t w = 1;
      if (rs && !rs->empty()) {
        const int64_t l = constValue(rs->at(0)->Left_expr());
        const int64_t r = constValue(rs->at(0)->Right_expr());
        w = (l > r ? l - r : r - l) + 1;
      }
      bits[std::string(n->VpiFullName())] = w;
    }
  } widths;
  ASSERT_NE(d.get()->TopModules(), nullptr);
  ASSERT_EQ(d.get()->TopModules()->size(), 1u);
  widths.listenAny(d.get()->TopModules()->at(0));
  EXPECT_EQ(widths.bits["work@top.u1.r"], 8u);
  EXPECT_EQ(widths.bits["work@top.u2.r"], 1u);
}

TEST(VhdlUhdmBuilder, ProtectedType) {
  // A protected type is a class: its body's variables are the state, its
  // subprograms the methods; obj.method(args) is a method call.
  VhdlDesign d(std::vector<std::string_view>{R"(
package cnt_pkg is
  type counter_t is protected
    procedure inc (by : in natural := 1);
    procedure reset;
    impure function get return natural;
    impure function ge (n : natural) return boolean;
  end protected;
end package;
package body cnt_pkg is
  type counter_t is protected body
    variable v : natural := 0;
    procedure inc (by : in natural := 1) is
    begin
      v := v + by;
    end procedure;
    procedure reset is
    begin
      v := 0;
    end procedure;
    impure function get return natural is
    begin
      return v;
    end function;
    impure function ge (n : natural) return boolean is
    begin
      return v >= n;
    end function;
  end protected body;
end package body;
use work.cnt_pkg.all;
entity tb is
end entity;
architecture sim of tb is
  shared variable c : counter_t;
  signal n : natural;
begin
  process
    variable l : counter_t;
  begin
    c.inc;
    c.inc(3);
    l.reset;
    n <= c.get + l.get;
    if c.ge(4) then
      c.reset;
    end if;
    wait;
  end process;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  struct Calls : public UhdmListener {
    std::multiset<std::string> calls;
    std::set<std::string> vars;
    void enterMethod_func_call(const method_func_call* c) override {
      if (c->Function() && c->Prefix())
        calls.insert(StrCat(c->Prefix()->VpiName(), ".", c->VpiName(), ":",
                            c->VpiLineNo()));
    }
    void enterMethod_task_call(const method_task_call* c) override {
      if (c->Task() && c->Prefix())
        calls.insert(StrCat(c->Prefix()->VpiName(), ".", c->VpiName(), ":",
                            c->VpiLineNo()));
    }
    void enterClass_var(const class_var* v) override {
      vars.insert(std::string(v->VpiName()));
    }
  } calls;
  ASSERT_NE(d.get()->TopModules(), nullptr);
  ASSERT_EQ(d.get()->TopModules()->size(), 1u);
  calls.listenAny(d.get()->TopModules()->at(0));
  EXPECT_EQ(calls.vars, (std::set<std::string>{"c", "l"}));
  const std::set<std::string> distinct(calls.calls.begin(), calls.calls.end());
  EXPECT_EQ(distinct, (std::set<std::string>{
                          "c.inc:41", "c.inc:42", "l.reset:43", "c.get:44",
                          "l.get:44", "c.ge:45", "c.reset:46"}));
  // The class holds the state and the methods.
  const class_defn* cd = nullptr;
  ASSERT_NE(d.get()->AllPackages(), nullptr);
  for (const package* p : *d.get()->AllPackages())
    if (p->Class_defns())
      for (const class_defn* c : *p->Class_defns())
        if (c->VpiName() == "counter_t") cd = c;
  ASSERT_NE(cd, nullptr);
  ASSERT_NE(cd->Variables(), nullptr);
  EXPECT_EQ(cd->Variables()->size(), 1u);
  ASSERT_NE(cd->Task_funcs(), nullptr);
  EXPECT_EQ(cd->Task_funcs()->size(), 4u);
}

TEST(VhdlUhdmBuilder, ModeView) {
  // A mode view (VHDL-2019, LRM 6.5.2): the mode of each element of a
  // record.  A port of a view is one port of the record, inout when its
  // elements differ in mode; v'converse is the view of the other side.
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  type rec_t is record
    valid : bit;
    data : bit_vector(7 downto 0);
    ready : bit;
  end record;
  type rec_arr_t is array (0 to 1) of rec_t;
  view master_view of rec_t is
    valid, data : out;
    ready : in;
  end view;
  alias slave_view is master_view'converse;
  alias m2 is master_view;
  view in_view of rec_t is
    valid, data, ready : in;
  end view in_view;
  type pair_t is record
    m : rec_t;
    s : rec_t;
  end record;
  view pair_view of pair_t is
    m : view master_view;
    s : view slave_view;
  end view;
  procedure drive (signal b : view master_view; signal c : view in_view of rec_t);
end package;
package body p is
  procedure drive (signal b : view master_view; signal c : view in_view of rec_t) is
  begin
    b.valid <= c.valid;
  end procedure;
end package body;
use work.p.all;
entity top is
  port (b : view master_view; b2 : view slave_view of rec_t;
        arr : view (m2) of rec_arr_t; pp : view pair_view'converse;
        i : view work.p.in_view; o : view in_view'converse);
end entity;
architecture a of top is
begin
  b.valid <= b.ready;
  b.data <= b2.data;
  b2.ready <= b2.valid;
  arr(0).valid <= arr(1).ready;
  o <= i;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  ASSERT_EQ(d.get()->TopModules()->size(), 1u);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Ports(), nullptr);
  std::map<std::string, const port*> ports;
  for (const port* pt : *top->Ports()) ports[std::string(pt->VpiName())] = pt;
  ASSERT_EQ(ports.size(), 6u);
  auto typeName = [](const port* pt) {
    return std::string(pt->Typespec()->Actual_typespec()->VpiName());
  };
  auto modes = [](const mode_view* mv) {
    std::string out;
    for (const io_decl* io : *mv->Io_decls()) {
      out += std::string(io->VpiName()) + ":" +
             std::to_string(io->VpiDirection()) + " ";
    }
    return out;
  };
  const std::string in = std::to_string(vpiInput);
  const std::string out = std::to_string(vpiOutput);
  const std::string inout = std::to_string(vpiInout);

  const port* b = ports["b"];
  ASSERT_NE(b->Mode_view(), nullptr);
  EXPECT_EQ(b->Mode_view()->VpiName(), "master_view");
  EXPECT_EQ(b->VpiDirection(), vpiInout);
  EXPECT_EQ(typeName(b), "rec_t");
  EXPECT_NE(any_cast<const struct_typespec*>(b->Typespec()->Actual_typespec()),
            nullptr);
  EXPECT_EQ(modes(b->Mode_view()),
            "valid:" + out + " data:" + out + " ready:" + in + " ");
  EXPECT_EQ(b->Mode_view()->Typespec()->Actual_typespec(),
            b->Typespec()->Actual_typespec());

  const port* b2 = ports["b2"];
  ASSERT_NE(b2->Mode_view(), nullptr);
  EXPECT_EQ(b2->Mode_view()->VpiName(), "master_view'converse");
  EXPECT_EQ(b2->VpiDirection(), vpiInout);
  EXPECT_EQ(modes(b2->Mode_view()),
            "valid:" + in + " data:" + in + " ready:" + out + " ");

  // An array of records, each element seen through the view.
  const port* arr = ports["arr"];
  EXPECT_EQ(arr->Mode_view(), b->Mode_view());
  EXPECT_EQ(typeName(arr), "rec_arr_t");

  // Nested views, and the converse of each.
  const port* pp = ports["pp"];
  ASSERT_NE(pp->Mode_view(), nullptr);
  EXPECT_EQ(pp->VpiDirection(), vpiInout);
  ASSERT_EQ(pp->Mode_view()->Io_decls()->size(), 2u);
  EXPECT_EQ(modes(pp->Mode_view()), "m:" + inout + " s:" + inout + " ");
  EXPECT_EQ(pp->Mode_view()->Io_decls()->at(0)->Mode_view(), b2->Mode_view());
  EXPECT_EQ(pp->Mode_view()->Io_decls()->at(1)->Mode_view(), b->Mode_view());

  // Every element in one mode: a port of that mode.
  EXPECT_EQ(ports["i"]->VpiDirection(), vpiInput);
  EXPECT_EQ(ports["i"]->VhpiModeP(), vhpiInMode);
  EXPECT_EQ(ports["o"]->VpiDirection(), vpiOutput);
  EXPECT_EQ(ports["o"]->VhpiModeP(), vhpiOutMode);
  EXPECT_EQ(ports["o"]->Mode_view()->VpiName(), "in_view'converse");

  // The package lists its views, and the signal parameters of its
  // procedure have theirs.
  ASSERT_NE(d.get()->AllPackages(), nullptr);
  const package* pk = nullptr;
  for (const package* x : *d.get()->AllPackages())
    if (x->VpiName() == "p") pk = x;
  ASSERT_NE(pk, nullptr);
  ASSERT_NE(pk->Mode_views(), nullptr);
  std::set<std::string> views;
  for (const mode_view* mv : *pk->Mode_views())
    views.emplace(mv->VpiFullName());
  EXPECT_EQ(views.count("work@p.master_view"), 1u);
  EXPECT_EQ(views.count("work@p.master_view'converse"), 1u);
  EXPECT_EQ(views.count("work@p.pair_view"), 1u);
  ASSERT_NE(pk->Task_funcs(), nullptr);
  const task_func* drive = nullptr;
  for (const task_func* tf : *pk->Task_funcs())
    if (tf->VpiName() == "drive" && tf->Stmt()) drive = tf;
  ASSERT_NE(drive, nullptr);
  ASSERT_EQ(drive->Io_decls()->size(), 2u);
  EXPECT_EQ(drive->Io_decls()->at(0)->Mode_view(), b->Mode_view());
  EXPECT_EQ(drive->Io_decls()->at(0)->VpiDirection(), vpiInout);
  EXPECT_EQ(drive->Io_decls()->at(0)->VpiObjectClass(), vpiSignalClass);
  EXPECT_EQ(drive->Io_decls()->at(1)->VpiDirection(), vpiInput);
}

TEST(VhdlUhdmBuilder, ModeViewUnsupportedIsReported) {
  // A view of something that is no record, and a port of a view that is
  // not known: reported.
  VhdlDesign notRecord(std::vector<std::string_view>{R"(
entity e is
end entity;
architecture a of e is
  view v of bit is
  end view;
begin
end architecture;
)"});
  ASSERT_NE(notRecord.get(), nullptr);
  EXPECT_GT(notRecord.errors(), 0);
  VhdlDesign unknown(std::vector<std::string_view>{R"(
entity e is
  port (p : view nowhere);
end entity;
architecture a of e is
begin
end architecture;
)"});
  ASSERT_NE(unknown.get(), nullptr);
  EXPECT_GT(unknown.errors(), 0);
}

// The subprogram each call is bound to, by the call's name: "" when unbound.
// The calls of a module definition, where a generic has no actual, are left
// out.
struct CallBindings : public UhdmListener {
  std::map<std::string, std::set<std::string>> bound;
  static bool inDefinition(const any* c) {
    for (const any* p = c; p != nullptr; p = p->VpiParent())
      if (const module_inst* m = any_cast<const module_inst*>(p))
        return m->VpiParent() == nullptr ||
               m->VpiParent()->UhdmType() == uhdmdesign;
    return false;
  }
  void enterFunc_call(const func_call* c) override {
    if (inDefinition(c) && c->Function() == nullptr) return;
    bound[std::string(c->VpiName())].insert(
        c->Function() ? std::string(c->Function()->VpiFullName()) : "");
  }
  void enterTask_call(const task_call* c) override {
    if (inDefinition(c) && c->Task() == nullptr) return;
    bound[std::string(c->VpiName())].insert(
        c->Task() ? std::string(c->Task()->VpiFullName()) : "");
  }
};

TEST(VhdlUhdmBuilder, GenericSubprogram) {
  // A generic subprogram declares nothing callable; each instantiation is
  // a subprogram of its own, with the generic types and constants bound --
  // also one made before the body, which the body then completes.
  VhdlDesign d(std::vector<std::string_view>{R"(
package gp is
  function max_of generic (type t; function "<" (l, r : t) return boolean is <>)
    (a, b : t) return t;
  function max_int is new max_of generic map (t => integer);
  procedure swap generic (type t) (variable a, b : inout t);
  procedure swap_bv is new swap generic map (t => bit_vector(7 downto 0));
  function fact generic (type t; one : t; function "*" (l, r : t) return t is <>)
    (n : t) return t;
end package;
package body gp is
  function max_of generic (type t; function "<" (l, r : t) return boolean is <>)
    (a, b : t) return t is
  begin
    if a < b then return b; else return a; end if;
  end function;
  procedure swap generic (type t) (variable a, b : inout t) is
    variable tmp : t;
  begin
    tmp := a; a := b; b := tmp;
  end procedure;
  function fact generic (type t; one : t; function "*" (l, r : t) return t is <>)
    (n : t) return t is
  begin
    if n = one then return one; end if;
    return n * fact(n - one);
  end function;
end package body;
use work.gp.all;
entity top is
  port (a, b : in integer; ra : in real; o, p, q : out integer; rq : out real);
end entity;
architecture rtl of top is
  function adder generic (type t; n : t) (x : t) return t is
  begin
    return x + n;
  end function;
  function add1 is new adder generic map (t => integer, n => 1);
  function add1 is new adder generic map (t => real, n => 1.0);
  function fact_int is new work.gp.fact generic map (t => integer, one => 1);
  function adder is new adder generic map (integer, 5);
  function addn generic (n : integer) (x : real) return real is
  begin
    return x;
  end function;
  function addn generic (n : integer) (x : integer) return integer is
  begin
    return x + n;
  end function;
  function add7 is new addn [integer return integer] generic map (7);
begin
  o <= max_int(a, b);
  p <= fact_int(add1(a));
  rq <= add1(ra);
  q <= adder(add7(b));
  process (a, b)
    variable x, y : bit_vector(7 downto 0);
  begin
    swap_bv(x, y);
  end process;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  CallBindings calls;
  ASSERT_NE(d.get()->TopModules(), nullptr);
  ASSERT_EQ(d.get()->TopModules()->size(), 1u);
  const module_inst* top = d.get()->TopModules()->at(0);
  calls.listenAny(top);
  ASSERT_NE(d.get()->TopPackages(), nullptr);
  for (const package* p : *d.get()->TopPackages()) calls.listenAny(p);
  using Names = std::set<std::string>;
  EXPECT_EQ(calls.bound["max_int"], Names{"work@gp.max_int"});
  EXPECT_EQ(calls.bound["swap_bv"], Names{"work@gp.swap_bv"});
  EXPECT_EQ(calls.bound["fact_int"], Names{"work@top.fact_int"});
  // Inside the generic subprogram its name is the instance being built.
  EXPECT_EQ(calls.bound["fact"], Names{"work@top.fact_int"});
  EXPECT_EQ(calls.bound["adder"], Names{"work@top.adder"});
  EXPECT_EQ(calls.bound["add7"], Names{"work@top.add7"});
  // The generic subprograms themselves are not in the model; max_int, made
  // before the body of max_of, has that body; the two add1 differ by the
  // type of their formal.
  std::map<std::string, const task_func*> tfs;
  int add1Int = 0, add1Real = 0;
  auto collect = [&](const VectorOftask_func* v) {
    if (v == nullptr) return;
    for (const task_func* tf : *v) {
      tfs[std::string(tf->VpiFullName())] = tf;
      if (tf->VpiName() != "add1") continue;
      const typespec* ts = tf->Io_decls()->at(0)->Typespec()->Actual_typespec();
      if (ts->UhdmType() == uhdmint_typespec) add1Int++;
      if (ts->UhdmType() == uhdmreal_typespec) add1Real++;
    }
  };
  collect(top->Task_funcs());
  for (const package* p : *d.get()->TopPackages()) collect(p->Task_funcs());
  EXPECT_EQ(tfs.count("work@gp.max_of"), 0u);
  EXPECT_EQ(tfs.count("work@gp.swap"), 0u);
  EXPECT_EQ(tfs.count("work@gp.fact"), 0u);
  EXPECT_EQ(add1Int, 1);
  EXPECT_EQ(add1Real, 1);
  // The signature picks the generic subprogram of that profile.
  ASSERT_EQ(tfs.count("work@top.add7"), 1u);
  EXPECT_EQ(tfs["work@top.add7"]
                ->Io_decls()
                ->at(0)
                ->Typespec()
                ->Actual_typespec()
                ->UhdmType(),
            uhdmint_typespec);
  ASSERT_EQ(tfs.count("work@gp.max_int"), 1u);
  const task_func* maxInt = tfs["work@gp.max_int"];
  EXPECT_NE(maxInt->Stmt(), nullptr);
  ASSERT_NE(maxInt->Io_decls(), nullptr);
  ASSERT_EQ(maxInt->Io_decls()->size(), 2u);
  EXPECT_EQ(
      maxInt->Io_decls()->at(0)->Typespec()->Actual_typespec()->UhdmType(),
      uhdmint_typespec);
  ASSERT_EQ(tfs.count("work@gp.swap_bv"), 1u);
  EXPECT_NE(tfs["work@gp.swap_bv"]->Stmt(), nullptr);
  ASSERT_EQ(tfs.count("work@top.fact_int"), 1u);
  // The constant generic is a parameter of the instance, with its actual.
  ASSERT_NE(tfs["work@top.fact_int"]->Param_assigns(), nullptr);
  ASSERT_EQ(tfs["work@top.fact_int"]->Param_assigns()->size(), 1u);
  EXPECT_EQ(constValue(tfs["work@top.fact_int"]->Param_assigns()->at(0)->Rhs()),
            1);
}

TEST(VhdlUhdmBuilder, GenericSubprogramFormal) {
  // generic (function f ...): a call of the formal is a call of the
  // actual's subprogram -- the one named in the generic map, the default's,
  // or for `is <>` the one of the formal's name where the unit is
  // instantiated; among overloads, the one of the formal's profile.
  VhdlDesign d(std::vector<std::string_view>{R"(
package fns is
  function neg (x : integer) return integer;
  function scale (x : integer) return integer;
  function scale (x : bit) return bit;
end package;
package body fns is
  function neg (x : integer) return integer is
  begin
    return -x;
  end function;
  function scale (x : integer) return integer is
  begin
    return 4 * x;
  end function;
  function scale (x : bit) return bit is
  begin
    return not x;
  end function;
end package body;
package gp is
  generic (type t; function conv (x : t) return t);
  function twice (x : t) return t;
end package;
package body gp is
  function twice (x : t) return t is
  begin
    return conv(conv(x));
  end function;
end package body;
use work.fns.all;
entity e is
  generic (function f (x : integer) return integer;
           function g (x : integer) return integer is neg;
           function scale (x : integer) return integer is <>;
           procedure log (x : in integer));
  port (a : in integer; o : out integer);
end entity;
architecture rtl of e is
begin
  process (a)
  begin
    log(a);
    o <= f(g(scale(a)));
  end process;
end architecture;
use work.fns.all;
entity top is
  port (a : in integer; o, p : out integer);
end entity;
architecture rtl of top is
  function twice (x : integer) return integer is
  begin
    return 2 * x;
  end function;
  procedure show (x : in integer) is
  begin
    report "x";
  end procedure;
  package pi is new work.gp generic map (t => integer, conv => work.fns.neg);
begin
  u : entity work.e generic map (f => twice, log => show) port map (a, o);
  p <= pi.twice(a);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  CallBindings calls;
  ASSERT_NE(d.get()->TopModules(), nullptr);
  ASSERT_EQ(d.get()->TopModules()->size(), 1u);
  calls.listenAny(d.get()->TopModules()->at(0));
  ASSERT_NE(d.get()->TopPackages(), nullptr);
  for (const package* p : *d.get()->TopPackages())
    if (p->VpiName() == "top.pi") calls.listenAny(p);
  using Names = std::set<std::string>;
  EXPECT_EQ(calls.bound["f"], Names{"work@top.twice"});
  EXPECT_EQ(calls.bound["g"], Names{"work@fns.neg"});
  EXPECT_EQ(calls.bound["log"], Names{"work@top.show"});
  ASSERT_EQ(calls.bound["scale"].size(), 1u);
  const std::string scale = *calls.bound["scale"].begin();
  EXPECT_EQ(scale, "work@fns.scale");
  EXPECT_EQ(calls.bound["conv"], Names{"work@fns.neg"});
}

TEST(VhdlUhdmBuilder, GenericPackageFormal) {
  // generic (package p is new gp generic map (<>)): the formal is the
  // instance its actual names, and p.item an item of that instance.
  VhdlDesign d(std::vector<std::string_view>{R"(
package gp is
  generic (width : natural := 4);
  constant mask_w : natural := width * 2;
  function widen (x : integer) return integer;
end package;
package body gp is
  function widen (x : integer) return integer is
  begin
    return x * mask_w;
  end function;
end package body;
package user is
  generic (package p is new work.gp generic map (<>));
  constant total : natural := p.mask_w + 1;
  function f (x : integer) return integer;
end package;
package body user is
  use p.all;
  function f (x : integer) return integer is
  begin
    return widen(x);
  end function;
end package body;
package gp8 is new work.gp generic map (width => 8);
package user8 is new work.user generic map (p => work.gp8);
entity leaf is
  generic (package q is new work.gp generic map (<>));
  port (a : in integer; o : out integer);
end entity;
architecture rtl of leaf is
begin
  o <= q.widen(a) + q.mask_w;
end architecture;
entity mid is
  generic (package p is new work.gp generic map (<>));
  port (a : in integer; o : out integer);
end entity;
architecture rtl of mid is
begin
  u : entity work.leaf generic map (q => p) port map (a, o);
end architecture;
entity top is
  port (a : in integer; o, o2 : out integer;
        v : out bit_vector(work.user8.total - 1 downto 0));
end entity;
architecture rtl of top is
  package gp3 is new work.gp generic map (width => 3);
begin
  o <= work.user8.f(a);
  v <= (others => '0');
  u : entity work.mid generic map (p => gp3) port map (a, o2);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  CallBindings calls;
  ASSERT_NE(d.get()->TopPackages(), nullptr);
  for (const package* p : *d.get()->TopPackages()) calls.listenAny(p);
  using Names = std::set<std::string>;
  ASSERT_NE(d.get()->TopModules(), nullptr);
  ASSERT_EQ(d.get()->TopModules()->size(), 1u);
  calls.listenAny(d.get()->TopModules()->at(0));
  // user8's call is gp8's widen; in the instances, the formal handed down
  // from mid to leaf is top's own gp3.
  // A definition sees the formal itself: leaf's q is gp, its generics open.
  const Names widen{"work@gp8.widen", "work@leaf.q.widen",
                    "work@top.gp3.widen"};
  EXPECT_EQ(calls.bound["widen"], widen);
  const module_inst* top = d.get()->TopModules()->at(0);
  int64_t left = -1;
  for (const port* pt : *top->Ports()) {
    if (pt->VpiName() != "v") continue;
    const bit_typespec* bt =
        any_cast<const bit_typespec*>(pt->Typespec()->Actual_typespec());
    ASSERT_NE(bt, nullptr);
    ASSERT_NE(bt->Ranges(), nullptr);
    left = constValue(bt->Ranges()->at(0)->Left_expr());
  }
  EXPECT_EQ(left, 16);
}

// The typespec of a net of a module, and the bounds of its first range.
const typespec* netTypeOf(const module_inst* m, std::string_view name) {
  if (m == nullptr) return nullptr;
  if (const net* n = findNamed<net>(m->Nets(), name))
    return n->Typespec() ? n->Typespec()->Actual_typespec() : nullptr;
  if (const array_net* n = findNamed<array_net>(m->Array_nets(), name))
    return n->Typespec() ? n->Typespec()->Actual_typespec() : nullptr;
  if (const variables* v = findNamed<variables>(m->Variables(), name))
    return v->Typespec() ? v->Typespec()->Actual_typespec() : nullptr;
  return nullptr;
}

std::string firstBounds(const typespec* ts) {
  const VectorOfrange* rs = nullptr;
  if (const logic_typespec* lt = any_cast<const logic_typespec*>(ts))
    rs = lt->Ranges();
  else if (const bit_typespec* bt = any_cast<const bit_typespec*>(ts))
    rs = bt->Ranges();
  else if (const array_typespec* at = any_cast<const array_typespec*>(ts))
    rs = at->Ranges();
  if (rs == nullptr || rs->empty()) return "?";
  return StrCat(constValue(rs->at(0)->Left_expr()), ":",
                constValue(rs->at(0)->Right_expr()));
}

const typespec* memberType(const typespec* ts, std::string_view name) {
  const struct_typespec* st = any_cast<const struct_typespec*>(ts);
  if (st == nullptr || st->Members() == nullptr) return nullptr;
  for (const typespec_member* tm : *st->Members())
    if (tm->VpiName() == name && tm->Typespec())
      return tm->Typespec()->Actual_typespec();
  return nullptr;
}

const typespec* elemType(const typespec* ts) {
  const array_typespec* at = any_cast<const array_typespec*>(ts);
  return (at && at->Elem_typespec()) ? at->Elem_typespec()->Actual_typespec()
                                     : nullptr;
}

TEST(VhdlUhdmBuilder, GenericPackageFormalWithMap) {
  // generic (package p is new g generic map (N => WIDTH)) left without an
  // actual, in a top unit or an instance (GHDL issue1262 / issue2749): the
  // formal is g with the generics its own map gives, read where the unit
  // is -- so a port of type p.slv_t is as wide as that unit's WIDTH.
  VhdlDesign d(std::vector<std::string_view>{R"(
package slv is
  generic (N : integer);
  subtype slv_t is bit_vector(N - 1 downto 0);
end package;
entity ent is
  generic (WIDTH : integer := 2;
           package slv_pkg is new work.slv generic map (N => WIDTH));
  port (o : out slv_pkg.slv_t);
end entity;
architecture beh of ent is
begin
  o <= (others => '1');
end architecture;
entity top is
end entity;
architecture rtl of top is
  signal s : bit_vector(4 downto 0);
begin
  e : entity work.ent generic map (WIDTH => 5) port map (o => s);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* ent =
      findNamed<module_inst>(d.get()->AllModules(), "work@ent");
  ASSERT_NE(ent, nullptr);
  EXPECT_EQ(firstBounds(netTypeOf(ent, "o")), "1:0");
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Modules(), nullptr);
  const module_inst* e = findNamed<module_inst>(top->Modules(), "e");
  ASSERT_NE(e, nullptr);
  EXPECT_EQ(firstBounds(netTypeOf(e, "o")), "4:0");
}

TEST(VhdlUhdmBuilder, ConvertedPieceOfOutput) {
  // An output associated piece by piece where a piece is converted (GHDL
  // gna issue2955): `w8(o(1)) => x8` connects o(1) to a net of its own
  // and drives x8 with w8 of that net.
  VhdlDesign d(std::vector<std::string_view>{R"(
package p2 is
  type sv is array (natural range <>) of bit_vector;
  subtype nib is bit_vector(3 downto 0);
  subtype byte is bit_vector(7 downto 0);
  function w8 (x : nib) return byte;
end package;
package body p2 is
  function w8 (x : nib) return byte is
  begin
    return x & x;
  end w8;
end package body;
use work.p2.all;
entity dut2 is
  generic (g : positive);
  port (o : out sv(0 to g-1));
end entity;
architecture a of dut2 is
begin
  o(0) <= "0100";
  o(1) <= "0100";
end architecture;
use work.p2.all;
entity tb_conv is end entity;
architecture a of tb_conv is
  signal y4 : nib;
  signal x8 : byte;
begin
  u : entity work.dut2 generic map (g => 2)
      port map (o(0) => y4, w8(o(1)) => x8);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  const module_inst* u = findNamed<module_inst>(top->Modules(), "u");
  ASSERT_NE(u, nullptr);
  ASSERT_NE(u->Ports(), nullptr);
  const operation* hc =
      any_cast<const operation*>(u->Ports()->at(0)->High_conn());
  ASSERT_NE(hc, nullptr);
  ASSERT_NE(hc->Operands(), nullptr);
  ASSERT_EQ(hc->Operands()->size(), 2u);
  EXPECT_EQ(hc->Operands()->at(0)->VpiName(), "y4");
  EXPECT_EQ(hc->Operands()->at(1)->VpiName(), "u__o__conv0");
  // x8 <= w8(u__o__conv0)
  ASSERT_NE(top->Cont_assigns(), nullptr);
  const cont_assign* drive = nullptr;
  for (const cont_assign* ca : *top->Cont_assigns())
    if (ca->Lhs() && ca->Lhs()->VpiName() == "x8") drive = ca;
  ASSERT_NE(drive, nullptr);
  const func_call* fc = any_cast<const func_call*>(drive->Rhs());
  ASSERT_NE(fc, nullptr);
  EXPECT_EQ(fc->VpiName(), "w8");
  // The element type is not constrained: the net is w8's parameter's.
  EXPECT_EQ(firstBounds(netTypeOf(top, "u__o__conv0")), "3:0");
}

TEST(VhdlUhdmBuilder, RangeRecords) {
  // VHDL-2019 range records (LCS-2016-099; NVC regress range4, VHDL
  // compliance tb_099): T'range'record is a record of T's bounds and a
  // std.standard.range_direction, X'range'value one of its values, and an
  // object of that type stands for its range where a range is expected.
  VhdlDesign d(std::vector<std::string_view>{R"(
entity rr is
end entity;
architecture a of rr is
  type ranges_t is array (natural range <>) of integer'range'record;
  subtype nr is natural'range'record;
  signal a : bit_vector(7 downto 0);
  constant r : nr := a'range'value;
  signal x : bit_vector(r);
  constant r2 : nr := (direction => descending, left => 30, right => 0);
  signal y : bit_vector(r2);
  subtype s is integer range 2 to 9;
  alias srr is s'range'record;
  constant k : srr := s'range'value;
  signal z : bit_vector(k);
  constant set : ranges_t := (s'range'value, (1, 3, ascending));
  function f (q : nr) return natural is
    variable v : bit_vector(q);
  begin
    return v'length;
  end function;
begin
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  // A range record that is not static: its direction is not known.
  EXPECT_EQ(d.errors(), 1u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@rr");
  ASSERT_NE(m, nullptr);
  EXPECT_EQ(firstBounds(netTypeOf(m, "x")), "7:0");
  EXPECT_EQ(firstBounds(netTypeOf(m, "y")), "30:0");
  EXPECT_EQ(firstBounds(netTypeOf(m, "z")), "2:9");
  const typespec* ranges = nullptr;
  for (const typespec* ts : *m->Typespecs())
    if (ts->VpiName() == "ranges_t") ranges = ts;
  const struct_typespec* rec =
      any_cast<const struct_typespec*>(elemType(ranges));
  ASSERT_NE(rec, nullptr);
  ASSERT_NE(rec->Members(), nullptr);
  ASSERT_EQ(rec->Members()->size(), 3u);
  EXPECT_EQ(rec->Members()->at(0)->VpiName(), "left");
  EXPECT_EQ(rec->Members()->at(1)->VpiName(), "right");
  EXPECT_NE(any_cast<const int_typespec*>(memberType(rec, "left")), nullptr);
  const enum_typespec* dir =
      any_cast<const enum_typespec*>(memberType(rec, "direction"));
  ASSERT_NE(dir, nullptr);
  EXPECT_EQ(dir->VpiName(), "range_direction");
  ASSERT_NE(dir->Enum_consts(), nullptr);
  EXPECT_EQ(dir->Enum_consts()->size(), 2u);
}

TEST(VhdlUhdmBuilder, VitalTableTypes) {
  // ieee.vital_primitives' VitalStateTableType: a two-dimensional array of
  // VitalStateSymbolType, a subtype of the enumeration VitalTableSymbolType
  // (NVC regress vital1).
  VhdlDesign d(std::vector<std::string_view>{R"(
library ieee;
use ieee.vital_timing.all;
use ieee.vital_primitives.all;
use ieee.std_logic_1164.all;
entity v is
end entity;
architecture test of v is
  constant tbl : VitalStateTableType := (('0', '-', '0'), ('1', '/', 'S'));
  constant sym : VitalTruthSymbolType := 'X';
begin
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@v");
  ASSERT_NE(m, nullptr);
  const typespec* tbl = nullptr;
  const typespec* sym = nullptr;
  for (const any* p : *m->Parameters()) {
    const parameter* pm = any_cast<const parameter*>(p);
    if (pm == nullptr || pm->Typespec() == nullptr) continue;
    if (pm->VpiName() == "tbl") tbl = pm->Typespec()->Actual_typespec();
    if (pm->VpiName() == "sym") sym = pm->Typespec()->Actual_typespec();
  }
  const array_typespec* at = any_cast<const array_typespec*>(tbl);
  ASSERT_NE(at, nullptr);
  EXPECT_EQ(at->VpiName(), "vitalstatetabletype");
  ASSERT_NE(at->Index_typespecs(), nullptr);
  EXPECT_EQ(at->Index_typespecs()->size(), 2u);
  const enum_typespec* et = any_cast<const enum_typespec*>(elemType(at));
  ASSERT_NE(et, nullptr);
  ASSERT_NE(et->Enum_consts(), nullptr);
  ASSERT_EQ(et->Enum_consts()->size(), 23u);
  EXPECT_EQ(et->Enum_consts()->front()->VpiName(), "'/'");
  EXPECT_EQ(et->Enum_consts()->back()->VpiName(), "'S'");
  EXPECT_EQ(sym, et);
}

// A generate condition or selector that is a string: a literal, or a
// constant or generic whose value is one (`if MODE = "fast" generate`).
TEST(VhdlUhdmBuilder, GrammarBatch) {
  // else unaffected in a conditional variable assignment (VHDL-2019), a
  // character literal after an opening parenthesis, a Latin-1 letter in an
  // identifier, a conditional analysis directive.
  VhdlDesign d(std::vector<std::string_view>{R"(
entity e is
  port (a : in bit; n : in integer; q : out integer);
end entity;
architecture rtl of e is
  constant pair : string := ('(', ' ');
  signal café : bit;
`if TOOL_TYPE = "SIMULATION" then
  this is not analyzed
`else
  signal kept : bit;
`end if
begin
  café <= a;
  kept <= a;
  process (a, n)
    variable v : integer;
  begin
    v := 1 when n = 0 else unaffected when n = 1 else 3;
    v := 5 when a = '1' else unaffected;
    q <= v;
  end process;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Nets(), nullptr);
  std::set<std::string> nets;
  for (const net* n : *top->Nets()) nets.insert(std::string(n->VpiName()));
  EXPECT_EQ(nets.count("kept"), 1u);
  EXPECT_EQ(nets.count("caf\xC3\xA9"), 1u);
  // The unaffected arms: null statements, and no else for the second.
  struct Nulls : public UhdmListener {
    std::set<const any*> nulls, ifs, ifElses;
    void enterNull_stmt(const null_stmt* o) override { nulls.insert(o); }
    void enterIf_stmt(const if_stmt* o) override { ifs.insert(o); }
    void enterIf_else(const if_else* o) override { ifElses.insert(o); }
  } nulls;
  nulls.listenAny(top);
  // Each is seen in the process and in its elaborated copy.
  EXPECT_EQ(nulls.nulls.size(), 2u);
  EXPECT_EQ(nulls.ifElses.size(), 4u);
  EXPECT_EQ(nulls.ifs.size(), 2u);
}

// Conditional analysis identifiers from the command line (-vhdlcond): a
// user identifier, and an override of the standard TOOL_TYPE, which flips
// the branch analyzed.  `warning and `error in the text analyzed only.
TEST(VhdlUhdmBuilder, CondIdentifiersFromCommandLine) {
  const std::string_view src = R"(
entity e is
  port (a : in bit; q : out bit);
end entity;
architecture rtl of e is
`if TOOL_TYPE = "SIMULATION" then
  `warning "simulation model"
  signal sim_only : bit;
`else
  `warning "synthesis model"
  signal synth_only : bit;
`end if
`if Board = "arty" then
  signal arty : bit;
`elsif BOARD /= "" then
  `error "unknown board"
`end if
begin
  q <= a;
end architecture;
)";
  auto nets = [](const VhdlDesign& d) {
    std::set<std::string> out;
    if (d.get() == nullptr || d.get()->TopModules() == nullptr ||
        d.get()->TopModules()->empty())
      return out;
    const module_inst* top = d.get()->TopModules()->at(0);
    if (top->Nets() == nullptr) return out;
    for (const net* n : *top->Nets()) out.insert(std::string(n->VpiName()));
    return out;
  };
  {
    VhdlDesign d(std::vector<std::string_view>{src});
    ASSERT_NE(d.get(), nullptr);
    EXPECT_EQ(d.errors(), 0u);
    const std::set<std::string> n = nets(d);
    EXPECT_EQ(n.count("synth_only"), 1u);
    EXPECT_EQ(n.count("sim_only"), 0u);
    EXPECT_EQ(n.count("arty"), 0u);
    EXPECT_EQ(d.reports(ErrorDefinition::PA_VHDL_WARNING_DIRECTIVE),
              std::vector<std::string>{"synthesis model"});
  }
  {
    VhdlDesign::Options options;
    options.args = {"-vhdlcond", "tool_type=SIMULATION", "-vhdlcond",
                    "BOARD=arty"};
    VhdlDesign d({{"f0.vhd", src}}, {}, options);
    ASSERT_NE(d.get(), nullptr);
    EXPECT_EQ(d.errors(), 0u);
    const std::set<std::string> n = nets(d);
    EXPECT_EQ(n.count("sim_only"), 1u);
    EXPECT_EQ(n.count("synth_only"), 0u);
    EXPECT_EQ(n.count("arty"), 1u);
    EXPECT_EQ(d.reports(ErrorDefinition::PA_VHDL_WARNING_DIRECTIVE),
              std::vector<std::string>{"simulation model"});
  }
  {
    // The `error: the file is not analyzed, so there is no design unit.
    VhdlDesign::Options options;
    options.args = {"-vhdlcond", "board=zed"};
    VhdlDesign d({{"f0.vhd", src}}, {}, options);
    EXPECT_EQ(d.errors(), 1u);
    EXPECT_EQ(d.reports(ErrorDefinition::PA_VHDL_ERROR_DIRECTIVE),
              std::vector<std::string>{"unknown board"});
    EXPECT_TRUE(nets(d).empty());
  }
}

TEST(VhdlUhdmBuilder, IndexConstraintFromFormalRange) {
  // t(x'range, 3 downto 0): an index constraint of several ranges parses as
  // a constraint, not as a name; the range of an unconstrained formal is
  // x'left to x'right there too.
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  subtype nibble is bit_vector(3 downto 0);
  type vv_t is array (natural range <>) of nibble;
  type m_t is array (natural range <>, natural range <>) of bit;
  function to_m (vv : vv_t) return m_t;
end package;
package body p is
  function to_m (vv : vv_t) return m_t is
    variable m : m_t(vv'range, 3 downto 0);
    variable n : m_t(1 to 2, vv'reverse_range);
  begin
    for i in vv'range loop
      for j in nibble'range loop
        m(i, j) := vv(i)(j);
      end loop;
    end loop;
    return m;
  end function;
end package body;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const package* pk = findNamed<package>(d.get()->AllPackages(), "p");
  ASSERT_NE(pk, nullptr);
  const task_func* tf = findNamed<task_func>(pk->Task_funcs(), "to_m");
  ASSERT_NE(tf, nullptr);
  const variables* m = findNamed<variables>(tf->Variables(), "m");
  ASSERT_NE(m, nullptr);
  ASSERT_NE(m->Typespec(), nullptr);
  const array_typespec* at =
      any_cast<const array_typespec*>(m->Typespec()->Actual_typespec());
  ASSERT_NE(at, nullptr);
  ASSERT_NE(at->Ranges(), nullptr);
  ASSERT_EQ(at->Ranges()->size(), 2u);
  const attribute_name* left =
      any_cast<const attribute_name*>(at->Ranges()->at(0)->Left_expr());
  ASSERT_NE(left, nullptr);
  EXPECT_EQ(left->VpiName(), "left");
  EXPECT_EQ(constValue(at->Ranges()->at(1)->Left_expr()), 3);
  const variables* n = findNamed<variables>(tf->Variables(), "n");
  ASSERT_NE(n, nullptr);
  at = any_cast<const array_typespec*>(n->Typespec()->Actual_typespec());
  ASSERT_NE(at, nullptr);
  ASSERT_EQ(at->Ranges()->size(), 2u);
  left = any_cast<const attribute_name*>(at->Ranges()->at(1)->Left_expr());
  ASSERT_NE(left, nullptr);
  EXPECT_EQ(left->VpiName(), "right");
}

TEST(VhdlUhdmBuilder, FixedAndFloatTypes) {
  // ieee.fixed_pkg and ieee.float_pkg are instances of generic packages the
  // sources seldom provide: their vectors are predefined, as numeric_std's
  // are.  The index is an integer, negative right of the binary point.
  VhdlDesign d(std::vector<std::string_view>{R"(
library ieee;
use ieee.std_logic_1164.all;
use ieee.fixed_float_types.all;
use ieee.fixed_pkg.all;
use ieee.float_pkg.all;
entity top is
  generic (round : fixed_round_style_type := fixed_truncate);
  port (a : in sfixed(3 downto -4);
        b : in ufixed(7 downto -3);
        c : in unresolved_ufixed(1 downto 0);
        f : in float32;
        g : in float(5 downto -10);
        o : out u_sfixed(4 downto -4));
end entity;
architecture rtl of top is
  signal h : float64;
begin
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  auto isSigned = [&](std::string_view name) {
    const logic_typespec* lt =
        any_cast<const logic_typespec*>(netTypeOf(m, name));
    return lt != nullptr && lt->VpiSigned();
  };
  EXPECT_EQ(firstBounds(netTypeOf(m, "a")), "3:-4");
  EXPECT_TRUE(isSigned("a"));
  EXPECT_EQ(firstBounds(netTypeOf(m, "b")), "7:-3");
  EXPECT_FALSE(isSigned("b"));
  EXPECT_EQ(firstBounds(netTypeOf(m, "c")), "1:0");
  EXPECT_EQ(firstBounds(netTypeOf(m, "f")), "8:-23");
  EXPECT_FALSE(isSigned("f"));
  EXPECT_EQ(firstBounds(netTypeOf(m, "g")), "5:-10");
  EXPECT_EQ(firstBounds(netTypeOf(m, "o")), "4:-4");
  EXPECT_TRUE(isSigned("o"));
  EXPECT_EQ(firstBounds(netTypeOf(m, "h")), "11:-52");
  // A declaration of the design's own takes precedence.
  VhdlDesign own(std::vector<std::string_view>{R"(
package p is
  type float is (single, double);
end package;
use work.p.all;
entity top is
end entity;
architecture rtl of top is
  signal a : float;
begin
end architecture;
)"});
  ASSERT_NE(own.get(), nullptr);
  EXPECT_EQ(own.errors(), 0u);
  m = findNamed<module_inst>(own.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  EXPECT_NE(any_cast<const enum_typespec*>(netTypeOf(m, "a")), nullptr);
}

TEST(VhdlUhdmBuilder, VitalDelayTypes) {
  // ieee.vital_timing: VitalDelayType is time, VitalDelayType01 /01Z /01ZX
  // one delay for each transition.
  VhdlDesign d(std::vector<std::string_view>{R"(
library ieee;
use ieee.vital_timing.all;
entity top is
  generic (tpd   : VitalDelayType     := 1 ns;
           tpd01 : VitalDelayType01   := (1 ns, 2 ns);
           tpdz  : VitalDelayType01Z  := (others => 1 ns);
           tpdx  : VitalDelayType01ZX := (others => 1 ns));
end entity;
architecture rtl of top is
  signal d0 : VitalDelayType;
  signal d1 : VitalDelayType01;
  signal d2 : VitalDelayType01Z;
  signal d3 : VitalDelayType01ZX;
begin
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  EXPECT_NE(any_cast<const time_typespec*>(netTypeOf(m, "d0")), nullptr);
  EXPECT_EQ(firstBounds(netTypeOf(m, "d1")), "0:1");
  EXPECT_NE(any_cast<const time_typespec*>(elemType(netTypeOf(m, "d1"))),
            nullptr);
  EXPECT_EQ(firstBounds(netTypeOf(m, "d2")), "0:5");
  EXPECT_EQ(firstBounds(netTypeOf(m, "d3")), "0:11");
}

TEST(VhdlUhdmBuilder, FormalPackageOfDefinition) {
  // generic (package p is new gp generic map (<>)): in a unit that is not
  // instantiated, p is gp with its generics still formal, and p.t a type.
  VhdlDesign d(std::vector<std::string_view>{R"(
package adder is
  generic (type t; width : natural := 4);
  subtype word_t is bit_vector(width - 1 downto 0);
  function add (x, y : t) return t;
end package;
package body adder is
  function add (x, y : t) return t is
  begin
    return x;
  end function;
end package body;
entity sub is
  generic (package p is new work.adder generic map (<>);
           package q is new work.adder generic map (t => integer, width => 8));
  port (x, y : in p.t;
        z    : out p.t;
        w    : out q.word_t);
end entity;
architecture rtl of sub is
begin
  z <= p.add(x, y);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@sub");
  ASSERT_NE(m, nullptr);
  const typespec* xt = netTypeOf(m, "x");
  ASSERT_NE(xt, nullptr);
  EXPECT_EQ(xt, netTypeOf(m, "z"));
  // The formal with a generic map has those generics bound.
  EXPECT_EQ(firstBounds(netTypeOf(m, "w")), "7:0");
  EXPECT_NE(findNamed<package>(d.get()->AllPackages(), "sub.p"), nullptr);
}

TEST(VhdlUhdmBuilder, ConstraintOfSelectedTypeMark) {
  // pkg.rec(field(7 downto 0)), lib.pkg.vec(0 to 3): the type mark is a
  // selected name, the constraint what follows it.
  VhdlDesign d(std::vector<std::string_view>{R"(
package pkg is
  type rec is record
    data : bit_vector;
    keep : bit_vector;
  end record;
  type int_list_t is array (natural range <>) of integer;
  type vv_t is array (natural range <>) of bit_vector;
end package;
entity top is
  port (r : in pkg.rec(data(7 downto 0), keep(0 downto 0));
        s : in work.pkg.rec(data(3 downto 0), keep(open)));
end entity;
architecture rtl of top is
  signal l : work.pkg.int_list_t(0 to 3);
  signal v : pkg.vv_t(1 to 2)(5 downto 0);
begin
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  EXPECT_EQ(firstBounds(memberType(netTypeOf(m, "r"), "data")), "7:0");
  EXPECT_EQ(firstBounds(memberType(netTypeOf(m, "r"), "keep")), "0:0");
  EXPECT_EQ(firstBounds(memberType(netTypeOf(m, "s"), "data")), "3:0");
  EXPECT_EQ(firstBounds(netTypeOf(m, "l")), "0:3");
  EXPECT_EQ(firstBounds(netTypeOf(m, "v")), "1:2");
  EXPECT_EQ(firstBounds(elemType(netTypeOf(m, "v"))), "5:0");
}

TEST(VhdlUhdmBuilder, RecordElementLevelsConstraint) {
  // rec(a(1 to 2)(x(1 to 3))): the element a is an array of records, whose
  // index and then whose element x are constrained.
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  type rec1_t is record
    x : bit_vector;
  end record;
  type rec1_array_t is array (natural range <>) of rec1_t;
  type rec2_t is record
    a : rec1_array_t;
  end record;
  type rec2_array_t is array (natural range <>) of rec2_t;
end package;
use work.p.all;
entity top is
  port (r : in rec2_t(a(1 to 2)(x(1 to 3)));
        q : in rec2_array_t(0 to 1)(a(0 to 31)(x(7 downto 0)));
        o : in rec2_t(a(4 to 5)(open)));
end entity;
architecture rtl of top is
begin
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  const typespec* a = memberType(netTypeOf(m, "r"), "a");
  EXPECT_EQ(firstBounds(a), "1:2");
  EXPECT_EQ(firstBounds(memberType(elemType(a), "x")), "1:3");
  const typespec* q = netTypeOf(m, "q");
  EXPECT_EQ(firstBounds(q), "0:1");
  a = memberType(elemType(q), "a");
  EXPECT_EQ(firstBounds(a), "0:31");
  EXPECT_EQ(firstBounds(memberType(elemType(a), "x")), "7:0");
  a = memberType(netTypeOf(m, "o"), "a");
  EXPECT_EQ(firstBounds(a), "4:5");
  EXPECT_EQ(firstBounds(memberType(elemType(a), "x")), "?");
}

TEST(VhdlUhdmBuilder, SubtypeOfSelectedObject) {
  // r.field'subtype, a(0)'subtype: the subtype of an element of an object;
  // x'subtype(0 to 3) constrains it.
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  type rec_t is record
    data : bit_vector;
    tag  : bit_vector(2 downto 0);
  end record;
  type rec_array_t is array (natural range <>) of rec_t;
end package;
use work.p.all;
entity top is
  port (r : in rec_t(data(7 downto 0));
        a : in rec_array_t(0 to 1)(data(3 downto 0)));
end entity;
architecture rtl of top is
  signal s : r.data'subtype;
  signal t : r.tag'subtype;
  signal e : a(0)'subtype;
  signal f : a(0).data'subtype;
  signal u : bit_vector(15 downto 0);
  signal w : u'subtype;
begin
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  EXPECT_EQ(firstBounds(netTypeOf(m, "s")), "7:0");
  EXPECT_EQ(firstBounds(netTypeOf(m, "t")), "2:0");
  EXPECT_EQ(firstBounds(memberType(netTypeOf(m, "e"), "data")), "3:0");
  EXPECT_EQ(firstBounds(netTypeOf(m, "f")), "3:0");
  EXPECT_EQ(firstBounds(netTypeOf(m, "w")), "15:0");
}

TEST(VhdlUhdmBuilder, IndexAndDesignatedSubtype) {
  // t'index, t'index(n): the subtype of an index of an array;
  // t'designated_subtype: what an access or file type designates
  // (VHDL-2019).  An index the array does not have is reported.
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  type map_t is array (integer range <>, boolean range <>) of integer;
  type int_ptr is access integer;
  type int_file is file of integer;
  signal i1 : map_t'index;
  signal i2 : map_t'index(2);
  signal i3 : bit_vector'index;
  signal d1 : int_ptr'designated_subtype;
  signal d2 : int_file'designated_subtype;
end package;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const package* pk = findNamed<package>(d.get()->AllPackages(), "p");
  ASSERT_NE(pk, nullptr);
  auto typeOf = [&](std::string_view name) -> const typespec* {
    const net* n = findNamed<net>(pk->Nets(), name);
    return (n && n->Typespec()) ? n->Typespec()->Actual_typespec() : nullptr;
  };
  EXPECT_NE(any_cast<const int_typespec*>(typeOf("i1")), nullptr);
  EXPECT_NE(any_cast<const bit_typespec*>(typeOf("i2")), nullptr);
  ASSERT_NE(typeOf("i3"), nullptr);
  EXPECT_EQ(typeOf("i3")->VpiName(), "natural");
  EXPECT_NE(any_cast<const int_typespec*>(typeOf("d1")), nullptr);
  EXPECT_NE(any_cast<const int_typespec*>(typeOf("d2")), nullptr);
  VhdlDesign bad(std::vector<std::string_view>{R"(
package p is
  type map_t is array (integer range <>, boolean range <>) of integer;
  signal i3 : map_t'index(3);
end package;
)"});
  ASSERT_NE(bad.get(), nullptr);
  EXPECT_EQ(bad.errors(), 1u);
}

TEST(VhdlUhdmBuilder, ReturnIdentifier) {
  // return rv_t of bit_vector (VHDL-2019): rv_t is the subtype of the
  // result, a type inside the function -- not its result variable.
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  function to_bv (x : natural) return rv_t of bit_vector;
end package;
package body p is
  function to_bv (x : natural) return rv_t of bit_vector is
    variable rv : rv_t := (others => '0');
  begin
    return rv;
  end function;
end package body;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const package* pk = findNamed<package>(d.get()->AllPackages(), "p");
  ASSERT_NE(pk, nullptr);
  const function* f = findNamed<function>(pk->Task_funcs(), "to_bv");
  ASSERT_NE(f, nullptr);
  ASSERT_NE(f->Return(), nullptr);
  EXPECT_EQ(f->Return()->VpiName(), "to_bv");
  const variables* rv = findNamed<variables>(f->Variables(), "rv");
  ASSERT_NE(rv, nullptr);
  ASSERT_NE(rv->Typespec(), nullptr);
  ASSERT_NE(f->Return()->Typespec(), nullptr);
  EXPECT_EQ(rv->Typespec()->Actual_typespec(),
            f->Return()->Typespec()->Actual_typespec());
}

// A case-generate alternative may close with `end <label>;` without a
// `begin` (LRM 11.8), like an if-generate alternative: `n0` below.
TEST(VhdlUhdmBuilder, GenerateOnString) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity leaf is
  generic (MODE : string := "slow"; KIND : string := "none");
  port (a : in bit; y, z : out bit);
end entity;
architecture rtl of leaf is
  constant FAST : string := "fast";
begin
  g_fast : if MODE = FAST generate
    y <= a;
  end generate;
  g_slow : if MODE /= "fast" generate
    y <= not a;
  end generate;
  g_kind : case KIND generate
    when "even" | "odd" => parity : z <= a;
    when n0 : "none" => plain : z <= '0';
    end n0;
    when others => other : z <= '1';
  end generate;
end architecture;
entity top is
  port (a : in bit; y0, y1, z0, z1 : out bit);
end entity;
architecture rtl of top is
  constant K : string := "odd";
begin
  u0 : entity work.leaf port map (a, y0, z0);
  u1 : entity work.leaf generic map (MODE => "fast", KIND => K)
                        port map (a, y1, z1);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  ASSERT_EQ(d.get()->TopModules()->size(), 1u);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Modules(), nullptr);
  auto scopes = [&](std::string_view label) {
    std::string out;
    const module_inst* u = findNamed<module_inst>(top->Modules(), label);
    if (u == nullptr || u->Gen_scope_arrays() == nullptr) return out;
    for (const gen_scope_array* ga : *u->Gen_scope_arrays()) {
      out += StrCat(ga->VpiName(), " ");
      // The alternative of the case generate that was taken.
      if (ga->VpiName() != "g_kind") continue;
      const gen_scope* gs = ga->Gen_scopes()->at(0);
      const cont_assign* ca =
          gs->Cont_assigns() ? gs->Cont_assigns()->at(0) : nullptr;
      const constant* k = ca ? any_cast<const constant*>(ca->Rhs()) : nullptr;
      out += k ? StrCat("(", k->VpiDecompile(), ") ") : "(a) ";
    }
    return out;
  };
  EXPECT_EQ(scopes("u0"), "g_slow g_kind ('0') ");
  EXPECT_EQ(scopes("u1"), "g_fast g_kind (a) ");
}

// `f(port) => g(sig)` on an inout port (LRM 6.5.7.1): the port is connected
// to a net of its own type, sig is f(net) and the net is g(sig).
TEST(VhdlUhdmBuilder, ConvertedInoutFormal) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity child is
  port (io : inout integer);
end entity;
architecture rtl of child is
begin
end architecture;
entity top is
  port (s1, s2 : inout boolean);
end entity;
architecture rtl of top is
  function to_bool(x : integer) return boolean is
  begin
    return x /= 0;
  end function;
  function to_int(x : boolean) return integer is
  begin
    if x then return 1; end if;
    return 0;
  end function;
  component child is
    port (io : inout integer);
  end component;
begin
  u1 : entity work.child port map (to_bool(io) => to_int(s1));
  u2 : child port map (to_bool(io) => to_int(s2));
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Modules(), nullptr);
  ASSERT_NE(top->Cont_assigns(), nullptr);
  for (const auto& [label, sig] :
       std::vector<std::pair<std::string, std::string>>{{"u1", "s1"},
                                                        {"u2", "s2"}}) {
    const std::string name = StrCat(label, "__io");
    const module_inst* u = findNamed<module_inst>(top->Modules(), label);
    ASSERT_NE(u, nullptr);
    const port* io = findNamed<port>(u->Ports(), "io");
    ASSERT_NE(io, nullptr);
    ASSERT_NE(io->High_conn(), nullptr);
    EXPECT_EQ(io->High_conn()->VpiName(), name);
    int out = 0, in = 0;
    for (const cont_assign* ca : *top->Cont_assigns()) {
      const func_call* fc = any_cast<const func_call*>(ca->Rhs());
      if (fc == nullptr || fc->Tf_call_args() == nullptr) continue;
      EXPECT_NE(fc->Function(), nullptr);
      const std::string_view arg = fc->Tf_call_args()->at(0)->VpiName();
      // sig <= to_bool(net);  net <= to_int(sig)
      if (fc->VpiName() == "to_bool" && arg == name &&
          ca->Lhs()->VpiName() == sig)
        out++;
      if (fc->VpiName() == "to_int" && arg == sig &&
          ca->Lhs()->VpiName() == name)
        in++;
    }
    EXPECT_EQ(out, 1) << label;
    EXPECT_EQ(in, 1) << label;
  }
}

// Each statement once, by its place in the source: the listener reaches a
// statement more than once.
struct ForceStmts : public UhdmListener {
  std::vector<std::string> seen;
  std::set<std::pair<uint32_t, uint32_t>> visited;
  bool first(const any* o) {
    return visited.emplace(o->VpiLineNo(), o->VpiColumnNo()).second;
  }
  void enterForce(const force* f) override {
    if (!first(f)) return;
    seen.push_back(StrCat("force ", f->Lhs() ? f->Lhs()->VpiName() : "?",
                          f->Rhs() ? "" : " without a value"));
  }
  void enterRelease(const release* r) override {
    if (!first(r)) return;
    seen.push_back(StrCat("release ", r->Lhs() ? r->Lhs()->VpiName() : "?"));
  }
};

// s <= force x; and s <= release; (LRM 10.5.2.1): a force and a release.
// With an explicit mode they name the driving or the effective value,
// which the model does not tell apart: reported where the two differ.
TEST(VhdlUhdmBuilder, ForceAndRelease) {
  auto top = [](std::string_view body) {
    return StrCat(R"(
entity top is
  port (sel : in bit; a, b : in bit_vector(3 downto 0));
end entity;
architecture rtl of top is
  signal s, t, u : bit_vector(3 downto 0);
begin
  process
  begin
)",
                  body, R"(
    wait;
  end process;
end architecture;
)");
  };
  const std::string good = top(R"(
    s <= force a;
    t <= force a when sel = '1' else b;
    with sel select u <= force a when '1', b when others;
    s <= release;
    s <= force out a;
    s <= release in;
)");
  VhdlDesign d(std::vector<std::string_view>{good});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* mtop = d.get()->TopModules()->at(0);
  ASSERT_NE(mtop->Process(), nullptr);
  ASSERT_EQ(mtop->Process()->size(), 1u);
  ForceStmts stmts;
  stmts.listenAny(mtop->Process()->at(0));
  // An explicit mode on a signal that is no port names the one value it
  // has.
  const std::vector<std::string> expected{"force s", "force t",  "force t",
                                          "force u", "force u",  "release s",
                                          "force s", "release s"};
  EXPECT_EQ(stmts.seen, expected);

  // The driving value of an input port is not the unit's to force.
  for (std::string_view stmt : {"a <= force out b;", "a <= release out;"}) {
    const std::string bad = top(stmt);
    VhdlDesign r(std::vector<std::string_view>{bad});
    ASSERT_NE(r.get(), nullptr);
    EXPECT_GT(r.errors(), 0u) << stmt;
  }
}

// A port associated piece by piece, where the port's bounds are not the
// entity's to give: a component nothing binds (the component's own port
// type, at the instance's generics), an unconstrained port (the bounds are
// those of the pieces), an array of elements (an assignment pattern), and
// an instance bound by a configuration specification with a port map.
TEST(VhdlUhdmBuilder, PartialPortAssociationOtherPorts) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package types is
  type word_vector is array (natural range <>) of bit_vector(3 downto 0);
end package;
use work.types.all;
entity leaf is
  port (v : in bit_vector; w : in word_vector(0 to 1);
        y : out bit_vector(2 downto 0));
end entity;
architecture rtl of leaf is
begin
end architecture;
use work.types.all;
entity top is
  port (a, b, c : in bit; m, n : in bit_vector(3 downto 0);
        p, q, r : out bit; o : out bit_vector(1 downto 0));
end entity;
architecture rtl of top is
  component box is
    generic (W : natural);
    port (d : in bit_vector(W - 1 downto 0));
  end component;
  component gate is
    port (o : out bit_vector(2 downto 0));
  end component;
  for u2 : gate use entity work.leaf port map (v => "00", w => (m, n), y => o);
begin
  u0 : box generic map (W => 3) port map (d(0) => a, d(2 downto 1) => m(1 downto 0));
  u1 : entity work.leaf port map (v(1) => b, v(0) => a, v(2) => c,
                                  w(1) => n, w(0) => m,
                                  y(2) => p, y(1) => q, y(0) => r);
  u2 : gate port map (o(0) => r, o(2 downto 1) => o);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  auto pieces = [](const port* p, int type) {
    std::string out;
    const operation* op =
        p ? any_cast<const operation*>(p->High_conn()) : nullptr;
    if (op == nullptr || op->VpiOpType() != type) return out;
    for (const any* o : *op->Operands()) out += StrCat(o->VpiName(), " ");
    return out;
  };
  // The unbound component: W is 3, so d is (2 downto 0).
  const ref_module* u0 = findNamed<ref_module>(top->Ref_modules(), "u0");
  ASSERT_NE(u0, nullptr);
  EXPECT_EQ(pieces(findNamed<port>(u0->Ports(), "d"), vpiConcatOp), "m a ");
  const module_inst* u1 = findNamed<module_inst>(top->Modules(), "u1");
  ASSERT_NE(u1, nullptr);
  // v is (0 to 2), from its pieces.
  EXPECT_EQ(pieces(findNamed<port>(u1->Ports(), "v"), vpiConcatOp), "a b c ");
  EXPECT_EQ(pieces(findNamed<port>(u1->Ports(), "w"), vpiAssignmentPatternOp),
            "m n ");
  EXPECT_EQ(pieces(findNamed<port>(u1->Ports(), "y"), vpiConcatOp), "p q r ");
  // The pieces are written over the component's o, which is the entity's y.
  const module_inst* u2 = findNamed<module_inst>(top->Modules(), "u2");
  ASSERT_NE(u2, nullptr);
  EXPECT_EQ(pieces(findNamed<port>(u2->Ports(), "y"), vpiConcatOp), "o r ");
  // The binding's own actuals that name no port of the component.
  const port* v = findNamed<port>(u2->Ports(), "v");
  ASSERT_NE(v, nullptr);
  EXPECT_NE(any_cast<const constant*>(v->High_conn()), nullptr);
}

// A block's port associated piece by piece: each piece is connected in the
// direction of the port.
TEST(VhdlUhdmBuilder, BlockPartialPortMap) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
  port (a, b : in bit; y : out bit; z : out bit_vector(1 downto 0));
end entity;
architecture rtl of top is
begin
  blk : block
    port (i : in bit_vector(1 downto 0); o : out bit_vector(2 downto 0));
    port map (i(0) => a, i(1) => b, o(2) => y, o(1 downto 0) => z);
  begin
    o <= i & '1';
  end block;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  const gen_scope_array* ga =
      findNamed<gen_scope_array>(top->Gen_scope_arrays(), "blk");
  ASSERT_NE(ga, nullptr);
  const gen_scope* gs = ga->Gen_scopes()->at(0);
  ASSERT_NE(gs->Cont_assigns(), nullptr);
  std::set<std::string> conns;
  for (const cont_assign* ca : *gs->Cont_assigns())
    conns.insert(StrCat(ca->Lhs()->UhdmType() == uhdmoperation
                            ? "{}"
                            : std::string(ca->Lhs()->VpiName()),
                        ":", UhdmName(ca->Lhs()->UhdmType()),
                        "<=", ca->Rhs()->VpiName(), ":",
                        UhdmName(ca->Rhs()->UhdmType())));
  // i(0) <= a, i(1) <= b; y <= o(2), z <= o(1 downto 0)
  EXPECT_EQ(conns.count("i:bit_select<=a:ref_obj"), 1u);
  EXPECT_EQ(conns.count("i:bit_select<=b:ref_obj"), 1u);
  EXPECT_EQ(conns.count("y:ref_obj<=o:bit_select"), 1u);
  EXPECT_EQ(conns.count("z:ref_obj<=o:part_select"), 1u);
}

// A configuration specification's own maps may give an entity's generic a
// value that is no integer, tie a port to a value, and connect one local
// port of the component to several ports of the entity.
TEST(VhdlUhdmBuilder, BindingWithValues) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity gate3 is
  generic (tpd : time := 1 ns);
  port (a, b, c : in bit; y : out bit);
end entity;
architecture rtl of gate3 is
begin
  y <= a and b and c after tpd;
end architecture;
entity top is
  port (x : in bit; y1 : out bit);
end entity;
architecture rtl of top is
  component buf is
    port (i : in bit; o : out bit);
  end component;
  for all : buf use entity work.gate3
    generic map (tpd => 2 ns)
    port map (a => i, b => i, c => '1', y => o);
begin
  u1 : buf port map (i => x, o => y1);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Modules(), nullptr);
  const module_inst* u1 = top->Modules()->at(0);
  EXPECT_EQ(u1->VpiDefName(), "work@gate3");
  ASSERT_NE(u1->Ports(), nullptr);
  std::map<std::string, std::string> conns;
  for (const port* pt : *u1->Ports()) {
    ASSERT_NE(pt->High_conn(), nullptr) << pt->VpiName();
    const constant* k = any_cast<const constant*>(pt->High_conn());
    conns[std::string(pt->VpiName())] =
        k ? std::string(k->VpiDecompile())
          : std::string(pt->High_conn()->VpiName());
  }
  const std::map<std::string, std::string> expected{
      {"a", "x"}, {"b", "x"}, {"c", "'1'"}, {"y", "y1"}};
  EXPECT_EQ(conns, expected);
  ASSERT_NE(u1->Param_assigns(), nullptr);
  const constant* tpd =
      any_cast<const constant*>(u1->Param_assigns()->at(0)->Rhs());
  ASSERT_NE(tpd, nullptr);
  EXPECT_EQ(tpd->VpiDecompile(), "2ns");
}

// context c is ... end context; (LRM 13.3): a reference to it stands for
// its library and use clauses, those of the contexts it references included.
TEST(VhdlUhdmBuilder, ContextDeclaration) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package sizes is
  constant W : natural := 5;
end package;
package more is
  constant D : natural := 3;
end package;
context base is
  use work.sizes.all;
end context;
context proj is
  context work.base;
  use work.more.all;
end context;
context work.proj;
entity top is
  port (a : in bit_vector(W - 1 downto 0); y : out bit_vector(D - 1 downto 0));
end entity;
architecture rtl of top is
begin
  y <= a(D - 1 downto 0);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  std::map<std::string, int64_t> left;
  for (const port* pt : *top->Ports()) {
    const bit_typespec* bt =
        any_cast<const bit_typespec*>(pt->Typespec()->Actual_typespec());
    ASSERT_NE(bt, nullptr);
    ASSERT_NE(bt->Ranges(), nullptr);
    left[std::string(pt->VpiName())] =
        constValue(bt->Ranges()->at(0)->Left_expr());
  }
  EXPECT_EQ(left["a"], 4);
  EXPECT_EQ(left["y"], 2);
}

// A package declared, with its body, in an architecture (LRM 4.7): a
// package of its own that sees the architecture's declarations.
TEST(VhdlUhdmBuilder, NestedPackageDeclaration) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
  port (a : in integer; o : out integer;
        v : out bit_vector(7 downto 0));
end entity;
architecture rtl of top is
  constant BASE : natural := 2;
  package local is
    constant W : natural := BASE + 1;
    function bump(x : integer) return integer;
  end package;
  package body local is
    function bump(x : integer) return integer is
    begin
      return x + W;
    end function;
  end package body;
  use local.all;
  signal s : bit_vector(W - 1 downto 0);
begin
  o <= local.bump(a) + bump(a);
  v <= (others => '0');
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  const package* local =
      findNamed<package>(d.get()->TopPackages(), "top.local");
  ASSERT_NE(local, nullptr);
  ASSERT_NE(local->Task_funcs(), nullptr);
  ASSERT_EQ(local->Task_funcs()->size(), 1u);
  EXPECT_NE(local->Task_funcs()->at(0)->Stmt(), nullptr);
  CallBindings calls;
  calls.listenAny(top);
  const std::set<std::string> bump{"work@top.local.bump"};
  EXPECT_EQ(calls.bound["bump"], bump);
  // W is 3: s is (2 downto 0).
  const net* sn = findNamed<net>(top->Nets(), "s");
  ASSERT_NE(sn, nullptr);
  const bit_typespec* bt =
      any_cast<const bit_typespec*>(sn->Typespec()->Actual_typespec());
  ASSERT_NE(bt, nullptr);
  ASSERT_NE(bt->Ranges(), nullptr);
  EXPECT_EQ(constValue(bt->Ranges()->at(0)->Left_expr()), 2);
}

// A generic package declared in a package, with its body in that package's
// body, is instantiated under its selected name (`is new work.outer.make`).
TEST(VhdlUhdmBuilder, GenericPackageNestedInPackage) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package outer is
  constant BASE : natural := 4;
  package make is
    generic (EXTRA : natural);
    constant W : natural := BASE + EXTRA;
    function bump(x : integer) return integer;
  end package;
end package;
package body outer is
  package body make is
    function bump(x : integer) return integer is
    begin
      return x + W;
    end function;
  end package body;
end package body;
package made is new work.outer.make generic map (EXTRA => 2);
entity top is
  port (a : in integer; o : out integer;
        v : out bit_vector(work.made.W - 1 downto 0));
end entity;
architecture rtl of top is
begin
  o <= work.made.bump(a);
  v <= (others => '0');
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  CallBindings calls;
  calls.listenAny(top);
  const std::set<std::string> bump{"work@made.bump"};
  EXPECT_EQ(calls.bound["bump"], bump);
  const port* v = findNamed<port>(top->Ports(), "v");
  ASSERT_NE(v, nullptr);
  const bit_typespec* bt =
      any_cast<const bit_typespec*>(v->Typespec()->Actual_typespec());
  ASSERT_NE(bt, nullptr);
  ASSERT_NE(bt->Ranges(), nullptr);
  EXPECT_EQ(constValue(bt->Ranges()->at(0)->Left_expr()), 5);
}

// An architecture in another file than its entity: what it declares, and
// what is reported in it, is located in its own file.

// alias s is to_string [integer return string]: the subprogram of that
// profile.  One nothing declares is a predefined operation, and a call of
// the alias a call of it by name; a declared one is the overload the
// signature tells apart.
TEST(VhdlUhdmBuilder, ArchitectureInAnotherFileIsLocatedThere) {
  VhdlDesign d({{"ent.vhd", R"(
entity top is
  port (a : in bit; y : out bit);
end entity;
)"},
                {"arch.vhd", R"(

architecture rtl of top is
  signal s : bit;
begin
  s <= a;
  y <= s;
end architecture;
)"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  const net* a = findNamed<net>(top->Nets(), "a");
  const net* sn = findNamed<net>(top->Nets(), "s");
  ASSERT_NE(a, nullptr);
  ASSERT_NE(sn, nullptr);
  EXPECT_EQ(fs::path(a->VpiFile()).filename(), "ent.vhd");
  EXPECT_EQ(fs::path(sn->VpiFile()).filename(), "arch.vhd");
  ASSERT_NE(top->Cont_assigns(), nullptr);
  EXPECT_EQ(fs::path(top->Cont_assigns()->at(0)->VpiFile()).filename(),
            "arch.vhd");
}

// entity work.e(a) instantiates the architecture it names, not the last
// one analyzed.
TEST(VhdlUhdmBuilder, EntityInstantiationNamesItsArchitecture) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity leaf is
  port (a : in bit; y : out bit);
end entity;
architecture first of leaf is
begin
  y <= a;
end architecture;
architecture second of leaf is
begin
  y <= not a;
end architecture;
entity top is
  port (a : in bit; x, y, z : out bit);
end entity;
architecture rtl of top is
  component leaf is
    port (a : in bit; y : out bit);
  end component;
  for u3 : leaf use entity work.leaf(first);
begin
  u1 : entity work.leaf(first) port map (a => a, y => x);
  u2 : entity work.leaf port map (a => a, y => y);
  u3 : leaf port map (a => a, y => z);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  ASSERT_EQ(d.get()->TopModules()->size(), 1u);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top, nullptr);
  const module_inst* u1 = findNamed<module_inst>(top->Modules(), "u1");
  const module_inst* u2 = findNamed<module_inst>(top->Modules(), "u2");
  const module_inst* u3 = findNamed<module_inst>(top->Modules(), "u3");
  ASSERT_NE(u1, nullptr);
  ASSERT_NE(u2, nullptr);
  ASSERT_NE(u3, nullptr);
  EXPECT_EQ(u1->VpiArchitectureName(), "first");
  EXPECT_EQ(u2->VpiArchitectureName(), "second");
  EXPECT_EQ(u3->VpiArchitectureName(), "first");
}

// The types VHDL-2019 adds to std.env (and std.textio's line_vector) are
// predefined, as std.textio's are; so is the class of a floating point
// number of ieee.float_generic_pkg.
TEST(VhdlUhdmBuilder, StdEnvTypesArePredefined) {
  VhdlDesign d(std::vector<std::string_view>{R"(
use std.env.all;
use std.textio.all;
entity top is
  port (o : out integer);
end entity;
architecture rtl of top is
  type directory;
  type dir_ptr is access directory;
  type directory is record
    depth : natural;
    up    : dir_ptr;
  end record;
begin
  process
    variable tr  : time_record;
    variable day : dayofweek;
    variable os  : dir_open_status;
    variable cs  : dir_create_status;
    variable ds  : dir_delete_status;
    variable fs  : file_delete_status;
    variable cp  : call_path_vector_ptr;
    variable lv  : line_vector(0 to 1);
    variable fc  : valid_fpstate;
    variable mine : dir_ptr;
  begin
    o <= tr.hour + tr.minute + mine.depth;
    wait;
  end process;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* top = d.get()->TopModules()->at(0);
  struct Vars : public UhdmListener {
    std::map<std::string, const typespec*> types;
    void enterAny(const any* const o) override {
      const variables* v = any_cast<const variables*>(o);
      if (v && v->Typespec())
        types[std::string(v->VpiName())] = v->Typespec()->Actual_typespec();
    }
  } vars;
  vars.listenAny(top);
  const struct_typespec* tr =
      any_cast<const struct_typespec*>(vars.types["tr"]);
  ASSERT_NE(tr, nullptr);
  ASSERT_NE(tr->Members(), nullptr);
  ASSERT_EQ(tr->Members()->size(), 9u);
  EXPECT_EQ(tr->Members()->at(3)->VpiName(), "hour");
  const int_typespec* hour = any_cast<const int_typespec*>(
      tr->Members()->at(3)->Typespec()->Actual_typespec());
  ASSERT_NE(hour, nullptr);
  ASSERT_NE(hour->Ranges(), nullptr);
  EXPECT_EQ(constValue(hour->Ranges()->at(0)->Right_expr()), 23);
  EXPECT_NE(any_cast<const enum_typespec*>(
                tr->Members()->at(7)->Typespec()->Actual_typespec()),
            nullptr);
  for (const auto& [name, count] : std::map<std::string, size_t>{{"day", 7},
                                                                 {"os", 5},
                                                                 {"cs", 4},
                                                                 {"ds", 5},
                                                                 {"fs", 4},
                                                                 {"fc", 11}}) {
    const enum_typespec* et = any_cast<const enum_typespec*>(vars.types[name]);
    ASSERT_NE(et, nullptr) << name;
    EXPECT_EQ(et->Enum_consts()->size(), count) << name;
  }
  // access call_path_vector, an array of the record call_path_element.
  const access_typespec* cp =
      any_cast<const access_typespec*>(vars.types["cp"]);
  ASSERT_NE(cp, nullptr);
  const array_typespec* cv =
      any_cast<const array_typespec*>(cp->Elem_typespec()->Actual_typespec());
  ASSERT_NE(cv, nullptr);
  const struct_typespec* ce =
      any_cast<const struct_typespec*>(cv->Elem_typespec()->Actual_typespec());
  ASSERT_NE(ce, nullptr);
  EXPECT_EQ(ce->Members()->size(), 4u);
  EXPECT_NE(any_cast<const array_typespec*>(vars.types["lv"]), nullptr);
  // A declared type wins, an incomplete one included: `directory` is the
  // architecture's record, with its two elements.
  const access_typespec* mine =
      any_cast<const access_typespec*>(vars.types["mine"]);
  ASSERT_NE(mine, nullptr);
  ASSERT_NE(mine->Elem_typespec(), nullptr);
  const struct_typespec* dir = any_cast<const struct_typespec*>(
      mine->Elem_typespec()->Actual_typespec());
  ASSERT_NE(dir, nullptr);
  EXPECT_EQ(dir->Members()->size(), 2u);
}

// p.m(x) with p an access to a protected type is a call of the method m of
// the object p designates.
TEST(VhdlUhdmBuilder, MethodCallThroughAccessValue) {
  VhdlDesign::Options options;
  options.args.push_back("-elabuhdm");
  VhdlDesign d({{"top.vhd", R"(
package p is
  type counter_pt is protected
    procedure bump (by : natural);
    impure function value return natural;
  end protected;
  type counter is access counter_pt;
  impure function twice (variable c : counter) return natural;
end package;
package body p is
  type counter_pt is protected body
    variable n : natural := 0;
    procedure bump (by : natural) is
    begin
      n := n + by;
    end procedure;
    impure function value return natural is
    begin
      return n;
    end function;
  end protected body;
  impure function twice (variable c : counter) return natural is
  begin
    c.bump(1);
    return c.value + c.value;
  end function;
end package body;
)"}},
               {}, options);
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  struct Calls : public UhdmListener {
    std::map<std::string, int> bound;
    void enterMethod_func_call(const method_func_call* c) override {
      if (c->Function() && c->Prefix()) bound[std::string(c->VpiName())]++;
    }
    void enterMethod_task_call(const method_task_call* c) override {
      if (c->Task() && c->Prefix()) bound[std::string(c->VpiName())]++;
    }
  } calls;
  const package* pk = findNamed<package>(d.get()->AllPackages(), "p");
  ASSERT_NE(pk, nullptr);
  calls.listenAny(pk);
  EXPECT_GT(calls.bound["bump"], 0);
  EXPECT_GT(calls.bound["value"], 0);
}

// A positional aggregate is in the order of its type: eight records for
// an array of records of two fields are the array's elements, not fields.
TEST(VhdlUhdmBuilder, PositionalAggregateOfRecords) {
  VhdlDesign::Options options;
  options.args.push_back("-elabuhdm");
  VhdlDesign d({{"top.vhd", R"(
package p is
  type pair is record
    a, b : natural;
  end record;
  type pairs is array (1 to 4) of pair;
  constant one : pair := (1, 2);
  constant all4 : pairs := (one, one, one, one);
  constant named : pair := (b => 2, a => 1);
end package;
use work.p.all;
entity top is
  port (o : out natural);
end entity;
architecture rtl of top is
begin
  o <= all4(3).b + named.a;
end architecture;
)"}},
               {}, options);
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const package* pk = findNamed<package>(d.get()->AllPackages(), "p");
  ASSERT_NE(pk, nullptr);
  std::map<std::string, const operation*> values;
  for (const param_assign* pa : *pk->Param_assigns())
    values[std::string(pa->Lhs()->VpiName())] =
        any_cast<const operation*>(pa->Rhs());
  ASSERT_NE(values["all4"], nullptr);
  EXPECT_TRUE(values["all4"]->VpiFlattened());
  EXPECT_EQ(values["all4"]->Operands()->size(), 4u);
  ASSERT_NE(values["one"], nullptr);
  EXPECT_TRUE(values["one"]->VpiFlattened());
  ASSERT_NE(values["named"], nullptr);
}

// std.reflection has no VHDL body: its declaration is installed with the
// precompiled libraries and analyzed when a design names the package.
TEST(VhdlUhdmBuilder, StdReflectionFromInstalledSource) {
  constexpr std::string_view kTop = R"(
library std;
use std.reflection.all;
package pack is
  impure function class_of (variable v : value_mirror) return value_class;
  impure function left_of (variable v : value_mirror) return index;
end package;
package body pack is
  impure function class_of (variable v : value_mirror) return value_class is
  begin
    return v.get_value_class;
  end function;
  impure function left_of (variable v : value_mirror) return index is
    variable sub : subtype_mirror := v.get_subtype_mirror;
  begin
    return sub.left(1);
  end function;
end package body;
)";
  VhdlDesign::Options options;
  options.precompiledSources.emplace_back("std/reflection.vhdl", R"(
package reflection is
  type index is range integer'low to integer'high;
  type value_class is (class_enumeration, class_integer, class_array);
  type subtype_mirror_pt is protected
    impure function left (dim : positive) return index;
  end protected;
  type subtype_mirror is access subtype_mirror_pt;
  type value_mirror_pt is protected
    impure function get_value_class return value_class;
    impure function get_subtype_mirror return subtype_mirror;
  end protected;
  type value_mirror is access value_mirror_pt;
end package;
)");
  options.args.push_back("-elabuhdm");
  {
    VhdlDesign d({{"top.vhd", kTop}}, {}, options);
    ASSERT_NE(d.get(), nullptr);
    EXPECT_EQ(d.errors(), 0u);
    struct Calls : public UhdmListener {
      std::set<std::string> methods;
      void enterMethod_func_call(const method_func_call* c) override {
        methods.emplace(c->VpiName());
      }
    } calls;
    const package* pk = findNamed<package>(d.get()->AllPackages(), "pack");
    ASSERT_NE(pk, nullptr);
    calls.listenAny(pk);
    const std::set<std::string> expected{"get_subtype_mirror",
                                         "get_value_class", "left"};
    EXPECT_EQ(calls.methods, expected);
    // The package joined the design, in library std.
    const package* rp =
        findNamed<package>(d.get()->AllPackages(), "reflection");
    ASSERT_NE(rp, nullptr);
    EXPECT_EQ(rp->VpiLibrary(), "std");
  }
  // Without the installed declaration its types stay reported.
  VhdlDesign missing(std::vector<std::string_view>{kTop});
  EXPECT_NE(missing.errors(), 0u);
}

// A constant of an unconstrained array type takes its index range from its
// initial value: c'range folds, and a generate over it unrolls.
TEST(VhdlUhdmBuilder, ConstantTakesItsRangeFromItsValue) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
  port (o : out bit_vector(0 to 2));
end entity;
architecture rtl of top is
  type tuple is record
    a, b : natural;
  end record;
  type tuples is array (natural range <>) of tuple;
  type names is array (positive range <>) of character;
  constant list : tuples := ((8, 32), (8, 20), (8, 36));
  constant name : names := "ab""c";
  signal s : bit_vector(name'range);
begin
  g : for i in list'range generate
    constant w : natural := list(i).b;
  begin
    o(i) <= '1';
  end generate;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Gen_scope_arrays(), nullptr);
  std::set<std::string> scopes;
  for (const gen_scope_array* ga : *top->Gen_scope_arrays())
    scopes.emplace(ga->VpiName());
  const std::set<std::string> expected{"g[0]", "g[1]", "g[2]"};
  EXPECT_EQ(scopes, expected);
  // name'range is 1 to 4: positive'left, and "" is one character.
  const net* sn = findNamed<net>(top->Nets(), "s");
  ASSERT_NE(sn, nullptr);
  const bit_typespec* bt =
      any_cast<const bit_typespec*>(sn->Typespec()->Actual_typespec());
  ASSERT_NE(bt, nullptr);
  ASSERT_NE(bt->Ranges(), nullptr);
  EXPECT_EQ(constValue(bt->Ranges()->at(0)->Left_expr()), 1);
  EXPECT_EQ(constValue(bt->Ranges()->at(0)->Right_expr()), 4);
}

// A block's generic (type t) is the type its generic map gives it.
TEST(VhdlUhdmBuilder, BlockGenericType) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
  port (a : in bit_vector(3 downto 0); y : out bit_vector(3 downto 0));
end entity;
architecture rtl of top is
begin
  b : block is
    generic (type t; n : natural);
    generic map (t => bit_vector(3 downto 0), n => 2);
    port (i : in t; o : out t);
    port map (i => a, o => y);
    signal s : t;
  begin
    s <= i;
    o <= s;
  end block;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* top = d.get()->TopModules()->at(0);
  struct Nets : public UhdmListener {
    const typespec* s = nullptr;
    const type_parameter* t = nullptr;
    void enterLogic_net(const logic_net* n) override {
      if (n->VpiName() == "s" && n->Typespec())
        s = n->Typespec()->Actual_typespec();
    }
    void enterBit_var(const bit_var* n) override {
      if (n->VpiName() == "s" && n->Typespec())
        s = n->Typespec()->Actual_typespec();
    }
    void enterType_parameter(const type_parameter* p) override { t = p; }
  } nets;
  nets.listenAny(top);
  ASSERT_NE(nets.t, nullptr);
  EXPECT_EQ(nets.t->VpiName(), "t");
  const bit_typespec* bt = any_cast<const bit_typespec*>(nets.s);
  ASSERT_NE(bt, nullptr);
  ASSERT_NE(bt->Ranges(), nullptr);
  EXPECT_EQ(constValue(bt->Ranges()->at(0)->Left_expr()), 3);
}

TEST(VhdlUhdmBuilder, AliasOfSubprogramWithSignature) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
  port (a : in integer; y, z : out integer);
end entity;
architecture rtl of top is
  function f(x : integer) return integer is
  begin
    return x + 1;
  end function;
  function f(x : boolean) return integer is
  begin
    return 0;
  end function;
  alias fi is f [integer return integer];
  alias fb is f [boolean return integer];
  alias s is to_string [integer return string];
  alias mx is maximum [integer, integer return integer];
begin
  y <= fi(a) + fb(true);
  z <= mx(a, 3);
  process
  begin
    report s(a);
    wait;
  end process;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  ASSERT_NE(m->Cont_assigns(), nullptr);
  ASSERT_EQ(m->Cont_assigns()->size(), 2u);
  const operation* sum =
      any_cast<const operation*>(m->Cont_assigns()->at(0)->Rhs());
  ASSERT_NE(sum, nullptr);
  ASSERT_EQ(sum->Operands()->size(), 2u);
  const func_call* c0 = any_cast<const func_call*>(sum->Operands()->at(0));
  const func_call* c1 = any_cast<const func_call*>(sum->Operands()->at(1));
  ASSERT_NE(c0, nullptr);
  ASSERT_NE(c1, nullptr);
  // Each alias is bound to the overload of its signature.
  ASSERT_NE(c0->Function(), nullptr);
  ASSERT_NE(c1->Function(), nullptr);
  EXPECT_NE(c0->Function(), c1->Function());
  auto formalType = [](const func_call* c) -> std::string {
    const function* f = c->Function();
    if (f->Io_decls() == nullptr || f->Io_decls()->empty()) return "";
    const ref_typespec* rt = f->Io_decls()->at(0)->Typespec();
    return rt && rt->Actual_typespec()
               ? std::string(rt->Actual_typespec()->VpiName())
               : "";
  };
  EXPECT_EQ(formalType(c0), "integer");
  EXPECT_EQ(formalType(c1), "boolean");
  // The predefined operation, called by its own name.
  const func_call* mx =
      any_cast<const func_call*>(m->Cont_assigns()->at(1)->Rhs());
  ASSERT_NE(mx, nullptr);
  EXPECT_EQ(mx->VpiName(), "maximum");
  EXPECT_EQ(mx->Function(), nullptr);
  ASSERT_NE(mx->Tf_call_args(), nullptr);
  EXPECT_EQ(mx->Tf_call_args()->size(), 2u);
}

// alias y : bit_vector(1 to 4) is x: the object under other bounds.  An
// element of the alias is the element of the object at the same position
// from the left; so is a slice of an alias of a slice.
TEST(VhdlUhdmBuilder, AliasUnderOtherBounds) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
  port (x : in bit_vector(3 downto 0); i : in bit_vector(7 downto 0);
        a, b, c : out bit; e, w : out bit_vector(1 downto 0);
        f : out bit_vector(3 downto 0));
end entity;
architecture rtl of top is
  alias y : bit_vector(1 to 4) is x;
  alias i_alias : bit_vector(7 downto 2) is i(6 downto 1);
  alias lower : bit_vector(3 downto 0) is i_alias(6 downto 3);
begin
  a <= y(1);
  e <= y(2 to 3);
  f <= y;
  b <= lower(0);
  w <= lower(3 downto 2);
  c <= i_alias(7);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  ASSERT_NE(m->Cont_assigns(), nullptr);
  ASSERT_EQ(m->Cont_assigns()->size(), 6u);
  auto sel = [](const any* e) -> std::string {
    if (const part_select* ps = any_cast<const part_select*>(e))
      return StrCat(ps->VpiName(), "[", constValue(ps->Left_range()), ":",
                    constValue(ps->Right_range()), "]");
    if (const bit_select* bs = any_cast<const bit_select*>(e))
      return StrCat(bs->VpiName(), "[", constValue(bs->VpiIndex()), "]");
    if (const ref_obj* r = any_cast<const ref_obj*>(e))
      return std::string(r->VpiName());
    return "?";
  };
  EXPECT_EQ(sel(m->Cont_assigns()->at(0)->Rhs()), "x[3]");
  EXPECT_EQ(sel(m->Cont_assigns()->at(1)->Rhs()), "x[2:1]");
  EXPECT_EQ(sel(m->Cont_assigns()->at(2)->Rhs()), "x");
  // lower is i_alias(6 downto 3), which is i(5 downto 2).
  EXPECT_EQ(sel(m->Cont_assigns()->at(3)->Rhs()), "i[2]");
  EXPECT_EQ(sel(m->Cont_assigns()->at(4)->Rhs()), "i[5:4]");
  EXPECT_EQ(sel(m->Cont_assigns()->at(5)->Rhs()), "i[6]");

  // Bounds of another length are not the object's.
  VhdlDesign bad(std::vector<std::string_view>{R"(
entity top is
  port (x : in bit_vector(3 downto 0); a : out bit);
end entity;
architecture rtl of top is
  alias y : bit_vector(1 to 5) is x;
begin
  a <= y(1);
end architecture;
)"});
  ASSERT_NE(bad.get(), nullptr);
  EXPECT_GT(bad.errors(), 0u);
}

// alias elem_t is ram_t'element: the subtype the attribute denotes; and
// alias p is pkg: the package under another name.
TEST(VhdlUhdmBuilder, AliasOfTypeAttributeAndPackage) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package pkg is
  constant WIDTH : natural := 5;
  type ram_t is array (0 to 3) of bit_vector(7 downto 0);
end package;
)",
                                             R"(
use work.pkg.all;
entity top is
  port (a : in bit_vector(7 downto 0); y : out bit_vector(7 downto 0);
        z : out bit_vector(4 downto 0));
end entity;
architecture rtl of top is
  alias elem_t is ram_t'element;
  alias p is work.pkg;
  signal e : elem_t;
  signal w : bit_vector(p.WIDTH - 1 downto 0);
begin
  e <= a;
  y <= e;
  z <= w;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  auto width = [&](std::string_view name) -> int64_t {
    const net* n = findNamed<net>(m->Nets(), name);
    const typespec* ts =
        (n && n->Typespec()) ? n->Typespec()->Actual_typespec() : nullptr;
    const bit_typespec* bt = any_cast<const bit_typespec*>(ts);
    if (bt == nullptr || bt->Ranges() == nullptr || bt->Ranges()->empty())
      return -1;
    const range* r = bt->Ranges()->front();
    return constValue(r->Left_expr()) - constValue(r->Right_expr()) + 1;
  };
  EXPECT_EQ(width("e"), 8);
  EXPECT_EQ(width("w"), 5);
}

// A formal associated piece by piece may select deeper than one level:
// the pieces of one element are assembled first, then the elements.
TEST(VhdlUhdmBuilder, NestedPartialPortAssociation) {
  constexpr std::string_view kPkg = R"(
package pkg is
  type my_rec is record
    adr : bit_vector(7 downto 0);
    en : bit;
  end record;
  type vec2 is array (1 to 2) of bit_vector(3 downto 0);
end package;
)";
  constexpr std::string_view kLeaf = R"(
use work.pkg.all;
entity leaf is
  port (v : in my_rec; m : in vec2; o : out bit);
end entity;
architecture rtl of leaf is
begin
  o <= v.en and m(1)(0);
end architecture;
)";
  auto top = [](std::string_view map) {
    return StrCat(R"(
use work.pkg.all;
entity top is
  port (s : in bit_vector(7 downto 0); t : in bit_vector(3 downto 0);
        b : in bit; o : out bit);
end entity;
architecture rtl of top is
begin
  u0 : entity work.leaf port map ()",
                  map, R"();
end architecture;
)");
  };
  const std::string good =
      top("v.adr(3 downto 0) => s(3 downto 0), v.en => b, "
          "v.adr(7 downto 4) => s(7 downto 4), "
          "m(2) => t, m(1)(3 downto 2) => t(3 downto 2), "
          "m(1)(1 downto 0) => t(1 downto 0), o => o");
  VhdlDesign d(std::vector<std::string_view>{kPkg, kLeaf, good});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* u0 = d.get()->TopModules()->at(0)->Modules()->at(0);
  auto leafText = [](const any* o) -> std::string {
    if (const part_select* ps = any_cast<const part_select*>(o))
      return StrCat(ps->VpiName(), "[", constValue(ps->Left_range()), ":",
                    constValue(ps->Right_range()), "]");
    return std::string(o->VpiName());
  };
  std::function<std::string(const any*)> shape = [&](const any* o) {
    const operation* op = any_cast<const operation*>(o);
    if (op == nullptr) return leafText(o);
    std::string out = op->VpiOpType() == vpiConcatOp ? "{" : "'{";
    for (const any* x : *op->Operands()) out += shape(x) + " ";
    return out + "}";
  };
  const port* v = findNamed<port>(u0->Ports(), "v");
  ASSERT_NE(v, nullptr);
  ASSERT_NE(v->High_conn(), nullptr);
  // The record's elements in order, adr from its left bound.
  EXPECT_EQ(shape(v->High_conn()), "{{s[7:4] s[3:0] } b }");
  const port* m = findNamed<port>(u0->Ports(), "m");
  ASSERT_NE(m, nullptr);
  ASSERT_NE(m->High_conn(), nullptr);
  EXPECT_EQ(shape(m->High_conn()), "'{{t[3:2] t[1:0] } t }");

  // Bits 1 downto 0 of v.adr are left out: not a whole port.
  const std::string gap =
      top("v.adr(3 downto 2) => s(3 downto 2), v.en => b, "
          "v.adr(7 downto 4) => s(7 downto 4), m => (t, t), o => o");
  VhdlDesign g(std::vector<std::string_view>{kPkg, kLeaf, gap});
  ASSERT_NE(g.get(), nullptr);
  EXPECT_GT(g.errors(), 0u);
}

// A call of a pure function on integers with static arguments is static:
// the constant it initializes decides generates and ranges.  A function
// the interpreter cannot follow leaves the constant unfolded.
TEST(VhdlUhdmBuilder, ConstantFunctionCallFolds) {
  auto design = [](std::string_view fn) {
    return StrCat(R"(
entity top is
  generic (N : positive := 9);
  port (a : in bit_vector(15 downto 0); y : out bit_vector(15 downto 0));
end entity;
architecture rtl of top is
)",
                  fn, R"(
  constant LEVELS : natural := log2ceil(N);
  constant WIDE : boolean := boolean(LEVELS > 3);
begin
  w : if WIDE generate
    y(14) <= a(14);
  end generate;
  g : for i in 0 to LEVELS - 1 generate
    y(i) <= a(i);
  end generate;
  h : if LEVELS = 4 generate
    y(15) <= a(15);
  end generate;
end architecture;
)");
  };
  const std::string good = design(R"(
  function double(x : natural) return natural is
  begin
    return x * 2;
  end function;
  function log2ceil(arg : positive) return natural is
    variable tmp : positive := 1;
    variable log : natural := 0;
  begin
    if arg = 1 then
      return 0;
    end if;
    while arg > tmp loop
      tmp := double(tmp);
      log := log + 1;
    end loop;
    for k in 1 to 3 loop
      next when k = 2;
      exit when k = 3;
    end loop;
    return log;
  end function;
)");
  VhdlDesign d(std::vector<std::string_view>{good});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Gen_scope_arrays(), nullptr);
  // log2ceil(9) = 4: w, g[0..3] and h.
  ASSERT_EQ(top->Gen_scope_arrays()->size(), 6u);
  EXPECT_EQ(top->Gen_scope_arrays()->at(0)->VpiName(), "w");
  EXPECT_EQ(top->Gen_scope_arrays()->at(4)->VpiName(), "g[3]");
  EXPECT_EQ(top->Gen_scope_arrays()->at(5)->VpiName(), "h");

  // An impure function computing from constants alone is evaluated too:
  // the constant it initializes is globally static (LRM 9.4.3), whatever
  // its initial value.  (One reading a shared variable stays unfolded:
  // ImpureFunctionOfConstantsFolds.)
  const std::string impure = design(R"(
  impure function log2ceil(arg : positive) return natural is
  begin
    return 4;
  end function;
)");
  VhdlDesign u(std::vector<std::string_view>{impure});
  ASSERT_NE(u.get(), nullptr);
  EXPECT_EQ(u.errors(), 0u);
  ASSERT_NE(u.get()->TopModules(), nullptr);
  ASSERT_NE(u.get()->TopModules()->at(0)->Gen_scope_arrays(), nullptr);
  EXPECT_EQ(u.get()->TopModules()->at(0)->Gen_scope_arrays()->size(), 6u);

  // Neither is one that never returns: the interpretation is bounded.
  const std::string endless = design(R"(
  function log2ceil(arg : positive) return natural is
    variable n : natural := 0;
  begin
    while true loop
      n := 1 - n;
    end loop;
    return n;
  end function;
)");
  VhdlDesign e(std::vector<std::string_view>{endless});
  ASSERT_NE(e.get(), nullptr);
  EXPECT_GT(e.errors(), 0u);
}

// An element of a constant of a composite type is static when the
// constant's value is an aggregate that gives it one: `EN(i)` decides a
// generate, as does a field of a record generic at the instance's actual.

// PSL: the assertions of the top module, by name.
std::map<std::string, const concurrent_assertions*> pslAssertions(
    const module_inst* m) {
  std::map<std::string, const concurrent_assertions*> out;
  if (m->Assertions() == nullptr) return out;
  for (const any* a : *m->Assertions())
    if (const auto* ca = any_cast<const concurrent_assertions*>(a))
      out.emplace(ca->VpiName(), ca);
  return out;
}

const property_spec* pslSpec(const concurrent_assertions* a) {
  return a ? any_cast<const property_spec*>(a->VpiProperty()) : nullptr;
}

// The operation an object is, when of that type.
const operation* pslOp(const any* o, int type) {
  const operation* op = any_cast<const operation*>(o);
  return (op && op->VpiOpType() == type) ? op : nullptr;
}

std::string pslArchitecture(std::string_view decls, std::string_view stmts) {
  return StrCat(R"(
entity e is
  port ( clk, rst, req, ack, busy : in bit;
         d : in bit_vector(3 downto 0) );
end entity;
architecture a of e is
)",
                decls, "begin\n", stmts, "end architecture;\n");
}

TEST(VhdlUhdmBuilder, CompositeConstantElementFolds) {
  VhdlDesign::Options options;
  options.args.push_back("-elabuhdm");
  VhdlDesign d({{"top.vhd", R"(
package pack is
  type rec is record
    x : integer;
    y : integer;
    z : boolean;
  end record;
end package;
use work.pack.all;
entity sub is
  generic (r : rec);
  port (i : in bit_vector(1 to 4); o : out bit);
end entity;
architecture rtl of sub is
begin
  g1 : if r.z generate
    o <= i(r.x);
  end generate;
  g2 : if not r.z generate
    o <= '0';
  end generate;
  g3 : if r.y = 4 generate
  end generate;
end architecture;
use work.pack.all;
entity top is
  generic (A_EN : boolean := true; B_EN : boolean := false);
  port (a : in bit_vector(1 to 4); y : out bit_vector(3 downto 0));
end entity;
architecture rtl of top is
  type en_list_t is array (3 downto 0) of boolean;
  constant EN : en_list_t := (0 => A_EN, 1 => B_EN, others => A_EN);
  type nat_list_t is array (0 to 2) of natural;
  constant POS : nat_list_t := (5, 6, 7);
  constant COPY : nat_list_t := POS;
  constant CFG : rec := (x => 2, y => 4, z => true);
begin
  g : for k in 0 to 3 generate
    on_g : if EN(k) generate
      y(k) <= a(1);
    end generate;
    off_g : if not EN(k) generate
      y(k) <= '0';
    end generate;
  end generate;
  p : if COPY(1) = 6 generate
  end generate;
  q : if CFG.y = POS(0) - 1 generate
  end generate;
  u : entity work.sub generic map (r => (2, 4, true)) port map (i => a, o => open);
end architecture;
)"}},
               {}, options);
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top =
      findNamed<module_inst>(d.get()->TopModules(), "work@top");
  ASSERT_NE(top, nullptr);
  ASSERT_NE(top->Gen_scope_arrays(), nullptr);
  std::set<std::string> inner;
  std::set<std::string> outer;
  for (const gen_scope_array* ga : *top->Gen_scope_arrays()) {
    outer.emplace(ga->VpiName());
    if (ga->Gen_scopes() == nullptr) continue;
    for (const gen_scope* gs : *ga->Gen_scopes())
      if (gs->Gen_scope_arrays())
        for (const gen_scope_array* in : *gs->Gen_scope_arrays())
          inner.emplace(StrCat(ga->VpiName(), ".", in->VpiName()));
  }
  // EN = (3 => true, 2 => true, 1 => false, 0 => true).
  EXPECT_EQ(inner, (std::set<std::string>{"g[0].on_g", "g[1].off_g",
                                          "g[2].on_g", "g[3].on_g"}));
  EXPECT_EQ(outer.count("p"), 1u);
  EXPECT_EQ(outer.count("q"), 1u);
  // The fields of the record the instance is given.
  ASSERT_NE(top->Modules(), nullptr);
  const module_inst* u = findNamed<module_inst>(top->Modules(), "u");
  ASSERT_NE(u, nullptr);
  ASSERT_NE(u->Gen_scope_arrays(), nullptr);
  ASSERT_EQ(u->Gen_scope_arrays()->size(), 2u);
  EXPECT_EQ(u->Gen_scope_arrays()->at(0)->VpiName(), "g1");
  EXPECT_EQ(u->Gen_scope_arrays()->at(1)->VpiName(), "g3");
}

// A choice of an aggregate that is the name of a scalar subtype, or the
// range attribute of an array subtype, stands for that range; the name of
// another type is the element of a record that bears the same name.
TEST(VhdlUhdmBuilder, AggregateChoiceNamesARange) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
  port (b : in bit_vector(7 downto 0); w : out bit_vector(15 downto 0));
end entity;
architecture rtl of top is
  subtype low_rng is integer range 0 to 1;
  subtype high_rng is integer range 2 to 3;
  type bools is array (0 to 3) of boolean;
  constant C : bools := (low_rng => true, high_rng => false);
  subtype byte is bit_vector(7 downto 0);
  type cbv is array (0 to 1) of bit;
  type rcd is record
    cbv : cbv;
    n : integer;
  end record;
  constant R : rcd := (cbv => "01", n => 3);
  constant M : bit_vector(15 downto 0) := (byte'range => '1', others => '0');
begin
  w <= M;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  auto patternOf = [&](std::string_view name) -> std::vector<std::string> {
    std::vector<std::string> tags;
    if (top->Param_assigns() == nullptr) return tags;
    for (const param_assign* pa : *top->Param_assigns()) {
      if (pa->Lhs() == nullptr || pa->Lhs()->VpiName() != name) continue;
      const operation* op = any_cast<const operation*>(pa->Rhs());
      if (op == nullptr || op->Operands() == nullptr) continue;
      for (const any* o : *op->Operands()) tags.emplace_back(o->VpiName());
    }
    return tags;
  };
  // One indexed element per position of each range.
  EXPECT_EQ(patternOf("c"), (std::vector<std::string>{"0", "1", "2", "3"}));
  // The record's own elements, by name.
  EXPECT_EQ(patternOf("r"), (std::vector<std::string>{"cbv", "n"}));
  // byte'range is 7 downto 0: eight indexed elements and the default.
  EXPECT_EQ(patternOf("m"), (std::vector<std::string>{"0", "1", "2", "3", "4",
                                                      "5", "6", "7", ""}));
}

// The generic packages of library ieee are not precompiled: one is analyzed
// from its source, beside the precompiled library, when an instantiation
// names it, and built with that instantiation's actuals.
TEST(VhdlUhdmBuilder, IeeeGenericPackageFromSource) {
  constexpr std::string_view kTop = R"(
library ieee;
package my_pkg is new ieee.sized_generic_pkg generic map (width => 12);
use work.my_pkg.all;
entity top is
  port (a : in word_t; y : out word_t; z : out bit_vector(msb(0) downto 0));
end entity;
architecture rtl of top is
begin
  y <= a;
end architecture;
)";
  VhdlDesign::Options options;
  options.precompiledSources.emplace_back("ieee/sized_generic_pkg.vhdl", R"(
package sized_generic_pkg is
  generic (width : positive := 8);
  subtype word_t is bit_vector(width - 1 downto 0);
  function msb (extra : natural) return natural;
end package;
)");
  options.precompiledSources.emplace_back("ieee/sized_generic_pkg-body.vhdl",
                                          R"(
package body sized_generic_pkg is
  function msb (extra : natural) return natural is
  begin
    return width - 1 + extra;
  end function;
end package body;
)");
  options.args.push_back("-elabuhdm");
  {
    VhdlDesign d({{"top.vhd", kTop}}, {}, options);
    ASSERT_NE(d.get(), nullptr);
    EXPECT_EQ(d.errors(), 0u);
    ASSERT_NE(d.get()->TopModules(), nullptr);
    const module_inst* top = d.get()->TopModules()->at(0);
    const port* a = findNamed<port>(top->Ports(), "a");
    ASSERT_NE(a, nullptr);
    ASSERT_NE(a->Typespec(), nullptr);
    const bit_typespec* ts =
        any_cast<const bit_typespec*>(a->Typespec()->Actual_typespec());
    ASSERT_NE(ts, nullptr);
    ASSERT_NE(ts->Ranges(), nullptr);
    // word_t at the instance's width: 11 downto 0.
    EXPECT_EQ(constValue(ts->Ranges()->at(0)->Left_expr()), 11);
    // The body came with the declaration: msb(0) folds.
    const port* z = findNamed<port>(top->Ports(), "z");
    ASSERT_NE(z, nullptr);
    const bit_typespec* zts =
        any_cast<const bit_typespec*>(z->Typespec()->Actual_typespec());
    ASSERT_NE(zts, nullptr);
    ASSERT_NE(zts->Ranges(), nullptr);
    EXPECT_EQ(constValue(zts->Ranges()->at(0)->Left_expr()), 11);
  }
  // Without the source the package is not known: reported.
  VhdlDesign missing(std::vector<std::string_view>{kTop});
  EXPECT_GT(missing.errors(), 0u);
}

// A guarded assignment to a std_logic signal of kind bus drives 'Z' while
// the guard is false: for resolved() that is the driver taking no part.  A
// disconnection specification only gives the delay of that.  Another
// resolved type has no such value: reported.
TEST(VhdlUhdmBuilder, GuardedAssignmentToStdLogicBus) {
  constexpr std::string_view kGood = R"(
library ieee;
use ieee.std_logic_1164.all;
entity top is
  port (en : in boolean; c : in std_logic; d : in std_logic_vector(3 downto 0));
end entity;
architecture rtl of top is
  signal a : std_logic bus;
  signal v : std_logic_vector(3 downto 0) bus;
  disconnect a : std_logic after 5 ns;
  disconnect others : std_logic_vector after 1 ns;
begin
  b : block (en) is
  begin
    a <= guarded c;
    v <= guarded d;
  end block;
end architecture;
)";
  VhdlDesign d(std::vector<std::string_view>{kGood});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  struct Else : public UhdmListener {
    std::vector<std::string> values;
    size_t defaults = 0;
    void enterIf_else(const if_else* ie) override {
      const assignment* a = any_cast<const assignment*>(ie->VpiElseStmt());
      if (a == nullptr) return;
      if (const constant* k = any_cast<const constant*>(a->Rhs()))
        values.emplace_back(k->VpiValue());
      if (const operation* op = any_cast<const operation*>(a->Rhs()))
        if (op->VpiOpType() == vpiAssignmentPatternOp && op->Operands() &&
            op->Operands()->size() == 1)
          if (const tagged_pattern* tp =
                  any_cast<const tagged_pattern*>(op->Operands()->at(0));
              tp && tp->Typespec() &&
              tp->Typespec()->Actual_typespec()->VpiName() == "default")
            defaults++;
    }
  } listener;
  listener.listenAny(d.get());
  // a <= 'Z', v <= (others => 'Z').
  EXPECT_FALSE(listener.values.empty());
  for (const std::string& v : listener.values) EXPECT_EQ(v, "BIN:z");
  EXPECT_GT(listener.defaults, 0u);

  VhdlDesign bad(std::vector<std::string_view>{R"(
entity top is
  port (en : in boolean; c : in bit);
end entity;
architecture rtl of top is
  function wired_or (v : bit_vector) return bit is
  begin
    return '0';
  end function;
  subtype rbit is wired_or bit;
  signal a : rbit bus;
  signal plain : bit;
  disconnect plain : bit after 1 ns;
begin
  b : block (en) is
  begin
    a <= guarded c;
  end block;
  process (c) is
  begin
    a <= not c;
  end process;
end architecture;
)"});
  // The disconnection of a signal that is not guarded.  (The process is a
  // driver of the bus that is never disconnected: see
  // ResolvedBusWithProcessDriver.)
  EXPECT_EQ(bad.errors(), 1u);
}

// An unconstrained port takes the index range of its actual: the
// attributes of the port are then static inside the instance, and decide
// its generates.  The definition leaves them undecided.
TEST(VhdlUhdmBuilder, UnconstrainedPortTakesActualBounds) {
  VhdlDesign::Options options;
  options.args.push_back("-elabuhdm");
  VhdlDesign d({{"top.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
entity sub is
  port (d : in std_logic_vector; q : out std_logic_vector; b : in bit_vector);
end entity;
architecture rtl of sub is
begin
  g1 : for i in d'low to d'high generate
    q(i) <= d(i);
  end generate;
  g2 : if b'length = 3 generate
  end generate;
  g3 : for i in q'range generate
  end generate;
end architecture;
library ieee;
use ieee.std_logic_1164.all;
entity top is
  port (x : in std_logic_vector(7 downto 4);
        y : out std_logic_vector(0 to 5);
        z : in bit_vector(9 downto 0));
end entity;
architecture rtl of top is
begin
  u : entity work.sub port map (d => x, q => y(1 to 2), b => z(2 downto 0));
end architecture;
)"}},
               {}, options);
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top =
      findNamed<module_inst>(d.get()->TopModules(), "work@top");
  ASSERT_NE(top, nullptr);
  ASSERT_NE(top->Modules(), nullptr);
  const module_inst* u = findNamed<module_inst>(top->Modules(), "u");
  ASSERT_NE(u, nullptr);
  const port* q = findNamed<port>(u->Ports(), "q");
  ASSERT_NE(q, nullptr);
  ASSERT_NE(q->Typespec(), nullptr);
  const logic_typespec* qts =
      any_cast<const logic_typespec*>(q->Typespec()->Actual_typespec());
  ASSERT_NE(qts, nullptr);
  ASSERT_NE(qts->Ranges(), nullptr);
  EXPECT_EQ(constValue(qts->Ranges()->at(0)->Left_expr()), 1);
  EXPECT_EQ(constValue(qts->Ranges()->at(0)->Right_expr()), 2);
  ASSERT_NE(u->Gen_scope_arrays(), nullptr);
  std::vector<std::string> names;
  for (const gen_scope_array* ga : *u->Gen_scope_arrays())
    names.emplace_back(ga->VpiName());
  EXPECT_EQ(names, (std::vector<std::string>{"g1[4]", "g1[5]", "g1[6]", "g1[7]",
                                             "g2", "g3[1]", "g3[2]"}));
}

// The sizing idiom `natural(ceil(log2(real(N))))` is static: real(N), the
// functions of ieee.math_real and the conversion back to an integer type
// are folded, and decide the generates that read the constant.
TEST(VhdlUhdmBuilder, StaticRealSizingExpressionFolds) {
  constexpr std::string_view kTop = R"(
library ieee;
use ieee.math_real.all;
entity top is
  generic (NBITS : positive := 9);
  port (a : in bit_vector(7 downto 0); y : out bit_vector(7 downto 0));
end entity;
architecture rtl of top is
  constant UP : natural := natural(ceil(log2(real(NBITS))));
  constant DOWN : natural := integer(floor(log2(real(NBITS))));
  constant HALF : integer := integer(real(NBITS) / 2.0 - 1.0);
begin
  g : for i in 0 to UP - 1 generate
    y(i) <= a(i);
  end generate;
  h : for i in 1 to DOWN generate
  end generate;
  k : if HALF = 4 generate
  end generate;
end architecture;
)";
  VhdlDesign::Options options;
  options.precompiledSources.emplace_back("ieee/math_real.vhdl", R"(
package math_real is
  function ceil (x : in real) return real;
  function floor (x : in real) return real;
  function log2 (x : in real) return real;
end package;
)");
  {
    VhdlDesign d({{"top.vhd", kTop}}, {}, options);
    ASSERT_NE(d.get(), nullptr);
    EXPECT_EQ(d.errors(), 0u);
    ASSERT_NE(d.get()->TopModules(), nullptr);
    const module_inst* top = d.get()->TopModules()->at(0);
    ASSERT_NE(top->Gen_scope_arrays(), nullptr);
    std::vector<std::string> names;
    for (const gen_scope_array* ga : *top->Gen_scope_arrays())
      names.emplace_back(ga->VpiName());
    // ceil(log2(9)) = 4, floor(log2(9)) = 3, 9 / 2.0 - 1.0 = 3.5 -> 4.
    EXPECT_EQ(names, (std::vector<std::string>{"g[0]", "g[1]", "g[2]", "g[3]",
                                               "h[1]", "h[2]", "h[3]", "k"}));
  }
  // A function of that name the design declares is not the package's: the
  // value is the one its body computes, log2(9) = 1.0 here.
  VhdlDesign own(std::vector<std::string_view>{R"(
entity top is
  generic (NBITS : positive := 9);
  port (a : in bit_vector(7 downto 0); y : out bit_vector(7 downto 0));
end entity;
architecture rtl of top is
  function log2 (x : in real) return real is
  begin
    return 1.0;
  end function;
  constant UP : natural := natural(log2(real(NBITS)));
begin
  g : for i in 0 to UP - 1 generate
    y(i) <= a(i);
  end generate;
end architecture;
)"});
  ASSERT_NE(own.get(), nullptr);
  ASSERT_NE(own.get()->TopModules(), nullptr);
  const module_inst* ownTop = own.get()->TopModules()->at(0);
  ASSERT_NE(ownTop->Gen_scope_arrays(), nullptr);
  ASSERT_EQ(ownTop->Gen_scope_arrays()->size(), 1u);
  EXPECT_EQ(ownTop->Gen_scope_arrays()->at(0)->VpiName(), "g[0]");
}

// return a when c [else b when d];  (VHDL-2019) returns only when a
// condition holds: an if chain of return statements.
TEST(VhdlUhdmBuilder, ConditionalReturnStatement) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
  port (a : in integer; y : out integer);
end entity;
architecture rtl of top is
  function pick (x : integer) return integer is
  begin
    return 7 when x = 2 else 9 when x = 3;
    return 0;
  end function;
begin
  y <= pick(a);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  struct Returns : public UhdmListener {
    std::vector<int64_t> guarded;
    void enterIf_else(const if_else* ie) override { take(ie->VpiStmt()); }
    void enterIf_stmt(const if_stmt* is) override { take(is->VpiStmt()); }
    void take(const any* stmt) {
      if (const return_stmt* r = any_cast<const return_stmt*>(stmt))
        guarded.push_back(constValue(r->VpiCondition()));
    }
  } returns;
  returns.listenAny(d.get());
  std::sort(returns.guarded.begin(), returns.guarded.end());
  returns.guarded.erase(
      std::unique(returns.guarded.begin(), returns.guarded.end()),
      returns.guarded.end());
  EXPECT_EQ(returns.guarded, (std::vector<int64_t>{7, 9}));
}

// A force or release with an explicit mode is read where the mode is the
// one the port has without it (LRM 10.5.2.1): `in` for an input, `out` for
// a port the unit drives.  The other mode names a value the model does not
// hold apart, and stays reported.

// alias aa : t(1 to a'length) is a: the normalised view of a formal of an
// unconstrained type.  The whole alias is the object; an element of it is
// the element at the same position from the left, whichever way the object
// runs -- which only a'ascending tells.
TEST(VhdlUhdmBuilder, PslDirectives) {
  VhdlDesign d(std::vector<std::string_view>{pslArchitecture(R"(
  default clock is rising_edge(clk);
)",
                                                             R"(
  a1 : assert always (req -> next ack);
  a2 : assert never {req; ack};
  a3 : assert always {req; busy[*1 to inf]} |=> {ack} @ falling_edge(clk);
  a4 : assume always req -> (busy until_ ack);
  a5 : assert always (req -> eventually! ack) abort rst;
  a6 : assert (always (req -> next[2] (ack)) @ falling_edge(clk));
  a7 : assert always stable(d) or prev(d, 2) = d;
  c1 : cover {req; [*]; ack : busy};
  v1 : assert req = '1' report "a VHDL assertion" severity note;
)")});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  const auto as = pslAssertions(top);
  // The VHDL assertion is a simulation check: not a directive.
  ASSERT_EQ(as.size(), 8u);

  // always (req -> next ack) at the default clock: @(posedge clk) of the
  // implication; the `always` is the assertion's own.
  const concurrent_assertions* a1 = as.at("a1");
  EXPECT_EQ(a1->UhdmType(), uhdmassert_stmt);
  EXPECT_EQ(a1->VpiFullName(), "work@e.a1");
  const property_spec* ps = pslSpec(a1);
  ASSERT_NE(ps, nullptr);
  const operation* ck = pslOp(ps->VpiClockingEvent(), vpiPosedgeOp);
  ASSERT_NE(ck, nullptr);
  EXPECT_EQ(ck->Operands()->at(0)->VpiName(), "clk");
  const operation* imp = pslOp(ps->VpiPropertyExpr(), vpiImplyOp);
  ASSERT_NE(imp, nullptr);
  ASSERT_EQ(imp->Operands()->size(), 2u);
  EXPECT_EQ(imp->Operands()->at(0)->VpiName(), "req");
  const operation* nx = pslOp(imp->Operands()->at(1), vpiNexttimeOp);
  ASSERT_NE(nx, nullptr);
  EXPECT_FALSE(nx->VpiOpStrong());
  ASSERT_EQ(nx->Operands()->size(), 1u);
  EXPECT_EQ(nx->Operands()->at(0)->VpiName(), "ack");

  // never {req; ack}: not (req ##1 ack)
  const operation* no =
      pslOp(pslSpec(as.at("a2"))->VpiPropertyExpr(), vpiNotOp);
  ASSERT_NE(no, nullptr);
  const operation* cat = pslOp(no->Operands()->at(0), vpiCycleDelayOp);
  ASSERT_NE(cat, nullptr);
  ASSERT_EQ(cat->Operands()->size(), 3u);
  EXPECT_EQ(cat->Operands()->at(0)->VpiName(), "req");
  EXPECT_EQ(any_cast<const constant*>(cat->Operands()->at(1))->VpiValue(),
            "UINT:1");
  EXPECT_EQ(cat->Operands()->at(2)->VpiName(), "ack");

  // Its own clock, |=> and busy[*1 to inf].
  ps = pslSpec(as.at("a3"));
  EXPECT_NE(pslOp(ps->VpiClockingEvent(), vpiNegedgeOp), nullptr);
  const operation* si = pslOp(ps->VpiPropertyExpr(), vpiNonOverlapImplyOp);
  ASSERT_NE(si, nullptr);
  cat = pslOp(si->Operands()->at(0), vpiCycleDelayOp);
  ASSERT_NE(cat, nullptr);
  const operation* rp = pslOp(cat->Operands()->at(2), vpiConsecutiveRepeatOp);
  ASSERT_NE(rp, nullptr);
  EXPECT_EQ(rp->Operands()->at(0)->VpiName(), "busy");
  const range* rg = any_cast<const range*>(rp->Operands()->at(1));
  ASSERT_NE(rg, nullptr);
  EXPECT_EQ(rg->Left_expr()->VpiValue(), "UINT:1");
  EXPECT_EQ(any_cast<const constant*>(rg->Right_expr())->VpiConstType(),
            vpiUnboundedConst);

  // assume, and until_ as until_with.
  EXPECT_EQ(as.at("a4")->UhdmType(), uhdmassume);
  imp = pslOp(pslSpec(as.at("a4"))->VpiPropertyExpr(), vpiImplyOp);
  ASSERT_NE(imp, nullptr);
  EXPECT_NE(pslOp(imp->Operands()->at(1), vpiUntilWithOp), nullptr);

  // abort is accept_on (rst); eventually! the strong eventually.
  const operation* ab =
      pslOp(pslSpec(as.at("a5"))->VpiPropertyExpr(), vpiAcceptOnOp);
  ASSERT_NE(ab, nullptr);
  EXPECT_EQ(ab->Operands()->at(0)->VpiName(), "rst");
  imp = pslOp(ab->Operands()->at(1), vpiImplyOp);
  ASSERT_NE(imp, nullptr);
  const operation* ev = pslOp(imp->Operands()->at(1), vpiEventuallyOp);
  ASSERT_NE(ev, nullptr);
  EXPECT_TRUE(ev->VpiOpStrong());

  // The clock inside the parentheses is the directive's; next[2].
  ps = pslSpec(as.at("a6"));
  EXPECT_NE(pslOp(ps->VpiClockingEvent(), vpiNegedgeOp), nullptr);
  imp = pslOp(ps->VpiPropertyExpr(), vpiImplyOp);
  ASSERT_NE(imp, nullptr);
  nx = pslOp(imp->Operands()->at(1), vpiNexttimeOp);
  ASSERT_NE(nx, nullptr);
  ASSERT_EQ(nx->Operands()->size(), 2u);
  EXPECT_EQ(any_cast<const constant*>(nx->Operands()->at(0))->VpiValue(),
            "UINT:2");

  // The built-in functions are SVA's system functions.
  const operation* orop =
      any_cast<const operation*>(pslSpec(as.at("a7"))->VpiPropertyExpr());
  ASSERT_NE(orop, nullptr);
  const sys_func_call* st =
      any_cast<const sys_func_call*>(orop->Operands()->at(0));
  ASSERT_NE(st, nullptr);
  EXPECT_EQ(st->VpiName(), "$stable");
  const operation* eq = any_cast<const operation*>(orop->Operands()->at(1));
  ASSERT_NE(eq, nullptr);
  const sys_func_call* past =
      any_cast<const sys_func_call*>(eq->Operands()->at(0));
  ASSERT_NE(past, nullptr);
  EXPECT_EQ(past->VpiName(), "$past");
  EXPECT_EQ(past->Tf_call_args()->size(), 2u);

  // cover {req; [*]; ack : busy}
  const cover* c1 = any_cast<const cover*>(as.at("c1"));
  ASSERT_NE(c1, nullptr);
  EXPECT_TRUE(c1->VpiIsCoverSequence());
  cat = pslOp(pslSpec(c1)->VpiPropertyExpr(), vpiCycleDelayOp);
  ASSERT_NE(cat, nullptr);
  // ... ; (ack : busy): the fusion is a ##0.
  const operation* fus = pslOp(cat->Operands()->at(2), vpiCycleDelayOp);
  ASSERT_NE(fus, nullptr);
  EXPECT_EQ(any_cast<const constant*>(fus->Operands()->at(1))->VpiValue(),
            "UINT:0");
  // req ; [*]: any number of cycles of anything.
  const operation* head = pslOp(cat->Operands()->at(0), vpiCycleDelayOp);
  ASSERT_NE(head, nullptr);
  rp = pslOp(head->Operands()->at(2), vpiConsecutiveRepeatOp);
  ASSERT_NE(rp, nullptr);
  EXPECT_EQ(any_cast<const constant*>(rp->Operands()->at(0))->VpiValue(),
            "BIN:1");
}

TEST(VhdlUhdmBuilder, PslDeclarations) {
  VhdlDesign d(std::vector<std::string_view>{pslArchitecture(R"(
  default clock is rising_edge(clk);
  sequence s_req (boolean x) is {x; busy[*2]};
  property p_ack is always (req -> next ack);
)",
                                                             R"(
  property p_late (boolean x) is never {x; ack};
  a1 : assert p_ack;
  a2 : assert always s_req(req) |-> ack;
  a3 : assume p_late(busy);
  c1 : cover s_req(ack);
  g : for i in 0 to 1 generate
    sequence s_bit is {d(i); not d(i)};
    a4 : assert never s_bit;
  end generate;
)")});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* top = d.get()->TopModules()->at(0);

  ASSERT_NE(top->Sequence_decls(), nullptr);
  ASSERT_EQ(top->Sequence_decls()->size(), 1u);
  const sequence_decl* sd = top->Sequence_decls()->at(0);
  EXPECT_EQ(sd->VpiName(), "s_req");
  ASSERT_NE(sd->Seq_formal_decls(), nullptr);
  EXPECT_EQ(sd->Seq_formal_decls()->at(0)->VpiName(), "x");
  const operation* cat =
      pslOp(sd->Sequence_expr_multiclock_group(), vpiCycleDelayOp);
  ASSERT_NE(cat, nullptr);
  // The formal is not what the architecture may call x.
  const ref_obj* x = any_cast<const ref_obj*>(cat->Operands()->at(0));
  ASSERT_NE(x, nullptr);
  EXPECT_EQ(x->VpiName(), "x");
  EXPECT_EQ(x->Actual_group(), nullptr);

  ASSERT_NE(top->Property_decls(), nullptr);
  ASSERT_EQ(top->Property_decls()->size(), 2u);
  const property_decl* pd = top->Property_decls()->at(0);
  EXPECT_EQ(pd->VpiName(), "p_ack");
  // A declaration keeps its `always`: an instance may be an operand.
  const operation* al =
      pslOp(pd->Property_spec()->VpiPropertyExpr(), vpiAlwaysOp);
  ASSERT_NE(al, nullptr);
  EXPECT_NE(pslOp(al->Operands()->at(0), vpiImplyOp), nullptr);
  const property_decl* late = top->Property_decls()->at(1);
  EXPECT_EQ(late->VpiName(), "p_late");
  ASSERT_NE(late->Prop_formal_decls(), nullptr);
  al = pslOp(late->Property_spec()->VpiPropertyExpr(), vpiAlwaysOp);
  ASSERT_NE(al, nullptr);
  EXPECT_NE(pslOp(al->Operands()->at(0), vpiNotOp), nullptr);

  const auto as = pslAssertions(top);
  ASSERT_EQ(as.size(), 4u);
  const property_inst* pi =
      any_cast<const property_inst*>(pslSpec(as.at("a1"))->VpiPropertyExpr());
  ASSERT_NE(pi, nullptr);
  EXPECT_EQ(pi->VpiName(), "p_ack");
  const operation* imp =
      pslOp(pslSpec(as.at("a2"))->VpiPropertyExpr(), vpiOverlapImplyOp);
  ASSERT_NE(imp, nullptr);
  const sequence_inst* si =
      any_cast<const sequence_inst*>(imp->Operands()->at(0));
  ASSERT_NE(si, nullptr);
  EXPECT_EQ(si->VpiName(), "s_req");
  ASSERT_EQ(si->Named_event_sequence_expr_groups()->size(), 1u);
  EXPECT_EQ(si->Named_event_sequence_expr_groups()->at(0)->VpiName(), "req");
  pi = any_cast<const property_inst*>(pslSpec(as.at("a3"))->VpiPropertyExpr());
  ASSERT_NE(pi, nullptr);
  ASSERT_EQ(pi->VpiArguments()->size(), 1u);
  const cover* c1 = any_cast<const cover*>(as.at("c1"));
  ASSERT_NE(c1, nullptr);
  EXPECT_TRUE(c1->VpiIsCoverSequence());

  // The generate's own sequence and assertion, once per iteration.
  ASSERT_NE(top->Gen_scope_arrays(), nullptr);
  ASSERT_EQ(top->Gen_scope_arrays()->size(), 2u);
  for (const gen_scope_array* ga : *top->Gen_scope_arrays()) {
    const gen_scope* gs = ga->Gen_scopes()->at(0);
    ASSERT_NE(gs->Sequence_decls(), nullptr);
    EXPECT_EQ(gs->Sequence_decls()->at(0)->VpiName(), "s_bit");
    ASSERT_NE(gs->Assertions(), nullptr);
    ASSERT_EQ(gs->Assertions()->size(), 1u);
    EXPECT_EQ(gs->Assertions()->at(0)->UhdmType(), uhdmassert_stmt);
  }
}

TEST(VhdlUhdmBuilder, PslInEntity) {
  // The PSL declarations and directives of an entity are its
  // architecture's too.
  VhdlDesign d(std::vector<std::string_view>{R"(
entity e is
  port ( clk, a, b : in bit );
  default clock is rising_edge(clk);
begin
  ea : assert always (a -> b);
  assert a = '1' report "a VHDL assertion";
end entity;
architecture rtl of e is
begin
  aa : cover {a; b};
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const auto as = pslAssertions(d.get()->TopModules()->at(0));
  ASSERT_EQ(as.size(), 2u);
  EXPECT_EQ(as.at("ea")->UhdmType(), uhdmassert_stmt);
  EXPECT_NE(pslOp(pslSpec(as.at("ea"))->VpiPropertyExpr(), vpiImplyOp),
            nullptr);
  EXPECT_EQ(as.at("aa")->UhdmType(), uhdmcover);
  EXPECT_NE(pslOp(pslSpec(as.at("aa"))->VpiClockingEvent(), vpiPosedgeOp),
            nullptr);
}

TEST(VhdlUhdmBuilder, PslWordsAreIdentifiers) {
  // The PSL words name ordinary objects, and a concurrent assertion over
  // them is VHDL's.
  VhdlDesign d(std::vector<std::string_view>{R"(
entity clock is
  port ( always, never, before : in bit; cover, assume : out bit );
end entity;
architecture default of clock is
  signal abort, within, eventually, restrict, property, sequence : bit;
  function prev (x : bit) return bit is
  begin
    return not x;
  end function;
begin
  abort <= always and never;
  cover <= abort or before;
  assume <= prev(within) xor eventually xor restrict;
  property <= sequence;
  assert always = '1' report "always" severity note;
  assert (never or before) = '0';
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  EXPECT_EQ(d.get()->TopModules()->at(0)->Assertions(), nullptr);
}

TEST(VhdlUhdmBuilder, PslVerificationUnit) {
  // A verification unit bound to an architecture is built with it: its
  // signals, its processes and its directives.
  const std::string design = pslArchitecture("", "");
  const std::string_view vunit = R"(
vunit v (e(a)) {
  signal cnt : natural;
  default clock is rising_edge(clk);
  cnt <= cnt + 1 when req = '1';
  a1 : assert always (req -> next ack);
  c1 : cover {cnt = 3};
}
)";
  VhdlDesign d(std::vector<std::string_view>{design, vunit});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* top = d.get()->TopModules()->at(0);
  const auto as = pslAssertions(top);
  ASSERT_EQ(as.size(), 2u);
  EXPECT_EQ(as.count("a1"), 1u);
  EXPECT_EQ(as.count("c1"), 1u);
  bool cnt = false;
  for (const net* n : *top->Nets()) cnt = cnt || n->VpiName() == "cnt";
  EXPECT_TRUE(cnt);

  // One that is bound to nothing and that nothing inherits, inherits a
  // unit that is not there, or is of an entity or an architecture that is
  // not there cannot be: reported.
  for (const char* unit :
       {"vunit v { default clock is rising_edge(clk); }",
        "vunit v (nothere) { default clock is rising_edge(clk); }",
        "vunit v (e(nothere)) { default clock is rising_edge(clk); }",
        "vunit v (e(a)) { inherit w; }", "vprop v (e) { cover {req}; }"}) {
    VhdlDesign u(std::vector<std::string_view>{design, unit});
    ASSERT_NE(u.get(), nullptr);
    EXPECT_GT(u.errors(), 0u) << unit;
  }
}

TEST(VhdlUhdmBuilder, PslUnsupportedIsReported) {
  // What a SystemVerilog assertion cannot say is reported, and no
  // directive is built for it.
  for (const char* stmt : {
           // No SVA operator: a strong sequence, the strong forms of the
           // next_event family, a count that is not static, `before` over
           // anything but conditions.
           "assert always {req; ack}!;",
           "assert always (req -> next_event!(busy)(ack));",
           "assert always (req -> next_e[1 to inf] (ack));",
           "assert always (req -> ({ack; ack} before busy));",
           "assume_guarantee always req;",
           "fairness req;",
           // A clock that is a level.
           "assert always req @ clk;",
           "assert always req @ (clk = '1');",
       }) {
    VhdlDesign d(std::vector<std::string_view>{pslArchitecture(
        "  default clock is rising_edge(clk);\n", StrCat("  ", stmt, "\n"))});
    ASSERT_NE(d.get(), nullptr);
    EXPECT_GT(d.errors(), 0u) << stmt;
    EXPECT_EQ(d.get()->TopModules()->at(0)->Assertions(), nullptr) << stmt;
  }
  // Without a clock a property is checked on every simulation cycle.
  VhdlDesign d(std::vector<std::string_view>{
      pslArchitecture("", "  assert always (req -> next ack);\n")});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_GT(d.errors(), 0u);
  // A named property that could not be built is not a VHDL condition.
  VhdlDesign n(std::vector<std::string_view>{
      pslArchitecture("  default clock is rising_edge(clk);\n"
                      "  property p is always (req -> {ack; busy}!);\n",
                      "  assert p;\n")});
  ASSERT_NE(n.get(), nullptr);
  EXPECT_GT(n.errors(), 0u);
  EXPECT_EQ(n.get()->TopModules()->at(0)->Assertions(), nullptr);
}

TEST(VhdlUhdmBuilder, ForceWithExplicitMode) {
  auto top = [](std::string_view body) {
    return StrCat(R"(
entity top is
  port (a : in bit; y : out bit; z : inout bit);
end entity;
architecture rtl of top is
begin
  process
    variable v : bit;
  begin
)",
                  body, R"(
    wait;
  end process;
end architecture;
)");
  };
  const std::string good = top(R"(
    a <= force in '1';
    y <= force out '0';
    z <= force out '1';
    a <= release in;
    y <= release out;
)");
  VhdlDesign d(std::vector<std::string_view>{good});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* mtop = d.get()->TopModules()->at(0);
  ASSERT_NE(mtop->Process(), nullptr);
  ForceStmts stmts;
  stmts.listenAny(mtop->Process()->at(0));
  const std::vector<std::string> expected{"force a", "force y", "force z",
                                          "release a", "release y"};
  EXPECT_EQ(stmts.seen, expected);

  for (std::string_view stmt :
       {"a <= force out '1';", "y <= force in '1';", "z <= force in '1';",
        "y <= release in;", "v <= force out '1';"}) {
    const std::string bad = top(stmt);
    VhdlDesign r(std::vector<std::string_view>{bad});
    ASSERT_NE(r.get(), nullptr);
    EXPECT_GT(r.errors(), 0u) << stmt;
  }
}

// The instance of a component associates the component's ports: a
// positional actual goes by the order the component declares them in, not
// by the order of the entity the component is bound to by default.
TEST(VhdlUhdmBuilder, ComponentPositionalOrder) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity leaf is
  generic (w : natural := 1; d : natural := 2);
  port (a : in bit; b : in bit_vector(1 downto 0); y : out bit);
end entity;
architecture rtl of leaf is
begin
  y <= a;
end architecture;
entity top is
  port (p : in bit; q : in bit_vector(1 downto 0); r : out bit);
end entity;
architecture rtl of top is
  component leaf is
    generic (d : natural := 2; w : natural := 1);
    port (b : in bit_vector(1 downto 0); y : out bit; a : in bit);
  end component;
begin
  u : leaf generic map (7, 5) port map (q, r, p);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top =
      findNamed<module_inst>(d.get()->TopModules(), "work@top");
  ASSERT_NE(top, nullptr);
  const module_inst* u = findNamed<module_inst>(top->Modules(), "u");
  ASSERT_NE(u, nullptr);
  auto conn = [&](std::string_view name) {
    const port* p = findNamed<port>(u->Ports(), name);
    return (p && p->High_conn()) ? std::string(p->High_conn()->VpiName())
                                 : std::string();
  };
  EXPECT_EQ(conn("a"), "p");
  EXPECT_EQ(conn("b"), "q");
  EXPECT_EQ(conn("y"), "r");
  EXPECT_EQ(paramValue(u, "d"), 7);
  EXPECT_EQ(paramValue(u, "w"), 5);
}

// A block's port map converts a formal as an instance's does: `f(p) => s`
// drives s with f(p), p being an output of the block.
TEST(VhdlUhdmBuilder, BlockConvertedFormal) {
  auto top = [](std::string_view mode) {
    return StrCat(R"(
entity top is
  port (x : in bit_vector(3 downto 0); v : out bit_vector(3 downto 0);
        n : out natural; w : out bit_vector(1 downto 0));
end entity;
architecture rtl of top is
  function inv (b : bit_vector) return bit_vector is
  begin
    return not b;
  end function;
begin
  b3 : block
    port (o : out bit_vector(3 downto 0));
    port map (inv(o(1 downto 0)) => w);
  begin
  end block;
  b1 : block
    port (p : )",
                  mode, R"( bit_vector(3 downto 0));
    port map (inv(p) => v);
  begin
  end block;
  b2 : block
    port (q : out integer);
    port map (natural(q) => n);
  begin
    q <= 3;
  end block;
end architecture;
)");
  };
  const std::string good = top("out");
  VhdlDesign d(std::vector<std::string_view>{good});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* mtop = d.get()->TopModules()->at(0);
  auto assign = [&](std::string_view blk) -> const cont_assign* {
    const gen_scope_array* ga =
        findNamed<gen_scope_array>(mtop->Gen_scope_arrays(), blk);
    if (ga == nullptr || ga->Gen_scopes()->at(0)->Cont_assigns() == nullptr)
      return nullptr;
    for (const cont_assign* ca : *ga->Gen_scopes()->at(0)->Cont_assigns())
      if (ca->Lhs()->VpiName() == "v" || ca->Lhs()->VpiName() == "n") return ca;
    return nullptr;
  };
  const cont_assign* a1 = assign("b1");
  ASSERT_NE(a1, nullptr);
  EXPECT_EQ(a1->Lhs()->VpiName(), "v");
  const func_call* fc = any_cast<const func_call*>(a1->Rhs());
  ASSERT_NE(fc, nullptr);
  EXPECT_EQ(fc->VpiName(), "inv");
  ASSERT_NE(fc->Tf_call_args(), nullptr);
  EXPECT_EQ(fc->Tf_call_args()->at(0)->VpiName(), "p");
  const cont_assign* a2 = assign("b2");
  ASSERT_NE(a2, nullptr);
  const operation* cast = any_cast<const operation*>(a2->Rhs());
  ASSERT_NE(cast, nullptr);
  EXPECT_EQ(cast->VpiOpType(), vpiCastOp);
  EXPECT_EQ(cast->Operands()->at(0)->VpiName(), "q");
  // A piece of the port is converted the same way: w = inv(o(1 downto 0)).
  const gen_scope_array* g3 =
      findNamed<gen_scope_array>(mtop->Gen_scope_arrays(), "b3");
  ASSERT_NE(g3, nullptr);
  ASSERT_NE(g3->Gen_scopes()->at(0)->Cont_assigns(), nullptr);
  ASSERT_EQ(g3->Gen_scopes()->at(0)->Cont_assigns()->size(), 1u);
  const cont_assign* a3 = g3->Gen_scopes()->at(0)->Cont_assigns()->at(0);
  EXPECT_EQ(a3->Lhs()->VpiName(), "w");
  fc = any_cast<const func_call*>(a3->Rhs());
  ASSERT_NE(fc, nullptr);
  EXPECT_EQ(fc->VpiName(), "inv");
  const part_select* sl =
      any_cast<const part_select*>(fc->Tf_call_args()->at(0));
  ASSERT_NE(sl, nullptr);
  EXPECT_EQ(sl->VpiName(), "o");

  // Nothing leaves the block through an input.
  const std::string bad = top("in");
  VhdlDesign r(std::vector<std::string_view>{bad});
  ASSERT_NE(r.get(), nullptr);
  EXPECT_GT(r.errors(), 0u);
}

// A generic associated piece by piece (LRM 6.5.7.1) has the value its
// pieces make: the elements of a vector from its left bound to its right
// one, the elements of an array, the elements of a record in their order.
TEST(VhdlUhdmBuilder, PartialGenericAssociation) {
  constexpr std::string_view kSub = R"(
package pk is
  type ints is array (natural range <>) of integer;
  type rec is record
    a, b : integer;
  end record;
end package;
use work.pk.all;
entity sub is
  generic (y : bit_vector(1 to 3); t : ints(0 to 1); r : rec);
end entity;
architecture rtl of sub is
begin
end architecture;
)";
  auto top = [](std::string_view map) {
    return StrCat(R"(
use work.pk.all;
entity top is
end entity;
architecture rtl of top is
begin
  u : entity work.sub generic map ()",
                  map, R"();
  b : block
    generic (g : ints(1 to 2));
    generic map (g(2) => 4, g(1) => 3);
  begin
  end block;
end architecture;
)");
  };
  const std::string good =
      top("y(1) => '1', y(2 to 3) => \"01\", t(1) => 7, t(0) => 5, "
          "r.b => 3, r.a => 2");
  VhdlDesign d(std::vector<std::string_view>{kSub, good});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* mtop =
      findNamed<module_inst>(d.get()->TopModules(), "work@top");
  ASSERT_NE(mtop, nullptr);
  const module_inst* u = findNamed<module_inst>(mtop->Modules(), "u");
  ASSERT_NE(u, nullptr);
  ASSERT_NE(u->Param_assigns(), nullptr);
  auto value = [](const VectorOfparam_assign* pas,
                  std::string_view name) -> const operation* {
    for (const param_assign* pa : *pas)
      if (pa->Lhs()->VpiName() == name)
        return any_cast<const operation*>(pa->Rhs());
    return nullptr;
  };
  const operation* y = value(u->Param_assigns(), "y");
  ASSERT_NE(y, nullptr);
  EXPECT_EQ(y->VpiOpType(), vpiConcatOp);
  EXPECT_EQ(y->Operands()->size(), 2u);
  const operation* t = value(u->Param_assigns(), "t");
  ASSERT_NE(t, nullptr);
  EXPECT_EQ(t->VpiOpType(), vpiAssignmentPatternOp);
  ASSERT_EQ(t->Operands()->size(), 2u);
  EXPECT_EQ(constValue(t->Operands()->at(0)), 5);
  EXPECT_EQ(constValue(t->Operands()->at(1)), 7);
  const operation* r = value(u->Param_assigns(), "r");
  ASSERT_NE(r, nullptr);
  ASSERT_EQ(r->Operands()->size(), 2u);
  EXPECT_EQ(constValue(r->Operands()->at(0)), 2);
  EXPECT_EQ(constValue(r->Operands()->at(1)), 3);
  const gen_scope_array* ga =
      findNamed<gen_scope_array>(mtop->Gen_scope_arrays(), "b");
  ASSERT_NE(ga, nullptr);
  ASSERT_NE(ga->Gen_scopes()->at(0)->Param_assigns(), nullptr);
  const operation* g = value(ga->Gen_scopes()->at(0)->Param_assigns(), "g");
  ASSERT_NE(g, nullptr);
  ASSERT_EQ(g->Operands()->size(), 2u);
  EXPECT_EQ(constValue(g->Operands()->at(0)), 3);
  EXPECT_EQ(constValue(g->Operands()->at(1)), 4);

  // y(3) has no value.
  const std::string gap =
      top("y(1) => '1', y(2) => '0', t(1) => 7, t(0) => 5, r.b => 3, r.a => 2");
  VhdlDesign e(std::vector<std::string_view>{kSub, gap});
  ASSERT_NE(e.get(), nullptr);
  EXPECT_GT(e.errors(), 0u);
}

// A piece of an output left open is connected to a net of the piece's
// width that nothing reads.  A piece of an input left open, or that no
// piece associates, is that piece of the port's default; without a default
// there is no value for it: reported.
TEST(VhdlUhdmBuilder, OpenPieceOfOutputPort) {
  constexpr std::string_view kLeaf = R"(
entity leaf is
  port (i : in bit_vector(1 downto 0) := "00";
        o : out bit_vector(3 downto 0));
end entity;
architecture rtl of leaf is
begin
  o <= i & i;
end architecture;
)";
  auto top = [](std::string_view map) {
    return StrCat(R"(
entity top is
  port (a : in bit_vector(1 downto 0); z : out bit_vector(1 downto 0));
end entity;
architecture rtl of top is
begin
  u : entity work.leaf port map ()",
                  map, R"();
end architecture;
)");
  };
  const std::string good =
      top("i => a, o(3) => open, o(2 downto 1) => z, o(0) => open");
  VhdlDesign d(std::vector<std::string_view>{kLeaf, good});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* mtop =
      findNamed<module_inst>(d.get()->TopModules(), "work@top");
  ASSERT_NE(mtop, nullptr);
  const module_inst* u = findNamed<module_inst>(mtop->Modules(), "u");
  ASSERT_NE(u, nullptr);
  const port* o = findNamed<port>(u->Ports(), "o");
  ASSERT_NE(o, nullptr);
  const operation* cat = any_cast<const operation*>(o->High_conn());
  ASSERT_NE(cat, nullptr);
  ASSERT_EQ(cat->Operands()->size(), 3u);
  EXPECT_EQ(cat->Operands()->at(0)->VpiName(), "u__o__open0");
  EXPECT_EQ(cat->Operands()->at(1)->VpiName(), "z");
  EXPECT_EQ(cat->Operands()->at(2)->VpiName(), "u__o__open1");
  EXPECT_NE(findNamed<net>(mtop->Nets(), "u__o__open0"), nullptr);
  EXPECT_NE(findNamed<net>(mtop->Nets(), "u__o__open1"), nullptr);

  const std::string in =
      top("i(1) => open, i(0) => a(0), o(3 downto 2) => z, "
          "o(1 downto 0) => open");
  VhdlDesign r(std::vector<std::string_view>{kLeaf, in});
  ASSERT_NE(r.get(), nullptr);
  EXPECT_EQ(r.errors(), 0u);
  mtop = findNamed<module_inst>(r.get()->TopModules(), "work@top");
  ASSERT_NE(mtop, nullptr);
  u = findNamed<module_inst>(mtop->Modules(), "u");
  ASSERT_NE(u, nullptr);
  const port* i = findNamed<port>(u->Ports(), "i");
  ASSERT_NE(i, nullptr);
  cat = any_cast<const operation*>(i->High_conn());
  ASSERT_NE(cat, nullptr);
  ASSERT_EQ(cat->Operands()->size(), 2u);
  const bit_select* piece = any_cast<const bit_select*>(cat->Operands()->at(0));
  ASSERT_NE(piece, nullptr);
  EXPECT_EQ(piece->VpiName(), "u__i__default");
  EXPECT_EQ(constValue(piece->VpiIndex()), 1);
  EXPECT_EQ(cat->Operands()->at(1)->VpiName(), "a");
  // The net holds the default.
  ASSERT_NE(findNamed<net>(mtop->Nets(), "u__i__default"), nullptr);
  bool held = false;
  for (const cont_assign* ca : *mtop->Cont_assigns())
    held = held || (ca->Lhs()->VpiName() == "u__i__default" &&
                    any_cast<const constant*>(ca->Rhs()) != nullptr);
  EXPECT_TRUE(held);

  // i(1) is not associated at all: the same piece of the default.
  const std::string gap = top("i(0) => a(0), o => open");
  VhdlDesign g(std::vector<std::string_view>{kLeaf, gap});
  ASSERT_NE(g.get(), nullptr);
  EXPECT_EQ(g.errors(), 0u);
  mtop = findNamed<module_inst>(g.get()->TopModules(), "work@top");
  ASSERT_NE(mtop, nullptr);
  u = findNamed<module_inst>(mtop->Modules(), "u");
  ASSERT_NE(u, nullptr);
  i = findNamed<port>(u->Ports(), "i");
  ASSERT_NE(i, nullptr);
  cat = any_cast<const operation*>(i->High_conn());
  ASSERT_NE(cat, nullptr);
  ASSERT_EQ(cat->Operands()->size(), 2u);
  EXPECT_EQ(cat->Operands()->at(0)->VpiName(), "u__i__default");
  EXPECT_EQ(cat->Operands()->at(1)->VpiName(), "a");

  // No default: no value for the piece left open.
  constexpr std::string_view kBare = R"(
entity leaf is
  port (i : in bit_vector(1 downto 0); o : out bit_vector(3 downto 0));
end entity;
architecture rtl of leaf is
begin
  o <= i & i;
end architecture;
)";
  VhdlDesign n(std::vector<std::string_view>{kBare, in});
  ASSERT_NE(n.get(), nullptr);
  EXPECT_GT(n.errors(), 0u);
}

// An unconstrained port associated piece by piece has the index range of
// its pieces, in the direction its slices are written in; a slice may be
// written as the range of an object (`d(x'range) => ...`).
TEST(VhdlUhdmBuilder, PieceBoundsOfUnconstrainedPort) {
  constexpr std::string_view kSub = R"(
library ieee;
use ieee.std_logic_1164.all;
entity sub is
  port (d : in std_logic_vector; q : out std_logic_vector);
end entity;
architecture rtl of sub is
begin
  g1 : for i in d'range generate
  end generate;
  g2 : if q'left = 5 and q'right = 2 generate
  end generate;
end architecture;
)";
  auto top = [](std::string_view map) {
    return StrCat(R"(
library ieee;
use ieee.std_logic_1164.all;
entity top is
  port (x : in std_logic_vector(2 downto 0);
        y : out std_logic_vector(3 downto 0));
end entity;
architecture rtl of top is
begin
  u : entity work.sub port map ()",
                  map, R"();
end architecture;
)");
  };
  const std::string good =
      top("d(x'range) => x, q(3 downto 2) => y(1 downto 0), "
          "q(5 downto 4) => y(3 downto 2)");
  VhdlDesign::Options options;
  options.args.push_back("-elabuhdm");
  VhdlDesign d({{"sub.vhd", kSub}, {"top.vhd", good}}, {}, options);
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* mtop =
      findNamed<module_inst>(d.get()->TopModules(), "work@top");
  ASSERT_NE(mtop, nullptr);
  const module_inst* u = findNamed<module_inst>(mtop->Modules(), "u");
  ASSERT_NE(u, nullptr);
  auto bounds = [&](std::string_view name) {
    const port* p = findNamed<port>(u->Ports(), name);
    const logic_typespec* ts =
        (p && p->Typespec())
            ? any_cast<const logic_typespec*>(p->Typespec()->Actual_typespec())
            : nullptr;
    if (ts == nullptr || ts->Ranges() == nullptr) return std::string("none");
    return StrCat(constValue(ts->Ranges()->at(0)->Left_expr()), ":",
                  constValue(ts->Ranges()->at(0)->Right_expr()));
  };
  EXPECT_EQ(bounds("d"), "2:0");
  EXPECT_EQ(bounds("q"), "5:2");
  ASSERT_NE(u->Gen_scope_arrays(), nullptr);
  std::vector<std::string> names;
  for (const gen_scope_array* ga : *u->Gen_scope_arrays())
    names.emplace_back(ga->VpiName());
  EXPECT_EQ(names, (std::vector<std::string>{"g1[2]", "g1[1]", "g1[0]", "g2"}));
  const port* q = findNamed<port>(u->Ports(), "q");
  const operation* cat = any_cast<const operation*>(q->High_conn());
  ASSERT_NE(cat, nullptr);
  ASSERT_EQ(cat->Operands()->size(), 2u);
  // q(5 downto 4) first.
  const part_select* hi = any_cast<const part_select*>(cat->Operands()->at(0));
  ASSERT_NE(hi, nullptr);
  EXPECT_EQ(constValue(hi->Left_range()), 3);

  // Slices of both directions make no range.
  const std::string mixed =
      top("d => x, q(2 to 3) => y(1 downto 0), q(5 downto 4) => y(3 downto 2)");
  VhdlDesign r({{"sub.vhd", kSub}, {"top.vhd", mixed}}, {}, options);
  ASSERT_NE(r.get(), nullptr);
  EXPECT_GT(r.errors(), 0u);
}

// A slice of a port that is an array of elements is associated with an
// array: its elements are the elements of the actual, one by one.
TEST(VhdlUhdmBuilder, SlicePieceOfArrayPort) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package pk is
  type bytes is array (natural range <>) of bit_vector(7 downto 0);
end package;
use work.pk.all;
entity leaf is
  port (i : in bytes(0 to 3); o : out bit_vector(7 downto 0));
end entity;
architecture rtl of leaf is
begin
  o <= i(0) or i(1) or i(2) or i(3);
end architecture;
use work.pk.all;
entity top is
  port (b : in bit_vector(7 downto 0); y : out bit_vector(7 downto 0));
end entity;
architecture rtl of top is
  signal a : bytes(0 to 1);
  signal c : bytes(5 downto 0);
begin
  u : entity work.leaf
    port map (i(0) => b, i(1 to 2) => a, i(3 to 3) => c(4 downto 4), o => y);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* mtop =
      findNamed<module_inst>(d.get()->TopModules(), "work@top");
  ASSERT_NE(mtop, nullptr);
  const module_inst* u = findNamed<module_inst>(mtop->Modules(), "u");
  ASSERT_NE(u, nullptr);
  const port* i = findNamed<port>(u->Ports(), "i");
  ASSERT_NE(i, nullptr);
  const operation* pat = any_cast<const operation*>(i->High_conn());
  ASSERT_NE(pat, nullptr);
  EXPECT_EQ(pat->VpiOpType(), vpiAssignmentPatternOp);
  ASSERT_EQ(pat->Operands()->size(), 4u);
  std::string items;
  for (const any* o : *pat->Operands()) {
    items += std::string(o->VpiName());
    if (const bit_select* bs = any_cast<const bit_select*>(o))
      items += StrCat("(", constValue(bs->VpiIndex()), ")");
    items += " ";
  }
  EXPECT_EQ(items, "b a(0) a(1) c(4) ");
}

// A port or a generic of an unconstrained type that is no vector of bits
// -- an array of records, a record with an unconstrained element -- has
// the subtype of the object it is associated with, in an instance and in a
// block; a generic of an unconstrained type has the bounds of its actual.
TEST(VhdlUhdmBuilder, UnconstrainedCompositePortTakesActualSubtype) {
  VhdlDesign::Options options;
  options.args.push_back("-elabuhdm");
  VhdlDesign d({{"top.vhd", R"(
package pk is
  type rec is record
    x : integer;
    y : bit_vector;
  end record;
  type rec_array is array (natural range <>) of rec;
  type ints is array (natural range <>) of integer;
end package;
use work.pk.all;
entity sub is
  generic (s : string; t : bit_vector; v : bit_vector; w : ints);
  port (i : in rec_array; r : in rec);
end entity;
architecture rtl of sub is
begin
  g1 : for n in i'range generate
    g2 : for k in i(n).y'range generate
    end generate;
  end generate;
  g3 : for k in r.y'range generate
  end generate;
  g4 : if s'length = 2 and s'right = 2 generate
  end generate;
  g5 : if t'length = 2 and t'left = 1 generate
  end generate;
  g6 : for k in v'range generate
  end generate;
  g7 : for k in w'range generate
  end generate;
end architecture;
use work.pk.all;
entity top is
end entity;
architecture rtl of top is
  signal a : rec_array(1 to 2)(y(1 to 3));
  signal b : rec(y(4 to 5));
  constant c : bit_vector(1 downto 0) := "10";
begin
  u : entity work.sub
    generic map (s => "ab", t => c, v => "101", w => (4, 5))
    port map (a, b);
  blk : block
    port (p : in rec_array);
    port map (a);
  begin
    g6 : for n in p'range generate
    end generate;
  end block;
end architecture;
)"}},
               {}, options);
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top =
      findNamed<module_inst>(d.get()->TopModules(), "work@top");
  ASSERT_NE(top, nullptr);
  const module_inst* u = findNamed<module_inst>(top->Modules(), "u");
  ASSERT_NE(u, nullptr);
  ASSERT_NE(u->Gen_scope_arrays(), nullptr);
  std::vector<std::string> names;
  for (const gen_scope_array* ga : *u->Gen_scope_arrays())
    names.emplace_back(ga->VpiName());
  EXPECT_EQ(names, (std::vector<std::string>{"g1[1]", "g1[2]", "g3[4]", "g3[5]",
                                             "g4", "g5", "g6[0]", "g6[1]",
                                             "g6[2]", "g7[0]", "g7[1]"}));
  const gen_scope_array* g1 =
      findNamed<gen_scope_array>(u->Gen_scope_arrays(), "g1[1]");
  ASSERT_NE(g1, nullptr);
  ASSERT_NE(g1->Gen_scopes()->at(0)->Gen_scope_arrays(), nullptr);
  EXPECT_EQ(g1->Gen_scopes()->at(0)->Gen_scope_arrays()->size(), 3u);
  const gen_scope_array* blk =
      findNamed<gen_scope_array>(top->Gen_scope_arrays(), "blk");
  ASSERT_NE(blk, nullptr);
  ASSERT_NE(blk->Gen_scopes()->at(0)->Gen_scope_arrays(), nullptr);
  EXPECT_EQ(blk->Gen_scopes()->at(0)->Gen_scope_arrays()->size(), 2u);
}

// An inout port of a block, and a port of a mode view whose elements go
// both ways, is the signal it is associated with (LRM 6.5.6.3), not a copy
// driven from it: its name is another name of that signal.  With a
// conversion on both parts each side reaches the other through its own.
TEST(VhdlUhdmBuilder, AliasNormalisingUnconstrainedObject) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  type int_array is array (integer range <>) of integer;
  procedure fill(a : out int_array; x : in integer);
  procedure flip(v : inout bit_vector(7 downto 0); n : in integer);
  procedure clear(res : out bit_vector);
end package;
package body p is
  procedure fill(a : out int_array; x : in integer) is
    alias aa : int_array(1 to a'length) is a;
  begin
    aa(1) := x;
    aa := (others => x);
    aa(aa'right) := x;
  end procedure;
  procedure flip(v : inout bit_vector(7 downto 0); n : in integer) is
    alias av : bit_vector(n to n + 7) is v;
  begin
    av(n) := '1';
  end procedure;
  procedure clear(res : out bit_vector) is
    alias ares : bit_vector(res'length - 1 downto 0) is res;
    alias same : bit_vector(ares'range) is res;
  begin
    for i in ares'range loop
      ares(i) := '0';
    end loop;
    same(0) := '1';
  end procedure;
end package body;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const package* p = findNamed<package>(d.get()->AllPackages(), "p");
  ASSERT_NE(p, nullptr);
  const task* fill = findNamed<task>(p->Task_funcs(), "fill");
  ASSERT_NE(fill, nullptr);
  const VectorOfany* stmts = any_cast<const begin*>(fill->Stmt())->Stmts();
  ASSERT_EQ(stmts->size(), 3u);
  // aa(1) is a(a'left + 0 * (a'ascending ? 1 : -1)).
  const bit_select* e0 = any_cast<const bit_select*>(
      any_cast<const assignment*>(stmts->at(0))->Lhs());
  ASSERT_NE(e0, nullptr);
  EXPECT_EQ(e0->VpiName(), "a");
  const operation* at = any_cast<const operation*>(e0->VpiIndex());
  ASSERT_NE(at, nullptr);
  EXPECT_EQ(at->VpiOpType(), vpiAddOp);
  const attribute_name* left =
      any_cast<const attribute_name*>(at->Operands()->at(0));
  ASSERT_NE(left, nullptr);
  EXPECT_EQ(left->VpiName(), "left");
  EXPECT_EQ(left->Prefix()->VpiName(), "a");
  const operation* step = any_cast<const operation*>(at->Operands()->at(1));
  ASSERT_NE(step, nullptr);
  EXPECT_EQ(step->VpiOpType(), vpiMultOp);
  EXPECT_EQ(constValue(step->Operands()->at(0)), 0);
  const operation* dir = any_cast<const operation*>(step->Operands()->at(1));
  ASSERT_NE(dir, nullptr);
  EXPECT_EQ(dir->VpiOpType(), vpiConditionOp);
  EXPECT_EQ(dir->Operands()->at(0)->VpiName(), "ascending");
  // The whole alias is the object.
  const ref_obj* whole = any_cast<const ref_obj*>(
      any_cast<const assignment*>(stmts->at(1))->Lhs());
  ASSERT_NE(whole, nullptr);
  EXPECT_EQ(whole->VpiName(), "a");
  // aa'right is the bound the alias declares, a'length.
  const bit_select* e2 = any_cast<const bit_select*>(
      any_cast<const assignment*>(stmts->at(2))->Lhs());
  ASSERT_NE(e2, nullptr);
  EXPECT_EQ(e2->VpiName(), "a");

  // An object whose own bounds are static tells its direction: av(n) is
  // v(7 - (n - n)).
  const task* flip = findNamed<task>(p->Task_funcs(), "flip");
  ASSERT_NE(flip, nullptr);
  const VectorOfany* fs = any_cast<const begin*>(flip->Stmt())->Stmts();
  ASSERT_EQ(fs->size(), 1u);
  const bit_select* f0 = any_cast<const bit_select*>(
      any_cast<const assignment*>(fs->at(0))->Lhs());
  ASSERT_NE(f0, nullptr);
  EXPECT_EQ(f0->VpiName(), "v");
  const operation* sub = any_cast<const operation*>(f0->VpiIndex());
  ASSERT_NE(sub, nullptr);
  EXPECT_EQ(sub->VpiOpType(), vpiSubOp);
  EXPECT_EQ(constValue(sub->Operands()->at(0)), 7);

  // A loop over the alias's range runs the way the alias declares.
  const task* clear = findNamed<task>(p->Task_funcs(), "clear");
  ASSERT_NE(clear, nullptr);
  const VectorOfany* cs = any_cast<const begin*>(clear->Stmt())->Stmts();
  ASSERT_EQ(cs->size(), 2u);
  // An alias declaring the range of such an alias runs the same way.
  const bit_select* s0 = any_cast<const bit_select*>(
      any_cast<const assignment*>(cs->at(1))->Lhs());
  ASSERT_NE(s0, nullptr);
  EXPECT_EQ(s0->VpiName(), "res");
  EXPECT_EQ(any_cast<const operation*>(s0->VpiIndex())->VpiOpType(), vpiAddOp);
  const for_stmt* loop = any_cast<const for_stmt*>(cs->at(0));
  ASSERT_NE(loop, nullptr);
  EXPECT_EQ(any_cast<const operation*>(loop->VpiCondition())->VpiOpType(),
            vpiGeOp);
  const assignment* inc = any_cast<const assignment*>(loop->VpiForIncStmt());
  ASSERT_NE(inc, nullptr);
  EXPECT_EQ(any_cast<const operation*>(inc->Rhs())->VpiOpType(), vpiSubOp);
}

// An alias that keeps the indices of its name -- no subtype of its own, or
// the name's own range -- is that name: a selection of the alias is the
// same selection of it.
TEST(VhdlUhdmBuilder, AliasKeepingIndicesIsItsName) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  type rec_t is record
    f : bit_vector(3 downto 0);
    g : bit;
  end record;
end package;
use work.p.all;
entity top is
  port (r : in rec_t; a, b : out bit; n : out integer);
end entity;
architecture rtl of top is
  alias rf : bit_vector(r.f'range) is r.f;
  alias plain is r.f;
begin
  a <= rf(2);
  b <= plain(1);
  n <= rf'length;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  ASSERT_NE(m->Cont_assigns(), nullptr);
  ASSERT_EQ(m->Cont_assigns()->size(), 3u);
  for (int k = 0; k < 2; k++) {
    const hier_path* hp =
        any_cast<const hier_path*>(m->Cont_assigns()->at(k)->Rhs());
    ASSERT_NE(hp, nullptr);
    ASSERT_EQ(hp->Path_elems()->size(), 2u);
    EXPECT_EQ(hp->Path_elems()->at(0)->VpiName(), "r");
    const bit_select* bs = any_cast<const bit_select*>(hp->Path_elems()->at(1));
    ASSERT_NE(bs, nullptr);
    EXPECT_EQ(bs->VpiName(), "f");
    EXPECT_EQ(constValue(bs->VpiIndex()), k == 0 ? 2 : 1);
  }
  const attribute_name* len =
      any_cast<const attribute_name*>(m->Cont_assigns()->at(2)->Rhs());
  ASSERT_NE(len, nullptr);
  EXPECT_EQ(len->VpiName(), "length");
  EXPECT_NE(any_cast<const hier_path*>(len->Prefix()), nullptr);
}

// alias "*" is std.standard."and" [bit, bit return bit]: an operator symbol
// for a predefined operation.  An infix use on operands of that profile is
// that operation; on others it is the operator the symbol always was.
TEST(VhdlUhdmBuilder, AliasOfOperatorSymbol) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package ops is
  function "+" (l, r : bit_vector) return bit_vector;
end package;
package body ops is
  function "+" (l, r : bit_vector) return bit_vector is
  begin
    return l or r;
  end function;
end package body;
package q is
  alias "+" is work.ops."+" [bit_vector, bit_vector return bit_vector];
end package;
use work.q.all;
entity top is
  port (a, b, c : in bit; k : in integer; s : out bit; m, h : out integer;
        v, w : in bit_vector(3 downto 0); z : out bit_vector(3 downto 0));
end entity;
architecture rtl of top is
  alias "*" is std.standard."and" [bit, bit return bit];
  alias "+" is "or" [bit, bit return bit];
  alias "-" is "not" [bit return bit];
  alias to_hash is "mod" [integer, integer return integer];
begin
  s <= a * b + (-a) * c;
  m <= k * 2 + 1;
  h <= to_hash(k, 7);
  z <= "+"(v, w);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  ASSERT_NE(m->Cont_assigns(), nullptr);
  ASSERT_EQ(m->Cont_assigns()->size(), 4u);
  // (a and b) or ((not a) and c)
  const operation* sum =
      any_cast<const operation*>(m->Cont_assigns()->at(0)->Rhs());
  ASSERT_NE(sum, nullptr);
  EXPECT_EQ(sum->VpiOpType(), vpiBitOrOp);
  const operation* l = any_cast<const operation*>(sum->Operands()->at(0));
  const operation* r = any_cast<const operation*>(sum->Operands()->at(1));
  ASSERT_NE(l, nullptr);
  ASSERT_NE(r, nullptr);
  EXPECT_EQ(l->VpiOpType(), vpiBitAndOp);
  EXPECT_EQ(r->VpiOpType(), vpiBitAndOp);
  const operation* neg = any_cast<const operation*>(r->Operands()->at(0));
  ASSERT_NE(neg, nullptr);
  EXPECT_EQ(neg->VpiOpType(), vpiBitNegOp);
  // Integers keep their arithmetic.
  const operation* add =
      any_cast<const operation*>(m->Cont_assigns()->at(1)->Rhs());
  ASSERT_NE(add, nullptr);
  EXPECT_EQ(add->VpiOpType(), vpiAddOp);
  EXPECT_EQ(any_cast<const operation*>(add->Operands()->at(0))->VpiOpType(),
            vpiMultOp);
  // A call of an alias of a predefined operator is a call of it by name.
  const func_call* hash =
      any_cast<const func_call*>(m->Cont_assigns()->at(2)->Rhs());
  ASSERT_NE(hash, nullptr);
  EXPECT_EQ(hash->VpiName(), "mod");
  // An alias of a declared operator is that function.
  const func_call* plus =
      any_cast<const func_call*>(m->Cont_assigns()->at(3)->Rhs());
  ASSERT_NE(plus, nullptr);
  ASSERT_NE(plus->Function(), nullptr);
  EXPECT_EQ(plus->Function()->VpiName(), "+");
}

// alias b is t'base: a type; alias d : bit is s'delayed(1 ns), alias st is
// s'stable: what the attribute denotes, wherever the alias is named.
TEST(VhdlUhdmBuilder, AliasOfAttribute) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
  port (s : in bit; o : out bit; q : out boolean);
end entity;
architecture rtl of top is
  alias bit_base is bit'base;
  alias d : bit is s'delayed(1 ns);
  alias st is s'stable;
  signal x : bit_base;
begin
  o <= d;
  q <= st;
  x <= s;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  ASSERT_NE(m->Cont_assigns(), nullptr);
  ASSERT_EQ(m->Cont_assigns()->size(), 3u);
  const attribute_name* delayed =
      any_cast<const attribute_name*>(m->Cont_assigns()->at(0)->Rhs());
  ASSERT_NE(delayed, nullptr);
  EXPECT_EQ(delayed->VpiName(), "delayed");
  EXPECT_EQ(delayed->Prefix()->VpiName(), "s");
  ASSERT_NE(delayed->Arguments(), nullptr);
  EXPECT_EQ(delayed->Arguments()->size(), 1u);
  const attribute_name* stable =
      any_cast<const attribute_name*>(m->Cont_assigns()->at(1)->Rhs());
  ASSERT_NE(stable, nullptr);
  EXPECT_EQ(stable->VpiName(), "stable");
  const any* x = findNamed<any>(m->Nets(), "x");
  ASSERT_NE(x, nullptr);
}

// A component configuration may configure the architecture it binds; and
// each configuration declared for one architecture gives its own bindings
// to the instances elaborated under it.
TEST(VhdlUhdmBuilder, ConfigurationsNestedAndSeveral) {
  constexpr std::string_view kLeaves = R"(
entity leaf_a is port (i : in bit; o : out bit); end entity;
architecture rtl of leaf_a is begin o <= i; end architecture;
entity leaf_b is port (i : in bit; o : out bit); end entity;
architecture rtl of leaf_b is begin o <= not i; end architecture;
entity mid is port (i : in bit; o : out bit); end entity;
architecture rtl of mid is
  component leaf is port (i : in bit; o : out bit); end component;
begin
  u : leaf port map (i => i, o => o);
end architecture;
)";
  VhdlDesign d(std::vector<std::string_view>{kLeaves, R"(
entity top is port (i : in bit; o : out bit); end entity;
architecture rtl of top is
  component mid is port (i : in bit; o : out bit); end component;
begin
  m1 : mid port map (i => i, o => o);
end architecture;
configuration cfg of top is
  for rtl
    for m1 : mid
      use entity work.mid(rtl);
      for rtl
        for u : leaf
          use entity work.leaf_b(rtl);
        end for;
      end for;
    end for;
  end for;
end configuration;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top =
      findNamed<module_inst>(d.get()->TopModules(), "work@top");
  ASSERT_NE(top, nullptr);
  const module_inst* m1 = findNamed<module_inst>(top->Modules(), "m1");
  ASSERT_NE(m1, nullptr);
  EXPECT_EQ(m1->VpiDefName(), "work@mid");
  const module_inst* u = findNamed<module_inst>(m1->Modules(), "u");
  ASSERT_NE(u, nullptr);
  EXPECT_EQ(u->VpiDefName(), "work@leaf_b");

  VhdlDesign g(std::vector<std::string_view>{kLeaves, R"(
configuration c1 of mid is
  for rtl
    for u : leaf use entity work.leaf_a(rtl); end for;
  end for;
end configuration;
configuration c2 of mid is
  for rtl
    for u : leaf use entity work.leaf_b(rtl); end for;
  end for;
end configuration;
entity top is port (i : in bit; o1, o2 : out bit); end entity;
architecture rtl of top is
  component mid is port (i : in bit; o : out bit); end component;
  for m3 : mid use configuration work.c2;
begin
  m1 : configuration work.c1 port map (i => i, o => o1);
  m2 : configuration work.c2 port map (i => i, o => o2);
  m3 : mid port map (i => i, o => open);
end architecture;
)"});
  ASSERT_NE(g.get(), nullptr);
  EXPECT_EQ(g.errors(), 0u);
  ASSERT_NE(g.get()->TopModules(), nullptr);
  const module_inst* gt =
      findNamed<module_inst>(g.get()->TopModules(), "work@top");
  ASSERT_NE(gt, nullptr);
  const char* const expected[][2] = {
      {"m1", "work@leaf_a"}, {"m2", "work@leaf_b"}, {"m3", "work@leaf_b"}};
  for (const auto& [inst, def] : expected) {
    const module_inst* mi = findNamed<module_inst>(gt->Modules(), inst);
    ASSERT_NE(mi, nullptr) << inst;
    const module_inst* gu = findNamed<module_inst>(mi->Modules(), "u");
    ASSERT_NE(gu, nullptr) << inst;
    EXPECT_EQ(gu->VpiDefName(), def) << inst;
  }
}

// The definition of an architecture that only a block configuration nested
// in a component configuration configures is under that configuration's
// bindings: its component instance is no unit nothing defines (Vests
// tc846).  An instance elaborated outside the configuration keeps the
// default binding.
TEST(VhdlUhdmBuilder, NestedConfigurationBindsTheDefinition) {
  constexpr std::string_view kMid = R"(
entity leaf_b is port (i : in bit; o : out bit); end entity;
architecture rtl of leaf_b is begin o <= not i; end architecture;
entity mid is port (i : in bit; o : out bit); end entity;
architecture rtl of mid is
  component leaf is port (i : in bit; o : out bit); end component;
begin
  u : leaf port map (i => i, o => o);
end architecture;
)";
  constexpr std::string_view kConfig = R"(
configuration cfg of top is
  for rtl
    for m1 : mid
      use entity work.mid(rtl);
      for rtl
        for u : leaf
          use entity work.leaf_b(rtl);
        end for;
      end for;
    end for;
  end for;
end configuration;
)";
  VhdlDesign d(std::vector<std::string_view>{kMid, R"(
entity top is port (i : in bit; o : out bit); end entity;
architecture rtl of top is
  component mid is port (i : in bit; o : out bit); end component;
begin
  m1 : mid port map (i => i, o => o);
end architecture;
)",
                                             kConfig});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  EXPECT_TRUE(d.reports(ErrorDefinition::ELAB_NO_MODULE_DEFINITION).empty());
  const module_inst* def =
      findNamed<module_inst>(d.get()->AllModules(), "work@mid");
  ASSERT_NE(def, nullptr);
  const ref_module* du = findNamed<ref_module>(def->Ref_modules(), "u");
  ASSERT_NE(du, nullptr);
  EXPECT_EQ(du->VpiDefName(), "work@leaf_b");
  const module_inst* top =
      findNamed<module_inst>(d.get()->TopModules(), "work@top");
  ASSERT_NE(top, nullptr);
  const module_inst* m1 = findNamed<module_inst>(top->Modules(), "m1");
  ASSERT_NE(m1, nullptr);
  const module_inst* u = findNamed<module_inst>(m1->Modules(), "u");
  ASSERT_NE(u, nullptr);
  EXPECT_EQ(u->VpiDefName(), "work@leaf_b");

  VhdlDesign g(std::vector<std::string_view>{kMid, R"(
entity leaf is port (i : in bit; o : out bit); end entity;
architecture rtl of leaf is begin o <= i; end architecture;
entity top is port (i : in bit; o1, o2 : out bit); end entity;
architecture rtl of top is
  component mid is port (i : in bit; o : out bit); end component;
begin
  m1 : mid port map (i => i, o => o1);
  m2 : entity work.mid(rtl) port map (i => i, o => o2);
end architecture;
)",
                                             kConfig});
  ASSERT_NE(g.get(), nullptr);
  EXPECT_EQ(g.errors(), 0u);
  const module_inst* gt =
      findNamed<module_inst>(g.get()->TopModules(), "work@top");
  ASSERT_NE(gt, nullptr);
  const char* const expected[][2] = {{"m1", "work@leaf_b"},
                                     {"m2", "work@leaf"}};
  for (const auto& [inst, unit] : expected) {
    const module_inst* mi = findNamed<module_inst>(gt->Modules(), inst);
    ASSERT_NE(mi, nullptr) << inst;
    const module_inst* gu = findNamed<module_inst>(mi->Modules(), "u");
    ASSERT_NE(gu, nullptr) << inst;
    EXPECT_EQ(gu->VpiDefName(), unit) << inst;
  }
}

// alias c_a is c;  an instance of the alias is one of the component: bound
// by default to the entity of the component's name, and by a configuration
// specification of either name (NVC elab/comp).
TEST(VhdlUhdmBuilder, InstanceOfAComponentAlias) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity c is port (i : in bit; o : out bit); end entity;
architecture rtl of c is begin o <= i; end architecture;
entity other is port (i : in bit; o : out bit); end entity;
architecture rtl of other is begin o <= not i; end architecture;
entity top is port (i : in bit; o1, o2, o3 : out bit); end entity;
architecture rtl of top is
  component c is port (i : in bit; o : out bit); end component;
  alias c_a is c;
  for u2 : c use entity work.other(rtl);
  for u3 : c_a use entity work.other(rtl);
begin
  u1 : c_a port map (i => i, o => o1);
  u2 : c_a port map (i => i, o => o2);
  u3 : c port map (i => i, o => o3);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  EXPECT_TRUE(d.reports(ErrorDefinition::ELAB_NO_MODULE_DEFINITION).empty());
  const module_inst* top =
      findNamed<module_inst>(d.get()->TopModules(), "work@top");
  ASSERT_NE(top, nullptr);
  const char* const expected[][2] = {
      {"u1", "work@c"}, {"u2", "work@other"}, {"u3", "work@other"}};
  for (const auto& [inst, unit] : expected) {
    const module_inst* mi = findNamed<module_inst>(top->Modules(), inst);
    ASSERT_NE(mi, nullptr) << inst;
    EXPECT_EQ(mi->VpiDefName(), unit) << inst;
  }
}

// << signal .tb.u.m : mem_t >>(2, 1): an element of an external array of
// two dimensions; alias f is << ... >>.f: an alias of a selection of an
// external name.
TEST(VhdlUhdmBuilder, ExternalNameElementsAndAliasOfSelection) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  type mem_t is array (0 to 3, 0 to 3) of bit;
  type rec_t is record
    f : bit;
  end record;
end package;
use work.p.all;
entity dut is end entity;
architecture rtl of dut is
  signal m : mem_t;
  signal r : rec_t;
begin
end architecture;
use work.p.all;
entity tb is end entity;
architecture sim of tb is
  signal x, y : bit;
begin
  u : entity work.dut;
  process
    alias f is << signal .tb.u.r : rec_t >>.f;
  begin
    x <= << signal .tb.u.m : mem_t >>(2, 1);
    y <= f;
    wait;
  end process;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@tb");
  ASSERT_NE(m, nullptr);
  ASSERT_NE(m->Process(), nullptr);
  struct Paths : UhdmListener {
    std::vector<const hier_path*> paths;
    void enterAssignment(const assignment* const o) final {
      const hier_path* hp = any_cast<const hier_path*>(o->Rhs());
      if (hp == nullptr) return;
      for (const hier_path* seen : paths)
        if (seen->VpiName() == hp->VpiName()) return;
      paths.push_back(hp);
    }
  } paths;
  paths.listenAny(m->Process()->at(0));
  ASSERT_EQ(paths.paths.size(), 2u);
  const var_select* elem =
      any_cast<const var_select*>(paths.paths[0]->Path_elems()->back());
  ASSERT_NE(elem, nullptr);
  EXPECT_EQ(elem->VpiName(), "m");
  ASSERT_EQ(elem->Exprs()->size(), 2u);
  EXPECT_EQ(constValue(elem->Exprs()->at(0)), 2);
  EXPECT_EQ(constValue(elem->Exprs()->at(1)), 1);
  EXPECT_TRUE(paths.paths[1]->VpiExternalName());
  EXPECT_EQ(paths.paths[1]->Path_elems()->back()->VpiName(), "f");
}

// Choices that are values of a discrete type: t'pos(x), and, in an
// aggregate whose type is written and is indexed by character, character
// literals, the names of the other characters and ranges of them.  A slice
// may be written with a subtype indication.
TEST(VhdlUhdmBuilder, DiscreteChoicesAndSubtypeSlice) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  type dev_t is (d0, d1, d2);
  type arr_t is array (0 to 2) of integer;
  constant c : arr_t := (dev_t'pos(d1) => 5, others => 0);
  type char_arr is array (character) of bit;
  constant k : char_arr :=
      char_arr'('a' => '1', 'c' to 'e' => '1', NUL to ' ' => '0',
                DEL => '1', others => '0');
  constant a : integer_vector(0 to 1) := (0, 1);
  constant b : integer_vector(0 to 0) := a(integer range 0 to 0);
end package;
entity top is
  port (x : in bit_vector(7 downto 0); y : out bit_vector(1 downto 0));
end entity;
architecture rtl of top is
begin
  y <= x(natural range 3 downto 2);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const package* p = findNamed<package>(d.get()->AllPackages(), "p");
  ASSERT_NE(p, nullptr);
  auto valueOf = [&](std::string_view name) -> const any* {
    for (const param_assign* pa : *p->Param_assigns())
      if (pa->Lhs()->VpiName() == name) return pa->Rhs();
    return nullptr;
  };
  const operation* c = any_cast<const operation*>(valueOf("c"));
  ASSERT_NE(c, nullptr);
  ASSERT_EQ(c->Operands()->size(), 2u);
  EXPECT_EQ(c->Operands()->at(0)->VpiName(), "1");
  const operation* cast = any_cast<const operation*>(valueOf("k"));
  ASSERT_NE(cast, nullptr);
  const operation* k = any_cast<const operation*>(cast->Operands()->at(0));
  ASSERT_NE(k, nullptr);
  // 'a', 'c' to 'e', NUL to ' ', DEL, others.
  ASSERT_EQ(k->Operands()->size(), 1u + 3u + 33u + 1u + 1u);
  EXPECT_EQ(k->Operands()->at(0)->VpiName(), "97");
  EXPECT_EQ(k->Operands()->at(1)->VpiName(), "99");
  EXPECT_EQ(k->Operands()->at(3)->VpiName(), "101");
  EXPECT_EQ(k->Operands()->at(4)->VpiName(), "0");
  EXPECT_EQ(k->Operands()->at(36)->VpiName(), "32");
  EXPECT_EQ(k->Operands()->at(37)->VpiName(), "127");
  const part_select* bs = any_cast<const part_select*>(valueOf("b"));
  ASSERT_NE(bs, nullptr);
  EXPECT_EQ(bs->VpiName(), "a");
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  const part_select* ps =
      any_cast<const part_select*>(m->Cont_assigns()->at(0)->Rhs());
  ASSERT_NE(ps, nullptr);
  EXPECT_EQ(ps->VpiName(), "x");
  EXPECT_EQ(constValue(ps->Left_range()), 3);
  EXPECT_EQ(constValue(ps->Right_range()), 2);
}

// subtype hi is natural range n - 1 downto n / 2: its name as a discrete
// range is that range -- of a slice, x(hi), and of the one choice of an
// aggregate, (hi => '0') -- bounds that are not static included.
TEST(VhdlUhdmBuilder, SubtypeNameAsSliceAndChoice) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  function clear_high(vector : bit_vector) return bit_vector;
end package;
package body p is
  function clear_high(vector : bit_vector) return bit_vector is
    subtype ur is natural range vector'length - 1 downto vector'length / 2;
    variable r : bit_vector(vector'length - 1 downto 0);
  begin
    r := vector;
    r(ur) := (ur => '0');
    return r;
  end function;
end package body;
entity top is
  port (x : in bit_vector(7 downto 0); y : out bit_vector(3 downto 0));
end entity;
architecture rtl of top is
  subtype nib is natural range 3 downto 0;
begin
  y <= x(nib);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const package* p = findNamed<package>(d.get()->AllPackages(), "p");
  ASSERT_NE(p, nullptr);
  const function* f = findNamed<function>(p->Task_funcs(), "clear_high");
  ASSERT_NE(f, nullptr);
  const VectorOfany* stmts = any_cast<const begin*>(f->Stmt())->Stmts();
  ASSERT_EQ(stmts->size(), 3u);
  const assignment* a = any_cast<const assignment*>(stmts->at(1));
  ASSERT_NE(a, nullptr);
  const part_select* lhs = any_cast<const part_select*>(a->Lhs());
  ASSERT_NE(lhs, nullptr);
  EXPECT_EQ(lhs->VpiName(), "r");
  EXPECT_FALSE(lhs->VpiConstantSelect());
  EXPECT_EQ(any_cast<const operation*>(lhs->Left_range())->VpiOpType(),
            vpiSubOp);
  const operation* rhs = any_cast<const operation*>(a->Rhs());
  ASSERT_NE(rhs, nullptr);
  EXPECT_EQ(rhs->VpiOpType(), vpiMultiConcatOp);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  const part_select* ps =
      any_cast<const part_select*>(m->Cont_assigns()->at(0)->Rhs());
  ASSERT_NE(ps, nullptr);
  EXPECT_EQ(ps->VpiName(), "x");
  EXPECT_EQ(constValue(ps->Left_range()), 3);
  EXPECT_EQ(constValue(ps->Right_range()), 0);
}

// A block's generic subprogram (LRM 11.2, 6.5.6.2): a call of the formal
// in the block is a call of the subprogram its actual names, and one left
// without an actual whose default is `<>` is the visible subprogram of its
// own name.
TEST(VhdlUhdmBuilder, BlockGenericSubprogram) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
  port (a, b : in integer; y : out integer);
end entity;
architecture rtl of top is
  function add (x, y : integer) return integer is
  begin
    return x + y;
  end function;
  function twice (x : integer) return integer is
  begin
    return x + x;
  end function;
begin
  b1 : block is
    generic (function f1 (x, y : integer) return integer;
             function twice (x : integer) return integer is <>);
    generic map (f1 => add);
  begin
    y <= f1(a, twice(b));
  end block;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  const function* add = findNamed<function>(m->Task_funcs(), "add");
  const function* twice = findNamed<function>(m->Task_funcs(), "twice");
  ASSERT_NE(add, nullptr);
  ASSERT_NE(twice, nullptr);
  ASSERT_NE(m->Gen_scope_arrays(), nullptr);
  const gen_scope* gs = m->Gen_scope_arrays()->at(0)->Gen_scopes()->at(0);
  ASSERT_NE(gs->Cont_assigns(), nullptr);
  const func_call* fc =
      any_cast<const func_call*>(gs->Cont_assigns()->at(0)->Rhs());
  ASSERT_NE(fc, nullptr);
  EXPECT_EQ(fc->VpiName(), "f1");
  EXPECT_EQ(fc->Function(), add);
  ASSERT_EQ(fc->Tf_call_args()->size(), 2u);
  const func_call* inner =
      any_cast<const func_call*>(fc->Tf_call_args()->at(1));
  ASSERT_NE(inner, nullptr);
  EXPECT_EQ(inner->Function(), twice);
}

// The prefix of 'range selects into a type as into an object: an element
// of a record type (rec_t.vec'range), the element subtype of an array type
// (arr_t'element'range, LRM 16.2.2) and an element of that subtype
// (bus_array'element.address'range).
TEST(VhdlUhdmBuilder, RangeOfTypeElementAndElementSubtype) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  type rec_t is record
    flag : bit;
    vec  : bit_vector(15 downto 0);
  end record;
  constant c : bit_vector(rec_t.vec'range) := (others => '1');
  type arr_t is array (natural range <>) of bit_vector(1 to 4);
  subtype pos_t is natural range arr_t'element'range;
  type bus_t is record
    valid   : bit;
    address : bit_vector(31 downto 0);
  end record;
  type bus_array_t is array (integer range <>) of bus_t;
end package;
use work.p.all;
entity top is
  port (y : out bit_vector(31 downto 0));
end entity;
architecture rtl of top is
  signal bus_array : bus_array_t(2 downto 0);
  constant k : bit_vector(bus_array'element.address'range) := (others => '0');
begin
  y <= k;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const package* p = findNamed<package>(d.get()->AllPackages(), "p");
  ASSERT_NE(p, nullptr);
  auto bounds = [](const typespec* ts) {
    const VectorOfrange* rs = nullptr;
    if (auto b = any_cast<const bit_typespec*>(ts)) rs = b->Ranges();
    if (auto i = any_cast<const int_typespec*>(ts)) rs = i->Ranges();
    if (rs == nullptr || rs->size() != 1)
      return std::pair<int64_t, int64_t>(-1, -1);
    return std::pair<int64_t, int64_t>(constValue(rs->at(0)->Left_expr()),
                                       constValue(rs->at(0)->Right_expr()));
  };
  const parameter* c = findNamed<parameter>(p->Parameters(), "c");
  ASSERT_NE(c, nullptr);
  ASSERT_NE(c->Typespec(), nullptr);
  EXPECT_EQ(bounds(c->Typespec()->Actual_typespec()),
            (std::pair<int64_t, int64_t>(15, 0)));
  const typespec* pos = findNamed<typespec>(p->Typespecs(), "pos_t");
  ASSERT_NE(pos, nullptr);
  EXPECT_EQ(bounds(pos), (std::pair<int64_t, int64_t>(1, 4)));
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  const parameter* k = findNamed<parameter>(m->Parameters(), "k");
  ASSERT_NE(k, nullptr);
  ASSERT_NE(k->Typespec(), nullptr);
  EXPECT_EQ(bounds(k->Typespec()->Actual_typespec()),
            (std::pair<int64_t, int64_t>(31, 0)));
}

// outer.inner.t: a type of a package instantiated inside a package is
// named through both, as a type mark.
TEST(VhdlUhdmBuilder, TypeOfNestedPackageInstance) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package gp is
  generic (n : natural);
  subtype t is bit_vector(n - 1 downto 0);
end package;
package outer is
  package inner is new work.gp generic map (n => 8);
end package;
entity top is
  port (a : in work.outer.inner.t; y : out work.outer.inner.t);
end entity;
architecture rtl of top is
  signal s : outer.inner.t;
begin
  s <= a;
  y <= s;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  const port* a = findNamed<port>(m->Ports(), "a");
  ASSERT_NE(a, nullptr);
  ASSERT_NE(a->Typespec(), nullptr);
  const bit_typespec* ts =
      any_cast<const bit_typespec*>(a->Typespec()->Actual_typespec());
  ASSERT_NE(ts, nullptr);
  EXPECT_EQ(ts->VpiName(), "t");
  ASSERT_NE(ts->Ranges(), nullptr);
  EXPECT_EQ(constValue(ts->Ranges()->at(0)->Left_expr()), 7);
  EXPECT_EQ(constValue(ts->Ranges()->at(0)->Right_expr()), 0);
  const logic_net* sn = findNamed<logic_net>(m->Nets(), "s");
  ASSERT_NE(sn, nullptr);
  ASSERT_NE(sn->Typespec(), nullptr);
  EXPECT_EQ(sn->Typespec()->Actual_typespec(), ts);
}

// context foo.ctx, where the design has no library foo: the context was
// analyzed into another library, as a package named through foo is
// (LRM 13.3, 13.4).
TEST(VhdlUhdmBuilder, ContextReferenceThroughUnknownLibrary) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package pack is
  type color_t is (red, green, blue);
end package;
context ctx is
  library foo;
  use foo.pack.all;
end context;
library foo;
context foo.ctx;
entity top is
  port (x : in color_t; y : out color_t);
end entity;
architecture rtl of top is
begin
  y <= x;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  const port* x = findNamed<port>(m->Ports(), "x");
  ASSERT_NE(x, nullptr);
  ASSERT_NE(x->Typespec(), nullptr);
  const enum_typespec* et =
      any_cast<const enum_typespec*>(x->Typespec()->Actual_typespec());
  ASSERT_NE(et, nullptr);
  EXPECT_EQ(et->VpiName(), "color_t");
}

TEST(VhdlUhdmBuilder, BlockInoutPortIsItsActual) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
  port (a : in bit; s : inout bit_vector(3 downto 0); n : inout natural);
end entity;
architecture rtl of top is
  type rec is record
    req : bit;
    ack : bit;
  end record;
  view master of rec is
    req : out;
    ack : in;
  end view;
  signal r : rec;
begin
  b1 : block
    port (p : inout bit_vector(3 downto 0));
    port map (p => s);
  begin
    p(0) <= a;
  end block;
  b2 : block
    port (m : view master);
    port map (r);
  begin
    m.req <= m.ack;
  end block;
  b3 : block
    port (q : inout integer);
    port map (natural(q) => integer(n));
  begin
  end block;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* mtop = d.get()->TopModules()->at(0);
  auto block = [&](std::string_view name) -> const gen_scope* {
    const gen_scope_array* ga =
        findNamed<gen_scope_array>(mtop->Gen_scope_arrays(), name);
    return ga ? ga->Gen_scopes()->at(0) : nullptr;
  };
  // b1 has no net of its own for p, and drives s(0).
  const gen_scope* b1 = block("b1");
  ASSERT_NE(b1, nullptr);
  EXPECT_EQ(b1->Nets(), nullptr);
  ASSERT_NE(b1->Cont_assigns(), nullptr);
  ASSERT_EQ(b1->Cont_assigns()->size(), 1u);
  const bit_select* bs =
      any_cast<const bit_select*>(b1->Cont_assigns()->at(0)->Lhs());
  ASSERT_NE(bs, nullptr);
  EXPECT_EQ(bs->VpiName(), "s");
  EXPECT_EQ(bs->Actual_group(), findNamed<net>(mtop->Nets(), "s"));
  // b2: m.req <= m.ack is r.req <= r.ack.
  const gen_scope* b2 = block("b2");
  ASSERT_NE(b2, nullptr);
  EXPECT_EQ(b2->Nets(), nullptr);
  ASSERT_NE(b2->Cont_assigns(), nullptr);
  ASSERT_EQ(b2->Cont_assigns()->size(), 1u);
  EXPECT_EQ(b2->Cont_assigns()->at(0)->Lhs()->VpiName(), "r.req");
  EXPECT_EQ(b2->Cont_assigns()->at(0)->Rhs()->VpiName(), "r.ack");
  // b3: n = natural(q) and q = integer(n).
  const gen_scope* b3 = block("b3");
  ASSERT_NE(b3, nullptr);
  ASSERT_NE(b3->Nets(), nullptr);
  ASSERT_NE(b3->Cont_assigns(), nullptr);
  ASSERT_EQ(b3->Cont_assigns()->size(), 2u);
  bool out = false, in = false;
  for (const cont_assign* ca : *b3->Cont_assigns()) {
    const operation* cast = any_cast<const operation*>(ca->Rhs());
    ASSERT_NE(cast, nullptr);
    EXPECT_EQ(cast->VpiOpType(), vpiCastOp);
    out = out || (ca->Lhs()->VpiName() == "n" &&
                  cast->Operands()->at(0)->VpiName() == "q");
    in = in || (ca->Lhs()->VpiName() == "q" &&
                cast->Operands()->at(0)->VpiName() == "n");
  }
  EXPECT_TRUE(out);
  EXPECT_TRUE(in);

  // Only a signal named as a whole is one net with the port.
  VhdlDesign r(std::vector<std::string_view>{R"(
entity top is
  port (s : inout bit_vector(3 downto 0));
end entity;
architecture rtl of top is
begin
  b1 : block
    port (p : inout bit_vector(1 downto 0));
    port map (p => s(1 downto 0));
  begin
  end block;
end architecture;
)"});
  ASSERT_NE(r.get(), nullptr);
  EXPECT_GT(r.errors(), 0u);
}

// An input port the instance leaves unassociated, or open, has the value
// of its default expression (LRM 6.5.6.3): the entity's, driven inside the
// instance, or the component's when the instance is of a component that
// declares one.  The top unit's own inputs are driven from outside.
TEST(VhdlUhdmBuilder, PortDefaultOfUnassociatedInput) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity leaf is
  generic (W : natural := 2);
  port (a : in bit := '1'; b : in bit := '0'; c : in bit := '1';
        n : in natural := W + 1; y : out bit);
end entity;
architecture rtl of leaf is
begin
  y <= a and b and c;
end architecture;
entity top is
  port (x : in bit := '1'; z1, z2 : out bit);
end entity;
architecture rtl of top is
  component leaf is
    port (a : in bit := '0'; b : in bit; c : in bit; y : out bit);
  end component;
begin
  u1 : entity work.leaf port map (b => open, c => x, y => z1);
  u2 : leaf port map (b => x, c => x, y => z2);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* mtop =
      findNamed<module_inst>(d.get()->TopModules(), "work@top");
  ASSERT_NE(mtop, nullptr);
  // The top's own input is not driven with its default.
  EXPECT_EQ(mtop->Cont_assigns(), nullptr);
  auto defaults = [](const module_inst* m) {
    std::map<std::string, const any*> out;
    if (m->Cont_assigns())
      for (const cont_assign* ca : *m->Cont_assigns())
        if (ca->Lhs()->VpiName() != "y")
          out.emplace(ca->Lhs()->VpiName(), ca->Rhs());
    return out;
  };
  // u1: a and n are not associated, b is open, c is.
  const module_inst* u1 = findNamed<module_inst>(mtop->Modules(), "u1");
  ASSERT_NE(u1, nullptr);
  const auto d1 = defaults(u1);
  ASSERT_EQ(d1.size(), 3u);
  EXPECT_EQ(constValue(d1.at("a")), 1);
  EXPECT_EQ(constValue(d1.at("b")), 0);
  EXPECT_EQ(d1.count("c"), 0u);
  // n's default is read inside the instance, where W is.
  const operation* sum = any_cast<const operation*>(d1.at("n"));
  ASSERT_NE(sum, nullptr);
  EXPECT_EQ(sum->Operands()->at(0)->VpiName(), "w");
  EXPECT_EQ(findNamed<port>(u1->Ports(), "a")->High_conn(), nullptr);
  // u2: the component's default of a is the port's actual; n, which the
  // component lacks, has the entity's.
  const module_inst* u2 = findNamed<module_inst>(mtop->Modules(), "u2");
  ASSERT_NE(u2, nullptr);
  const auto d2 = defaults(u2);
  ASSERT_EQ(d2.size(), 1u);
  EXPECT_EQ(d2.count("n"), 1u);
  EXPECT_EQ(constValue(findNamed<port>(u2->Ports(), "a")->High_conn()), 0);
}

// The PSL operators that count cycles or occurrences are what IEEE 1850
// defines them as, written out over nexttime and the goto repetition, and
// `before` over conditions is an until.
TEST(VhdlUhdmBuilder, PslCountingOperators) {
  VhdlDesign d(std::vector<std::string_view>{pslArchitecture(R"(
  default clock is rising_edge(clk);
)",
                                                             R"(
  a1 : assert always (req -> next_a[1 to 2] (ack));
  a2 : assert always (req -> next_e![2 to 3] (ack));
  a3 : assert always (req -> next_event(busy)(ack));
  a4 : assert always (req -> next_event(busy)[3](ack));
  a5 : assert always (req -> next_event_a(busy)[1 to 2](ack));
  a6 : assert always (req -> next_event_e(busy)[2 to 3](ack));
  a7 : assert always (req -> (ack before busy));
  a8 : assert always (req -> (ack before!_ busy));
)")});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const auto as = pslAssertions(d.get()->TopModules()->at(0));
  ASSERT_EQ(as.size(), 8u);
  auto consequent = [&](const char* name) -> const any* {
    const operation* imp =
        pslOp(pslSpec(as.at(name))->VpiPropertyExpr(), vpiImplyOp);
    return imp ? imp->Operands()->at(1) : nullptr;
  };
  // nexttime[k] ack
  auto next = [&](const any* o, int64_t k, bool strong) {
    const operation* nx = pslOp(o, vpiNexttimeOp);
    return nx && nx->VpiOpStrong() == strong && nx->Operands()->size() == 2 &&
           constValue(nx->Operands()->at(0)) == k &&
           nx->Operands()->at(1)->VpiName() == "ack";
  };
  // busy[->k] |-> ack
  auto event = [&](const any* o, int64_t k) {
    const operation* imp = pslOp(o, vpiOverlapImplyOp);
    const operation* rep =
        imp ? pslOp(imp->Operands()->at(0), vpiGotoRepeatOp) : nullptr;
    return rep && rep->Operands()->at(0)->VpiName() == "busy" &&
           constValue(rep->Operands()->at(1)) == k &&
           imp->Operands()->at(1)->VpiName() == "ack";
  };
  const operation* op = pslOp(consequent("a1"), vpiLogAndOp);
  ASSERT_NE(op, nullptr);
  EXPECT_TRUE(next(op->Operands()->at(0), 1, false));
  EXPECT_TRUE(next(op->Operands()->at(1), 2, false));
  op = pslOp(consequent("a2"), vpiLogOrOp);
  ASSERT_NE(op, nullptr);
  EXPECT_TRUE(next(op->Operands()->at(0), 2, true));
  EXPECT_TRUE(next(op->Operands()->at(1), 3, true));
  EXPECT_TRUE(event(consequent("a3"), 1));
  EXPECT_TRUE(event(consequent("a4"), 3));
  op = pslOp(consequent("a5"), vpiLogAndOp);
  ASSERT_NE(op, nullptr);
  EXPECT_TRUE(event(op->Operands()->at(0), 1));
  EXPECT_TRUE(event(op->Operands()->at(1), 2));
  op = pslOp(consequent("a6"), vpiLogOrOp);
  ASSERT_NE(op, nullptr);
  EXPECT_TRUE(event(op->Operands()->at(0), 2));
  EXPECT_TRUE(event(op->Operands()->at(1), 3));
  // ack before busy: (not busy) until (ack and not busy)
  op = pslOp(consequent("a7"), vpiUntilOp);
  ASSERT_NE(op, nullptr);
  EXPECT_FALSE(op->VpiOpStrong());
  const operation* nb = pslOp(op->Operands()->at(0), vpiNotOp);
  ASSERT_NE(nb, nullptr);
  EXPECT_EQ(nb->Operands()->at(0)->VpiName(), "busy");
  const operation* both = pslOp(op->Operands()->at(1), vpiLogAndOp);
  ASSERT_NE(both, nullptr);
  EXPECT_EQ(both->Operands()->at(0)->VpiName(), "ack");
  nb = pslOp(both->Operands()->at(1), vpiNotOp);
  ASSERT_NE(nb, nullptr);
  EXPECT_EQ(nb->Operands()->at(0)->VpiName(), "busy");
  // ack before!_ busy: (not busy) s_until ack
  op = pslOp(consequent("a8"), vpiUntilOp);
  ASSERT_NE(op, nullptr);
  EXPECT_TRUE(op->VpiOpStrong());
  EXPECT_NE(pslOp(op->Operands()->at(0), vpiNotOp), nullptr);
  EXPECT_EQ(op->Operands()->at(1)->VpiName(), "ack");
}

// A directive that does not say `always` is checked once, from the first
// cycle: a concurrent assertion in an initial procedure, which makes one
// attempt.  `restrict` is the restrict directive.
TEST(VhdlUhdmBuilder, PslCheckedOnce) {
  VhdlDesign d(std::vector<std::string_view>{pslArchitecture(R"(
  default clock is rising_edge(clk);
)",
                                                             R"(
  r1 : restrict {rst; not rst[+]};
  m1 : assume {req; ack};
  a1 : assert (always req) abort rst;
  r2 : restrict always (req or ack);
)")});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  // The one that says always is the module's own.
  const auto as = pslAssertions(top);
  ASSERT_EQ(as.size(), 1u);
  EXPECT_EQ(as.at("r2")->UhdmType(), uhdmrestrict);
  ASSERT_NE(pslSpec(as.at("r2")), nullptr);
  EXPECT_EQ(pslOp(pslSpec(as.at("r2"))->VpiPropertyExpr(), vpiAlwaysOp),
            nullptr);
  std::map<std::string, const concurrent_assertions*> once;
  ASSERT_NE(top->Process(), nullptr);
  for (const process_stmt* p : *top->Process()) {
    const initial* in = any_cast<const initial*>(p);
    ASSERT_NE(in, nullptr);
    const auto* ca = any_cast<const concurrent_assertions*>(in->Stmt());
    ASSERT_NE(ca, nullptr);
    once.emplace(ca->VpiName(), ca);
  }
  ASSERT_EQ(once.size(), 3u);
  EXPECT_EQ(once.at("r1")->UhdmType(), uhdmrestrict);
  EXPECT_EQ(once.at("m1")->UhdmType(), uhdmassume);
  EXPECT_EQ(once.at("a1")->UhdmType(), uhdmassert_stmt);
  const property_spec* ps = pslSpec(once.at("r1"));
  ASSERT_NE(ps, nullptr);
  EXPECT_NE(pslOp(ps->VpiClockingEvent(), vpiPosedgeOp), nullptr);
  EXPECT_NE(pslOp(ps->VpiPropertyExpr(), vpiCycleDelayOp), nullptr);
  // The always is part of the property checked once.
  const operation* acc =
      pslOp(pslSpec(once.at("a1"))->VpiPropertyExpr(), vpiAcceptOnOp);
  ASSERT_NE(acc, nullptr);
  EXPECT_NE(pslOp(acc->Operands()->at(1), vpiAlwaysOp), nullptr);
}

// c'event and c = '1' is the rising edge written out, c'event and c = '0'
// the falling one, and c'event alone any change of c.
TEST(VhdlUhdmBuilder, PslEventClock) {
  VhdlDesign d(std::vector<std::string_view>{pslArchitecture("", R"(
  a1 : assert always req @ (clk'event and clk = '1');
  a2 : assert always req @ (clk = '0' and clk'event);
  a3 : assert always req @ clk'event;
)")});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const auto as = pslAssertions(d.get()->TopModules()->at(0));
  ASSERT_EQ(as.size(), 3u);
  const operation* ck =
      pslOp(pslSpec(as.at("a1"))->VpiClockingEvent(), vpiPosedgeOp);
  ASSERT_NE(ck, nullptr);
  EXPECT_EQ(ck->Operands()->at(0)->VpiName(), "clk");
  ck = pslOp(pslSpec(as.at("a2"))->VpiClockingEvent(), vpiNegedgeOp);
  ASSERT_NE(ck, nullptr);
  EXPECT_EQ(ck->Operands()->at(0)->VpiName(), "clk");
  const any* ev = pslSpec(as.at("a3"))->VpiClockingEvent();
  ASSERT_NE(ev, nullptr);
  EXPECT_EQ(ev->UhdmType(), uhdmref_obj);
  EXPECT_EQ(ev->VpiName(), "clk");
}

// `inherit u;` makes the items of the unit u items of the inheriting one:
// a unit bound to nothing is built with the units that inherit it, once.
TEST(VhdlUhdmBuilder, PslVunitInherit) {
  const std::string design = pslArchitecture("", "");
  VhdlDesign d(std::vector<std::string_view>{design, R"(
vunit base {
  default clock is rising_edge(clk);
  sequence s_req is {req; req};
}
vunit v (e(a)) {
  inherit base;
  inherit base;
  c1 : cover s_req;
  a1 : assert always (req -> next ack);
}
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* top = d.get()->TopModules()->at(0);
  const auto as = pslAssertions(top);
  ASSERT_EQ(as.size(), 2u);
  EXPECT_EQ(as.count("a1"), 1u);
  EXPECT_EQ(as.count("c1"), 1u);
  ASSERT_NE(top->Sequence_decls(), nullptr);
  EXPECT_EQ(top->Sequence_decls()->size(), 1u);
}

// << constant @lib.pkg.c : t >> names the object c of a package: where the
// package is known it is that object, a declaration of its body included.
TEST(VhdlUhdmBuilder, ExternalNameOfPackageObject) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package pk is
  constant width : natural := 5;
  signal level : natural;
end package;
entity top is
  port (y, z : out natural);
end entity;
architecture rtl of top is
  alias sh is << signal @work.pk.level : natural >>;
begin
  y <= << constant @work.pk.width : natural >> + 1;
  z <= sh;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Cont_assigns(), nullptr);
  ASSERT_EQ(top->Cont_assigns()->size(), 2u);
  for (const cont_assign* ca : *top->Cont_assigns()) {
    const any* rhs = ca->Rhs();
    if (ca->Lhs()->VpiName() == "y") {
      const operation* sum = any_cast<const operation*>(rhs);
      ASSERT_NE(sum, nullptr);
      rhs = sum->Operands()->at(0);
    }
    // A reference to the package's object, not a path to resolve.
    const ref_obj* r = any_cast<const ref_obj*>(rhs);
    ASSERT_NE(r, nullptr) << ca->Lhs()->VpiName();
    EXPECT_EQ(r->VpiName(), ca->Lhs()->VpiName() == "y" ? "width" : "level");
    EXPECT_NE(r->Actual_group(), nullptr);
  }
}

TEST(VhdlUhdmBuilder, ExternalNameInPackageSubprogram) {
  // An absolute pathname in a procedure of a package is the path from the
  // root, whoever calls the procedure.
  // The external names under the packages of `d`.
  auto externalNames = [](const VhdlDesign& d) {
    class Paths : public UhdmListener {
     public:
      std::vector<const hier_path*> take() { return std::move(m_ext); }
      void enterHier_path(const hier_path* h) override {
        if (h->VpiExternalName()) m_ext.push_back(h);
      }

     private:
      std::vector<const hier_path*> m_ext;
    } paths;
    if (d.get()->AllPackages())
      for (const package* pk : *d.get()->AllPackages()) paths.listenAny(pk);
    return paths.take();
  };
  constexpr std::string_view kTop = R"(
use work.p.all;
entity top is end entity;
architecture a of top is
  signal s : bit;
begin
  process begin q; wait; end process;
end architecture;
)";
  VhdlDesign abs(std::vector<std::string_view>{R"(
package p is procedure q; end package;
package body p is
  procedure q is
    alias d is << signal .top.s : bit >>;
  begin
    assert d = '0';
  end procedure;
end package body;
)",
                                               kTop});
  ASSERT_NE(abs.get(), nullptr);
  EXPECT_EQ(abs.errors(), 0u);
  const std::vector<const hier_path*> ext = externalNames(abs);
  ASSERT_FALSE(ext.empty());
  EXPECT_EQ(ext.front()->VpiName(), ".top.s");

  // A relative one starts at the innermost concurrent region around the
  // name (LRM 8.7), which a library package does not have: an error, as
  // GHDL reports it, and no path.
  VhdlDesign rel(std::vector<std::string_view>{R"(
package p is procedure q; end package;
package body p is
  procedure q is
    alias d is << signal top.s : bit >>;
  begin
    assert d = '0';
  end procedure;
end package body;
)",
                                               kTop});
  ASSERT_NE(rel.get(), nullptr);
  EXPECT_EQ(rel.errors(), 1u);
  EXPECT_TRUE(externalNames(rel).empty());

  // A package of an architecture has one, but is built once for all the
  // instances of the architecture: reported, not bound to one of them.
  VhdlDesign nested(std::vector<std::string_view>{R"(
entity sub is end entity;
architecture a of sub is
  signal s : bit;
begin
end architecture;
entity top is end entity;
architecture a of top is
  package lp is procedure q; end package;
  package body lp is
    procedure q is
      alias d is << signal u.s : bit >>;
    begin
      assert d = '0';
    end procedure;
  end package body;
begin
  u : entity work.sub;
  process begin lp.q; wait; end process;
end architecture;
)"});
  ASSERT_NE(nested.get(), nullptr);
  EXPECT_EQ(nested.errors(), 1u);
}

// `parameter`, reserved since VHDL-2008, is a word of the language only
// between a subprogram's designator and its formals: earlier text names
// things with it.
TEST(VhdlUhdmBuilder, ParameterIsAnIdentifier) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
  generic (parameter : natural := 3);
  port (a : in bit_vector(parameter downto 0); y : out natural);
end entity;
architecture rtl of top is
  function twice parameter (parameter : natural) return natural is
  begin
    return 2 * parameter;
  end function;
begin
  y <= twice(parameter) + a'length;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Parameters(), nullptr);
  EXPECT_EQ(top->Parameters()->at(0)->VpiName(), "parameter");
  ASSERT_NE(top->Task_funcs(), nullptr);
  const function* f = any_cast<const function*>(top->Task_funcs()->at(0));
  ASSERT_NE(f, nullptr);
  ASSERT_NE(f->Io_decls(), nullptr);
  EXPECT_EQ(f->Io_decls()->at(0)->VpiName(), "parameter");
}

// A signal of kind bus whose subtype has a resolution function of the
// design's own: its value is that function applied to the values of the
// connected drivers, a guarded assignment being disconnected while its guard
// is false.  Each assignment drives a net of its own, and one process
// resolves them, for every set of connected drivers -- the empty one
// included, which is what a bus is when nothing drives it (LRM 4.6).

// port (variable v : inout t), VHDL-2019: the port of a protected type is
// a variable of the entity, and the shared variable of the instance its
// actual.
TEST(VhdlUhdmBuilder, GuardedAssignmentToResolvedBus) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
  port (g0, g1 : in boolean; c, d : in bit; sel : in bit; y : out bit);
end entity;
architecture rtl of top is
  function wired_or (v : bit_vector) return bit is
  begin
    for i in v'range loop
      if v(i) = '1' then
        return '1';
      end if;
    end loop;
    return '0';
  end function;
  subtype rbit is wired_or bit;
  signal a : rbit bus;
  disconnect a : rbit after 1 ns;
begin
  b0 : block (g0) is
  begin
    a <= guarded c;
  end block;
  b1 : block (g1) is
  begin
    with sel select a <= guarded d when '1', not d when others;
  end block;
  y <= a;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  // The drivers: a net in each block, assigned under the block's guard.
  for (const char* blk : {"b0", "b1"}) {
    const gen_scope_array* ga =
        findNamed<gen_scope_array>(top->Gen_scope_arrays(), blk);
    ASSERT_NE(ga, nullptr);
    const gen_scope* gs = ga->Gen_scopes()->at(0);
    const std::string driver =
        StrCat("a__driver", std::string_view(blk).substr(1));
    EXPECT_NE(findNamed<net>(gs->Nets(), driver), nullptr) << driver;
    ASSERT_NE(gs->Process(), nullptr);
    ASSERT_EQ(gs->Process()->size(), 1u);
    const always* al = any_cast<const always*>(gs->Process()->at(0));
    ASSERT_NE(al, nullptr);
    const if_stmt* is = any_cast<const if_stmt*>(al->Stmt());
    ASSERT_NE(is, nullptr) << blk;  // no else: nothing is driven on `a`
    EXPECT_EQ(is->VpiCondition()->VpiName(), "guard");
  }
  // The resolution: wired_or((d0, d1)), wired_or((d1)), wired_or((d0)),
  // wired_or(()).
  ASSERT_NE(top->Process(), nullptr);
  ASSERT_EQ(top->Process()->size(), 1u);
  const always* al = any_cast<const always*>(top->Process()->at(0));
  ASSERT_NE(al, nullptr);
  std::vector<std::string> sets;
  const any* st = al->Stmt();
  while (st != nullptr) {
    const if_else* ie = any_cast<const if_else*>(st);
    const assignment* as = any_cast<const assignment*>(ie ? ie->VpiStmt() : st);
    ASSERT_NE(as, nullptr);
    EXPECT_EQ(as->Lhs()->VpiName(), "a");
    const func_call* fc = any_cast<const func_call*>(as->Rhs());
    ASSERT_NE(fc, nullptr);
    EXPECT_EQ(fc->VpiName(), "wired_or");
    ASSERT_NE(fc->Function(), nullptr);
    EXPECT_EQ(fc->Function()->VpiName(), "wired_or");
    ASSERT_NE(fc->Tf_call_args(), nullptr);
    ASSERT_EQ(fc->Tf_call_args()->size(), 1u);
    const operation* op = any_cast<const operation*>(fc->Tf_call_args()->at(0));
    ASSERT_NE(op, nullptr);
    EXPECT_EQ(op->VpiOpType(), vpiAssignmentPatternOp);
    std::string set;
    if (op->Operands())
      for (const any* o : *op->Operands())
        set += StrCat(set.empty() ? "" : ",", o->VpiName());
    // The guards the set is chosen under.
    std::string guards;
    if (ie) {
      const any* c = ie->VpiCondition();
      if (const operation* both = any_cast<const operation*>(c)) {
        EXPECT_EQ(both->VpiOpType(), vpiLogAndOp);
        guards = "2";
      } else {
        const ref_obj* g = any_cast<const ref_obj*>(c);
        ASSERT_NE(g, nullptr);
        guards = g->VpiFullName().find(".b0.") != std::string_view::npos ? "b0"
                                                                         : "b1";
      }
    }
    sets.push_back(StrCat(guards, ":", set));
    st = ie ? ie->VpiElseStmt() : nullptr;
  }
  const std::vector<std::string> expected{
      "2:a__driver0,a__driver1", "b1:a__driver1", "b0:a__driver0", ":"};
  EXPECT_EQ(sets, expected);

  // A driver that is no guarded assignment (a port of mode out the bus is
  // associated with) is one the resolution would miss: reported.
  VhdlDesign other(std::vector<std::string_view>{R"(
entity src is
  port (o : out bit);
end entity;
architecture rtl of src is
begin
  o <= '1';
end architecture;
entity top is
  port (en : in boolean; c : in bit);
end entity;
architecture rtl of top is
  function wired_or (v : bit_vector) return bit is
  begin
    return '0';
  end function;
  signal a : wired_or bit bus;
begin
  b : block (en) is
  begin
    a <= guarded c;
  end block;
  u : entity work.src port map (o => a);
end architecture;
)"});
  EXPECT_EQ(other.errors(), 1u);
}

// A port of kind bus is a guarded signal: a disconnection specification
// may name it, and a guarded assignment to one of std_logic drives 'Z'
// while its guard is false.
TEST(VhdlUhdmBuilder, PortOfKindBus) {
  VhdlDesign d(std::vector<std::string_view>{R"(
library ieee;
use ieee.std_logic_1164.all;
entity top is
  port (en : in boolean; c : in std_logic; signal a : out std_logic bus);
  disconnect a : std_logic after 2 ns;
end entity;
architecture rtl of top is
begin
  b : block (en) is
  begin
    a <= guarded c;
  end block;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* top = d.get()->TopModules()->at(0);
  const net* a = findNamed<net>(top->Nets(), "a");
  ASSERT_NE(a, nullptr);
  EXPECT_EQ(a->VhpiSigKindP(), vhpiBus);
  const gen_scope* gs = findNamed<gen_scope_array>(top->Gen_scope_arrays(), "b")
                            ->Gen_scopes()
                            ->at(0);
  ASSERT_NE(gs->Process(), nullptr);
  const always* al = any_cast<const always*>(gs->Process()->at(0));
  ASSERT_NE(al, nullptr);
  const if_else* ie = any_cast<const if_else*>(al->Stmt());
  ASSERT_NE(ie, nullptr);
  const assignment* off = any_cast<const assignment*>(ie->VpiElseStmt());
  ASSERT_NE(off, nullptr);
  const constant* z = any_cast<const constant*>(off->Rhs());
  ASSERT_NE(z, nullptr);
  EXPECT_EQ(z->VpiValue(), "BIN:z");
}

// The pieces of a block's port of a mode view whose elements go both ways
// (LRM 6.5.7.1): each element of a piece is connected in the direction the
// view gives it, a nested view element by element.  An unconstrained array
// of such records has the indices of its pieces.
TEST(VhdlUhdmBuilder, ModeViewPiecesOfBlockPort) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
end entity;
architecture rtl of top is
  type bus_t is record
    valid : bit;
    ack   : bit;
  end record;
  view bus_master of bus_t is
    valid : out;
    ack   : in;
  end view;
  alias bus_slave is bus_master'converse;
  type double_t is record
    slave, master : bus_t;
  end record;
  view double_master of double_t is
    slave  : view bus_slave;
    master : view bus_master;
  end view;
  type bus_array is array (natural range <>) of bus_t;
  signal bs, bm, s : bus_t;
begin
  b : block is
    port (double : view double_master);
    port map (double.slave => bs, double.master => bm);
  begin
    double.slave.ack <= double.slave.valid;
    double.master.valid <= double.master.ack;
  end block;
  c : block is
    port (p : view (bus_master) of bus_array);
    port map (p(3) => s);
  begin
    p(3).valid <= p(3).ack;
  end block;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* top = d.get()->TopModules()->at(0);
  auto conns = [&](const char* blk) {
    std::set<std::string> out;
    const gen_scope_array* ga =
        findNamed<gen_scope_array>(top->Gen_scope_arrays(), blk);
    if (ga == nullptr || ga->Gen_scopes()->at(0)->Cont_assigns() == nullptr)
      return out;
    for (const cont_assign* ca : *ga->Gen_scopes()->at(0)->Cont_assigns())
      if (ca->VpiLineNo() != 0 && ca->Lhs() && ca->Rhs())
        out.insert(StrCat(ca->Lhs()->VpiName(), "<=", ca->Rhs()->VpiName()));
    return out;
  };
  const std::set<std::string> b = conns("b");
  // The slave side: valid comes in, ack goes out; the master side the
  // other way.
  EXPECT_EQ(b.count("double.slave.valid<=bs.valid"), 1u);
  EXPECT_EQ(b.count("bs.ack<=double.slave.ack"), 1u);
  EXPECT_EQ(b.count("bm.valid<=double.master.valid"), 1u);
  EXPECT_EQ(b.count("double.master.ack<=bm.ack"), 1u);
  const std::set<std::string> c = conns("c");
  EXPECT_EQ(c.count("s.valid<=p.valid"), 1u);
  EXPECT_EQ(c.count("p.ack<=s.ack"), 1u);
  // p is bus_array(3 to 3).
  const gen_scope* gs = findNamed<gen_scope_array>(top->Gen_scope_arrays(), "c")
                            ->Gen_scopes()
                            ->at(0);
  ASSERT_NE(gs->Array_nets(), nullptr);
  const array_net* p = findNamed<array_net>(gs->Array_nets(), "p");
  ASSERT_NE(p, nullptr);
  ASSERT_NE(p->Ranges(), nullptr);
  ASSERT_EQ(p->Ranges()->size(), 1u);
  EXPECT_EQ(p->Ranges()->at(0)->Left_expr()->VpiValue(), "UINT:3");
  EXPECT_EQ(p->Ranges()->at(0)->Right_expr()->VpiValue(), "UINT:3");
}

// The pieces of an instance's port of a mode view: an element the view
// makes an output may be left out, and is left open as an output port is;
// an element that is an input may not.
TEST(VhdlUhdmBuilder, ModeViewPiecesOfInstancePort) {
  constexpr std::string_view kUnits = R"(
package pk is
  type inner_t is record
    a, b : natural;
  end record;
  type outer_t is record
    x     : natural;
    y     : bit_vector(3 downto 0);
    inner : inner_t;
  end record;
  view inner_view of inner_t is
    a : in;
    b : out;
  end view;
  view outer_view of outer_t is
    x     : in;
    y     : out;
    inner : view inner_view;
  end view;
end package;
use work.pk.all;
entity sub is
  port (p : view outer_view);
end entity;
architecture rtl of sub is
begin
  p.inner.b <= p.inner.a + p.x;
  p.y <= "1010";
end architecture;
)";
  VhdlDesign::Options options;
  options.args.push_back("-elabuhdm");
  VhdlDesign d({{"top.vhd", StrCat(kUnits, R"(
use work.pk.all;
entity top is
end entity;
architecture rtl of top is
  signal x : natural;
  signal inner : inner_t;
begin
  u : entity work.sub port map (p.x => x, p.inner => inner);
end architecture;
)")}},
               {}, options);
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Modules(), nullptr);
  const port* p = top->Modules()->at(0)->Ports()->at(0);
  const operation* cat = any_cast<const operation*>(p->High_conn());
  ASSERT_NE(cat, nullptr);
  EXPECT_EQ(cat->VpiOpType(), vpiConcatOp);
  ASSERT_EQ(cat->Operands()->size(), 3u);
  EXPECT_EQ(cat->Operands()->at(0)->VpiName(), "x");
  // y, which no piece names: a net of its own, of y's type.
  EXPECT_EQ(cat->Operands()->at(1)->VpiName(), "u__p__open0");
  const net* open = findNamed<net>(top->Nets(), "u__p__open0");
  ASSERT_NE(open, nullptr);
  EXPECT_EQ(cat->Operands()->at(2)->VpiName(), "inner");

  VhdlDesign bad({{"top.vhd", StrCat(kUnits, R"(
use work.pk.all;
entity top is
end entity;
architecture rtl of top is
  signal y : bit_vector(3 downto 0);
  signal inner : inner_t;
begin
  u : entity work.sub port map (p.y => y, p.inner => inner);
end architecture;
)")}},
                 {}, options);
  EXPECT_EQ(bad.errors(), 1u);  // p.x, an input, is not associated
}

// The pieces of a port that is an array of several dimensions name one
// element each, by an index for every dimension: together they are the
// nested pattern an aggregate of the array is.  A missing element is a gap.
TEST(VhdlUhdmBuilder, MatrixPieceAssociation) {
  constexpr std::string_view kSub = R"(
package pk is
  type mat is array (natural range <>, natural range <>) of bit;
end package;
use work.pk.all;
entity sub is
  port (m : in mat(1 downto 0, 0 to 1); y : out bit);
end entity;
architecture rtl of sub is
begin
  y <= m(0, 0) xor m(1, 1);
end architecture;
use work.pk.all;
entity top is
  port (a, b, c, d : in bit; y : out bit);
end entity;
architecture rtl of top is
begin
)";
  VhdlDesign::Options options;
  options.args.push_back("-elabuhdm");
  VhdlDesign d({{"top.vhd", StrCat(kSub, R"(
  u : entity work.sub
    port map (m(0, 0) => a, m(0, 1) => b, m(1, 0) => c, m(1, 1) => d, y => y);
end architecture;
)")}},
               {}, options);
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Modules(), nullptr);
  const port* m = nullptr;
  for (const port* pt : *top->Modules()->at(0)->Ports())
    if (pt->VpiName() == "m") m = pt;
  ASSERT_NE(m, nullptr);
  // ((c, d), (a, b)): rows 1 downto 0, columns 0 to 1.
  const operation* rows = any_cast<const operation*>(m->High_conn());
  ASSERT_NE(rows, nullptr);
  EXPECT_EQ(rows->VpiOpType(), vpiAssignmentPatternOp);
  ASSERT_EQ(rows->Operands()->size(), 2u);
  std::string names;
  for (const any* r : *rows->Operands()) {
    const operation* row = any_cast<const operation*>(r);
    ASSERT_NE(row, nullptr);
    EXPECT_EQ(row->VpiOpType(), vpiAssignmentPatternOp);
    ASSERT_EQ(row->Operands()->size(), 2u);
    for (const any* x : *row->Operands()) names += x->VpiName();
  }
  EXPECT_EQ(names, "cdab");

  VhdlDesign gap({{"top.vhd", StrCat(kSub, R"(
  u : entity work.sub
    port map (m(0, 0) => a, m(0, 1) => b, m(1, 1) => d, y => y);
end architecture;
)")}},
                 {}, options);
  EXPECT_EQ(gap.errors(), 1u);
}

// c'delayed(0 ns)'event is the change of c one delta cycle later: as a
// clock, the event of c.  A delay that is not zero samples at another time.
TEST(VhdlUhdmBuilder, PslDelayedEventClock) {
  VhdlDesign d(std::vector<std::string_view>{pslArchitecture("", R"(
  a1 : assert always req @ clk'delayed(0 ns)'event;
  a2 : assert always req @ clk'delayed'event;
)")});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const auto as = pslAssertions(d.get()->TopModules()->at(0));
  ASSERT_EQ(as.size(), 2u);
  for (const char* label : {"a1", "a2"}) {
    const any* ev = pslSpec(as.at(label))->VpiClockingEvent();
    ASSERT_NE(ev, nullptr);
    EXPECT_EQ(ev->UhdmType(), uhdmref_obj);
    EXPECT_EQ(ev->VpiName(), "clk");
  }
  VhdlDesign bad(std::vector<std::string_view>{pslArchitecture("", R"(
  a1 : assert always req @ clk'delayed(2 ns)'event;
)")});
  EXPECT_EQ(bad.errors(), 1u);
}

// A subprogram only a package body declares is the body's own (LRM 4.8):
// `use p.all` does not see it, built from source or restored from a
// precompiled library, where the database marks it local (#4443).
TEST(VhdlUhdmBuilder, BodyOnlySubprogramIsPrivate) {
  constexpr std::string_view kPackage = R"(
package helpers is
  function pass (x : bit) return bit;
end package;
package body helpers is
  function hidden (x : bit) return bit;
  function twice (x : bit) return bit is
  begin
    return x;
  end function;
  function hidden (x : bit) return bit is
  begin
    return not x;
  end function;
  function pass (x : bit) return bit is
  begin
    return hidden(twice(x));
  end function;
end package body;
)";
  auto top = [](std::string_view library) {
    return StrCat("use ", library, R"(.helpers.all;
entity top is
  port (a : in bit; y, z, w : out bit);
end entity;
architecture rtl of top is
begin
  y <= pass(a);
  z <= hidden(a);
  w <= twice(a);
end architecture;
)");
  };
  // The functions the three calls of top are bound to, by name.
  auto bound = [](const VhdlDesign& d) {
    std::map<std::string, bool> out;
    const module_inst* m =
        findNamed<module_inst>(d.get()->AllModules(), "work@top");
    if (m && m->Cont_assigns())
      for (const cont_assign* ca : *m->Cont_assigns())
        if (const func_call* fc = any_cast<const func_call*>(ca->Rhs()))
          out[std::string(fc->VpiName())] = fc->Function() != nullptr;
    return out;
  };
  const std::map<std::string, bool> expected{
      {"pass", true}, {"hidden", false}, {"twice", false}};
  {
    VhdlDesign d({{"helpers.vhd", kPackage}, {"top.vhd", top("work")}});
    ASSERT_NE(d.get(), nullptr);
    EXPECT_EQ(bound(d), expected);
    const package* p = findNamed<package>(d.get()->AllPackages(), "helpers");
    ASSERT_NE(p, nullptr);
    ASSERT_NE(p->Task_funcs(), nullptr);
    for (const task_func* tf : *p->Task_funcs())
      EXPECT_EQ(tf->VpiVisibility() == vpiLocalVis, tf->VpiName() != "pass")
          << tf->VpiName();
  }
  VhdlDesign lib({{"ieee/helpers.vhd", kPackage}},
                 "library ieee ieee/*.vhd;\n");
  ASSERT_NE(lib.get(), nullptr);
  ASSERT_TRUE(fs::exists(lib.uhdm()));
  VhdlDesign::Options options;
  options.precompiledLibrary = "ieee";
  options.precompiledUhdm = lib.uhdm();
  VhdlDesign d({{"top.vhd", top("ieee")}}, {}, options);
  ASSERT_NE(d.get(), nullptr);
  ASSERT_NE(findNamed<package>(d.get()->AllPackages(), "helpers"), nullptr);
  EXPECT_EQ(bound(d), expected);
}

// The static evaluator interprets the functions that size a design: loops
// with exit and next, case, recursion, default and named parameters, over
// vectors with their bounds, arrays of one and two dimensions, records,
// enumeration values and strings.
TEST(VhdlUhdmBuilder, VariablePortOfProtectedType) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package pack is
  type counter_t is protected
    procedure bump;
  end protected;
end package;
package body pack is
  type counter_t is protected body
    variable n : natural := 0;
    procedure bump is
    begin
      n := n + 1;
    end procedure;
  end protected body;
end package body;
use work.pack.all;
entity sub is
  port (variable sv : inout counter_t);
end entity;
architecture rtl of sub is
begin
  process is
  begin
    sv.bump;
    wait;
  end process;
end architecture;
use work.pack.all;
entity top is
end entity;
architecture rtl of top is
  shared variable c : counter_t;
begin
  u : entity work.sub port map (sv => c);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Modules(), nullptr);
  const module_inst* u = top->Modules()->at(0);
  ASSERT_NE(u->Variables(), nullptr);
  const class_var* sv = any_cast<const class_var*>(u->Variables()->at(0));
  ASSERT_NE(sv, nullptr);
  EXPECT_EQ(sv->VpiName(), "sv");
  EXPECT_EQ(u->Nets(), nullptr);
  ASSERT_NE(u->Ports(), nullptr);
  const port* pt = u->Ports()->at(0);
  EXPECT_EQ(pt->VpiDirection(), vpiInout);
  const ref_obj* low = any_cast<const ref_obj*>(pt->Low_conn());
  ASSERT_NE(low, nullptr);
  EXPECT_EQ(low->Actual_group(), sv);
  ASSERT_NE(pt->High_conn(), nullptr);
  EXPECT_EQ(pt->High_conn()->VpiName(), "c");

  // Only a protected type has variable ports: any other is reported.
  VhdlDesign bad(std::vector<std::string_view>{R"(
entity top is
  port (variable a : boolean);
end entity;
architecture rtl of top is
begin
end architecture;
)"});
  ASSERT_NE(bad.get(), nullptr);
  EXPECT_GT(bad.errors(), 0u);
}

// p : type is private, VHDL-2019 (LCS-2016-016): the port declares a
// generic type without a name, whose actual is the subtype of the object
// the instance associates with the port.
TEST(VhdlUhdmBuilder, AnonymousTypePort) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity sub is
  generic (g : type is private);
  port (a : type is private; b : type is <>);
end entity;
architecture rtl of sub is
begin
end architecture;
entity top is
end entity;
architecture rtl of top is
  signal x : bit_vector(3 downto 0);
  signal n : natural range 0 to 7;
begin
  u : entity work.sub port map (a => x, b => n);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Modules(), nullptr);
  const module_inst* u = top->Modules()->at(0);
  ASSERT_NE(u->Ports(), nullptr);
  ASSERT_EQ(u->Ports()->size(), 2u);
  const port* a = u->Ports()->at(0);
  ASSERT_NE(a->Typespec(), nullptr);
  const bit_typespec* at =
      any_cast<const bit_typespec*>(a->Typespec()->Actual_typespec());
  ASSERT_NE(at, nullptr);
  ASSERT_NE(at->Ranges(), nullptr);
  EXPECT_EQ(constValue(at->Ranges()->at(0)->Left_expr()), 3);
  // An integer of a range is the vector covering it, as a port of that
  // subtype is.
  const port* b = u->Ports()->at(1);
  ASSERT_NE(b->Typespec(), nullptr);
  const logic_typespec* bt =
      any_cast<const logic_typespec*>(b->Typespec()->Actual_typespec());
  ASSERT_NE(bt, nullptr);
  ASSERT_NE(bt->Ranges(), nullptr);
  EXPECT_EQ(constValue(bt->Ranges()->at(0)->Left_expr()), 2);
}

// when t(x) =>: a choice the grammar reads as a subtype with an index
// constraint is a conversion, a discrete subtype having none.
TEST(VhdlUhdmBuilder, ConversionAsCaseChoice) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
  port (sel : in integer range 0 to 3; y : out bit);
end entity;
architecture rtl of top is
  type small is range 0 to 3;
  constant zero : small := 0;
begin
  process (sel)
  begin
    case sel is
      when integer(zero) => y <= '0';
      when integer(zero + 1) => y <= '1';
      when others => y <= '0';
    end case;
  end process;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Process(), nullptr);
  const any* st = top->Process()->at(0)->Stmt();
  while (st && any_cast<const case_stmt*>(st) == nullptr) {
    if (const event_control* ec = any_cast<const event_control*>(st)) {
      st = ec->Stmt();
    } else if (const begin* b = any_cast<const begin*>(st)) {
      ASSERT_NE(b->Stmts(), nullptr);
      st = b->Stmts()->at(0);
    } else {
      st = nullptr;
    }
  }
  const case_stmt* cs = any_cast<const case_stmt*>(st);
  ASSERT_NE(cs, nullptr);
  ASSERT_NE(cs->Case_items(), nullptr);
  ASSERT_EQ(cs->Case_items()->size(), 3u);
  for (size_t i = 0; i < 2; i++) {
    const case_item* ci = cs->Case_items()->at(i);
    ASSERT_NE(ci->VpiExprs(), nullptr);
    ASSERT_EQ(ci->VpiExprs()->size(), 1u);
    // A value, not the range of a type.
    EXPECT_EQ(
        any_cast<const operation*>(ci->VpiExprs()->at(0)) == nullptr ||
            any_cast<const operation*>(ci->VpiExprs()->at(0))->VpiOpType() !=
                vpiInsideOp,
        true);
  }
}

// f'range, f(x)'range: the range of what a call returns -- its subtype's
// when it has one, else the bounds of the call's own result, and for an
// access value those of what it designates.
TEST(VhdlUhdmBuilder, RangeOfFunctionCall) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
end entity;
architecture rtl of top is
  type range_t is array (integer range <>) of bit;
  type bv_acc is access bit_vector;
  subtype nibble is bit_vector(3 downto 0);
  function get_range (code : string) return range_t is
    constant r : range_t(1 to 10) := (others => '0');
  begin
    return r;
  end function;
  function f return bv_acc is
  begin
    return new bit_vector'("01");
  end function;
  function g return nibble is
  begin
    return "0000";
  end function;
  signal a : bit_vector(get_range("HELLO")'range);
  signal b : bit_vector(f'range);
  signal c : bit_vector(g'range);
begin
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  auto rangeOf = [&](std::string_view name) -> const range* {
    const net* n = findNamed<net>(top->Nets(), name);
    if (n == nullptr || n->Typespec() == nullptr) return nullptr;
    const bit_typespec* ts =
        any_cast<const bit_typespec*>(n->Typespec()->Actual_typespec());
    return (ts && ts->Ranges()) ? ts->Ranges()->at(0) : nullptr;
  };
  for (std::string_view name : {"a", "b"}) {
    const range* r = rangeOf(name);
    ASSERT_NE(r, nullptr) << name;
    const attribute_name* l = any_cast<const attribute_name*>(r->Left_expr());
    ASSERT_NE(l, nullptr) << name;
    EXPECT_EQ(l->VpiName(), "left");
    EXPECT_NE(any_cast<const func_call*>(l->Prefix()), nullptr) << name;
    const attribute_name* h = any_cast<const attribute_name*>(r->Right_expr());
    ASSERT_NE(h, nullptr) << name;
    EXPECT_EQ(h->VpiName(), "right");
  }
  const range* r = rangeOf("c");
  ASSERT_NE(r, nullptr);
  EXPECT_EQ(constValue(r->Left_expr()), 3);
  EXPECT_EQ(constValue(r->Right_expr()), 0);
}

// alias d is r.field; d'subtype, d'range: those of the element the alias
// names.
TEST(VhdlUhdmBuilder, SubtypeOfAliasOfElement) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  type bus_t is record
    address : bit_vector;
    data : bit_vector;
  end record;
end package;
use work.p.all;
entity top is
  port (axi : inout bus_t(address(7 downto 0), data(15 downto 0)));
end entity;
architecture rtl of top is
  alias axidata is axi.data;
  signal d1 : axidata'subtype;
  signal d2 : bit_vector(axidata'range);
begin
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  for (std::string_view name : {"d1", "d2"}) {
    const net* n = findNamed<net>(top->Nets(), name);
    ASSERT_NE(n, nullptr) << name;
    ASSERT_NE(n->Typespec(), nullptr) << name;
    const bit_typespec* ts =
        any_cast<const bit_typespec*>(n->Typespec()->Actual_typespec());
    ASSERT_NE(ts, nullptr) << name;
    ASSERT_NE(ts->Ranges(), nullptr) << name;
    EXPECT_EQ(constValue(ts->Ranges()->at(0)->Left_expr()), 15) << name;
    EXPECT_EQ(constValue(ts->Ranges()->at(0)->Right_expr()), 0) << name;
  }
}

// array (integer, natural) of t: an index that is a type mark of a
// predefined integer subtype is every value of it.
TEST(VhdlUhdmBuilder, IntegerSubtypeAsArrayIndex) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  type ar1 is array (integer, natural) of bit;
  type ar2 is array (positive) of bit;
end package;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->AllPackages(), nullptr);
  const package* p = d.get()->AllPackages()->at(0);
  const array_typespec* ar1 = findNamed<array_typespec>(p->Typespecs(), "ar1");
  ASSERT_NE(ar1, nullptr);
  ASSERT_NE(ar1->Ranges(), nullptr);
  ASSERT_EQ(ar1->Ranges()->size(), 2u);
  EXPECT_EQ(constValue(ar1->Ranges()->at(0)->Left_expr()), INT32_MIN);
  EXPECT_EQ(constValue(ar1->Ranges()->at(0)->Right_expr()), INT32_MAX);
  EXPECT_EQ(constValue(ar1->Ranges()->at(1)->Left_expr()), 0);
  const array_typespec* ar2 = findNamed<array_typespec>(p->Typespecs(), "ar2");
  ASSERT_NE(ar2, nullptr);
  ASSERT_NE(ar2->Ranges(), nullptr);
  EXPECT_EQ(constValue(ar2->Ranges()->at(0)->Left_expr()), 1);
}

// type t is range l to r: a floating type when its bounds are real, or
// the range is that of a floating type (real'range, real'base'range).
TEST(VhdlUhdmBuilder, FloatingTypeByItsBounds) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  type volt is range -5.0 to 5.0;
  type like_real is range real'base'range;
  type count is range 0 to 9;
  type like_nat is range natural'range;
end package;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->AllPackages(), nullptr);
  const package* p = d.get()->AllPackages()->at(0);
  EXPECT_NE(findNamed<typespec>(p->Typespecs(), "volt"), nullptr);
  for (const typespec* ts : *p->Typespecs()) {
    const bool real = ts->VpiName() == "volt" || ts->VpiName() == "like_real";
    EXPECT_EQ(any_cast<const real_typespec*>(ts) != nullptr, real)
        << ts->VpiName();
    EXPECT_EQ(any_cast<const int_typespec*>(ts) != nullptr, !real)
        << ts->VpiName();
  }
}

// v'index(n): a constrained array of several dimensions has the index
// subtypes of the type it is constrained from.
TEST(VhdlUhdmBuilder, IndexSubtypeOfConstrainedArray) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
end entity;
architecture rtl of top is
  type int_map is array (integer range <>, boolean range <>) of integer;
  signal v2 : int_map(1 to 3, false to true);
  signal c1 : v2'index(1);
  signal c2 : v2'index(2);
begin
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  const net* c1 = findNamed<net>(top->Nets(), "c1");
  ASSERT_NE(c1, nullptr);
  ASSERT_NE(c1->Typespec(), nullptr);
  EXPECT_NE(any_cast<const int_typespec*>(c1->Typespec()->Actual_typespec()),
            nullptr);
  const net* c2 = findNamed<net>(top->Nets(), "c2");
  ASSERT_NE(c2, nullptr);
  ASSERT_NE(c2->Typespec(), nullptr);
  EXPECT_EQ(c2->Typespec()->Actual_typespec()->VpiName(), "boolean");
}

// port (s : view v(field(7 downto 0))): the view's record, its elements
// constrained as written.
TEST(VhdlUhdmBuilder, ModeViewWithElementConstraint) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
end entity;
architecture rtl of top is
  type st_t is record
    data : bit_vector;
  end record;
  view st_source_v of st_t is
    data : out;
  end view;
  signal d : st_t(data(7 downto 0));
begin
  b1 : block
    port (s : view st_source_v(data(7 downto 0)));
    port map (s => d);
  begin
  end block;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Gen_scope_arrays(), nullptr);
  const gen_scope* b1 = top->Gen_scope_arrays()->at(0)->Gen_scopes()->at(0);
  const net* sn = findNamed<net>(b1->Nets(), "s");
  ASSERT_NE(sn, nullptr);
  ASSERT_NE(sn->Typespec(), nullptr);
  const struct_typespec* st =
      any_cast<const struct_typespec*>(sn->Typespec()->Actual_typespec());
  ASSERT_NE(st, nullptr);
  ASSERT_NE(st->Members(), nullptr);
  const bit_typespec* data = any_cast<const bit_typespec*>(
      st->Members()->at(0)->Typespec()->Actual_typespec());
  ASSERT_NE(data, nullptr);
  ASSERT_NE(data->Ranges(), nullptr);
  EXPECT_EQ(constValue(data->Ranges()->at(0)->Left_expr()), 7);
}

// for u : c use entity work.e generic map (g => n + n, h => n): a generic
// of the entity is an expression over the component's generics, at the
// values the instance gives them; one of those may be given to two formals.
// A configuration declaration's binding is reported in its own file.
TEST(VhdlUhdmBuilder, BindingGenericMapOverLocals) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity leaf is
  generic (g1 : integer := 0; g2 : integer := 0; g3 : integer := 0);
end entity;
architecture rtl of leaf is
begin
end architecture;
entity top is
end entity;
architecture rtl of top is
  component socket
    generic (n : integer := 2);
  end component;
  for u1 : socket use entity work.leaf(rtl)
    generic map (g1 => n + n, g2 => n, g3 => n);
  for u2 : socket use entity work.leaf(rtl)
    generic map (g1 => 3 * n + 1);
begin
  u1 : socket generic map (n => 5);
  u2 : socket;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Modules(), nullptr);
  ASSERT_EQ(top->Modules()->size(), 2u);
  auto generic = [](const module_inst* m, std::string_view name) -> int64_t {
    if (m->Param_assigns() == nullptr) return -1;
    for (const param_assign* pa : *m->Param_assigns())
      if (pa->Lhs() && pa->Lhs()->VpiName() == name)
        return constValue(pa->Rhs());
    return -1;
  };
  const module_inst* u1 = findNamed<module_inst>(top->Modules(), "u1");
  ASSERT_NE(u1, nullptr);
  EXPECT_EQ(u1->VpiDefName(), "work@leaf");
  EXPECT_EQ(generic(u1, "g1"), 10);
  EXPECT_EQ(generic(u1, "g2"), 5);
  EXPECT_EQ(generic(u1, "g3"), 5);
  const module_inst* u2 = findNamed<module_inst>(top->Modules(), "u2");
  ASSERT_NE(u2, nullptr);
  EXPECT_EQ(generic(u2, "g1"), 7);
}

// alias n : t(m'range) is v, m being an alias of a constant formal under
// bounds of its own: n has those bounds too, and an index of n is the
// element of v at the same position.
TEST(VhdlUhdmBuilder, AliasOverRangeOfConstantAlias) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  function f (max : bit_vector) return bit_vector;
end package;
package body p is
  function f (max : bit_vector) return bit_vector is
    alias norm_max : bit_vector(max'length downto 1) is max;
    variable result : bit_vector(max'range) := (others => '0');
    alias norm_result : bit_vector(norm_max'range) is result;
  begin
    norm_result(1) := norm_max(1);
    return result;
  end function;
end package body;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->AllPackages(), nullptr);
  const package* p = d.get()->AllPackages()->at(0);
  ASSERT_NE(p->Task_funcs(), nullptr);
  const function* f = any_cast<const function*>(p->Task_funcs()->at(0));
  ASSERT_NE(f, nullptr);
  const begin* body = any_cast<const begin*>(f->Stmt());
  ASSERT_NE(body, nullptr);
  ASSERT_NE(body->Stmts(), nullptr);
  const assignment* as = nullptr;
  for (const any* st : *body->Stmts())
    if (as == nullptr) as = any_cast<const assignment*>(st);
  ASSERT_NE(as, nullptr);
  // The variable the alias names, at an index computed from its bounds.
  const bit_select* lhs = any_cast<const bit_select*>(as->Lhs());
  ASSERT_NE(lhs, nullptr);
  EXPECT_EQ(lhs->VpiName(), "result");
  EXPECT_EQ(any_cast<const constant*>(lhs->VpiIndex()), nullptr);
}

// type t is protected generic (...) end protected;  type i is new t
// generic map (...);  VHDL-2019 (LCS-2016-034): each instance is a class of
// its own, the generics at its actuals, with the methods of the body --
// read before or after the instance is declared.
TEST(VhdlUhdmBuilder, GenericProtectedType) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  type acc_t is protected
    generic (type elem_t; step : integer := 1);
    procedure add (x : elem_t);
    impure function stride return integer;
  end protected;
  type early_t is new acc_t generic map (elem_t => integer, step => 2);
end package;
package body p is
  type acc_t is protected body
    variable last : elem_t;
    procedure add (x : elem_t) is
    begin
      last := x;
    end procedure;
    impure function stride return integer is
    begin
      return step;
    end function;
  end protected body;
  type late_t is new acc_t generic map (elem_t => bit);
end package body;
use work.p.all;
entity top is
end entity;
architecture rtl of top is
  shared variable v : early_t;
begin
  process is
  begin
    v.add(v.stride);
    wait;
  end process;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->AllPackages(), nullptr);
  const package* p = d.get()->AllPackages()->at(0);
  ASSERT_NE(p->Class_defns(), nullptr);
  // The generic type itself is no class.
  ASSERT_EQ(p->Class_defns()->size(), 2u);
  for (std::string_view name : {"early_t", "late_t"}) {
    const class_defn* cd = findNamed<class_defn>(p->Class_defns(), name);
    ASSERT_NE(cd, nullptr) << name;
    ASSERT_NE(cd->Parameters(), nullptr) << name;
    const type_parameter* tp =
        any_cast<const type_parameter*>(cd->Parameters()->at(0));
    ASSERT_NE(tp, nullptr) << name;
    ASSERT_NE(tp->Typespec(), nullptr) << name;
    EXPECT_EQ(tp->Typespec()->Actual_typespec()->VpiName(),
              name == "early_t" ? "integer" : "bit");
    ASSERT_NE(cd->Param_assigns(), nullptr) << name;
    EXPECT_EQ(constValue(cd->Param_assigns()->at(0)->Rhs()),
              name == "early_t" ? 2 : 1);
    // The methods of the body, and its state.
    ASSERT_NE(cd->Task_funcs(), nullptr) << name;
    EXPECT_EQ(cd->Task_funcs()->size(), 2u) << name;
    ASSERT_NE(cd->Variables(), nullptr) << name;
    EXPECT_EQ(cd->Variables()->at(0)->VpiName(), "last");
  }
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Variables(), nullptr);
  EXPECT_NE(any_cast<const class_var*>(top->Variables()->at(0)), nullptr);
}

// attribute a of x : class is v; (LRM 7.2) makes x'a a constant of the
// attribute's type with that value: read where x is visible -- in its
// region, through a use clause, by a selected name -- and selected like any
// constant.  `others` names the entities of the class that have none yet.
// Only an attribute that is read becomes a constant.
TEST(VhdlUhdmBuilder, UserDefinedAttributes) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  attribute width : integer;
  attribute unread : integer;
  constant c : bit := '0';
  attribute width of c : constant is 5;
  attribute unread of c : constant is 1;
end package;
use work.p.all;
entity top is
  port (clk : in bit);
  attribute depth : natural;
  attribute depth of clk : signal is 3;
end entity;
architecture rtl of top is
  type t_tuple is record
    a : natural;
    b : natural;
  end record;
  type t_vector is array (natural range <>) of t_tuple;
  attribute attr : t_vector;
  attribute attr of t_tuple : type is ((8, 32), (8, 20), (8, 36));
  signal s, u : bit;
  attribute width of s : signal is 4;
  attribute width of others : signal is 7;
  constant n1 : integer := c'width;
  constant n2 : integer := work.p.c'width;
  constant n3 : integer := clk'depth;
  constant n4 : integer := s'width + u'width;
  constant n5 : integer := t_tuple'attr'length;
begin
  g : for i in t_tuple'attr'range generate
    constant lb : natural := t_tuple'attr(i).b;
  begin
  end generate;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  EXPECT_EQ(paramValue(top, "n1"), 5);
  EXPECT_EQ(paramValue(top, "n2"), 5);
  EXPECT_EQ(paramValue(top, "n3"), 3);
  EXPECT_EQ(paramValue(top, "n4"), 11);
  EXPECT_EQ(paramValue(top, "n5"), 3);
  EXPECT_EQ(paramValue(top, "clk'depth"), 3);
  EXPECT_EQ(paramValue(top, "s'width"), 4);
  EXPECT_EQ(paramValue(top, "u'width"), 7);
  ASSERT_NE(top->Gen_scope_arrays(), nullptr);
  ASSERT_EQ(top->Gen_scope_arrays()->size(), 3u);
  const int64_t b[] = {32, 20, 36};
  for (size_t i = 0; i < 3; i++) {
    const gen_scope* gs = top->Gen_scope_arrays()->at(i)->Gen_scopes()->at(0);
    ASSERT_NE(gs->Param_assigns(), nullptr);
    const param_assign* lb = findNamedLhs(gs->Param_assigns(), "lb");
    ASSERT_NE(lb, nullptr);
    EXPECT_EQ(constValue(lb->Rhs()), b[i]);
  }
  ASSERT_NE(d.get()->AllPackages(), nullptr);
  const package* p = d.get()->AllPackages()->at(0);
  ASSERT_NE(p->Parameters(), nullptr);
  EXPECT_NE(findNamed<any>(p->Parameters(), "c'width"), nullptr);
  EXPECT_EQ(findNamed<any>(p->Parameters(), "c'unread"), nullptr);
}

// A slice of an attribute's value, the value being a call: pt'at(2 to 4).
// An attribute given to a subprogram by its signature is the one a name
// with that signature reads.
TEST(VhdlUhdmBuilder, UserAttributeSelectionsAndSignatures) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  type a1 is array (1 to 8) of boolean;
  attribute at1 : a1;
  attribute cost : integer;
  function fat1 (i : integer) return a1;
  function f (x : integer) return integer;
  function f (x : bit) return integer;
  attribute cost of f [integer return integer] : function is 2;
  attribute cost of f [bit return integer] : function is 9;
end package;
package body p is
  function fat1 (i : integer) return a1 is
    variable v : a1;
  begin
    return v;
  end function;
  function f (x : integer) return integer is
  begin
    return x;
  end function;
  function f (x : bit) return integer is
  begin
    return 0;
  end function;
end package body;
use work.p.all;
entity top is
  port (pt : in boolean);
  attribute at1 of pt : signal is fat1(8);
end entity;
architecture rtl of top is
  constant k : integer := f [bit return integer]'cost;
begin
  process
    variable v1 : a1;
  begin
    v1(2 to 4) := pt'at1(2 to 4);
    wait;
  end process;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  EXPECT_EQ(paramValue(top, "k"), 9);
  // The attribute: a constant whose value is the call.
  ASSERT_NE(top->Param_assigns(), nullptr);
  const param_assign* at = findNamedLhs(top->Param_assigns(), "pt'at1");
  ASSERT_NE(at, nullptr);
  const func_call* fc = any_cast<const func_call*>(at->Rhs());
  ASSERT_NE(fc, nullptr);
  EXPECT_EQ(fc->VpiName(), "fat1");
  // ...and the slice of it the process reads.
  ASSERT_NE(top->Process(), nullptr);
  const begin* body = any_cast<const begin*>(top->Process()->at(0)->Stmt());
  ASSERT_NE(body, nullptr);
  const assignment* as = any_cast<const assignment*>(body->Stmts()->at(0));
  ASSERT_NE(as, nullptr);
  const part_select* ps = any_cast<const part_select*>(as->Rhs());
  ASSERT_NE(ps, nullptr);
  EXPECT_EQ(ps->VpiName(), "pt'at1");
  EXPECT_EQ(ps->Actual_group(), at->Lhs());
  EXPECT_EQ(constValue(ps->Left_range()), 2);
  EXPECT_EQ(constValue(ps->Right_range()), 4);
}

// pkg'a and pkg.t'a: the attributes a package specifies are read through
// its name, without a use clause.  An attribute that is declared, read of
// an entity nothing gives it to, is reported: its value is nowhere.
TEST(VhdlUhdmBuilder, UserAttributeOfPackageAndUnspecified) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  attribute rev : integer;
  attribute rev of p : package is 4;
  type t is (x, y);
  attribute rev of t : type is 6;
end package;
entity top is
end entity;
architecture rtl of top is
  constant n1 : integer := work.p'rev;
  constant n2 : integer := work.p.t'rev;
begin
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  EXPECT_EQ(paramValue(top, "n1"), 4);
  EXPECT_EQ(paramValue(top, "n2"), 6);

  VhdlDesign bad(std::vector<std::string_view>{R"(
entity top is
end entity;
architecture rtl of top is
  attribute a : integer;
  signal s : bit;
  constant k : integer := s'a;
begin
end architecture;
)"});
  ASSERT_NE(bad.get(), nullptr);
  EXPECT_EQ(bad.errors(), 1u);
}

TEST(VhdlUhdmBuilder, StaticEvalFunctionsOverComposites) {
  const fs::path ieee =
      FileSystem::getProgramPath().parent_path() / "pkg" / "ieee" / "ieee.uhdm";
  if (!fs::exists(ieee)) GTEST_SKIP() << "no " << ieee << " (PrecompileIEEE)";
  VhdlDesign::Options options;
  options.precompiledLibrary = "ieee";
  options.precompiledUhdm = ieee;
  options.args.push_back("-elabuhdm");
  VhdlDesign d({{"top.vhd", R"vhdl(
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
use ieee.math_real.all;
package pk is
  type color is (red, green, blue);
  type rec_t is record
    a : natural;
    b : std_logic_vector(3 downto 0);
    c : color;
  end record;
  type nat_arr is array (natural range <>) of natural;
  type mat_t is array (natural range <>, natural range <>) of natural;
  function b2n(b : boolean) return natural;
  function log2c(n : positive) return natural;
  function nbits(v : natural) return natural;
  function cnt_ones(v : std_logic_vector) return natural;
  function rev(v : std_logic_vector) return std_logic_vector;
  function mk(n : natural) return rec_t;
  function fill(n : natural) return nat_arr;
  function sum(a : nat_arr) return natural;
  function name_of(c : color) return string;
  function pick(s : string) return color;
  function mat return mat_t;
  function fact(n : natural) return natural;
  function wloop(n : natural) return natural;
  function casev(v : std_logic_vector(1 downto 0)) return natural;
  function slicer return natural;
  function next_exit(n : natural) return natural;
  function dflt(a : natural; b : natural := 7) return natural;
  function strlen(s : string) return natural;
  function u2(n : natural) return unsigned;
end package;
package body pk is
  function b2n(b : boolean) return natural is
  begin
    if b then return 1; else return 0; end if;
  end function;
  function log2c(n : positive) return natural is
    variable r : natural := 0;
    variable v : natural := n - 1;
  begin
    while v > 0 loop
      r := r + 1;
      v := v / 2;
    end loop;
    return r;
  end function;
  function nbits(v : natural) return natural is
    variable u : unsigned(31 downto 0);
  begin
    if v = 0 then return 0; end if;
    u := to_unsigned(v, 32);
    for i in 31 downto 0 loop
      if u(i) = '1' then return i + 1; end if;
    end loop;
    return 1;
  end function;
  function cnt_ones(v : std_logic_vector) return natural is
    variable n : natural := 0;
  begin
    for i in v'range loop
      if v(i) = '1' then n := n + 1; end if;
    end loop;
    return n;
  end function;
  function rev(v : std_logic_vector) return std_logic_vector is
    variable r : std_logic_vector(v'reverse_range);
  begin
    for i in v'range loop
      r(i) := v(i);
    end loop;
    return r;
  end function;
  function mk(n : natural) return rec_t is
    variable r : rec_t;
  begin
    r.a := n * 2;
    r.b := std_logic_vector(to_unsigned(n, 4));
    r.c := blue;
    if n > 5 then r.c := green; end if;
    return r;
  end function;
  function fill(n : natural) return nat_arr is
    variable a : nat_arr(1 to n);
  begin
    for i in a'range loop
      a(i) := i * i;
    end loop;
    return a;
  end function;
  function sum(a : nat_arr) return natural is
    variable s : natural := 0;
  begin
    for i in a'low to a'high loop
      s := s + a(i);
    end loop;
    return s;
  end function;
  function name_of(c : color) return string is
  begin
    return color'image(c);
  end function;
  function pick(s : string) return color is
  begin
    if s = "green" then return green;
    elsif s = "blue" then return blue;
    end if;
    return red;
  end function;
  function mat return mat_t is
    variable m : mat_t(0 to 1, 2 downto 0);
  begin
    for i in m'range(1) loop
      for j in m'range(2) loop
        m(i, j) := 10 * i + j;
      end loop;
    end loop;
    return m;
  end function;
  function fact(n : natural) return natural is
  begin
    if n <= 1 then return 1; end if;
    return n * fact(n - 1);
  end function;
  function wloop(n : natural) return natural is
    variable i, acc : natural := 0;
  begin
    loop
      i := i + 1;
      next when i mod 2 = 0;
      exit when i > n;
      acc := acc + i;
    end loop;
    return acc;
  end function;
  function casev(v : std_logic_vector(1 downto 0)) return natural is
  begin
    case v is
      when "00" => return 3;
      when "01" | "10" => return 5;
      when others => return 9;
    end case;
  end function;
  function slicer return natural is
    constant org : bit_vector(31 downto 0) := x"76543210";
    variable v : bit_vector(31 downto 0);
    variable n : natural := 0;
  begin
    v := (others => '0');
    for i in 7 downto 0 loop
      v(31 downto 4) := v(27 downto 0);
      v(3 downto 0) := org(i*4+3 downto i*4);
    end loop;
    if v = org then n := n + 1; end if;
    v := v(15 downto 0) & v(31 downto 16);
    if v = x"32107654" then n := n + 2; end if;
    v := not v;
    if v(0) = '1' then n := n + 4; end if;
    return n;
  end function;
  function next_exit(n : natural) return natural is
    variable acc : natural := 0;
  begin
    for i in 1 to 100 loop
      next when i mod 3 /= 0;
      exit when i > n;
      acc := acc + 1;
    end loop;
    return acc;
  end function;
  function dflt(a : natural; b : natural := 7) return natural is
  begin
    return a + b;
  end function;
  function strlen(s : string) return natural is
  begin
    return s'length + s'left + s'right;
  end function;
  function u2(n : natural) return unsigned is
  begin
    return to_unsigned(n, 6) + 3;
  end function;
end package body;
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
use ieee.math_real.all;
use work.pk.all;
entity top is
end entity;
architecture a of top is

  constant N : positive := 9;
  constant k_log2 : natural := log2c(N);
  constant k_nbits : natural := nbits(200);
  constant k_ones : natural := cnt_ones("1011" & x"F0");
  constant rv : std_logic_vector(0 to 3) := rev("0111");
  constant k_rev : natural := to_integer(unsigned(rv)) + rv'left + rv'length;
  constant r1 : rec_t := mk(3);
  constant r2 : rec_t := mk(6);
  constant k_reca : natural := r1.a;
  constant k_recb : natural := to_integer(unsigned(r1.b));
  constant k_recc : natural := color'pos(r1.c) + color'pos(r2.c) * 4;
  constant arr : nat_arr := fill(4);
  constant k_arrlen : natural := arr'length;
  constant k_arrsum : natural := sum(arr);
  constant k_arr3 : natural := arr(3) + arr'left + arr'high;
  constant nm : string := name_of(green);
  constant k_nmlen : natural := nm'length;
  constant k_pick : natural := color'pos(pick(nm)) + 1;
  constant m : mat_t := mat;
  constant k_mat1 : natural := m'length(1);
  constant k_mat2 : natural := m'length(2);
  constant k_matv : natural := m(1, 2);
  constant k_matl : natural := m'left(2) + m'right(2) + m'high(1);
  constant k_fact : natural := fact(4);
  constant k_wloop : natural := wloop(7);
  constant k_casev : natural := casev("10") + casev("11") + casev("00");
  constant k_slicer : natural := slicer;
  constant k_nextexit : natural := next_exit(20);
  constant k_dflt : natural := dflt(1) + dflt(1, 2) + dflt(b => 1, a => 0);
  constant k_strlen : natural := strlen("hello");
  constant u : unsigned := u2(5);
  constant k_u : natural := to_integer(u) + u'length + u'left;
  constant k_img : natural := integer'image(1234)'length + boolean'image(true)'length;
  constant k_resize : natural := to_integer(resize(to_unsigned(200, 8), 4)) + to_integer(resize(to_signed(-3, 4), 8) + 10);
  constant k_cmp : natural := b2n(to_unsigned(5, 4) < to_unsigned(9, 8)) + 2 * b2n(to_signed(-1, 4) < 0) + 4 * b2n(unsigned'("0101") = 5);
  constant k_real : natural := integer(ceil(log2(real(N)))) + integer(floor(sqrt(17.0)));
  constant k_shift : natural := to_integer(shift_left(to_unsigned(3, 8), 2)) + to_integer(shift_right(to_unsigned(128, 8), 5));
  constant k_logic : natural := to_integer(unsigned(std_logic_vector'("1100") and "1010")) + to_integer(unsigned(not std_logic_vector'("1100")));
  constant k_maxmin : natural := maximum(3, 8) + minimum(3, 8);
  constant k_char : natural := character'pos('A') - 60 + b2n(character'val(66) = 'B');
  constant k_str : natural := b2n(nm = "green") + 2 * b2n(nm /= "gree") + 4 * b2n(nm < "grey");
begin
  g_k_log2 : if k_log2 = 4 generate
  end generate;
  g_k_nbits : if k_nbits = 8 generate
  end generate;
  g_k_ones : if k_ones = 7 generate
  end generate;
  g_k_rev : if k_rev = 18 generate
  end generate;
  g_k_reca : if k_reca = 6 generate
  end generate;
  g_k_recb : if k_recb = 3 generate
  end generate;
  g_k_recc : if k_recc = 6 generate
  end generate;
  g_k_arrlen : if k_arrlen = 4 generate
  end generate;
  g_k_arrsum : if k_arrsum = 30 generate
  end generate;
  g_k_arr3 : if k_arr3 = 14 generate
  end generate;
  g_k_nmlen : if k_nmlen = 5 generate
  end generate;
  g_k_pick : if k_pick = 2 generate
  end generate;
  g_k_mat1 : if k_mat1 = 2 generate
  end generate;
  g_k_mat2 : if k_mat2 = 3 generate
  end generate;
  g_k_matv : if k_matv = 12 generate
  end generate;
  g_k_matl : if k_matl = 3 generate
  end generate;
  g_k_fact : if k_fact = 24 generate
  end generate;
  g_k_wloop : if k_wloop = 16 generate
  end generate;
  g_k_casev : if k_casev = 17 generate
  end generate;
  g_k_slicer : if k_slicer = 7 generate
  end generate;
  g_k_nextexit : if k_nextexit = 6 generate
  end generate;
  g_k_dflt : if k_dflt = 12 generate
  end generate;
  g_k_strlen : if k_strlen = 11 generate
  end generate;
  g_k_u : if k_u = 19 generate
  end generate;
  g_k_img : if k_img = 8 generate
  end generate;
  g_k_resize : if k_resize = 15 generate
  end generate;
  g_k_cmp : if k_cmp = 7 generate
  end generate;
  g_k_real : if k_real = 8 generate
  end generate;
  g_k_shift : if k_shift = 16 generate
  end generate;
  g_k_logic : if k_logic = 11 generate
  end generate;
  g_k_maxmin : if k_maxmin = 11 generate
  end generate;
  g_k_char : if k_char = 6 generate
  end generate;
  g_k_str : if k_str = 7 generate
  end generate;
end architecture;
)vhdl"}},
               {}, options);
  ASSERT_NE(d.get(), nullptr);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  EXPECT_EQ(d.errors(), 0u);
  // Each condition compares with the value GHDL's simulation gives.
  std::set<std::string> scopes;
  if (top->Gen_scope_arrays())
    for (const gen_scope_array* g : *top->Gen_scope_arrays())
      scopes.emplace(g->VpiName());
  for (const char* name :
       {"g_k_log2",     "g_k_nbits", "g_k_ones",   "g_k_rev",    "g_k_reca",
        "g_k_recb",     "g_k_recc",  "g_k_arrlen", "g_k_arrsum", "g_k_arr3",
        "g_k_nmlen",    "g_k_pick",  "g_k_mat1",   "g_k_mat2",   "g_k_matv",
        "g_k_matl",     "g_k_fact",  "g_k_wloop",  "g_k_casev",  "g_k_slicer",
        "g_k_nextexit", "g_k_dflt",  "g_k_strlen", "g_k_u",      "g_k_img",
        "g_k_resize",   "g_k_cmp",   "g_k_real",   "g_k_shift",  "g_k_logic",
        "g_k_maxmin",   "g_k_char",  "g_k_str"})
    EXPECT_EQ(scopes.count(name), 1u) << name;
  EXPECT_EQ(scopes.size(), 33u);
}

TEST(VhdlUhdmBuilder, StaticEvalWideArithmetic) {
  // What the static evaluator computes past 64 bits before it checks the
  // result fits: products of integers, signed vectors of 64 bits, an
  // arithmetic shift of a negative value (#4495: a portable 128-bit integer
  // replaces __int128, which MSVC does not have).
  const fs::path ieee =
      FileSystem::getProgramPath().parent_path() / "pkg" / "ieee" / "ieee.uhdm";
  if (!fs::exists(ieee)) GTEST_SKIP() << "no " << ieee << " (PrecompileIEEE)";
  VhdlDesign::Options options;
  options.precompiledLibrary = "ieee";
  options.precompiledUhdm = ieee;
  options.args.push_back("-elabuhdm");
  VhdlDesign d({{"top.vhd", R"vhdl(
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
entity top is
end entity;
architecture a of top is
  constant k_sra : integer := to_integer(shift_right(to_signed(-64, 8), 3));
  constant k_sra_far : integer := to_integer(shift_right(to_signed(-5, 64), 70));
  constant k_resize : integer := to_integer(resize(to_signed(-5, 64), 40));
  constant k_smul : integer := to_integer(to_signed(-3, 32) * to_signed(5, 32));
  constant k_vsub : integer := to_integer(to_signed(-2147483648, 64) - 1 + 1);
  constant k_imul : integer := -3037000499 * 3037000499;
  constant k_idiv : integer := k_imul / 3037000499;
begin
  g_sra : if k_sra = -8 generate
  end generate;
  g_sra_far : if k_sra_far = -1 generate
  end generate;
  g_resize : if k_resize = -5 generate
  end generate;
  g_smul : if k_smul = -15 generate
  end generate;
  g_vsub : if k_vsub = -2147483648 generate
  end generate;
  g_imul : if k_imul = -9223372030926249001 generate
  end generate;
  g_idiv : if k_idiv = -3037000499 generate
  end generate;
end architecture;
)vhdl"}},
               {}, options);
  ASSERT_NE(d.get(), nullptr);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  EXPECT_EQ(d.errors(), 0u);
  std::set<std::string> scopes;
  if (top->Gen_scope_arrays())
    for (const gen_scope_array* g : *top->Gen_scope_arrays())
      scopes.emplace(g->VpiName());
  for (const char* name : {"g_sra", "g_sra_far", "g_resize", "g_smul", "g_vsub",
                           "g_imul", "g_idiv"})
    EXPECT_EQ(scopes.count(name), 1u) << name;
  EXPECT_EQ(scopes.size(), 7u);
}

// Aggregates, slices and the bounds of what an operation returns; signed and
// unsigned arithmetic; nested records and arrays assigned element by element.
TEST(VhdlUhdmBuilder, StaticEvalAggregatesAndBounds) {
  const fs::path ieee =
      FileSystem::getProgramPath().parent_path() / "pkg" / "ieee" / "ieee.uhdm";
  if (!fs::exists(ieee)) GTEST_SKIP() << "no " << ieee << " (PrecompileIEEE)";
  VhdlDesign::Options options;
  options.precompiledLibrary = "ieee";
  options.precompiledUhdm = ieee;
  options.args.push_back("-elabuhdm");
  VhdlDesign d({{"top.vhd", R"vhdl(
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
use ieee.math_real.all;
package pk is
  type color is (red, green, blue, cyan);
  subtype warm is color range green to blue;
  type mvl is ('X', '0', '1', 'Z');
  type mvl_vec is array (natural range <>) of mvl;
  type inner_t is record
    v : bit_vector(2 downto 0);
    n : integer;
  end record;
  type inner_arr is array (1 to 2) of inner_t;
  type outer_t is record
    items : inner_arr;
    flag : boolean;
    c : character;
  end record;
  type int_arr is array (integer range <>) of integer;
  type bool_arr is array (color) of boolean;
  subtype small is integer range -4 to 11;
  function b2n(b : boolean) return natural;
  function agg1 return natural;
  function agg2 return natural;
  function bounds1(s : string) return natural;
  function bounds2 return natural;
  function arith return natural;
  function sgn return natural;
  function sgn2 return natural;
  function enums return natural;
  function nested return natural;
  function chars return natural;
  function mvlf return natural;
  function intarr return natural;
  function boolarr return natural;
  function bits return natural;
  function consts(n : natural) return natural;
  function strs return natural;
  function wide return natural;
  function conv return natural;
end package;
package body pk is
  function b2n(b : boolean) return natural is
  begin
    if b then return 1; else return 0; end if;
  end function;
  function agg1 return natural is
    variable a : std_logic_vector(7 downto 0) := (7 => '1', 3 downto 1 => '1', others => '0');
    variable b : std_logic_vector(0 to 7) := ('1', '1', others => '0');
    variable c : std_logic_vector(7 downto 0) := ('1', '0', '1', others => '0');
  begin
    return to_integer(unsigned(a)) + to_integer(unsigned(b)) + to_integer(unsigned(c));
  end function;
  function agg2 return natural is
    constant t : int_arr := (5, 6, 7);
    constant u : int_arr(3 downto 1) := (5, 6, 7);
    constant w : int_arr(-1 to 1) := (0 => 10, others => 1);
    variable r : natural := 0;
  begin
    r := u(3) * 100 + u(1) * 10 + w(0) + w(-1) + t'length;
    return r;
  end function;
  function bounds1(s : string) return natural is
    constant t : string := s & "ab";
    constant u : string := s(2 to 3);
    variable v : string(5 to 9);
  begin
    v := s & "ab";
    return t'left + t'right * 10 + u'left * 100 + u'right * 1000 + v'low * 10000;
  end function;
  function bounds2 return natural is
    constant a : std_logic_vector(7 downto 4) := "1010";
    constant b : std_logic_vector := a & a;
    constant c : std_logic_vector := a(6 downto 5);
    constant d : unsigned := unsigned(a) + 1;
    constant e : std_logic_vector := a and a;
    constant f : bit_vector(3 to 6) := "1010";
    constant g : bit_vector := f and f;
    constant h : bit_vector := not f;
    constant i : bit_vector := f sll 1;
    constant j : std_logic_vector := std_logic_vector(d);
    constant k : unsigned := resize(d, 6);
    constant l : std_logic_vector := (a);
  begin
    return b'left + b'right + c'left * 10 + c'right * 10 + d'left * 100 + d'right + e'left * 1000 + e'right * 1000
      + g'left * 10000 + g'right * 10000 + h'left * 100000 + i'left * 100000 + j'left * 1000000 + k'left * 1000000 + l'left * 10000000;
  end function;
  function arith return natural is
    variable a : integer := -7;
    variable r : integer := 0;
  begin
    r := r + (a / 2) + 10;        -- -3 -> 7
    r := r * 10 + (a rem 3) + 5;  -- -1 -> 74
    r := r * 10 + (a mod 3);      -- 2 -> 742
    r := r * 10 + ((-a) mod (-3)) + 5; -- 7 mod -3 = -2 -> 3 -> 7423
    r := r * 10 + abs(a) - 2 ** 2;     -- 7-4=3
    return r;
  end function;
  function sgn return natural is
    variable s : signed(3 downto 0) := "1011";  -- -5
    variable u : unsigned(3 downto 0) := "1011"; -- 11
    variable r : natural := 0;
  begin
    r := to_integer(s + 8);            -- 3
    r := r * 10 + to_integer(u + 8);   -- (19 mod 16)=3
    r := r * 10 + to_integer(u - 12) - 10;  -- 15-10 = 5
    r := r * 100 + to_integer(u * u);  -- 121
    r := r * 10 + to_integer(-s);      -- 5
    r := r * 10 + to_integer(abs(s));  -- 5
    return r;
  end function;
  function sgn2 return natural is
    variable s : signed(3 downto 0) := "1011";  -- -5
    variable u : unsigned(3 downto 0) := "1011"; -- 11
    variable r : natural := 0;
  begin
    r := r * 10 + b2n(s < u'length) + b2n(s > -6) * 2 + b2n(u >= 11) * 4; -- 7
    r := r * 10 + to_integer(resize(s, 3)) + 5; -- "111" = -1 -> 4
    r := r * 10 + to_integer(shift_right(s, 1)) + 9; -- -3 -> 6
    return r;
  end function;
  function enums return natural is
    variable c : color := green;
    variable w : warm;
    variable r : natural := 0;
  begin
    r := color'pos(w);                       -- green = 1
    r := r * 10 + color'pos(color'succ(c));  -- 2
    r := r * 10 + color'pos(color'val(3));   -- 3
    r := r * 10 + color'pos(color'high) + color'pos(warm'low) + color'pos(warm'right); -- 3+1+2
    for k in color loop
      if k /= blue then r := r + 100000; end if;
    end loop;
    for k in warm loop
      r := r + 1000000;
    end loop;
    case c is
      when red => r := 0;
      when green | blue => r := r + 100000000;
      when others => r := 1;
    end case;
    case w is
      when warm => r := r + 100000000;
      when others => r := 1;
    end case;
    return r;
  end function;
  function nested return natural is
    variable o : outer_t;
    variable p : outer_t := (items => (1 => (v => "101", n => 4), 2 => ("011", 6)), flag => true, c => 'q');
    variable r : natural := 0;
  begin
    o := p;
    o.items(2).v(1) := '0';
    o.items(1).n := o.items(2).n * 2;
    o.items(1).v(2 downto 1) := "01";
    r := o.items(1).n;                              -- 12
    r := r * 10 + b2n(o.items(2).v = "001");        -- 1
    r := r * 10 + b2n(o.items(1).v = "011");        -- 1
    r := r * 10 + b2n(o = p) + 2 * b2n(p.items(2) = (v => "011", n => 6)) + 4 * b2n(o.flag); -- 6
    r := r * 1000 + character'pos(o.c);             -- 113
    return r;
  end function;
  function chars return natural is
    variable c : character := 'a';
    variable s : string(1 to 3) := "xyz";
    variable r : natural := 0;
  begin
    for k in 'a' to 'e' loop
      r := r + 1;
    end loop;
    s(2) := c;
    r := r * 10 + b2n(s = "xaz") + 2 * b2n(c < 'b') + 4 * b2n(s(1) > s(3));
    r := r * 1000 + character'pos(character'succ(c));
    return r;
  end function;
  function mvlf return natural is
    variable v : mvl_vec(0 to 3) := "X01Z";
    variable e : mvl;
    variable r : natural := 0;
  begin
    r := mvl'pos(e);                         -- 'X' = 0
    e := v(2);
    r := r * 10 + mvl'pos(e);                -- 2
    r := r * 10 + b2n(v(3) = 'Z') + 2 * b2n(v = "X01Z") + 4 * b2n(v(1) < v(2));  -- 7
    r := r * 10 + mvl'pos(mvl'val(3)) + b2n(mvl'image(e) = "'1'"); -- 4
    return r;
  end function;
  function intarr return natural is
    variable a : int_arr(-2 to 2);
    variable b : int_arr(2 downto -2);
    variable r : integer := 0;
  begin
    for i in a'range loop
      a(i) := i * 2;
    end loop;
    b := a;
    for i in b'reverse_range loop
      r := r * 3 + b(i) + 4;
    end loop;
    r := r + a'left + a'right * 10 + b'left * 100 + b'low * 1000 + a'length * 10000 + b2n(b'ascending) + 2 * b2n(a'ascending);
    return r;
  end function;
  function boolarr return natural is
    variable m : bool_arr := (green => true, others => false);
    variable bv : boolean_vector(0 to 2) := (true, false, true);
    variable r : natural := 0;
  begin
    m(blue) := m(green) and not m(red);
    for k in color loop
      r := r * 2 + b2n(m(k));
    end loop;
    r := r * 10 + b2n(bv(0)) + b2n(bv(2) xor bv(1)) + m'length;
    return r;
  end function;
  function bits return natural is
    variable a : bit_vector(7 downto 0) := x"A5";
    variable b : bit := '1';
    variable r : natural := 0;
  begin
    a := a xor x"0F";             -- AA
    r := b2n(a = x"AA");
    a := a srl 2;                 -- 2A
    r := r + 2 * b2n(a = "00101010");
    a := a rol 4;                 -- A2
    r := r + 4 * b2n(a = x"A2");
    b := b and a(7);
    r := r + 8 * b2n(b = '1') + 16 * b2n((b xor '1') = '0') + 32 * b2n(a(7 downto 4) > a(3 downto 0));
    r := r + 64 * b2n(to_bitvector(std_logic_vector'("1010")) = "1010");
    return r;
  end function;
  function consts(n : natural) return natural is
    constant w : natural := n * 2;
    constant v : std_logic_vector(w - 1 downto 0) := (others => '1');
    variable u : unsigned(v'range);
  begin
    u := unsigned(v);
    return to_integer(u) + u'length;
  end function;
  function strs return natural is
    constant a : string := integer'image(-42) & boolean'image(false) & color'image(cyan) & character'image('x');
    variable r : natural := a'length;  -- 3 + 5 + 4 + 3 = 15
  begin
    r := r * 10 + b2n(a = "-42falsecyan'x'");
    r := r * 10 + b2n(a(1) = '-') + b2n(a(a'high) = ''');
    return r;
  end function;
  function wide return natural is
    variable u : unsigned(39 downto 0) := x"FF00000001";
    variable s : signed(63 downto 0) := (others => '1');
  begin
    u := u + 1;
    return to_integer(u(7 downto 0)) + to_integer(u(39 downto 36)) + b2n(s = -1) + b2n(u > 16#7FFFFFFF#);
  end function;
  function conv return natural is
    variable r : real := 2.5;
    variable i : integer := integer(r) + integer(-2.5) + integer(3.4999);  -- 3 + -3 + 3 (ghdl rounds half away)
    variable x : real := real(i) / 2.0;   -- 1.5
  begin
    return i * 10 + integer(x * 4.0) + b2n(x > 1.4 and x <= 1.5) + integer(trunc(2.9)) + integer(round(2.5));
  end function;
end package body;
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
use ieee.math_real.all;
use work.pk.all;
entity top is
end entity;
architecture a of top is

  constant k_agg1 : natural := agg1;
  constant k_agg2 : natural := agg2;
  constant k_bounds1 : natural := bounds1("hey");
  constant k_arith : natural := arith;
  constant k_sgn : natural := sgn;
  constant k_sgn2 : natural := sgn2;
  constant k_enums : natural := enums;
  constant k_nested : natural := nested;
  constant k_mvl : natural := mvlf;
  constant k_intarr : natural := intarr;
  constant k_boolarr : natural := boolarr;
  constant k_bits : natural := bits;
  constant k_consts : natural := consts(3);
  constant k_strs : natural := strs;
  constant k_wide : natural := wide;
  constant k_conv : natural := conv;
begin
  g_k_agg1 : if k_agg1 = 494 generate
  end generate;
  g_k_agg2 : if k_agg2 = 584 generate
  end generate;
  g_k_bounds1 : if k_bounds1 = 53251 generate
  end generate;
  g_k_arith : if k_arith = 74233 generate
  end generate;
  g_k_sgn : if k_sgn = 3362155 generate
  end generate;
  g_k_sgn2 : if k_sgn2 = 746 generate
  end generate;
  g_k_enums : if k_enums = 202301236 generate
  end generate;
  g_k_nested : if k_nested = 12116113 generate
  end generate;
  g_k_mvl : if k_mvl = 274 generate
  end generate;
  g_k_intarr : if k_intarr = 49072 generate
  end generate;
  g_k_boolarr : if k_boolarr = 66 generate
  end generate;
  g_k_bits : if k_bits = 127 generate
  end generate;
  g_k_consts : if k_consts = 69 generate
  end generate;
  g_k_strs : if k_strs = 1512 generate
  end generate;
  g_k_wide : if k_wide = 19 generate
  end generate;
  g_k_conv : if k_conv = 42 generate
  end generate;
end architecture;
)vhdl"}},
               {}, options);
  ASSERT_NE(d.get(), nullptr);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  EXPECT_EQ(d.errors(), 0u);
  // Each condition compares with the value GHDL's simulation gives.
  std::set<std::string> scopes;
  if (top->Gen_scope_arrays())
    for (const gen_scope_array* g : *top->Gen_scope_arrays())
      scopes.emplace(g->VpiName());
  for (const char* name : {"g_k_agg1", "g_k_agg2", "g_k_bounds1", "g_k_arith",
                           "g_k_sgn", "g_k_sgn2", "g_k_enums", "g_k_nested",
                           "g_k_mvl", "g_k_intarr", "g_k_boolarr", "g_k_bits",
                           "g_k_consts", "g_k_strs", "g_k_wide", "g_k_conv"})
    EXPECT_EQ(scopes.count(name), 1u) << name;
  EXPECT_EQ(scopes.size(), 16u);
}

// Enumeration types and their subtypes: attributes, loops and choices.
TEST(VhdlUhdmBuilder, StaticEvalEnumerations) {
  const fs::path ieee =
      FileSystem::getProgramPath().parent_path() / "pkg" / "ieee" / "ieee.uhdm";
  if (!fs::exists(ieee)) GTEST_SKIP() << "no " << ieee << " (PrecompileIEEE)";
  VhdlDesign::Options options;
  options.precompiledLibrary = "ieee";
  options.precompiledUhdm = ieee;
  options.args.push_back("-elabuhdm");
  VhdlDesign d({{"top.vhd", R"vhdl(
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
use ieee.math_real.all;
package pk is
  type color is (red, green, blue, cyan);
  subtype warm is color range green to blue;
  function b2n(b : boolean) return natural;
  function e1 return natural;
  function e2 return natural;
  function e3 return natural;
  function e4 return natural;
  function e5 return natural;
  function e6 return natural;
  function chars return natural;
  function nb return natural;
end package;
package body pk is
  function b2n(b : boolean) return natural is
  begin
    if b then return 1; else return 0; end if;
  end function;
  function e1 return natural is
    variable w : warm;
  begin
    return color'pos(w);
  end function;
  function e2 return natural is
    variable c : color := green;
  begin
    return color'pos(color'succ(c)) * 10 +  color'pos(color'val(3));
  end function;
  function e3 return natural is
  begin
    return color'pos(color'high) * 100 + color'pos(warm'low) * 10 + color'pos(warm'right);
  end function;
  function e4 return natural is
    variable r : natural := 0;
  begin
    for k in color loop
      if k /= blue then r := r + 1; end if;
    end loop;
    for k in warm loop
      r := r + 10;
    end loop;
    return r;
  end function;
  function e5 return natural is
    variable c : color := green;
    variable r : natural := 0;
  begin
    case c is
      when red => r := 0;
      when green | blue => r := r + 1;
      when others => r := 5;
    end case;
    return r;
  end function;
  function e6 return natural is
    variable w : warm;
    variable r : natural := 0;
  begin
    case w is
      when warm => r := r + 1;
      when others => r := 7;
    end case;
    case w is
      when green to blue => r := r + 2;
      when others => r := 7;
    end case;
    return r;
  end function;
  function chars return natural is
    variable c : character := 'a';
    variable s : string(1 to 3) := "xyz";
    variable r : natural := 0;
  begin
    s(2) := c;
    r := r * 10 + b2n(s = "xaz") + 2 * b2n(c < 'b') + 4 * b2n(s(1) > s(3));
    r := r * 1000 + character'pos(character'succ(c));
    return r;
  end function;
  function nb return natural is
    variable s : signed(3 downto 0) := "1011";  -- -5
    variable u : unsigned(3 downto 0) := "1011"; -- 11
    constant a : unsigned := u * u;
    constant b : signed := -s;
    constant c : signed := abs(s);
    constant d : unsigned := shift_left(u, 1);
    constant e : unsigned := u and u;
    constant f : unsigned := not u;
    constant g : unsigned := u sll 1;
    constant h : signed := shift_right(s, 1);
    constant i : unsigned := rotate_left(u, 1);
    constant j : unsigned := u - 1;
    constant k : signed := s + 1;
    constant l : signed := to_signed(-3, 5);
    variable uu : unsigned(4 to 7) := "1011";
    constant m : unsigned := shift_left(uu, 1);
    constant n : unsigned := uu and uu;
    constant o : unsigned := uu + uu;
    constant p : unsigned := uu rol 1;
    constant q : unsigned := not uu;
  begin
    return a'left + b'left + c'left + d'left + e'left + f'left + g'left + h'left + i'left + j'left + k'left + l'left
       + 100 * (m'left + n'left + o'left + p'left + q'left)
       + 10000 * (m'right + n'right + o'right + p'right + q'right);
  end function;
end package body;
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
use ieee.math_real.all;
use work.pk.all;
entity top is
end entity;
architecture a of top is

  constant k_e1 : natural := e1;
  constant k_e2 : natural := e2;
  constant k_e3 : natural := e3;
  constant k_e4 : natural := e4;
  constant k_e5 : natural := e5;
  constant k_e6 : natural := e6;
  constant k_chars : natural := chars;
begin
  g_k_e1 : if k_e1 = 1 generate
  end generate;
  g_k_e2 : if k_e2 = 23 generate
  end generate;
  g_k_e3 : if k_e3 = 312 generate
  end generate;
  g_k_e4 : if k_e4 = 23 generate
  end generate;
  g_k_e5 : if k_e5 = 1 generate
  end generate;
  g_k_e6 : if k_e6 = 3 generate
  end generate;
  g_k_chars : if k_chars = 3098 generate
  end generate;
end architecture;
)vhdl"}},
               {}, options);
  ASSERT_NE(d.get(), nullptr);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  EXPECT_EQ(d.errors(), 0u);
  // Each condition compares with the value GHDL's simulation gives.
  std::set<std::string> scopes;
  if (top->Gen_scope_arrays())
    for (const gen_scope_array* g : *top->Gen_scope_arrays())
      scopes.emplace(g->VpiName());
  for (const char* name : {"g_k_e1", "g_k_e2", "g_k_e3", "g_k_e4", "g_k_e5",
                           "g_k_e6", "g_k_chars"})
    EXPECT_EQ(scopes.count(name), 1u) << name;
  EXPECT_EQ(scopes.size(), 7u);
}

// The index range of a numeric_std result is (n - 1 downto 0); that of a
// logical operator or of rol is the implementation's and is not relied on
// (see StaticEvalGivesUp).
TEST(VhdlUhdmBuilder, StaticEvalNumericStdBounds) {
  const fs::path ieee =
      FileSystem::getProgramPath().parent_path() / "pkg" / "ieee" / "ieee.uhdm";
  if (!fs::exists(ieee)) GTEST_SKIP() << "no " << ieee << " (PrecompileIEEE)";
  VhdlDesign::Options options;
  options.precompiledLibrary = "ieee";
  options.precompiledUhdm = ieee;
  options.args.push_back("-elabuhdm");
  VhdlDesign d({{"top.vhd", R"vhdl(
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
use ieee.math_real.all;
entity top is
end entity;
architecture a of top is
  constant s : signed(3 downto 0) := "1011";
  constant u : unsigned(3 downto 0) := "1011";
  constant uu : unsigned(4 to 7) := "1011";
  constant ss : signed(4 to 7) := "1011";
  constant a : unsigned := u * u;
  constant b : signed := -ss;
  constant c : signed := abs(ss);
  constant d : unsigned := shift_left(uu, 1);
  constant e : unsigned := uu and uu;
  constant f : unsigned := not uu;
  constant g : unsigned := uu sll 1;
  constant h : signed := shift_right(ss, 1);
  constant i : unsigned := rotate_left(uu, 1);
  constant j : unsigned := uu - 1;
  constant k : signed := ss + 1;
  constant l : signed := to_signed(-3, 5);
  constant o : unsigned := uu + uu;
  constant p : unsigned := uu rol 1;
  constant q : unsigned := uu * uu;
  constant r : unsigned := resize(uu, 6);
  constant t : unsigned := resize(uu, 2);
  constant v : unsigned := to_unsigned(3, uu);
  constant w : unsigned := uu srl 1;
  constant x : signed := shift_left(ss, 1);
  constant y : unsigned := 1 + uu;
  constant k_a : natural := a'left * 10 + a'right + to_integer(a) * 100;
  constant k_b : natural := b'left * 10 + b'right + to_integer(b) * 100;
  constant k_c : natural := c'left * 10 + c'right + to_integer(c) * 100;
  constant k_d : natural := d'left * 10 + d'right + to_integer(d) * 100;
  constant k_g : natural := g'left * 10 + g'right + to_integer(g) * 100;
  constant k_h : natural := h'left * 10 + h'right + (to_integer(h) + 8) * 100;
  constant k_i : natural := i'left * 10 + i'right + to_integer(i) * 100;
  constant k_j : natural := j'left * 10 + j'right + to_integer(j) * 100;
  constant k_k : natural := k'left * 10 + k'right + (to_integer(k) + 8)* 100;
  constant k_l : natural := l'left * 10 + l'right + (to_integer(l) + 8) * 100;
  constant k_o : natural := o'left * 10 + o'right + to_integer(o) * 100;
  constant k_q : natural := q'left * 10 + q'right + to_integer(q) * 100;
  constant k_r : natural := r'left * 10 + r'right + to_integer(r) * 100;
  constant k_t : natural := t'left * 10 + t'right + to_integer(t) * 100;
  constant k_v : natural := v'left * 10 + v'right + to_integer(v) * 100;
  constant k_w : natural := w'left * 10 + w'right + to_integer(w) * 100;
  constant k_x : natural := x'left * 10 + x'right + (to_integer(x) + 8) * 100;
  constant k_y : natural := y'left * 10 + y'right + to_integer(y) * 100;
begin
  g_k_a : if k_a = 12170 generate
  end generate;
  g_k_b : if k_b = 530 generate
  end generate;
  g_k_c : if k_c = 530 generate
  end generate;
  g_k_d : if k_d = 630 generate
  end generate;
  g_k_g : if k_g = 630 generate
  end generate;
  g_k_h : if k_h = 530 generate
  end generate;
  g_k_i : if k_i = 730 generate
  end generate;
  g_k_j : if k_j = 1030 generate
  end generate;
  g_k_k : if k_k = 430 generate
  end generate;
  g_k_l : if k_l = 540 generate
  end generate;
  g_k_o : if k_o = 630 generate
  end generate;
  g_k_q : if k_q = 12170 generate
  end generate;
  g_k_r : if k_r = 1150 generate
  end generate;
  g_k_t : if k_t = 310 generate
  end generate;
  g_k_v : if k_v = 330 generate
  end generate;
  g_k_w : if k_w = 530 generate
  end generate;
  g_k_x : if k_x = 1430 generate
  end generate;
  g_k_y : if k_y = 1230 generate
  end generate;
end architecture;
)vhdl"}},
               {}, options);
  ASSERT_NE(d.get(), nullptr);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  EXPECT_EQ(d.errors(), 0u);
  // Each condition compares with the value GHDL's simulation gives.
  std::set<std::string> scopes;
  if (top->Gen_scope_arrays())
    for (const gen_scope_array* g : *top->Gen_scope_arrays())
      scopes.emplace(g->VpiName());
  for (const char* name :
       {"g_k_a", "g_k_b", "g_k_c", "g_k_d", "g_k_g", "g_k_h", "g_k_i", "g_k_j",
        "g_k_k", "g_k_l", "g_k_o", "g_k_q", "g_k_r", "g_k_t", "g_k_v", "g_k_w",
        "g_k_x", "g_k_y"})
    EXPECT_EQ(scopes.count(name), 1u) << name;
  EXPECT_EQ(scopes.size(), 18u);
}

// What the evaluator is not sure of stays undecided: an index or a value out
// of range, a loop or a recursion that does not end (the evaluation is
// bounded), a failed assertion, a user's operator or procedure, an impure
// function, a metavalue, a function that does not return, a signal.
TEST(VhdlUhdmBuilder, StaticEvalGivesUp) {
  const fs::path ieee =
      FileSystem::getProgramPath().parent_path() / "pkg" / "ieee" / "ieee.uhdm";
  if (!fs::exists(ieee)) GTEST_SKIP() << "no " << ieee << " (PrecompileIEEE)";
  VhdlDesign::Options options;
  options.precompiledLibrary = "ieee";
  options.precompiledUhdm = ieee;
  options.args.push_back("-elabuhdm");
  VhdlDesign d({{"top.vhd", R"vhdl(
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
use ieee.math_real.all;
package pk is
  type nat_arr is array (natural range <>) of natural;
  type myvec is array (natural range <>) of bit;
  function "=" (a, b : myvec) return boolean;
  function oob(n : natural) return natural;
  function forever return natural;
  function deep(n : natural) return natural;
  function neg return natural;
  function asrt return natural;
  function ovl return natural;
  function proc return natural;
  function nullr return natural;
  function meta return natural;
  function lenmis return natural;
  function big return natural;
  function rpt return natural;
  function noret(n : natural) return natural;
  function divz return natural;
  function ovf return natural;
  impure function imp return natural;
  function badcase(n : natural) return natural;
  function sl return natural;
end package;
package body pk is
  function "=" (a, b : myvec) return boolean is
  begin
    return true;
  end function;
  function oob(n : natural) return natural is
    variable a : nat_arr(0 to 3) := (1, 2, 3, 4);
  begin
    return a(n);
  end function;
  function forever return natural is
    variable i : natural := 0;
  begin
    while true loop
      i := (i + 1) mod 7;
    end loop;
    return i;
  end function;
  function deep(n : natural) return natural is
  begin
    return deep(n + 1) + 1;
  end function;
  function neg return natural is
    variable i : natural := 3;
  begin
    i := i - 5;
    return 4;
  end function;
  function asrt return natural is
  begin
    assert false report "stop" severity failure;
    return 4;
  end function;
  function ovl return natural is
    variable a : myvec(0 to 1) := "01";
    variable b : myvec(0 to 1) := "10";
  begin
    if a = b then return 1; end if;
    return 2;
  end function;
  procedure p(x : out natural) is
  begin
    x := 3;
  end procedure;
  function proc return natural is
    variable v : natural;
  begin
    p(v);
    return v;
  end function;
  function nullr return natural is
    variable a : bit_vector(0 to -1);
    constant b : bit_vector := a & "1";
  begin
    return a'left;
  end function;
  function meta return natural is
    variable u : unsigned(3 downto 0) := "10X1";
  begin
    if u = 9 then return 1; end if;
    return to_integer(u);
  end function;
  function lenmis return natural is
    variable a : bit_vector(3 downto 0);
  begin
    a := "101";
    return 3;
  end function;
  function big return natural is
    variable a : bit_vector(0 to 100000000);
  begin
    return a'length;
  end function;
  function rpt return natural is
  begin
    report "bye" severity error;
    return 4;
  end function;
  function noret(n : natural) return natural is
  begin
    if n > 100 then return 1; end if;
  end function;
  function divz return natural is
    variable z : natural := 0;
  begin
    return 4 / z;
  end function;
  function ovf return natural is
    variable z : integer := 2147483647;
  begin
    z := z + 1;
    return 3;
  end function;
  function badcase(n : natural) return natural is
    subtype s3 is natural range 0 to 3;
    variable x : s3 := 1;
  begin
    return x;
  end function;
  function sl return natural is
    variable a : bit_vector(7 downto 0);
  begin
    return a(0 to 3)'length;
  end function;
end package body;
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
use ieee.math_real.all;
use work.pk.all;
entity top is
end entity;
architecture a of top is

  signal sig : natural := 3;
  constant unb : unsigned(4 to 7) := "1011";
  constant lg : unsigned := unb and unb;
  constant rl : unsigned := unb rol 1;
  constant k_oob : natural := oob(4);
  constant k_forever : natural := forever;
  constant k_deep : natural := deep(0);
  constant k_neg : natural := neg;
  constant k_asrt : natural := asrt;
  constant k_ovl : natural := ovl;
  constant k_proc : natural := proc;
  constant k_meta : natural := meta;
  constant k_lenmis : natural := lenmis;
  constant k_big : natural := big;
  constant k_rpt : natural := rpt;
  constant k_noret : natural := noret(3);
  constant k_divz : natural := divz;
  constant k_ovf : natural := ovf;
  constant k_badcase : natural := badcase(1);
  constant k_sl : natural := sl;
  constant k_lg : natural := lg'left;
  constant k_rl : natural := rl'left;
begin
  g_k_oob : if k_oob = 0 generate
  end generate;
  n_k_oob : if k_oob /= 0 generate
  end generate;
  g_k_forever : if k_forever = 0 generate
  end generate;
  n_k_forever : if k_forever /= 0 generate
  end generate;
  g_k_deep : if k_deep = 0 generate
  end generate;
  n_k_deep : if k_deep /= 0 generate
  end generate;
  g_k_neg : if k_neg = 0 generate
  end generate;
  n_k_neg : if k_neg /= 0 generate
  end generate;
  g_k_asrt : if k_asrt = 0 generate
  end generate;
  n_k_asrt : if k_asrt /= 0 generate
  end generate;
  g_k_ovl : if k_ovl = 0 generate
  end generate;
  n_k_ovl : if k_ovl /= 0 generate
  end generate;
  g_k_proc : if k_proc = 0 generate
  end generate;
  n_k_proc : if k_proc /= 0 generate
  end generate;
  g_k_meta : if k_meta = 0 generate
  end generate;
  n_k_meta : if k_meta /= 0 generate
  end generate;
  g_k_lenmis : if k_lenmis = 0 generate
  end generate;
  n_k_lenmis : if k_lenmis /= 0 generate
  end generate;
  g_k_big : if k_big = 0 generate
  end generate;
  n_k_big : if k_big /= 0 generate
  end generate;
  g_k_rpt : if k_rpt = 0 generate
  end generate;
  n_k_rpt : if k_rpt /= 0 generate
  end generate;
  g_k_noret : if k_noret = 0 generate
  end generate;
  n_k_noret : if k_noret /= 0 generate
  end generate;
  g_k_divz : if k_divz = 0 generate
  end generate;
  n_k_divz : if k_divz /= 0 generate
  end generate;
  g_k_ovf : if k_ovf = 0 generate
  end generate;
  n_k_ovf : if k_ovf /= 0 generate
  end generate;
  g_k_badcase : if k_badcase = 0 generate
  end generate;
  n_k_badcase : if k_badcase /= 0 generate
  end generate;
  g_k_sl : if k_sl = 0 generate
  end generate;
  n_k_sl : if k_sl /= 0 generate
  end generate;
  g_k_lg : if k_lg = 0 generate
  end generate;
  n_k_lg : if k_lg /= 0 generate
  end generate;
  g_k_rl : if k_rl = 0 generate
  end generate;
  n_k_rl : if k_rl /= 0 generate
  end generate;
end architecture;
)vhdl"}},
               {}, options);
  ASSERT_NE(d.get(), nullptr);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  // One error for each of the 36 generates, and no scope.
  EXPECT_EQ(d.errors(), 36u);
  EXPECT_EQ(top->Gen_scope_arrays(), nullptr);
}

// The same with the predefined types alone, no library being installed.
TEST(VhdlUhdmBuilder, StaticEvalStatementsWithoutIeee) {
  VhdlDesign::Options options;
  options.args.push_back("-elabuhdm");
  VhdlDesign d({{"top.vhd", R"vhdl(
package pk is
  type color is (red, green, blue);
  type nat_arr is array (natural range <>) of natural;
  type mat_t is array (natural range <>, natural range <>) of natural;
  function b2n(b : boolean) return natural;
  function log2c(n : positive) return natural;
  function fill(n : natural) return nat_arr;
  function sum(a : nat_arr) return natural;
  function name_of(c : color) return string;
  function pick(s : string) return color;
  function mat return mat_t;
  function fact(n : natural) return natural;
  function wloop(n : natural) return natural;
  function slicer return natural;
  function next_exit(n : natural) return natural;
  function dflt(a : natural; b : natural := 7) return natural;
  function strlen(s : string) return natural;
end package;
package body pk is
  function b2n(b : boolean) return natural is
  begin
    if b then return 1; else return 0; end if;
  end function;
  function log2c(n : positive) return natural is
    variable r : natural := 0;
    variable v : natural := n - 1;
  begin
    while v > 0 loop
      r := r + 1;
      v := v / 2;
    end loop;
    return r;
  end function;
  function fill(n : natural) return nat_arr is
    variable a : nat_arr(1 to n);
  begin
    for i in a'range loop
      a(i) := i * i;
    end loop;
    return a;
  end function;
  function sum(a : nat_arr) return natural is
    variable s : natural := 0;
  begin
    for i in a'low to a'high loop
      s := s + a(i);
    end loop;
    return s;
  end function;
  function name_of(c : color) return string is
  begin
    return color'image(c);
  end function;
  function pick(s : string) return color is
  begin
    if s = "green" then return green;
    elsif s = "blue" then return blue;
    end if;
    return red;
  end function;
  function mat return mat_t is
    variable m : mat_t(0 to 1, 2 downto 0);
  begin
    for i in m'range(1) loop
      for j in m'range(2) loop
        m(i, j) := 10 * i + j;
      end loop;
    end loop;
    return m;
  end function;
  function fact(n : natural) return natural is
  begin
    if n <= 1 then return 1; end if;
    return n * fact(n - 1);
  end function;
  function wloop(n : natural) return natural is
    variable i, acc : natural := 0;
  begin
    loop
      i := i + 1;
      next when i mod 2 = 0;
      exit when i > n;
      acc := acc + i;
    end loop;
    return acc;
  end function;
  function slicer return natural is
    constant org : bit_vector(31 downto 0) := x"76543210";
    variable v : bit_vector(31 downto 0);
    variable n : natural := 0;
  begin
    v := (others => '0');
    for i in 7 downto 0 loop
      v(31 downto 4) := v(27 downto 0);
      v(3 downto 0) := org(i*4+3 downto i*4);
    end loop;
    if v = org then n := n + 1; end if;
    v := v(15 downto 0) & v(31 downto 16);
    if v = x"32107654" then n := n + 2; end if;
    v := not v;
    if v(0) = '1' then n := n + 4; end if;
    return n;
  end function;
  function next_exit(n : natural) return natural is
    variable acc : natural := 0;
  begin
    for i in 1 to 100 loop
      next when i mod 3 /= 0;
      exit when i > n;
      acc := acc + 1;
    end loop;
    return acc;
  end function;
  function dflt(a : natural; b : natural := 7) return natural is
  begin
    return a + b;
  end function;
  function strlen(s : string) return natural is
  begin
    return s'length + s'left + s'right;
  end function;
end package body;
use work.pk.all;
entity top is
end entity;
architecture a of top is

  constant N : positive := 9;
  constant k_log2 : natural := log2c(N);
  constant arr : nat_arr := fill(4);
  constant k_arrlen : natural := arr'length;
  constant k_arrsum : natural := sum(arr);
  constant k_arr3 : natural := arr(3) + arr'left + arr'high;
  constant nm : string := name_of(green);
  constant k_nmlen : natural := nm'length;
  constant k_pick : natural := color'pos(pick(nm)) + 1;
  constant m : mat_t := mat;
  constant k_mat1 : natural := m'length(1);
  constant k_mat2 : natural := m'length(2);
  constant k_matv : natural := m(1, 2);
  constant k_matl : natural := m'left(2) + m'right(2) + m'high(1);
  constant k_fact : natural := fact(4);
  constant k_wloop : natural := wloop(7);
  constant k_slicer : natural := slicer;
  constant k_nextexit : natural := next_exit(20);
  constant k_dflt : natural := dflt(1) + dflt(1, 2) + dflt(b => 1, a => 0);
  constant k_strlen : natural := strlen("hello");
  constant k_img : natural := integer'image(1234)'length + boolean'image(true)'length;
  constant k_maxmin : natural := maximum(3, 8) + minimum(3, 8);
  constant k_char : natural := character'pos('A') - 60 + b2n(character'val(66) = 'B');
  constant k_str : natural := b2n(nm = "green") + 2 * b2n(nm /= "gree") + 4 * b2n(nm < "grey");
begin
  g_k_log2 : if k_log2 = 4 generate
  end generate;
  g_k_arrlen : if k_arrlen = 4 generate
  end generate;
  g_k_arrsum : if k_arrsum = 30 generate
  end generate;
  g_k_arr3 : if k_arr3 = 14 generate
  end generate;
  g_k_nmlen : if k_nmlen = 5 generate
  end generate;
  g_k_pick : if k_pick = 2 generate
  end generate;
  g_k_mat1 : if k_mat1 = 2 generate
  end generate;
  g_k_mat2 : if k_mat2 = 3 generate
  end generate;
  g_k_matv : if k_matv = 12 generate
  end generate;
  g_k_matl : if k_matl = 3 generate
  end generate;
  g_k_fact : if k_fact = 24 generate
  end generate;
  g_k_wloop : if k_wloop = 16 generate
  end generate;
  g_k_slicer : if k_slicer = 7 generate
  end generate;
  g_k_nextexit : if k_nextexit = 6 generate
  end generate;
  g_k_dflt : if k_dflt = 12 generate
  end generate;
  g_k_strlen : if k_strlen = 11 generate
  end generate;
  g_k_img : if k_img = 8 generate
  end generate;
  g_k_maxmin : if k_maxmin = 11 generate
  end generate;
  g_k_char : if k_char = 6 generate
  end generate;
  g_k_str : if k_str = 7 generate
  end generate;
end architecture;
)vhdl"}},
               {}, options);
  ASSERT_NE(d.get(), nullptr);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  EXPECT_EQ(d.errors(), 0u);
  // Each condition compares with the value GHDL's simulation gives.
  std::set<std::string> scopes;
  if (top->Gen_scope_arrays())
    for (const gen_scope_array* g : *top->Gen_scope_arrays())
      scopes.emplace(g->VpiName());
  for (const char* name :
       {"g_k_log2",   "g_k_arrlen", "g_k_arrsum", "g_k_arr3",     "g_k_nmlen",
        "g_k_pick",   "g_k_mat1",   "g_k_mat2",   "g_k_matv",     "g_k_matl",
        "g_k_fact",   "g_k_wloop",  "g_k_slicer", "g_k_nextexit", "g_k_dflt",
        "g_k_strlen", "g_k_img",    "g_k_maxmin", "g_k_char",     "g_k_str"})
    EXPECT_EQ(scopes.count(name), 1u) << name;
  EXPECT_EQ(scopes.size(), 20u);
}

// f(1)(2), f(x).field, f(x)(3 downto 0), t'image(x)(2): what is selected of
// a value that is not an object.  UHDM selects only in named objects, so the
// value is the first element of a hier_path and the selections follow it, as
// in a path through an object.  They were dropped, the call standing alone.
TEST(VhdlUhdmBuilder, SelectionOfValue) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
  port (a : in bit; n : in natural;
        o1, o2, o3, o4, o5, o6 : out bit;
        w1, w2 : out bit_vector(3 downto 0);
        c1, c2 : out character; k : out natural);
end entity;
architecture rtl of top is
  type rec_t is record
    f : bit;
    g : bit_vector(7 downto 0);
  end record;
  type arr_t is array (0 to 3) of bit_vector(7 downto 0);
  type pt is protected
    impure function get return bit_vector;
  end protected;
  type pt is protected body
    impure function get return bit_vector is
    begin
      return x"A5";
    end function;
  end protected body;
  shared variable sv : pt;
  function fv (i : natural) return bit_vector is
    variable r : bit_vector(7 downto 0) := (others => '0');
  begin
    r(i) := '1';
    return r;
  end function;
  function fr (i : bit) return rec_t is
  begin
    return (f => i, g => (others => i));
  end function;
  function fa (i : natural) return arr_t is
    variable r : arr_t := (others => (others => '0'));
  begin
    return r;
  end function;
  function f0 return bit_vector is
  begin
    return x"A5";
  end function;
  function second (b : bit) return character is
    alias img : string is bit'image(b);
  begin
    return img(2);
  end function;
begin
  o1 <= fv(1)(2);
  o2 <= fr(a).f;
  w1 <= fv(n)(3 downto 0);
  o3 <= fr(a).g(3);
  o4 <= fa(1)(2)(3);
  o5 <= f0(2);
  w2 <= fa(n)(2)(7 downto 4);
  c1 <= bit'image(a)(2);
  o6 <= sv.get(3);
  k <= bit'image(a)'length;
  c2 <= second(a);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  ASSERT_NE(m->Cont_assigns(), nullptr);
  ASSERT_EQ(m->Cont_assigns()->size(), 11u);
  // The path of the k-th assignment's value: `name`, a call of `callee`
  // first and `size` elements in all.
  auto path = [&](size_t k, std::string_view name, std::string_view callee,
                  size_t size) -> const hier_path* {
    const hier_path* hp =
        any_cast<const hier_path*>(m->Cont_assigns()->at(k)->Rhs());
    if (hp == nullptr || hp->Path_elems() == nullptr) return nullptr;
    EXPECT_EQ(hp->VpiName(), name);
    EXPECT_EQ(hp->Path_elems()->size(), size);
    if (hp->Path_elems()->size() != size) return nullptr;
    const func_call* fc = any_cast<const func_call*>(hp->Path_elems()->at(0));
    EXPECT_NE(fc, nullptr);
    if (fc == nullptr) return nullptr;
    EXPECT_EQ(fc->VpiName(), callee);
    EXPECT_NE(fc->Function(), nullptr);
    return hp;
  };
  // fv(1)(2): a bit_select without a name, of the call's result.
  const hier_path* hp = path(0, "fv(1)[2]", "fv", 2);
  ASSERT_NE(hp, nullptr);
  const func_call* fc = any_cast<const func_call*>(hp->Path_elems()->at(0));
  ASSERT_NE(fc->Tf_call_args(), nullptr);
  ASSERT_EQ(fc->Tf_call_args()->size(), 1u);
  EXPECT_EQ(constValue(fc->Tf_call_args()->at(0)), 1);
  const bit_select* bs = any_cast<const bit_select*>(hp->Path_elems()->at(1));
  ASSERT_NE(bs, nullptr);
  EXPECT_TRUE(bs->VpiName().empty());
  EXPECT_EQ(constValue(bs->VpiIndex()), 2);
  // fr(a).f: the element, bound to the member of the function's type.
  hp = path(1, "fr(a).f", "fr", 2);
  ASSERT_NE(hp, nullptr);
  const ref_obj* f = any_cast<const ref_obj*>(hp->Path_elems()->at(1));
  ASSERT_NE(f, nullptr);
  EXPECT_EQ(f->UhdmType(), uhdmref_obj);
  EXPECT_EQ(f->VpiName(), "f");
  EXPECT_NE(any_cast<const typespec_member*>(f->Actual_group()), nullptr);
  // fv(n)(3 downto 0)
  hp = path(2, "fv(n)(3 downto 0)", "fv", 2);
  ASSERT_NE(hp, nullptr);
  const part_select* ps = any_cast<const part_select*>(hp->Path_elems()->at(1));
  ASSERT_NE(ps, nullptr);
  EXPECT_EQ(constValue(ps->Left_range()), 3);
  EXPECT_EQ(constValue(ps->Right_range()), 0);
  // fr(a).g(3): the indexed element, as r.g(3) of an object is.
  hp = path(3, "fr(a).g[3]", "fr", 2);
  ASSERT_NE(hp, nullptr);
  bs = any_cast<const bit_select*>(hp->Path_elems()->at(1));
  ASSERT_NE(bs, nullptr);
  EXPECT_EQ(bs->VpiName(), "g");
  EXPECT_EQ(constValue(bs->VpiIndex()), 3);
  EXPECT_NE(any_cast<const typespec_member*>(bs->Actual_group()), nullptr);
  // fa(1)(2)(3): one select of both indices.
  hp = path(4, "fa(1)[2][3]", "fa", 2);
  ASSERT_NE(hp, nullptr);
  const var_select* vs = any_cast<const var_select*>(hp->Path_elems()->at(1));
  ASSERT_NE(vs, nullptr);
  ASSERT_EQ(vs->Exprs()->size(), 2u);
  EXPECT_EQ(constValue(vs->Exprs()->at(0)), 2);
  EXPECT_EQ(constValue(vs->Exprs()->at(1)), 3);
  // f0(2), f0 having no parameter: an index of its result, not an actual.
  hp = path(5, "f0[2]", "f0", 2);
  ASSERT_NE(hp, nullptr);
  fc = any_cast<const func_call*>(hp->Path_elems()->at(0));
  EXPECT_TRUE(fc->Tf_call_args() == nullptr || fc->Tf_call_args()->empty());
  bs = any_cast<const bit_select*>(hp->Path_elems()->at(1));
  ASSERT_NE(bs, nullptr);
  EXPECT_EQ(constValue(bs->VpiIndex()), 2);
  // fa(n)(2)(7 downto 4): the slice is the select's last expression.
  hp = path(6, "fa(n)[2](7 downto 4)", "fa", 2);
  ASSERT_NE(hp, nullptr);
  vs = any_cast<const var_select*>(hp->Path_elems()->at(1));
  ASSERT_NE(vs, nullptr);
  ASSERT_EQ(vs->Exprs()->size(), 2u);
  EXPECT_EQ(constValue(vs->Exprs()->at(0)), 2);
  ps = any_cast<const part_select*>(vs->Exprs()->at(1));
  ASSERT_NE(ps, nullptr);
  EXPECT_EQ(constValue(ps->Left_range()), 7);
  // bit'image(a)(2): of the attribute's value.
  hp = any_cast<const hier_path*>(m->Cont_assigns()->at(7)->Rhs());
  ASSERT_NE(hp, nullptr);
  EXPECT_EQ(hp->VpiName(), "bit'image(a)[2]");
  ASSERT_EQ(hp->Path_elems()->size(), 2u);
  const attribute_name* an =
      any_cast<const attribute_name*>(hp->Path_elems()->at(0));
  ASSERT_NE(an, nullptr);
  EXPECT_EQ(an->VpiName(), "image");
  bs = any_cast<const bit_select*>(hp->Path_elems()->at(1));
  ASSERT_NE(bs, nullptr);
  EXPECT_EQ(constValue(bs->VpiIndex()), 2);
  // sv.get(3): an index of what the method returns.
  hp = any_cast<const hier_path*>(m->Cont_assigns()->at(8)->Rhs());
  ASSERT_NE(hp, nullptr);
  ASSERT_EQ(hp->Path_elems()->size(), 2u);
  const method_func_call* mc =
      any_cast<const method_func_call*>(hp->Path_elems()->at(0));
  ASSERT_NE(mc, nullptr);
  EXPECT_EQ(mc->VpiName(), "get");
  EXPECT_TRUE(mc->Tf_call_args() == nullptr || mc->Tf_call_args()->empty());
  bs = any_cast<const bit_select*>(hp->Path_elems()->at(1));
  ASSERT_NE(bs, nullptr);
  EXPECT_EQ(constValue(bs->VpiIndex()), 3);
  // bit'image(a)'length: the attribute of the attribute's value.
  an = any_cast<const attribute_name*>(m->Cont_assigns()->at(9)->Rhs());
  ASSERT_NE(an, nullptr);
  EXPECT_EQ(an->VpiName(), "length");
  an = any_cast<const attribute_name*>(an->Prefix());
  ASSERT_NE(an, nullptr);
  EXPECT_EQ(an->VpiName(), "image");

  // alias img : string is bit'image(b);  img(2) is bit'image(b)(2).
  const function* second = nullptr;
  ASSERT_NE(m->Task_funcs(), nullptr);
  for (const task_func* tf : *m->Task_funcs())
    if (tf->VpiName() == "second") second = any_cast<const function*>(tf);
  ASSERT_NE(second, nullptr);
  ASSERT_NE(second->Stmt(), nullptr);
  const any* st = second->Stmt();
  if (const begin* b = any_cast<const begin*>(st)) {
    ASSERT_NE(b->Stmts(), nullptr);
    st = b->Stmts()->back();
  }
  const return_stmt* rs = any_cast<const return_stmt*>(st);
  ASSERT_NE(rs, nullptr);
  const hier_path* img = any_cast<const hier_path*>(rs->VpiCondition());
  ASSERT_NE(img, nullptr);
  ASSERT_EQ(img->Path_elems()->size(), 2u);
  EXPECT_NE(any_cast<const attribute_name*>(img->Path_elems()->at(0)), nullptr);
  bs = any_cast<const bit_select*>(img->Path_elems()->at(1));
  ASSERT_NE(bs, nullptr);
  EXPECT_EQ(constValue(bs->VpiIndex()), 2);

  // The subtype of each head, when it gives the range the selections index:
  // fv(1) folds to a bit_vector(7 downto 0), and fv(n) returns its local r
  // of that subtype; f0's x"A5" starts at natural'left, ascending.
  auto headTs = [&](size_t k) -> const typespec* {
    const hier_path* p =
        any_cast<const hier_path*>(m->Cont_assigns()->at(k)->Rhs());
    if (p == nullptr) return nullptr;
    const expr* head = any_cast<const expr*>(p->Path_elems()->at(0));
    return (head && head->Typespec()) ? head->Typespec()->Actual_typespec()
                                      : nullptr;
  };
  auto bounds = [&](size_t k) {
    const typespec* ts = headTs(k);
    const bit_typespec* bt = any_cast<const bit_typespec*>(ts);
    if (bt == nullptr || bt->Ranges() == nullptr || bt->Ranges()->size() != 1)
      return std::string("none");
    const range* rg = bt->Ranges()->front();
    return StrCat(constValue(rg->Left_expr()), ":",
                  constValue(rg->Right_expr()));
  };
  EXPECT_EQ(bounds(0), "7:0");
  EXPECT_EQ(bounds(2), "7:0");
  EXPECT_EQ(bounds(5), "0:7");
  // fr(a) is a record: nothing to index.  fa(n) has the constrained arr_t.
  EXPECT_EQ(headTs(1), nullptr);
  const array_typespec* at = any_cast<const array_typespec*>(headTs(6));
  ASSERT_NE(at, nullptr);
  EXPECT_EQ(at->VpiName(), "arr_t");
  // bit'image(a): a is no constant, the length of its image is not known.
  EXPECT_EQ(headTs(7), nullptr);
}

// The head of a value-headed path has the subtype of its value when the type
// of the call or the conversion leaves the bounds to the value and they are
// known (LRM 9.2.5, 9.3.6, 10.13): the selections index that range.  When
// they are not, the head has no typespec.
TEST(VhdlUhdmBuilder, SubtypeOfSelectedValue) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
  port (n : in natural; a : in bit; x : in bit_vector(7 downto 0);
        y : in bit_vector(3 downto 0); u : in bit_vector(3 to 6);
        o : out bit_vector(0 to 9); c1, c2 : out character);
end entity;
architecture rtl of top is
  subtype w8 is bit_vector(7 downto 0);
  function fc (v : bit_vector) return w8 is begin return v; end function;
  function cat (p, q : bit_vector) return bit_vector is
  begin
    return p & q;
  end function;
  function id (p : bit_vector) return bit_vector is
  begin
    return p;
  end function;
  function loc (k : natural; b : bit) return bit_vector is
    variable r : bit_vector(k - 1 downto 0) := (others => b);
  begin
    return r;
  end function;
  function two (s : bit; p : bit_vector) return bit_vector is
  begin
    if s = '1' then
      return p;
    end if;
    return "0000";
  end function;
  function lit return bit_vector is
  begin
    return x"A5";
  end function;
  function grow (p : bit_vector) return bit_vector is
  begin
    if p(p'left) = '1' then
      return p & p;
    end if;
    return p;
  end function;
begin
  o(0) <= fc(u & u)(3);
  o(1) <= cat(x, y)(3);
  o(2) <= cat("1100", "0011")(3);
  o(3) <= id(u)(4);
  o(4) <= loc(6, a)(5);
  o(5) <= two(a, y)(1);
  o(6) <= lit(2);
  o(7) <= grow(u)(4);
  o(8) <= bit_vector(x(6 downto 3))(5);
  o(9) <= id(x(5 downto 2))(3);
  c1 <= integer'image(42)(1);
  c2 <= integer'image(n)(1);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  ASSERT_NE(m->Cont_assigns(), nullptr);
  ASSERT_EQ(m->Cont_assigns()->size(), 12u);
  // "left:right" of the head of the k-th assignment's value, of a typespec
  // of class T named `type`; "none" without one.
  auto bounds = [&](size_t k, std::string_view type) -> std::string {
    const hier_path* hp =
        any_cast<const hier_path*>(m->Cont_assigns()->at(k)->Rhs());
    if (hp == nullptr || hp->Path_elems() == nullptr) return "no path";
    const expr* head = any_cast<const expr*>(hp->Path_elems()->at(0));
    if (head == nullptr) return "no head";
    if (head->Typespec() == nullptr) return "none";
    const typespec* ts = head->Typespec()->Actual_typespec();
    if (ts == nullptr || ts->VpiName() != type) return "other type";
    const VectorOfrange* rs = nullptr;
    if (const bit_typespec* bt = any_cast<const bit_typespec*>(ts))
      rs = bt->Ranges();
    else if (const array_typespec* at = any_cast<const array_typespec*>(ts))
      rs = at->Ranges();
    if (rs == nullptr || rs->size() != 1) return "no range";
    return StrCat(constValue(rs->front()->Left_expr()), ":",
                  constValue(rs->front()->Right_expr()));
  };
  // The return type's own subtype.
  EXPECT_EQ(bounds(0, "w8"), "7:0");
  // p & q: from natural'left, ascending, of the operands' lengths.
  EXPECT_EQ(bounds(1, "bit_vector"), "0:11");
  EXPECT_EQ(bounds(2, "bit_vector"), "0:7");
  // A formal of an unconstrained type has its actual's bounds.
  EXPECT_EQ(bounds(3, "bit_vector"), "3:6");
  // A local of a constrained subtype; k is a constant of the call.
  EXPECT_EQ(bounds(4, "bit_vector"), "5:0");
  // y (3 downto 0) or "0000" (0 to 3): not one subtype.
  EXPECT_EQ(bounds(5, "bit_vector"), "none");
  EXPECT_EQ(bounds(6, "bit_vector"), "0:7");
  // Its length depends on the value of p.
  EXPECT_EQ(bounds(7, "bit_vector"), "none");
  // A conversion to an unconstrained type keeps the operand's bounds, and
  // a slice has the bounds it selects.
  EXPECT_EQ(bounds(8, "bit_vector"), "6:3");
  EXPECT_EQ(bounds(9, "bit_vector"), "5:2");
  // integer'image(42) is "42", a string (1 to 2); n has no value.
  EXPECT_EQ(bounds(10, "string"), "1:2");
  EXPECT_EQ(bounds(11, "string"), "none");
  const hier_path* img =
      any_cast<const hier_path*>(m->Cont_assigns()->at(10)->Rhs());
  ASSERT_NE(img, nullptr);
  const array_typespec* st = any_cast<const array_typespec*>(
      static_cast<const expr*>(img->Path_elems()->at(0))
          ->Typespec()
          ->Actual_typespec());
  ASSERT_NE(st, nullptr);
  ASSERT_NE(st->Elem_typespec(), nullptr);
  EXPECT_EQ(st->Elem_typespec()->Actual_typespec()->VpiName(), "character");
  // A conversion that is no head keeps its type as written.
  const operation* cast = any_cast<const operation*>(static_cast<const expr*>(
      any_cast<const hier_path*>(m->Cont_assigns()->at(8)->Rhs())
          ->Path_elems()
          ->at(0)));
  ASSERT_NE(cast, nullptr);
  EXPECT_EQ(cast->VpiOpType(), vpiCastOp);
}

// a(b) and a(1 to 2), a a function without parameters and b a subtype
// declared with a range (GhdlGna bug08/paren9): slices of the value a
// returns, "hello", a string (1 to 5).
TEST(VhdlUhdmBuilder, SliceOfCallValue) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity paren9 is
end paren9;
architecture behav of paren9 is
begin
  process
    function a return string is
    begin
      return "hello";
    end a;
    subtype b is natural range 1 to 2;
  begin
    assert a(b) = "he";
    assert a(1 to 2) = "he";
    wait;
  end process;
end behav;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@paren9");
  ASSERT_NE(m, nullptr);
  ASSERT_NE(m->Process(), nullptr);
  // A process that ends in its only wait runs once: an initial, without
  // the wait.
  ASSERT_NE(any_cast<const initial*>(m->Process()->at(0)), nullptr);
  const begin* b = any_cast<const begin*>(m->Process()->at(0)->Stmt());
  ASSERT_NE(b, nullptr);
  ASSERT_NE(b->Stmts(), nullptr);
  ASSERT_EQ(b->Stmts()->size(), 2u);
  for (size_t k = 0; k < 2; k++) {
    SCOPED_TRACE(k);
    const immediate_assert* ia =
        any_cast<const immediate_assert*>(b->Stmts()->at(k));
    ASSERT_NE(ia, nullptr);
    const operation* eq = any_cast<const operation*>(ia->Expr());
    ASSERT_NE(eq, nullptr);
    const hier_path* hp = any_cast<const hier_path*>(eq->Operands()->at(0));
    ASSERT_NE(hp, nullptr);
    EXPECT_EQ(hp->VpiName(), "a(1 to 2)");
    ASSERT_EQ(hp->Path_elems()->size(), 2u);
    const func_call* fc = any_cast<const func_call*>(hp->Path_elems()->at(0));
    ASSERT_NE(fc, nullptr);
    EXPECT_EQ(fc->VpiName(), "a");
    ASSERT_NE(fc->Typespec(), nullptr);
    const array_typespec* st =
        any_cast<const array_typespec*>(fc->Typespec()->Actual_typespec());
    ASSERT_NE(st, nullptr);
    EXPECT_EQ(st->VpiName(), "string");
    ASSERT_NE(st->Ranges(), nullptr);
    ASSERT_EQ(st->Ranges()->size(), 1u);
    EXPECT_EQ(constValue(st->Ranges()->front()->Left_expr()), 1);
    EXPECT_EQ(constValue(st->Ranges()->front()->Right_expr()), 5);
    // The slice is of the value itself: a part_select without a name.
    const part_select* ps =
        any_cast<const part_select*>(hp->Path_elems()->at(1));
    ASSERT_NE(ps, nullptr);
    EXPECT_TRUE(ps->VpiName().empty());
    EXPECT_EQ(constValue(ps->Left_range()), 1);
    EXPECT_EQ(constValue(ps->Right_range()), 2);
  }
}

// to_unsigned(n, 8)(3): the sized conversions of the IEEE packages return
// (size - 1 downto 0) whatever the value converted, as those packages
// define them; std_logic_1164's conversions (x'length - 1 downto 0).
TEST(VhdlUhdmBuilder, SubtypeOfSelectedIeeeValue) {
  const fs::path ieee =
      FileSystem::getProgramPath().parent_path() / "pkg" / "ieee" / "ieee.uhdm";
  if (!fs::exists(ieee)) GTEST_SKIP() << "no " << ieee << " (PrecompileIEEE)";
  VhdlDesign::Options options;
  options.precompiledLibrary = "ieee";
  options.precompiledUhdm = ieee;
  VhdlDesign d({{"top.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
entity top is
  port (n : in natural; x : in std_logic_vector(7 downto 0);
        y : in std_logic_vector(3 downto 0); b : in bit_vector(0 to 2);
        o : out std_logic_vector(0 to 5));
end entity;
architecture rtl of top is
begin
  o(0) <= to_unsigned(n, 8)(3);
  o(1) <= to_unsigned(5, 8)(2);
  o(2) <= unsigned(x)(3);
  o(3) <= std_logic_vector(resize(unsigned(y), 6))(5);
  o(4) <= to_stdulogicvector(b)(1);
  o(5) <= resize(signed(y), n)(1);
end architecture;
)"}},
               {}, options);
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  ASSERT_NE(m->Cont_assigns(), nullptr);
  ASSERT_EQ(m->Cont_assigns()->size(), 6u);
  auto bounds = [&](size_t k) -> std::string {
    const hier_path* hp =
        any_cast<const hier_path*>(m->Cont_assigns()->at(k)->Rhs());
    if (hp == nullptr || hp->Path_elems() == nullptr) return "no path";
    const expr* head = any_cast<const expr*>(hp->Path_elems()->at(0));
    if (head == nullptr) return "no head";
    if (head->Typespec() == nullptr) return "none";
    const logic_typespec* lt =
        any_cast<const logic_typespec*>(head->Typespec()->Actual_typespec());
    if (lt == nullptr || lt->Ranges() == nullptr || lt->Ranges()->size() != 1)
      return "no range";
    return StrCat(constValue(lt->Ranges()->front()->Left_expr()), ":",
                  constValue(lt->Ranges()->front()->Right_expr()));
  };
  EXPECT_EQ(bounds(0), "7:0");
  EXPECT_EQ(bounds(1), "7:0");
  EXPECT_EQ(bounds(2), "7:0");
  EXPECT_EQ(bounds(3), "5:0");
  EXPECT_EQ(bounds(4), "2:0");
  // The size is no constant.
  EXPECT_EQ(bounds(5), "none");
}

// a(1)(2), r.m(1)(2), r.m(1)(7 downto 4): every index of an element of an
// array of arrays is kept, in one var_select.  The select of the first index
// was replaced by that of the second: a(1)(2) read a(2).
TEST(VhdlUhdmBuilder, IndexOfIndexedElement) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
  port (o1, o2, o3 : out bit; w1, w2 : out bit_vector(3 downto 0));
end entity;
architecture rtl of top is
  type arr_t is array (0 to 3) of bit_vector(7 downto 0);
  type rec_t is record
    m : arr_t;
  end record;
  signal ar : arr_t;
  signal r : rec_t;
begin
  o1 <= ar(1)(2);
  o2 <= r.m(1)(2);
  w1 <= r.m(1)(7 downto 4);
  w2 <= ar(1)(7 downto 4);
  o3 <= ar(1)(7 downto 4)(5);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@top");
  ASSERT_NE(m, nullptr);
  ASSERT_NE(m->Cont_assigns(), nullptr);
  ASSERT_EQ(m->Cont_assigns()->size(), 5u);
  const var_select* vs =
      any_cast<const var_select*>(m->Cont_assigns()->at(0)->Rhs());
  ASSERT_NE(vs, nullptr);
  EXPECT_EQ(vs->VpiName(), "ar");
  ASSERT_EQ(vs->Exprs()->size(), 2u);
  EXPECT_EQ(constValue(vs->Exprs()->at(0)), 1);
  EXPECT_EQ(constValue(vs->Exprs()->at(1)), 2);

  const hier_path* hp =
      any_cast<const hier_path*>(m->Cont_assigns()->at(1)->Rhs());
  ASSERT_NE(hp, nullptr);
  EXPECT_EQ(hp->VpiName(), "r.m[1][2]");
  ASSERT_EQ(hp->Path_elems()->size(), 2u);
  vs = any_cast<const var_select*>(hp->Path_elems()->at(1));
  ASSERT_NE(vs, nullptr);
  EXPECT_EQ(vs->VpiName(), "m");
  EXPECT_NE(any_cast<const typespec_member*>(vs->Actual_group()), nullptr);
  ASSERT_EQ(vs->Exprs()->size(), 2u);
  EXPECT_EQ(constValue(vs->Exprs()->at(0)), 1);
  EXPECT_EQ(constValue(vs->Exprs()->at(1)), 2);

  hp = any_cast<const hier_path*>(m->Cont_assigns()->at(2)->Rhs());
  ASSERT_NE(hp, nullptr);
  ASSERT_EQ(hp->Path_elems()->size(), 2u);
  vs = any_cast<const var_select*>(hp->Path_elems()->at(1));
  ASSERT_NE(vs, nullptr);
  EXPECT_EQ(vs->VpiName(), "m");
  ASSERT_EQ(vs->Exprs()->size(), 2u);
  EXPECT_EQ(constValue(vs->Exprs()->at(0)), 1);
  const part_select* ps = any_cast<const part_select*>(vs->Exprs()->at(1));
  ASSERT_NE(ps, nullptr);
  EXPECT_EQ(constValue(ps->Left_range()), 7);
  EXPECT_EQ(constValue(ps->Right_range()), 4);

  vs = any_cast<const var_select*>(m->Cont_assigns()->at(3)->Rhs());
  ASSERT_NE(vs, nullptr);
  ASSERT_EQ(vs->Exprs()->size(), 2u);
  EXPECT_NE(any_cast<const part_select*>(vs->Exprs()->at(1)), nullptr);

  // An index of a slice is an index of what it is a slice of.
  vs = any_cast<const var_select*>(m->Cont_assigns()->at(4)->Rhs());
  ASSERT_NE(vs, nullptr);
  ASSERT_EQ(vs->Exprs()->size(), 2u);
  EXPECT_EQ(constValue(vs->Exprs()->at(0)), 1);
  EXPECT_EQ(constValue(vs->Exprs()->at(1)), 5);
}

// for c in 'X' to 'Z' generate: one scope per character, the parameter
// being of type character and having the character's position.
TEST(VhdlUhdmBuilder, GenerateOverCharacters) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
end entity;
architecture rtl of top is
  signal s : bit;
begin
  g : for c in 'X' to 'Z' generate
    s <= '1';
  end generate;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Gen_scope_arrays(), nullptr);
  ASSERT_EQ(top->Gen_scope_arrays()->size(), 3u);
  for (int64_t i = 0; i < 3; i++) {
    const gen_scope_array* ga = top->Gen_scope_arrays()->at(i);
    EXPECT_EQ(ga->VpiName(), StrCat("g[", 88 + i, "]"));
    const gen_scope* gs = ga->Gen_scopes()->at(0);
    ASSERT_NE(gs->Param_assigns(), nullptr);
    const param_assign* pa = gs->Param_assigns()->at(0);
    EXPECT_EQ(constValue(pa->Rhs()), 88 + i);
    const parameter* p = any_cast<const parameter*>(pa->Lhs());
    ASSERT_NE(p, nullptr);
    ASSERT_NE(p->Typespec(), nullptr);
    ASSERT_NE(p->Typespec()->Actual_typespec(), nullptr);
    EXPECT_EQ(p->Typespec()->Actual_typespec()->VpiName(), "character");
  }
}

// x'element'length, x an alias of an external name: the attribute of what
// the first attribute denotes.  Folded when the subtype indication of the
// external name gives the element its bounds.
TEST(VhdlUhdmBuilder, AttributeOfAttributeOfExternalName) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  type vv is array (natural range <>) of bit_vector;
end package;
use work.p.all;
entity sub is
end entity;
architecture rtl of sub is
  signal ram : vv(0 to 3)(7 downto 0);
begin
end architecture;
use work.p.all;
entity top is
end entity;
architecture rtl of top is
  alias open_ram is << signal u.ram : vv >>;
  alias sized_ram is << signal u.ram : vv(0 to 3)(7 downto 0) >>;
  constant w1 : natural := open_ram'element'length;
  constant w2 : natural := sized_ram'element'length;
begin
  u : entity work.sub;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  EXPECT_EQ(paramValue(top, "w2"), 8);
  const param_assign* pa = findNamedLhs(top->Param_assigns(), "w1");
  ASSERT_NE(pa, nullptr);
  const attribute_name* an = any_cast<const attribute_name*>(pa->Rhs());
  ASSERT_NE(an, nullptr);
  EXPECT_EQ(an->VpiName(), "length");
  an = any_cast<const attribute_name*>(an->Prefix());
  ASSERT_NE(an, nullptr);
  EXPECT_EQ(an->VpiName(), "element");
  const hier_path* hp = any_cast<const hier_path*>(an->Prefix());
  ASSERT_NE(hp, nullptr);
  EXPECT_TRUE(hp->VpiExternalName());
}

// cfg'a, an attribute a configuration specifies for itself, read in one of
// its bindings: the specification is not kept, and the name is reported
// rather than left as a reference to nothing.
TEST(VhdlUhdmBuilder, AttributeOfConfigurationIsReported) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package pk is
  attribute a1 : integer;
end package;
entity leaf is
  generic (g : integer := 0);
  port (o : out integer);
end entity;
architecture rtl of leaf is
begin
  o <= g;
end architecture;
entity top is
  port (o : out integer);
end entity;
architecture rtl of top is
  component leaf is
    generic (g : integer := 0);
    port (o : out integer);
  end component;
begin
  u : leaf port map (o => o);
end architecture;
use work.pk.all;
configuration cfg of top is
  attribute a1 of cfg : configuration is 5;
  for rtl
    for u : leaf
      use entity work.leaf(rtl) generic map (g => cfg'a1);
    end for;
  end for;
end configuration;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_GE(d.errors(), 1u);
}

TEST(VhdlUhdmBuilder, UnsupportedIsReported) {
  // A generic subprogram that maps its own generics is not modelled yet:
  // reported, not dropped silently.
  VhdlDesign d(std::vector<std::string_view>{R"(
entity e is
end entity;
architecture a of e is
  function f generic (n : integer) generic map (n => 1) (x : integer)
    return integer is
  begin
    return x + n;
  end function;
begin
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_GT(d.errors(), 0);
}

// A generic of a component the instance leaves unassociated has the
// default the component declares, and the entity bound to the component
// takes it (LRM 6.5.6.2, 7.3.3): the entity's generic needs no default of
// its own, and the generate that reads it is decided.
TEST(VhdlUhdmBuilder, ComponentGenericDefaultReachesEntity) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity addern is
  generic (n : integer);
  port (a : in bit_vector(n - 1 downto 0); y : out bit_vector(n - 1 downto 0));
end entity;
architecture rtl of addern is
begin
  g : for i in 0 to n - 1 generate
    y(i) <= a(i);
  end generate;
end architecture;
entity top is
end entity;
architecture rtl of top is
  component add4
    generic (n : integer := 4);
    port (a : in bit_vector(n - 1 downto 0); y : out bit_vector(n - 1 downto 0));
  end component;
  component addern
    generic (n : integer := 3);
    port (a : in bit_vector(n - 1 downto 0); y : out bit_vector(n - 1 downto 0));
  end component;
  for all : add4 use entity work.addern;
  signal a4, y4 : bit_vector(3 downto 0);
  signal a3, y3 : bit_vector(2 downto 0);
  signal a2, y2 : bit_vector(1 downto 0);
begin
  u4 : add4 port map (a => a4, y => y4);
  u3 : addern port map (a => a3, y => y3);
  u2 : add4 generic map (n => 2) port map (a => a2, y => y2);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Modules(), nullptr);
  for (const auto& [label, n] : std::vector<std::pair<std::string, int64_t>>{
           {"u4", 4}, {"u3", 3}, {"u2", 2}}) {
    const module_inst* u = nullptr;
    for (const module_inst* m : *top->Modules())
      if (m->VpiName() == label) u = m;
    ASSERT_NE(u, nullptr) << label;
    EXPECT_EQ(paramValue(u, "n"), n) << label;
    ASSERT_NE(u->Gen_scope_arrays(), nullptr) << label;
    EXPECT_EQ(static_cast<int64_t>(u->Gen_scope_arrays()->size()), n) << label;
  }
}

// An impure function is evaluated for a constant when what it computes
// needs nothing but constants (`return s'length`).  One that reads a
// shared variable has no value at elaboration here: its generate is still
// reported, not decided.
TEST(VhdlUhdmBuilder, ImpureFunctionOfConstantsFolds) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
end entity;
architecture rtl of top is
  signal s : bit_vector(2 downto 0);
  impure function get_limit return integer is
  begin
    return s'length;
  end function;
  constant limit : integer := get_limit;
begin
  g : for i in 1 to limit generate
  end generate;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Gen_scope_arrays(), nullptr);
  EXPECT_EQ(top->Gen_scope_arrays()->size(), 3u);

  VhdlDesign shared(std::vector<std::string_view>{R"(
entity top is
end entity;
architecture rtl of top is
  shared variable counter : natural := 0;
  impure function get_id return natural is
  begin
    counter := counter + 1;
    return counter;
  end function;
  constant id : natural := get_id;
begin
  g : if id = 1 generate
  end generate;
end architecture;
)"});
  ASSERT_NE(shared.get(), nullptr);
  EXPECT_EQ(shared.errors(), 0u);
}

// A declarative part is elaborated in order (LRM 14.4.2.1): a constant
// initialized by an impure function that changes a shared variable of the
// part has the value of that call, there -- and every instance of the unit
// has a variable of its own (NvcRegress elab36; GHDL -frelaxed: 1 2 1 2).
TEST(VhdlUhdmBuilder, ImpureConstantsInElaborationOrder) {
  auto design = [](std::string_view between) {
    return StrCat(R"(
entity leaf is generic (id : natural); end entity;
architecture a of leaf is begin
  g1 : if id = 1 generate end generate;
  g2 : if id = 2 generate end generate;
  g3 : if id = 3 generate end generate;
end architecture;
entity mid is end entity;
architecture a of mid is
  shared variable counter : natural := 0;
  impure function get_id return natural is
  begin
    counter := counter + 1;
    return counter;
  end function;
  constant id1 : natural := get_id;
)",
                  between, R"(
  constant id2 : natural := get_id;
begin
  u1 : entity work.leaf generic map (id1);
  u2 : entity work.leaf generic map (id2);
end architecture;
entity top is end entity;
architecture a of top is begin
  m1 : entity work.mid;
  m2 : entity work.mid;
end architecture;
)");
  };
  // The full names of the generate scopes of `d`'s top.
  auto scopes = [](const VhdlDesign& d) {
    class Scopes : public UhdmListener {
     public:
      std::set<std::string> take() { return std::move(m_names); }
      void enterGen_scope_array(const gen_scope_array* g) override {
        m_names.insert(std::string(g->VpiFullName()));
      }

     private:
      std::set<std::string> m_names;
    } s;
    s.listenAny(d.get()->TopModules()->at(0));
    return s.take();
  };
  // Each constant one more than the last; each instance from 0.
  const std::string inOrder = design("");
  VhdlDesign d(std::vector<std::string_view>{inOrder});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  EXPECT_EQ(scopes(d),
            (std::set<std::string>{"work@top.m1.u1.g1", "work@top.m1.u2.g2",
                                   "work@top.m2.u1.g1", "work@top.m2.u2.g2"}));

  // One more such constant in between: id2 is 3.
  const std::string third = design("  constant x : natural := get_id;");
  VhdlDesign t(std::vector<std::string_view>{third});
  ASSERT_NE(t.get(), nullptr);
  EXPECT_EQ(t.errors(), 0u);
  ASSERT_NE(t.get()->TopModules(), nullptr);
  EXPECT_EQ(scopes(t).count("work@top.m1.u2.g3"), 1u);

  // A call the interpreter does not follow leaves the counter unknown:
  // id2 is not guessed (each leaf u2 reports its undecided generates).
  for (std::string_view unknown : {"  signal s : integer := get_id;",
                                   "  constant x : natural := get_id + 1;"}) {
    const std::string src = design(unknown);
    VhdlDesign u(std::vector<std::string_view>{src});
    ASSERT_NE(u.get(), nullptr);
    EXPECT_GT(u.errors(), 0u) << unknown;
    ASSERT_NE(u.get()->TopModules(), nullptr);
    for (const std::string& n : scopes(u))
      EXPECT_EQ(n.find(".u2."), std::string::npos) << unknown << ": " << n;
  }
}

// A real constant of a precompiled package (ieee.math_real's MATH_PI)
// has its value: an expression over it is static.
TEST(VhdlUhdmBuilder, PrecompiledRealConstantHasValue) {
  const fs::path ieee =
      FileSystem::getProgramPath().parent_path() / "pkg" / "ieee" / "ieee.uhdm";
  if (!fs::exists(ieee)) GTEST_SKIP() << "no " << ieee << " (PrecompileIEEE)";
  VhdlDesign::Options options;
  options.precompiledLibrary = "ieee";
  options.precompiledUhdm = ieee;
  options.args.emplace_back("-elabuhdm");
  VhdlDesign d({{"top.vhd", R"(
library ieee;
use ieee.math_real.all;
entity top is
end entity;
architecture rtl of top is
  function approx (x, y : real) return boolean is
  begin
    return abs(x - y) < 0.001;
  end function;
begin
  g_pi : if approx(MATH_PI, 3.14159) generate
  end generate;
  g_sin : if approx(sin(MATH_PI), 1.0) generate
  end generate;
end architecture;
)"}},
               {}, options);
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Gen_scope_arrays(), nullptr);
  ASSERT_EQ(top->Gen_scope_arrays()->size(), 1u);
  EXPECT_EQ(top->Gen_scope_arrays()->at(0)->VpiName(), "g_pi");
}

// A resolved bus declared in the entity, guarded by a signal `guard` the
// entity declares, and driven also by a process: the process drives a net
// of its own, a driver that is never disconnected, so every set of
// connected drivers includes it.
TEST(VhdlUhdmBuilder, ResolvedBusWithProcessDriver) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity top is
  function resfunc (s : bit_vector) return bit is
  begin
    for i in s'range loop
      if s(i) = '1' then
        return '1';
      end if;
    end loop;
    return '0';
  end function;
  subtype rbit is resfunc bit;
  signal sig : rbit bus;
  signal guard : boolean := false;
end entity;
architecture rtl of top is
begin
  l1 : block
  begin
    sig <= guarded '1';
  end block;
  p : process
  begin
    guard <= true;
    wait on sig;
    sig <= '0' after 10 ns;
    wait;
  end process;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  // The process's driver, and the assignment the process makes to it.
  EXPECT_NE(findNamed<net>(top->Nets(), "sig__driver1"), nullptr);
  const gen_scope_array* ga =
      findNamed<gen_scope_array>(top->Gen_scope_arrays(), "l1");
  ASSERT_NE(ga, nullptr);
  EXPECT_NE(findNamed<net>(ga->Gen_scopes()->at(0)->Nets(), "sig__driver0"),
            nullptr);
  // The resolution: resfunc((d0, d1)) under the entity's guard, else
  // resfunc((d1)) -- the process's driver is always connected.
  ASSERT_NE(top->Process(), nullptr);
  const if_else* ie = nullptr;
  std::vector<std::string> sets;
  std::string target;
  for (const process_stmt* p : *top->Process()) {
    const always* al = any_cast<const always*>(p);
    if (al != nullptr) ie = any_cast<const if_else*>(al->Stmt());
    if (ie != nullptr) break;
  }
  ASSERT_NE(ie, nullptr);
  const ref_obj* g = any_cast<const ref_obj*>(ie->VpiCondition());
  ASSERT_NE(g, nullptr);
  EXPECT_EQ(g->VpiFullName(), "work@top.guard");
  for (const any* st : {ie->VpiStmt(), ie->VpiElseStmt()}) {
    const assignment* as = any_cast<const assignment*>(st);
    ASSERT_NE(as, nullptr);
    target = std::string(as->Lhs()->VpiName());
    const func_call* fc = any_cast<const func_call*>(as->Rhs());
    ASSERT_NE(fc, nullptr);
    const operation* op = any_cast<const operation*>(fc->Tf_call_args()->at(0));
    ASSERT_NE(op, nullptr);
    std::string set;
    if (op->Operands())
      for (const any* o : *op->Operands())
        set += StrCat(set.empty() ? "" : ",", o->VpiName());
    sets.push_back(set);
  }
  EXPECT_EQ(target, "sig");
  EXPECT_EQ(sets, (std::vector<std::string>{"sig__driver0,sig__driver1",
                                            "sig__driver1"}));

  // A process with a local of the bus's name assigns that local, not the
  // bus: which one a target is is not told here, so the guarded assignment
  // is reported.
  VhdlDesign shadow(std::vector<std::string_view>{R"(
entity top is
  function resfunc (s : bit_vector) return bit is
  begin
    return '0';
  end function;
  subtype rbit is resfunc bit;
  signal sig : rbit bus;
  signal guard : boolean := false;
end entity;
architecture rtl of top is
begin
  sig <= guarded '1';
  p : process
    variable sig : bit;
  begin
    sig := '1';
    wait;
  end process;
end architecture;
)"});
  ASSERT_NE(shadow.get(), nullptr);
  EXPECT_EQ(shadow.errors(), 1u);
}

}  // namespace

// An instance of a unit nothing defines -- no VHDL entity, no
// SystemVerilog module -- is reported once, as SystemVerilog reports an
// undefined module; its partial associations are not reported one by one.
// An instance of a SystemVerilog module, or of an entity, is not.
TEST(VhdlUhdmBuilder, MissingUnitIsReported) {
  VhdlDesign d({{"top.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
entity leaf is
  port (a : in std_logic; y : out std_logic);
end entity;
architecture rtl of leaf is
begin
  y <= a;
end architecture;
library ieee;
use ieee.std_logic_1164.all;
entity top is
  port (a : in std_logic_vector(1 downto 0);
        y : out std_logic_vector(3 downto 0));
end entity;
architecture rtl of top is
  component gone is
    port (a : in std_logic; y : out std_logic);
  end component;
  component sv_buf is
    port (a : in std_logic; y : out std_logic);
  end component;
begin
  u0 : entity work.Missing_Sync port map (Input(0) => a(0), Output(0) => y(0));
  u1 : gone port map (a => a(1), y => y(1));
  u2 : sv_buf port map (a => a(0), y => y(2));
  u3 : entity work.leaf port map (a => a(1), y => y(3));
end architecture;
)"},
                {"sv.sv", R"(
module sv_buf(input logic a, output logic y);
  assign y = a;
endmodule
)"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  EXPECT_EQ(d.reports(ErrorDefinition::ELAB_NO_MODULE_DEFINITION),
            (std::vector<std::string>{"work.Missing_Sync", "gone"}));
  EXPECT_TRUE(d.reports(ErrorDefinition::UHDM_UNSUPPORTED_STMT).empty());
}

// v.f(s) => a: a method of the protected type of a shared variable as the
// conversion function of an output formal (GHDL issue400).  The port is
// connected to a net of its own type, and the actual driven with the
// method's call on that net.
TEST(VhdlUhdmBuilder, ProtectedMethodConvertsFormal) {
  VhdlDesign d(std::vector<std::string_view>{R"(
entity bb1 is
  port (s : out bit);
end entity;
architecture a of bb1 is
begin
  s <= '1';
end architecture;
entity e is
end entity;
architecture a of e is
  type p is protected
    function f(a : bit) return boolean;
  end protected;
  type p is protected body
    function f(a : bit) return boolean is begin return a = '1'; end function;
  end protected body;
  shared variable v : p;
  component bb1 is port (s : out bit); end component;
  signal s1 : boolean;
begin
  i1 : component bb1 port map (v.f(s) => s1);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  module_inst* top = findNamed<module_inst>(d.get()->TopModules(), "work@e");
  ASSERT_NE(top, nullptr);
  ASSERT_NE(top->Cont_assigns(), nullptr);
  const method_func_call* fc = nullptr;
  for (const cont_assign* ca : *top->Cont_assigns())
    if (const ref_obj* l = any_cast<const ref_obj*>(ca->Lhs());
        l && l->VpiName() == "s1")
      fc = any_cast<const method_func_call*>(ca->Rhs());
  ASSERT_NE(fc, nullptr);
  EXPECT_EQ(fc->VpiName(), "f");
  ASSERT_NE(fc->Function(), nullptr);
  const ref_obj* prefix = any_cast<const ref_obj*>(fc->Prefix());
  ASSERT_NE(prefix, nullptr);
  EXPECT_EQ(prefix->VpiName(), "v");
  ASSERT_NE(fc->Tf_call_args(), nullptr);
  ASSERT_EQ(fc->Tf_call_args()->size(), 1u);
  const ref_obj* arg = any_cast<const ref_obj*>(fc->Tf_call_args()->at(0));
  ASSERT_NE(arg, nullptr);
  EXPECT_EQ(arg->VpiName(), "i1__s");
  ASSERT_NE(top->Modules(), nullptr);
  port* s = findNamed<port>(top->Modules()->at(0)->Ports(), "s");
  ASSERT_NE(s, nullptr);
  const ref_obj* hc = any_cast<const ref_obj*>(s->High_conn());
  ASSERT_NE(hc, nullptr);
  EXPECT_EQ(hc->VpiName(), "i1__s");
}

// ">"(n, 1) in a condition: the operator a package overloads with a BIT
// result is not the one meant -- the context, of type BOOLEAN, resolves the
// overload by its result (LRM 12.5), so the generate is decided by the
// predefined ">" (GHDL issue1387).
TEST(VhdlUhdmBuilder, OperatorCallResolvedByResult) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package support_pkg is
  function ">" (l, r : integer) return bit;
end package;
package body support_pkg is
  function ">" (l, r : integer) return bit is
  begin
    if boolean'(l > r) then return '1'; else return '0'; end if;
  end function;
end package body;
use work.support_pkg.all;
entity e is
end entity;
architecture a of e is
  signal sov : bit_vector(0 to 21);
begin
  yes : if ">"(sov'length, 1) generate
  end generate;
  no : if ">"(sov'length, 100) generate
  end generate;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  module_inst* top = findNamed<module_inst>(d.get()->TopModules(), "work@e");
  ASSERT_NE(top, nullptr);
  ASSERT_NE(top->Gen_scope_arrays(), nullptr);
  ASSERT_EQ(top->Gen_scope_arrays()->size(), 1u);
  EXPECT_EQ(top->Gen_scope_arrays()->at(0)->VpiName(), "yes");
}

// alias w is work: a library by another name, in a use clause and in a
// selected name (GHDL issue652).
TEST(VhdlUhdmBuilder, LibraryAlias) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package p is
  constant N : integer := 5;
end package;
entity e is
  port (o : out integer);
end entity;
architecture a of e is
  alias w is work;
  use w.p.all;
  constant M : integer := w.p.N + 1;
begin
  g : if N + M = 11 generate
    o <= M;
  end generate;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  module_inst* top = findNamed<module_inst>(d.get()->TopModules(), "work@e");
  ASSERT_NE(top, nullptr);
  ASSERT_NE(top->Gen_scope_arrays(), nullptr);
  EXPECT_EQ(top->Gen_scope_arrays()->size(), 1u);
}

// The right-hand side of the concurrent assignment to `lhs`, or of the
// assignment to it in a process.
const expr* rhsOf(const module_inst* m, std::string_view lhs) {
  if (m->Cont_assigns())
    for (const cont_assign* ca : *m->Cont_assigns())
      if (ca->Lhs() && ca->Lhs()->VpiName() == lhs) return ca->Rhs();
  const expr* found = nullptr;
  std::function<void(const any*)> walk = [&](const any* o) {
    if (o == nullptr || found) return;
    if (const assignment* a = any_cast<const assignment*>(o)) {
      if (a->Lhs() && a->Lhs()->VpiName() == lhs)
        found = any_cast<const expr*>(a->Rhs());
      return;
    }
    if (const event_control* ec = any_cast<const event_control*>(o))
      walk(ec->Stmt());
    const VectorOfany* stmts = nullptr;
    if (const begin* b = any_cast<const begin*>(o)) stmts = b->Stmts();
    if (const named_begin* b = any_cast<const named_begin*>(o))
      stmts = b->Stmts();
    if (stmts)
      for (const any* st : *stmts) walk(st);
  };
  if (m->Process())
    for (const process_stmt* p : *m->Process())
      if (const always* a = any_cast<const always*>(p)) walk(a->Stmt());
  return found;
}

// The one operand of the conversion `rhs`.
const expr* convertedOperand(const expr* rhs) {
  const operation* op = any_cast<const operation*>(rhs);
  if (op == nullptr || op->VpiOpType() != vpiCastOp ||
      op->Operands() == nullptr || op->Operands()->size() != 1)
    return nullptr;
  return any_cast<const expr*>(op->Operands()->at(0));
}

// n(x) in an association list -- a conversion's operand, a call's actual --
// is read by the grammar as the conversion n of x whatever n denotes.  An
// object n is indexed, as it is outside a conversion: a variable, a signal,
// a constant, a port, a generic, a record element; a function n is called
// (GHDL issue2407: std_logic_vector(r(1)) was a call of a function r).
TEST(VhdlUhdmBuilder, IndexOfObjectInConversion) {
  VhdlDesign d(std::vector<std::string_view>{R"(
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
package p is
  type arr is array (1 to 3) of signed(1 downto 0);
  function f(x : integer) return std_logic_vector;
  constant k : arr := ("01", "10", "11");
end package;
package body p is
  function f(x : integer) return std_logic_vector is
  begin
    return std_logic_vector(to_unsigned(x, 2));
  end function;
end package body;
package p2 is
  function h(x : integer) return integer;
end package;
package body p2 is
  function h(x : integer) return integer is
  begin
    return x;
  end function;
end package body;
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
use work.p.all;
entity e is
  generic (g : arr := ("00", "01", "10"));
  port (pa : in arr; i : in integer range 1 to 3;
        y1, y2, y3, y4, y5, y6, y7, y9 : out std_logic_vector(1 downto 0);
        y8, y10 : out integer);
end entity;
architecture a of e is
  type signed_array is array (natural range <>) of signed;
  type rec is record
    arr : arr;
  end record;
  signal r : arr;
  signal r2 : signed_array(1 to 3)(1 downto 0);
  signal rc : rec;
begin
  y1 <= std_logic_vector(r(1));
  y2 <= std_logic_vector(r2(i));
  y3 <= std_logic_vector(pa(i));
  y4 <= std_logic_vector(g(2));
  y5 <= std_logic_vector(k(i));
  y6 <= std_logic_vector(rc.arr(1));
  y7 <= std_logic_vector(unsigned(f(i)));
  y8 <= to_integer(unsigned(r(i)));
  y10 <= to_integer(to_unsigned(work.p2.h(i), 4));
  process (all)
    variable v : arr;
  begin
    v := r;
    y9 <= std_logic_vector(v(i));
  end process;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top =
      findNamed<module_inst>(d.get()->TopModules(), "work@e");
  ASSERT_NE(top, nullptr);
  // y(n): the converted operand is n(...) selected of the object n.
  for (const auto& [y, n] :
       std::vector<std::pair<std::string, std::string>>{{"y1", "r"},
                                                        {"y2", "r2"},
                                                        {"y3", "pa"},
                                                        {"y4", "g"},
                                                        {"y5", "k"},
                                                        {"y9", "v"}}) {
    SCOPED_TRACE(y);
    const bit_select* bs =
        any_cast<const bit_select*>(convertedOperand(rhsOf(top, y)));
    ASSERT_NE(bs, nullptr);
    EXPECT_EQ(bs->VpiName(), n);
    EXPECT_NE(bs->Actual_group(), nullptr);
    ASSERT_NE(bs->VpiIndex(), nullptr);
  }
  EXPECT_EQ(
      constValue(any_cast<const bit_select*>(convertedOperand(rhsOf(top, "y1")))
                     ->VpiIndex()),
      1);
  // rc.arr(1): the record element, indexed.
  const hier_path* hp =
      any_cast<const hier_path*>(convertedOperand(rhsOf(top, "y6")));
  ASSERT_NE(hp, nullptr);
  ASSERT_EQ(hp->Path_elems()->size(), 2u);
  const bit_select* field =
      any_cast<const bit_select*>(hp->Path_elems()->back());
  ASSERT_NE(field, nullptr);
  EXPECT_EQ(field->VpiName(), "arr");
  EXPECT_EQ(constValue(field->VpiIndex()), 1);
  // unsigned(f(i)): a function stays a call, bound to it.
  const operation* u =
      any_cast<const operation*>(convertedOperand(rhsOf(top, "y7")));
  ASSERT_NE(u, nullptr);
  EXPECT_EQ(u->VpiOpType(), vpiCastOp);
  const func_call* fc = any_cast<const func_call*>(u->Operands()->at(0));
  ASSERT_NE(fc, nullptr);
  EXPECT_EQ(fc->VpiName(), "f");
  EXPECT_NE(fc->Function(), nullptr);
  // to_integer(unsigned(r(i))): nested, the index is still a select.
  const func_call* ti = any_cast<const func_call*>(rhsOf(top, "y8"));
  ASSERT_NE(ti, nullptr);
  EXPECT_EQ(ti->VpiName(), "to_integer");
  ASSERT_EQ(ti->Tf_call_args()->size(), 1u);
  const bit_select* ri = any_cast<const bit_select*>(
      convertedOperand(any_cast<const expr*>(ti->Tf_call_args()->at(0))));
  ASSERT_NE(ri, nullptr);
  EXPECT_EQ(ri->VpiName(), "r");
  // work.p2.h(i): a selected name is the function it selects, not whatever
  // `h` is visible here.
  const func_call* tu = nullptr;
  if (const func_call* outer = any_cast<const func_call*>(rhsOf(top, "y10")))
    tu = any_cast<const func_call*>(outer->Tf_call_args()->at(0));
  ASSERT_NE(tu, nullptr);
  EXPECT_EQ(tu->VpiName(), "to_unsigned");
  const func_call* h = any_cast<const func_call*>(tu->Tf_call_args()->at(0));
  ASSERT_NE(h, nullptr);
  EXPECT_EQ(h->VpiName(), "h");
  ASSERT_NE(h->Function(), nullptr);
  EXPECT_EQ(h->Function()->VpiFullName(), "work@p2.h");
}

// A signal hides a function of the same name a use clause makes visible,
// and a function hides a constant of the same name the same way (LRM 12.3,
// 12.4): n(x) in a conversion is what n denotes there.
TEST(VhdlUhdmBuilder, ObjectAndFunctionOfOneNameInConversion) {
  VhdlDesign d(std::vector<std::string_view>{R"(
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
package q is
  type arr is array (1 to 3) of signed(1 downto 0);
  function s(x : integer) return signed;
  constant t : arr := ("01", "10", "11");
end package;
package body q is
  function s(x : integer) return signed is
  begin
    return to_signed(x, 2);
  end function;
end package body;
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
use work.q.all;
entity e is
  port (i : in integer range 1 to 3;
        y1, y2 : out std_logic_vector(1 downto 0));
end entity;
architecture a of e is
  signal s : arr;
  function t(x : integer) return signed is
  begin
    return to_signed(x + 1, 2);
  end function;
begin
  y1 <= std_logic_vector(s(i));
  y2 <= std_logic_vector(t(i));
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top =
      findNamed<module_inst>(d.get()->TopModules(), "work@e");
  ASSERT_NE(top, nullptr);
  const bit_select* bs =
      any_cast<const bit_select*>(convertedOperand(rhsOf(top, "y1")));
  ASSERT_NE(bs, nullptr);
  EXPECT_EQ(bs->VpiName(), "s");
  EXPECT_NE(any_cast<const array_net*>(bs->Actual_group()), nullptr);
  const func_call* fc =
      any_cast<const func_call*>(convertedOperand(rhsOf(top, "y2")));
  ASSERT_NE(fc, nullptr);
  EXPECT_EQ(fc->VpiName(), "t");
  ASSERT_NE(fc->Function(), nullptr);
  EXPECT_EQ(fc->Function()->VpiFullName(), "work@e.t");
}

// The typespec of a net of a block.
const typespec* blockNetType(const gen_scope* gs, std::string_view name) {
  if (const net* n = findNamed<net>(gs->Nets(), name))
    return n->Typespec() ? n->Typespec()->Actual_typespec() : nullptr;
  if (const array_net* n = findNamed<array_net>(gs->Array_nets(), name))
    return n->Typespec() ? n->Typespec()->Actual_typespec() : nullptr;
  return nullptr;
}

// A port of an unconstrained type associated piece by piece has the
// subtype its pieces give (LRM 6.5.6.3, 6.5.7.1): the index range of the
// indices they associate, the element subtype of their actuals, and the
// subtype of a record element's actual for that element -- in a block and
// in an entity instance (nvc issue1366).
TEST(VhdlUhdmBuilder, PiecewisePortSubtype) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package pk is
  type axis_t is record
    data : bit_vector;
  end record;
  type axis_arr_t is array (natural range <>) of axis_t;
  view s_axis_v of axis_t is
    data : out;
  end view;
end package;
use work.pk.all;
entity ev is
  port (p : in bit_vector; q : in axis_arr_t; r : in axis_t;
        o1 : out bit_vector(1 downto 0); o2, o3 : out bit_vector(2 downto 0));
end entity;
architecture t of ev is
begin
  o1 <= p;
  o2 <= q(1).data;
  o3 <= r.data;
end architecture;
use work.pk.all;
entity top is
  port (a : in bit_vector(1 downto 0); b : in bit_vector(2 downto 0);
        y1, z1 : out bit_vector(1 downto 0);
        y2, y3, y4, z2, z3 : out bit_vector(2 downto 0));
end entity;
architecture t of top is
  signal s, v : axis_arr_t(0 to 1)(data(2 downto 0));
begin
  s(0).data <= b;
  s(1).data <= not b;
  b2 : block
    port (p : in bit_vector; q : in axis_arr_t; r : in axis_t);
    port map (p(1) => a(1), p(0) => a(0), q(0) => s(0), q(1) => s(1),
              r.data => b);
  begin
    y1 <= p;
    y2 <= q(1).data;
    y3 <= r.data;
  end block;
  bv : block
    port (w : view (s_axis_v) of axis_arr_t);
    port map (w(0) => v(0), w(1) => v(1));
  begin
    w(1).data <= b;
    w(0).data <= not b;
  end block;
  y4 <= v(1).data;
  u : entity work.ev
    port map (p(1) => a(1), p(0) => a(0), q(0) => s(0), q(1) => s(1),
              r.data => b, o1 => z1, o2 => z2, o3 => z3);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top =
      findNamed<module_inst>(d.get()->TopModules(), "work@top");
  ASSERT_NE(top, nullptr);
  ASSERT_NE(top->Gen_scope_arrays(), nullptr);
  const gen_scope* b2 = nullptr;
  const gen_scope* bv = nullptr;
  for (const gen_scope_array* ga : *top->Gen_scope_arrays()) {
    if (ga->VpiName() == "b2") b2 = ga->Gen_scopes()->at(0);
    if (ga->VpiName() == "bv") bv = ga->Gen_scopes()->at(0);
  }
  ASSERT_NE(b2, nullptr);
  ASSERT_NE(bv, nullptr);
  ASSERT_NE(top->Modules(), nullptr);
  const module_inst* u = findNamed<module_inst>(top->Modules(), "u");
  ASSERT_NE(u, nullptr);
  using Lookup = std::function<const typespec*(std::string_view)>;
  const std::vector<std::pair<std::string, Lookup>> scopes{
      {"block", [&](std::string_view n) { return blockNetType(b2, n); }},
      {"instance", [&](std::string_view n) { return netTypeOf(u, n); }}};
  for (const auto& [where, type] : scopes) {
    SCOPED_TRACE(where);
    // p(1) => a(1), p(0) => a(0): bit_vector(0 to 1), in the direction
    // of natural, as GHDL gives it ('left 0, 'ascending true).
    EXPECT_EQ(firstBounds(type("p")), "0:1");
    // q(0) => s(0), q(1) => s(1): axis_arr_t(0 to 1)(data(2 downto 0)).
    const typespec* q = type("q");
    EXPECT_EQ(firstBounds(q), "0:1");
    EXPECT_EQ(firstBounds(memberType(elemType(q), "data")), "2:0");
    // r.data => b: axis_t(data(2 downto 0)).
    EXPECT_EQ(firstBounds(memberType(type("r"), "data")), "2:0");
  }
  // view (s_axis_v) of axis_arr_t, w(0) => v(0), w(1) => v(1).
  const typespec* w = blockNetType(bv, "w");
  EXPECT_EQ(firstBounds(w), "0:1");
  EXPECT_EQ(firstBounds(memberType(elemType(w), "data")), "2:0");
}

// The pieces of one port that disagree on its element subtype: the first
// gives it, and an actual of another length is reported, as GHDL does
// ("length of actual doesn't match length of formal").  One of the same
// length in the other direction is converted, not reported (GHDL
// issue2955).
TEST(VhdlUhdmBuilder, PiecewisePortElementMismatch) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package pk is
  type axis_t is record
    data : bit_vector;
  end record;
  type axis_arr_t is array (natural range <>) of axis_t;
end package;
use work.pk.all;
entity top is
  port (y : out bit_vector(2 downto 0));
end entity;
architecture t of top is
  signal s : axis_arr_t(0 to 1)(data(2 downto 0));
  signal w : axis_t(data(3 downto 0));
  signal x : axis_t(data(0 to 2));
begin
  b2 : block
    port (q : in axis_arr_t);
    port map (q(0) => s(0), q(1) => w);
  begin
    y <= q(0).data;
  end block;
  b3 : block
    port (q : in axis_arr_t);
    port map (q(0) => s(0), q(1) => x);
  begin
  end block;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 1);
}

// Overloads that differ only in their result type (LRM 12.5): the context
// picks one -- an assignment's target, a qualified expression's type mark
// (here an alias of integer), a return statement's function.  The calls
// of pop(queue) in p's own pop(queue) return msg_t were bound to that
// function itself, a recursion the source does not have, whose evaluation
// overflowed the stack (and ran VUnit's com_types_pkg out of memory).
TEST(VhdlUhdmBuilder, OverloadByResultType) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package q is
  type queue_t is record
    h : natural;
  end record;
  alias val_t is integer;
  impure function pop(queue : queue_t) return integer;
  impure function pop(queue : queue_t) return character;
end package;
package body q is
  impure function pop(queue : queue_t) return integer is
  begin
    return queue.h;
  end function;
  impure function pop(queue : queue_t) return character is
  begin
    return 'a';
  end function;
end package body;
use work.q.all;
package p is
  type status_t is (ok, bad);
  type msg_t is record
    id     : natural;
    status : status_t;
  end record;
  impure function pop(queue : queue_t) return msg_t;
  impure function first(queue : queue_t) return character;
end package;
package body p is
  impure function pop(queue : queue_t) return msg_t is
    variable ret_val : msg_t;
  begin
    ret_val.id := pop(queue);
    ret_val.status := status_t'val(val_t'(pop(queue)));
    return ret_val;
  end function;
  impure function first(queue : queue_t) return character is
  begin
    return pop(queue);
  end function;
end package body;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const package* p = findNamed<package>(d.get()->AllPackages(), "p");
  ASSERT_NE(p, nullptr);
  ASSERT_NE(p->Task_funcs(), nullptr);
  // The result type of the function each call of pop is bound to, by the
  // function that makes the call.
  class Pops : public UhdmListener {
   public:
    explicit Pops(const task_func* caller) : m_caller(caller) {}
    const std::vector<std::string>& results() const { return m_results; }
    void enterFunc_call(const func_call* c) override {
      if (c->VpiName() != "pop" || !m_seen.insert(c).second) return;
      // Not the calls of a callee the walk reaches through the binding.
      const any* in = c->VpiParent();
      while (in && any_cast<const task_func*>(in) == nullptr)
        in = in->VpiParent();
      if (in != m_caller) return;
      const function* f = c->Function();
      const package* owner =
          f ? any_cast<const package*>(f->VpiParent()) : nullptr;
      const typespec* ts = f && f->Return() && f->Return()->Typespec()
                               ? f->Return()->Typespec()->Actual_typespec()
                               : nullptr;
      m_results.push_back(StrCat(owner ? owner->VpiName() : "?", ".",
                                 ts ? ts->VpiName() : "?"));
    }

   private:
    const task_func* m_caller;
    std::vector<std::string> m_results;
    std::set<const func_call*> m_seen;
  };
  std::map<std::string, std::vector<std::string>> byCaller;
  for (task_func* tf : *p->Task_funcs()) {
    Pops pops(tf);
    pops.listenAny(tf);
    byCaller[std::string(tf->VpiName())] = pops.results();
  }
  EXPECT_EQ(byCaller["pop"],
            (std::vector<std::string>{"q.integer", "q.integer"}));
  EXPECT_EQ(byCaller["first"], std::vector<std::string>{"q.character"});
}

// A generic package instantiated as a library unit of another library than
// work, `package g_bool is new work.g ...` analyzed into mylib: work is
// mylib there (LRM 13.2), and the instance declares g's protected type
// with T bound (OSVVM's SetGetBoundedPkg_Instances).  So is a selected
// name `work.rb.small_t` written as an index constraint (OSVVM's
// CovBinType(work.RandomBasePkg.NULL_RANGE_TYPE)).
TEST(VhdlUhdmBuilder, LibraryUnitsNameTheirLibraryWork) {
  VhdlDesign d({{"mylib/g.vhd", R"(
package g is
  generic (
    type T;
    init : T
  );
  type PType is protected
    procedure Set(A : T);
    impure function Get return T;
  end protected PType;
end package;
package body g is
  type PType is protected body
    variable v : T := init;
    procedure Set(A : T) is
    begin
      v := A;
    end procedure;
    impure function Get return T is
    begin
      return v;
    end function;
  end protected body PType;
end package body;
)"},
                {"mylib/i.vhd", R"(
package g_bool is new work.g
  generic map (
    T    => boolean,
    init => false
  );
)"},
                {"mylib/rb.vhd", R"(
package rb is
  constant NULL_STRING : string := "";
  subtype NULL_RANGE_T is integer range NULL_STRING'range;
  subtype SMALL_T is integer range 0 to 2;
end package;
)"},
                {"mylib/c.vhd", R"(
package c is
  type rec_t is record
    a : integer;
    b : integer;
  end record;
  type arr_t is array (natural range <>) of rec_t;
  constant NONE  : arr_t(work.rb.NULL_RANGE_T) := (others => (a => 1, b => 2));
  constant THREE : arr_t(work.rb.SMALL_T) := (others => (a => 1, b => 2));
end package;
)"},
                {"top.vhd", R"(
library mylib;
use mylib.g_bool.all;
entity top is
  port (o : out boolean; n : out natural);
end entity;
architecture a of top is
  shared variable flag : PType;
begin
  process
  begin
    flag.Set(true);
    o <= flag.Get;
    n <= mylib.c.THREE'length + mylib.c.NONE'length;
    wait;
  end process;
end architecture;
)"}},
               "library mylib mylib/*.vhd;\n");
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  const package* inst = findNamed<package>(d.get()->AllPackages(), "g_bool");
  ASSERT_NE(inst, nullptr);
  EXPECT_EQ(inst->VpiLibrary(), "mylib");
  const package* c = findNamed<package>(d.get()->AllPackages(), "c");
  ASSERT_NE(c, nullptr);
  ASSERT_NE(c->Parameters(), nullptr);
  auto bounds = [&](std::string_view name) {
    const parameter* pm = findNamed<parameter>(c->Parameters(), name);
    const array_typespec* at =
        pm && pm->Typespec()
            ? any_cast<const array_typespec*>(pm->Typespec()->Actual_typespec())
            : nullptr;
    if (at == nullptr || at->Ranges() == nullptr || at->Ranges()->size() != 1)
      return std::pair<int64_t, int64_t>{-1, -1};
    return std::pair<int64_t, int64_t>{
        constValue(at->Ranges()->at(0)->Left_expr()),
        constValue(at->Ranges()->at(0)->Right_expr())};
  };
  EXPECT_EQ(bounds("three"), (std::pair<int64_t, int64_t>{0, 2}));
  EXPECT_EQ(bounds("none"), (std::pair<int64_t, int64_t>{1, 0}));
}

// [label :] p(args);  A concurrent procedure call (LRM 11.4) is the process
// that calls p, then waits on the signals the actuals of its in and inout
// formals read: an always on those signals -- the longest static prefix of
// each, v(1) and v(0) rather than v -- or, with none, an initial.  With a
// label it parses as the instance of a component p and was reported as an
// undefined module (VHDL-93 ashenden ch_07_fg_07_15, nvc simp/cpcall).
TEST(VhdlUhdmBuilder, ConcurrentProcedureCall) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package pack is
  procedure proc;
end package;
package body pack is
  procedure proc is begin end procedure;
end package body;
use work.pack;
entity cp is
  port (a, b : in bit; y : out bit);
end entity;
architecture rtl of cp is
  procedure andp(signal x, z : in bit; signal o : out bit) is
  begin
    o <= x and z;
  end procedure;
  procedure clk(signal o : out bit; constant t : in time) is
  begin
    loop
      o <= '1'; wait for t;
      o <= '0'; wait for t;
    end loop;
  end procedure;
  signal c : bit;
  signal v : bit_vector(1 downto 0);
begin
  l1 : andp(a, b, y);
  andp(v(1), v(0), c);
  l2 : clk(c, 10 ns);
  x : pack.proc;
  postponed andp(o => y, z => b, x => a);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  EXPECT_TRUE(d.reports(ErrorDefinition::ELAB_NO_MODULE_DEFINITION).empty());
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Process(), nullptr);
  ASSERT_EQ(top->Process()->size(), 5u);
  // The sensitivity of process k and the procedure it calls, if it is an
  // always on an event control calling a bound procedure.
  auto sensitivity = [&](size_t k, std::string& callee) {
    std::vector<std::string> names;
    const always* a = any_cast<const always*>(top->Process()->at(k));
    const event_control* ec =
        a ? any_cast<const event_control*>(a->Stmt()) : nullptr;
    if (ec == nullptr) return names;
    if (const task_call* tc = any_cast<const task_call*>(ec->Stmt()))
      if (tc->Task()) callee = std::string(tc->Task()->VpiName());
    auto name = [](const any* x) {
      std::string n(x->VpiName());
      if (const bit_select* bs = any_cast<const bit_select*>(x))
        n += StrCat("(", constValue(bs->VpiIndex()), ")");
      return n;
    };
    const operation* op = any_cast<const operation*>(ec->VpiCondition());
    if (op == nullptr) {
      names.push_back(name(ec->VpiCondition()));
    } else if (op->VpiOpType() == vpiEventOrOp && op->Operands()) {
      for (const any* o : *op->Operands()) names.push_back(name(o));
    }
    return names;
  };
  std::string callee;
  EXPECT_EQ(sensitivity(0, callee), (std::vector<std::string>{"a", "b"}));
  EXPECT_EQ(callee, "andp");
  EXPECT_EQ(sensitivity(1, callee), (std::vector<std::string>{"v(1)", "v(0)"}));
  // Mode out and a constant: called once.
  for (size_t k : {2u, 3u}) {
    const initial* in = any_cast<const initial*>(top->Process()->at(k));
    ASSERT_NE(in, nullptr) << k;
    const task_call* tc = any_cast<const task_call*>(in->Stmt());
    ASSERT_NE(tc, nullptr) << k;
    ASSERT_NE(tc->Task(), nullptr) << k;
    EXPECT_EQ(tc->Task()->VpiName(), k == 2 ? "clk" : "proc");
  }
  callee.clear();
  EXPECT_EQ(sensitivity(4, callee), (std::vector<std::string>{"b", "a"}));
  EXPECT_EQ(callee, "andp");
  EXPECT_TRUE(top->Process()->at(4)->VhpiIsPostponedP());
}

// `label : n [maps];` whose n can name no component or unit -- an index,
// a slice or an attribute, an architecture without `entity`, a type, a
// package -- is reported as what it is, not looked up as a module (GHDL
// issue144, issue1631, issue1823, issue2116; nvc parse/instance,
// parse/issue1535).
TEST(VhdlUhdmBuilder, MalformedInstantiation) {
  VhdlDesign d(std::vector<std::string_view>{R"(
package pack is
  constant k : integer := 1;
end package;
entity leaf is
  port (a : in bit);
end entity;
architecture rtl of leaf is
begin
end architecture;
use work.pack;
entity bad is
end entity;
architecture a of bad is
  component leaf is
    port (a : in bit);
  end component;
  signal s : bit;
  type pair is array (0 to 1) of bit;
begin
  u0 : work.leaf(rtl) port map (a => s);
  u1 : leaf(rtl) port map (a => s);
  u2 : pair(0 to 1);
  u3 : work.pack;
  u4 : entity leaf'path_name port map (a => s);
  u5 : entity work.leaf(rtl) port map (a => s);
  u6 : leaf port map (a => s);
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.reports(ErrorDefinition::UHDM_WRONG_OBJECT_TYPE),
            (std::vector<std::string>{
                "component name expected: \"work.leaf(rtl)\"",
                "component name expected: \"leaf(rtl)\"",
                "\"pair(0to1)\" does not designate a procedure or a component",
                "\"work.pack\" does not designate a procedure or a component",
                "entity name expected: \"leaf'path_name\""}));
  EXPECT_TRUE(d.reports(ErrorDefinition::ELAB_NO_MODULE_DEFINITION).empty());
  const module_inst* top = d.get()->TopModules()->at(0);
  ASSERT_NE(top->Modules(), nullptr);
  EXPECT_EQ(top->Modules()->size(), 2u);  // u5 and u6
}

// (others => (f => x, g => y)), the pattern of an array of records: its
// `default:` gives every ELEMENT the record, not every member of the
// record.  ExprEval read it as the record's pattern when a function of the
// package returned the constant, reported "Undefined pattern key" against
// the members of the first member's type, and rewrote the constant into
// one element per member (OSVVM CoveragePkg NULL_BIN).
TEST(VhdlUhdmBuilder, ArrayOthersRecordPattern) {
  VhdlDesign::Options options;
  options.args.emplace_back("-elabuhdm");
  VhdlDesign d({{"p.vhd", R"(
package p is
  type range_t is record min, max : integer; end record;
  type ranges_t is array (integer range <>) of range_t;
  type bin_t is record
    val   : ranges_t(1 to 1);
    count : integer;
  end record;
  type bins_t is array (natural range <>) of bin_t;
  constant NULL_BIN : bins_t(1 to 0) :=
    (others => (val => (1 => (0, 0)), count => 0));
  function f(n : integer) return bins_t;
end package;
package body p is
  function f(n : integer) return bins_t is
  begin
    return NULL_BIN;
  end function;
end package body;
)"}},
               {}, options);
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  EXPECT_TRUE(d.reports(ErrorDefinition::UHDM_UNDEFINED_PATTERN_KEY).empty());
  const package* p = findNamed<package>(d.get()->AllPackages(), "p");
  ASSERT_NE(p, nullptr);
  ASSERT_NE(p->Param_assigns(), nullptr);
  const operation* rhs = nullptr;
  for (const param_assign* pa : *p->Param_assigns())
    if (pa->Lhs() && pa->Lhs()->VpiName() == "null_bin")
      rhs = any_cast<const operation*>(pa->Rhs());
  ASSERT_NE(rhs, nullptr);
  ASSERT_NE(rhs->Operands(), nullptr);
  ASSERT_EQ(rhs->Operands()->size(), 1u);
  const tagged_pattern* tp =
      any_cast<const tagged_pattern*>(rhs->Operands()->at(0));
  ASSERT_NE(tp, nullptr);
  ASSERT_NE(tp->Typespec(), nullptr);
  EXPECT_EQ(tp->Typespec()->Actual_typespec()->VpiName(), "default");
}

// Two libraries each declare an entity `c`: `entity lib.c` designates the
// one of that library, and `work` in a unit of lib1 designates lib1.  The
// definitions are `<library>@<name>`.
constexpr std::string_view kCWork = R"(
entity c is port (y : out bit); end;
architecture a of c is begin y <= '0'; end;
)";
constexpr std::string_view kCLib1 = R"(
entity c is port (y : out bit); end;
architecture a of c is begin y <= '1'; end;
entity d is port (y : out bit); end;
architecture a of d is begin i : entity work.c port map (y => y); end;
)";
constexpr std::string_view kCTop = R"(
library lib1;
entity t is port (y0, y1, y2 : out bit); end;
architecture a of t is
begin
  i0 : entity work.c port map (y => y0);
  i1 : entity lib1.c port map (y => y1);
  i2 : entity lib1.d port map (y => y2);
end;
)";

// The definition and the value each instance of kCTop drives, by name.
std::map<std::string, std::pair<std::string, int64_t>> libraryInstances(
    const design* d) {
  std::map<std::string, std::pair<std::string, int64_t>> out;
  std::function<void(const module_inst*)> walk = [&](const module_inst* m) {
    if (m->Cont_assigns())
      for (const cont_assign* ca : *m->Cont_assigns())
        if (any_cast<const constant*>(ca->Rhs()))
          out[std::string(m->VpiFullName())] = {std::string(m->VpiDefName()),
                                                constValue(ca->Rhs())};
    if (m->Modules())
      for (const module_inst* c : *m->Modules()) walk(c);
  };
  if (d->TopModules())
    for (const module_inst* m : *d->TopModules()) walk(m);
  return out;
}

const std::map<std::string, std::pair<std::string, int64_t>> kLibraryInstances =
    {{"work@t.i0", {"work@c", 0}},
     {"work@t.i1", {"lib1@c", 1}},
     {"work@t.i2.i", {"lib1@c", 1}}};

TEST(VhdlUhdmBuilder, EntitiesOfOneNameInTwoLibraries) {
  VhdlDesign d({{"c.vhd", kCWork}, {"lib1/c.vhd", kCLib1}, {"t.vhd", kCTop}},
               "library lib1 lib1/*.vhd;\n", {{}, {}, {}, {"-elabuhdm"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  EXPECT_EQ(libraryInstances(d.get()), kLibraryInstances);
  std::set<std::string> defs;
  for (const module_inst* m : *d.get()->AllModules())
    defs.emplace(m->VpiDefName());
  EXPECT_EQ(defs,
            (std::set<std::string>{"work@c", "lib1@c", "lib1@d", "work@t"}));
}

// GHDL's --work=<lib>: the files that follow are analyzed into <lib>.
TEST(VhdlUhdmBuilder, WorkOption) {
  VhdlDesign d({{"c.vhd", kCWork},
                {"--work=Lib1", ""},
                {"l1.vhd", kCLib1},
                {"--work=work", ""},
                {"t.vhd", kCTop}},
               {}, {{}, {}, {}, {"-elabuhdm"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  EXPECT_EQ(libraryInstances(d.get()), kLibraryInstances);
}

// -sepcomp analyzes VHDL files into their libraries, under the conditional
// analysis identifiers of the step; -link elaborates them together.
TEST(VhdlUhdmBuilder, SeparateCompilation) {
  constexpr std::string_view kCond = R"(
entity k is port (y : out bit); end;
architecture a of k is begin
`if TOOL_TYPE = "SIMULATION" then
  y <= '1';
`else
  y <= '0';
`end if
end;
)";
  constexpr std::string_view kTopK = R"(
library lib1;
entity t is port (y0, y1, y2, y3 : out bit); end;
architecture a of t is
begin
  i0 : entity work.c port map (y => y0);
  i1 : entity lib1.c port map (y => y1);
  i2 : entity lib1.d port map (y => y2);
  i3 : entity work.k port map (y => y3);
end;
)";
  const fs::path dir =
      fs::path(testing::TempDir()) /
      StrCat("SeparateCompilation-",
             std::chrono::steady_clock::now().time_since_epoch().count());
  auto step =
      [&](const std::vector<std::pair<std::string, std::string_view>>& sources,
          const std::vector<std::string>& args) {
        VhdlDesign::Options o;
        o.args = args;
        o.dir = dir;
        return std::make_unique<VhdlDesign>(sources, std::string_view{}, o);
      };
  EXPECT_EQ(
      step({{"--work=lib1", ""}, {"l1.vhd", kCLib1}}, {"-sepcomp"})->errors(),
      0u);
  EXPECT_EQ(step({{"c.vhd", kCWork}, {"k.vhd", kCond}},
                 {"-sepcomp", "-vhdlcond", "TOOL_TYPE=SIMULATION"})
                ->errors(),
            0u);
  EXPECT_EQ(step({{"t.vhd", kTopK}}, {"-sepcomp"})->errors(), 0u);
  auto link = step({}, {"-link", "-elabuhdm"});
  ASSERT_NE(link->get(), nullptr);
  EXPECT_EQ(link->errors(), 0u);
  auto expected = kLibraryInstances;
  expected["work@t.i3"] = {"work@k", 1};  // its step's TOOL_TYPE
  EXPECT_EQ(libraryInstances(link->get()), expected);
  link.reset();
  std::error_code ec;
  fs::remove_all(dir, ec);
}

// -link reads the -sepcomp steps in the order they were compiled, not in
// the order of their files in the compile directory: a package is analyzed
// before the steps that import it (#3846).  A chain of packages, one per
// step, folds as it does in one compilation.
TEST(VhdlUhdmBuilder, SeparateCompilationKeepsStepOrder) {
  constexpr int kChain = 8;
  std::vector<std::string> texts;
  texts.push_back("package p0; parameter int W = 1; endpackage\n");
  for (int i = 1; i < kChain; i++)
    texts.push_back(StrCat("package p", i, "; import p", i - 1,
                           "::*; parameter int W = p", i - 1,
                           "::W + 1; endpackage\n"));
  const fs::path dir =
      fs::path(testing::TempDir()) /
      StrCat("SeparateCompilationKeepsStepOrder-",
             std::chrono::steady_clock::now().time_since_epoch().count());
  auto step =
      [&](const std::vector<std::pair<std::string, std::string_view>>& sources,
          const std::vector<std::string>& args) {
        VhdlDesign::Options o;
        o.args = args;
        o.dir = dir;
        return std::make_unique<VhdlDesign>(sources, std::string_view{}, o);
      };
  for (int i = 0; i < kChain; i++)
    EXPECT_EQ(step({{StrCat("p", i, ".sv"), texts[i]}}, {"-sepcomp"})->errors(),
              0u);
  auto link = step({}, {"-link", "-elabuhdm"});
  ASSERT_NE(link->get(), nullptr);
  // The folded value of each elaborated package's W ("UINT:<n>"), -1 if
  // unfolded.
  std::map<std::string, int64_t> values;
  if (link->get()->TopPackages())
    for (const package* p : *link->get()->TopPackages()) {
      if (p->VpiName() == "builtin") continue;
      int64_t v = -1;
      if (p->Parameters())
        for (const any* a : *p->Parameters())
          if (const parameter* w = any_cast<const parameter*>(a)) {
            std::string_view s = w->VpiValue();
            if (!s.empty())
              v = std::stoll(std::string(s.substr(s.find(':') + 1)));
          }
      values[std::string(p->VpiName())] = v;
    }
  std::map<std::string, int64_t> expected;
  for (int i = 0; i < kChain; i++) expected[StrCat("p", i)] = i + 1;
  EXPECT_EQ(values, expected);
  link.reset();
  std::error_code ec;
  fs::remove_all(dir, ec);
}

// A package is compiled after the packages it imports, whatever the order
// of the files that declare them (#3846): given last-first, the chain folds
// as it does first-first.
TEST(VhdlUhdmBuilder, PackagesCompiledInImportOrder) {
  constexpr int kChain = 5;
  std::vector<std::string> texts;
  texts.push_back("package p0; parameter int W = 1; endpackage\n");
  for (int i = 1; i < kChain; i++)
    texts.push_back(StrCat("package p", i, "; import p", i - 1,
                           "::*; parameter int W = p", i - 1,
                           "::W + 1; endpackage\n"));
  std::vector<std::pair<std::string, std::string_view>> sources;
  for (int i = kChain - 1; i >= 0; i--)
    sources.emplace_back(StrCat("p", i, ".sv"), texts[i]);
  VhdlDesign d(sources, {}, {{}, {}, {}, {"-elabuhdm"}});
  ASSERT_NE(d.get(), nullptr);
  std::map<std::string, std::string> values;
  if (d.get()->TopPackages())
    for (const package* p : *d.get()->TopPackages())
      if (p->Parameters())
        for (const any* a : *p->Parameters())
          if (const parameter* w = any_cast<const parameter*>(a))
            values[std::string(p->VpiName())] = std::string(w->VpiValue());
  std::map<std::string, std::string> expected;
  for (int i = 0; i < kChain; i++)
    expected[StrCat("p", i)] = StrCat("UINT:", i + 1);
  EXPECT_EQ(values, expected);
}

// The statements of a process, depth first, as "<kind>" or, for a system
// call, "<name>(<format>)"; an assertion lists its else action after it.
static void statementKinds(const any* st, std::vector<std::string>& out) {
  if (st == nullptr) return;
  switch (st->UhdmType()) {
    case uhdmbegin:
      if (const VectorOfany* ss = static_cast<const begin*>(st)->Stmts())
        for (const any* x : *ss) statementKinds(x, out);
      return;
    case uhdmevent_control:
      statementKinds(static_cast<const event_control*>(st)->Stmt(), out);
      return;
    case uhdmif_stmt:
      out.push_back("if");
      statementKinds(static_cast<const if_stmt*>(st)->VpiStmt(), out);
      return;
    case uhdmimmediate_assert:
      out.push_back("assert");
      statementKinds(static_cast<const immediate_assert*>(st)->Else_stmt(),
                     out);
      return;
    case uhdmsys_func_call: {
      const sys_func_call* c = static_cast<const sys_func_call*>(st);
      std::string fmt;
      if (c->Tf_call_args())
        for (const any* a : *c->Tf_call_args())
          if (const constant* k = any_cast<const constant*>(a))
            if (k->VpiConstType() == vpiStringConst) {
              fmt = std::string(k->VpiValue().substr(7));
              break;
            }
      out.push_back(StrCat(c->VpiName(), "(", fmt, ")"));
      return;
    }
    case uhdmassignment:
      out.push_back("assignment");
      return;
    case uhdmtask_call:
      out.push_back(StrCat("call ", st->VpiName()));
      return;
    case uhdmwait_stmt:
      out.push_back("wait");
      return;
    default:
      out.push_back(std::string(UhdmName(st->UhdmType())));
      return;
  }
}

static std::vector<std::vector<std::string>> processKinds(
    const module_inst* m) {
  std::vector<std::vector<std::string>> out;
  if (m->Process())
    for (const process_stmt* p : *m->Process()) {
      out.emplace_back();
      if (const always* a = any_cast<const always*>(p)) {
        out.back().push_back(a->VpiAlwaysType() == vpiAlwaysComb ? "always_comb"
                                                                 : "always");
        statementKinds(a->Stmt(), out.back());
      }
    }
  return out;
}

// report is the severity task of its severity, its message a format of the
// pieces it concatenates; an assertion's else action reports its message;
// a concurrent assertion is a combinational process asserting it.
TEST(VhdlUhdmBuilder, ReportsAndAssertionMessages) {
  VhdlDesign d(std::vector<std::string_view>{R"(
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
entity t is
  port (clk : in std_logic; a : in std_logic_vector(3 downto 0);
        n : in integer range 0 to 15);
end entity;
architecture rtl of t is
begin
  process(clk) begin
    if rising_edge(clk) then
      report "a=" & to_string(a) & " n=" & integer'image(n) &
             " h=" & to_hstring(a);
      report "100% done" severity warning;
      assert n /= 3;
      assert n /= 4 report "four" severity error;
    end if;
  end process;
  assert n /= 7 report "seven" severity failure;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const std::vector<std::vector<std::string>> expected{
      {"always", "if", "$display(a=%b n=%0d h=%h)", "$warning(100%% done)",
       "assert", "$error(Assertion violation.)", "assert", "$error(four)"},
      {"always_comb", "assert", "$fatal(seven)"}};
  EXPECT_EQ(processKinds(d.get()->TopModules()->at(0)), expected);
}

// -synth: a process with a timed or bare wait, the file, access, real and
// time objects and every statement that uses one (or now) are dropped, the
// rest of the process stays, reports and assertions included.
TEST(VhdlUhdmBuilder, SynthDropsNonSynthesizable) {
  VhdlDesign d(
      std::vector<std::pair<std::string, std::string_view>>{{"t.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
use std.textio.all;
entity t is
  port (clk : in std_logic; a : in std_logic_vector(3 downto 0);
        q : out std_logic_vector(3 downto 0));
end entity;
architecture rtl of t is
  signal r : std_logic_vector(3 downto 0);
  signal tm : time := 0 ns;
  signal x : real := 0.0;
  file f : text open write_mode is "out.txt";
begin
  process(clk)
    variable l : line;
  begin
    if rising_edge(clk) then
      r <= a after 1 ns;
      report "r=" & to_string(r);
      assert a /= "0111" report "seven";
      write(l, string'("hello"));
      writeline(f, l);
      x <= x + 1.0;
      tm <= now;
    end if;
  end process;
  q <= r;
  stim : process begin
    wait for 10 ns;
    wait;
  end process;
end architecture;
)"}},
      {}, {{}, {}, {}, {"-synth"}});
  ASSERT_NE(d.get(), nullptr);
  ASSERT_NE(d.get()->TopModules(), nullptr);
  const module_inst* top = d.get()->TopModules()->at(0);
  const std::vector<std::vector<std::string>> expected{
      {"always", "if", "assignment", "$display(r=%b)", "assert",
       "$error(seven)"}};
  EXPECT_EQ(processKinds(top), expected);
  std::set<std::string> names;
  if (top->Nets())
    for (const net* n : *top->Nets()) names.insert(std::string(n->VpiName()));
  if (top->Variables())
    for (const variables* v : *top->Variables())
      names.insert(std::string(v->VpiName()));
  EXPECT_EQ(names, (std::set<std::string>{"clk", "a", "q", "r"}));
  ASSERT_NE(top->Cont_assigns(), nullptr);
  EXPECT_EQ(top->Cont_assigns()->size(), 1);
}

TEST(VhdlUhdmBuilder, LowercaseLettersAreNotLogicValues) {
  // Character literals are case-sensitive (LRM 15.6): 'X' is a std_ulogic
  // value, 'x' only a character.  A string literal holding a lowercase
  // letter is therefore a string, never a bit string.
  VhdlDesign d({R"(library ieee;
use ieee.std_logic_1164.all;
entity t is
  port (s : out std_logic_vector(2 downto 0));
end entity;
architecture rtl of t is
  constant str : string(1 to 3) := "0x1";
  constant lz  : string(1 to 2) := "uz";
  constant v   : std_logic_vector(2 downto 0) := "0X1";
begin
  s <= v;
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  const module_inst* m =
      findNamed<module_inst>(d.get()->AllModules(), "work@t");
  ASSERT_NE(m, nullptr);
  ASSERT_NE(m->Param_assigns(), nullptr);
  std::map<std::string, const constant*, std::less<>> rhs;
  for (const param_assign* pa : *m->Param_assigns())
    rhs.emplace(pa->Lhs()->VpiName(), any_cast<const constant*>(pa->Rhs()));
  ASSERT_NE(rhs["str"], nullptr);
  EXPECT_EQ(rhs["str"]->VpiConstType(), vpiStringConst);
  EXPECT_EQ(rhs["str"]->VpiValue(), "STRING:0x1");
  ASSERT_NE(rhs["lz"], nullptr);
  EXPECT_EQ(rhs["lz"]->VpiConstType(), vpiStringConst);
  ASSERT_NE(rhs["v"], nullptr);
  EXPECT_EQ(rhs["v"]->VpiValue(), "BIN:0x1");
}

TEST(VhdlUhdmBuilder, CharacterLiteralOfCharacterType) {
  // A character literal has the type its context requires (LRM 9.3.2):
  // where that is CHARACTER, '0' is the character, code 48 on 8 bits, not
  // the std_ulogic value; where it is std_ulogic it stays one bit.
  VhdlDesign d({R"(library ieee;
use ieee.std_logic_1164.all;
entity t is
  port (x : in character; s : out std_logic; o : out integer;
        b : out boolean);
end entity;
architecture rtl of t is
  constant k : character := 'W';
  function f return character is
    variable c : character;
  begin
    c := '0';
    if c = '1' then
      return 'Z';
    end if;
    return c;
  end function;
  function g (c : character) return integer is
  begin
    return character'pos(c);
  end function;
  signal y : character;
  signal u : std_ulogic;
  constant s1 : string(1 to 3) := "a" & 'H' & 'b';
  constant s2 : string(1 to 3) := ('x', '0', 'y');
  constant v : std_ulogic_vector(1 to 2) := ('Z', 'W');
begin
  process (x)
  begin
    s <= '1';
    b <= x = 'X';
    case x is
      when 'U' => o <= g('L');
      when others => o <= character'pos(f) + character'pos(k);
    end case;
  end process;
  y <= 'H';
  u <= '-';
end architecture;
)"});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0u);
  // Every constant written as a character literal, by its spelling.
  struct Chars : public UhdmListener {
    std::map<std::string, std::set<std::string>> values;
    void enterConstant(const constant* c) override {
      const std::string_view text = c->VpiDecompile();
      if (text.size() == 3 && text.front() == '\'')
        values[std::string(text)].insert(
            StrCat(c->VpiValue(), "/", c->VpiSize()));
    }
  } chars;
  chars.listenAny(d.get());
  const std::map<std::string, std::string> want{
      // character: a constant's value, a variable assignment, a comparison
      // with a character, a return of a function returning character, a
      // case choice on a character, an actual of a character formal, a
      // concurrent assignment to a character signal.
      {"'0'", "UINT:48/8"},
      {"'1'", ""},  // both: '1' compared with c, and s <= '1'
      {"'Z'", ""},  // both: returned as a character, an element of v
      {"'X'", "UINT:88/8"},
      {"'U'", "UINT:85/8"},
      {"'L'", "UINT:76/8"},
      {"'H'", "UINT:72/8"},   // also an operand of a string concatenation
      {"'x'", "UINT:120/8"},  // an element of a string aggregate
      // std_ulogic: one bit, also as an element of a std_ulogic_vector.
      {"'-'", "BIN:x/1"},
      {"'W'", ""},  // both: the character k and an element of v
  };
  for (const auto& [text, value] : want) {
    SCOPED_TRACE(text);
    auto it = chars.values.find(text);
    ASSERT_NE(it, chars.values.end());
    if (text == "'Z'") {
      EXPECT_EQ(it->second, (std::set<std::string>{"BIN:z/1", "UINT:90/8"}));
      continue;
    }
    if (text == "'W'") {
      EXPECT_EQ(it->second, (std::set<std::string>{"BIN:x/1", "UINT:87/8"}));
      continue;
    }
    if (text == "'1'") {
      EXPECT_EQ(it->second, (std::set<std::string>{"BIN:1/1", "UINT:49/8"}));
      continue;
    }
    EXPECT_EQ(it->second, std::set<std::string>{value});
  }
}

TEST(VhdlUhdmBuilder, SvActualsConstrainUnconstrainedPorts) {
  // A VHDL entity with unconstrained ports instantiated from SystemVerilog
  // at two widths: each instance's ports take the index range of their
  // actual (LRM 6.5.6.3) -- a vector, a part-select, by name or by
  // position -- so 'length, 'high and 'range fold in it.  They were left
  // rangeless, and a'length did not fold.
  VhdlDesign d(
      std::vector<std::pair<std::string, std::string_view>>{{"core.vhd", R"(
library ieee;
use ieee.std_logic_1164.all;
entity leaf is
  generic (W : natural; H : natural);
  port (a : in std_logic_vector(W - 1 downto 0);
        y : out std_logic_vector(W - 1 downto 0));
end entity;
architecture rtl of leaf is
begin
  y <= a;
end architecture;
library ieee;
use ieee.std_logic_1164.all;
entity uadd is
  port (a : in std_logic_vector;
        s : out std_logic_vector);
end entity;
architecture rtl of uadd is
  signal t : std_logic_vector(a'range);
begin
  u : entity work.leaf generic map (W => a'length, H => a'high)
    port map (a => a, y => t);
  s <= t;
end architecture;
)"},
                                                            {"top.sv", R"(
module top (input logic [3:0] a4, input logic [11:0] a12,
            input logic [15:0] w,
            output logic [3:0] s4, output logic [11:0] s12,
            output logic [5:2] s6);
  uadd u4  (.a(a4), .s(s4));
  uadd u12 (a12, s12);
  uadd u6  (.a(w[9:6]), .s(s6));
endmodule
)"}});
  ASSERT_NE(d.get(), nullptr);
  ASSERT_EQ(d.get()->TopModules()->size(), 1);
  const module_inst* top = d.get()->TopModules()->at(0);
  auto inst = [&](std::string_view name) {
    return findNamed<module_inst>(top->Modules(), name);
  };
  EXPECT_EQ(firstBounds(netTypeOf(inst("u4"), "a")), "3:0");
  EXPECT_EQ(firstBounds(netTypeOf(inst("u4"), "s")), "3:0");
  EXPECT_EQ(firstBounds(netTypeOf(inst("u4"), "t")), "3:0");
  EXPECT_EQ(firstBounds(netTypeOf(inst("u12"), "a")), "11:0");
  EXPECT_EQ(firstBounds(netTypeOf(inst("u12"), "s")), "11:0");
  EXPECT_EQ(firstBounds(netTypeOf(inst("u12"), "t")), "11:0");
  EXPECT_EQ(firstBounds(netTypeOf(inst("u6"), "a")), "9:6");
  EXPECT_EQ(firstBounds(netTypeOf(inst("u6"), "s")), "5:2");
  auto leaf = [&](std::string_view name) {
    const module_inst* m = inst(name);
    return m ? findNamed<module_inst>(m->Modules(), "u") : nullptr;
  };
  EXPECT_EQ(paramValue(leaf("u4"), "w"), 4);
  EXPECT_EQ(paramValue(leaf("u4"), "h"), 3);
  EXPECT_EQ(paramValue(leaf("u12"), "w"), 12);
  EXPECT_EQ(paramValue(leaf("u12"), "h"), 11);
  EXPECT_EQ(paramValue(leaf("u6"), "w"), 4);
  EXPECT_EQ(paramValue(leaf("u6"), "h"), 9);
}

TEST(VhdlUhdmBuilder, MixedVhdlRealGenericToSv) {
  // A VHDL real constant, a real expression over it and a real literal
  // passed to a SystemVerilog `parameter real`: each reaches the module with
  // its value.  A constant used to be dropped (the module kept its default)
  // because the request only folded integers.
  VhdlDesign d(std::vector<std::pair<std::string, std::string_view>>{
      {"gain.sv",
       R"(module gain_sv #(parameter real GAIN = 1.0)
               (input logic [7:0] a, output logic [11:0] y);
  localparam int K = int'(GAIN * 4.0);
  assign y = a * 4'(K);
endmodule
)"},
      {"top.vhd", R"(library ieee;
use ieee.std_logic_1164.all;
entity vtop is
  port (a : in std_logic_vector(7 downto 0);
        y1, y2, y3 : out std_logic_vector(11 downto 0));
end entity;
architecture rtl of vtop is
  constant G : real := 3.25;
  component gain_sv is
    generic (GAIN : real);
    port (a : in std_logic_vector(7 downto 0);
          y : out std_logic_vector(11 downto 0));
  end component;
begin
  u1 : gain_sv generic map (GAIN => G) port map (a => a, y => y1);
  u2 : gain_sv generic map (GAIN => G * 2.0) port map (a => a, y => y2);
  u3 : gain_sv generic map (GAIN => 0.5) port map (a => a, y => y3);
end architecture;
)"}});
  ASSERT_NE(d.get(), nullptr);
  EXPECT_EQ(d.errors(), 0);
  ASSERT_EQ(d.get()->TopModules()->size(), 1);
  const module_inst* top = d.get()->TopModules()->at(0);
  auto gain = [&](std::string_view inst) {
    const module_inst* m = findNamed<module_inst>(top->Modules(), inst);
    if (m == nullptr || m->Param_assigns() == nullptr) return -1.0;
    for (const param_assign* pa : *m->Param_assigns()) {
      if (pa->Lhs() == nullptr || pa->Lhs()->VpiName() != "GAIN") continue;
      const constant* k = any_cast<const constant*>(pa->Rhs());
      if (k == nullptr) return -1.0;
      const std::string_view v = k->VpiValue();
      if (v.substr(0, 5) != "REAL:") return -1.0;
      return std::strtod(std::string(v.substr(5)).c_str(), nullptr);
    }
    return -1.0;
  };
  EXPECT_DOUBLE_EQ(gain("u1"), 3.25);
  EXPECT_DOUBLE_EQ(gain("u2"), 6.5);
  EXPECT_DOUBLE_EQ(gain("u3"), 0.5);
}

TEST(VhdlUhdmBuilder, MixedSvTypeToVhdlTypeGeneric) {
  // A SystemVerilog type passed to a VHDL-2008 generic type, the entity
  // relaying its ports to a SystemVerilog leaf: the generic is bound to the
  // type, and the leaf the entity instantiates is elaborated (the probe
  // alone never sees it, the entity being no root with an unbound generic).
  VhdlDesign d(std::vector<std::pair<std::string, std::string_view>>{
      {"leaf.sv",
       R"(module add6_sv (input logic [5:0] a, b, output logic [5:0] y);
  assign y = a + b;
endmodule
)"},
      {"vmid.vhd", R"(library ieee;
use ieee.std_logic_1164.all;
entity vtyp is
  generic (type T);
  port (a, b : in T; y : out T);
end entity;
architecture rtl of vtyp is
  component add6_sv is
    port (a, b : in std_logic_vector(5 downto 0);
          y    : out std_logic_vector(5 downto 0));
  end component;
begin
  u_s : add6_sv port map (a => a, b => b, y => y);
end architecture;
)"},
      {"top.sv",
       R"(module top (input logic [5:0] a, b, output logic [5:0] y);
  vtyp #(.T(logic [5:0])) u_v (.a(a), .b(b), .y(y));
endmodule
)"}});
  ASSERT_NE(d.get(), nullptr);
  ASSERT_EQ(d.get()->TopModules()->size(), 1);
  const module_inst* top = d.get()->TopModules()->at(0);
  const module_inst* v = findNamed<module_inst>(top->Modules(), "u_v");
  ASSERT_NE(v, nullptr);
  const type_parameter* t = nullptr;
  if (v->Parameters())
    for (const any* p : *v->Parameters())
      if (const type_parameter* tp = any_cast<const type_parameter*>(p))
        if (lower(tp->VpiName()) == "t") t = tp;
  ASSERT_NE(t, nullptr);
  ASSERT_NE(t->Typespec(), nullptr);
  EXPECT_NE(t->Typespec()->Actual_typespec(), nullptr);
  EXPECT_NE(findNamed<module_inst>(v->Modules(), "u_s"), nullptr);
}

TEST(VhdlUhdmBuilder, CallBeforeOverloadBody) {
  // A call of an overload whose body comes later in the package body binds
  // to that overload.  It used to be left unbound (the declaration had no
  // function yet) and the UHDM elaborator bound it by name to another one.
  VhdlDesign d(std::vector<std::string_view>{R"(
library ieee;
use ieee.std_logic_1164.all;
package p is
  function sel(c : boolean; t : integer; f : integer) return integer;
  function sel(c : boolean; t : std_logic_vector; f : std_logic_vector)
    return std_logic_vector;
  function sel(c : boolean; t : std_logic; f : std_logic) return std_logic;
  function sel(c : boolean; t : string; f : string) return string;
  function div_ceil(a : integer; b : integer) return integer;
end package;
package body p is
  function sel(c : boolean; t : std_logic; f : std_logic) return std_logic is
  begin
    if c then return t; end if;
    return f;
  end function;
  function sel(c : boolean; t : string; f : string) return string is
  begin
    if c then return t; else return f; end if;
  end function;
  function div_ceil(a : integer; b : integer) return integer is
  begin
    return a / b + sel(a mod b /= 0, 1, 0);
  end function;
  function sel(c : boolean; t : integer; f : integer) return integer is
  begin
    if c then return t; else return f; end if;
  end function;
  function sel(c : boolean; t : std_logic_vector; f : std_logic_vector)
    return std_logic_vector is
  begin
    if c then return t; else return f; end if;
  end function;
end package body;
)"});
  ASSERT_NE(d.get(), nullptr);
  const package* p = findNamed<package>(d.get()->AllPackages(), "p");
  ASSERT_NE(p, nullptr);
  ASSERT_NE(p->Task_funcs(), nullptr);
  const function* divCeil = nullptr;
  const function* selInt = nullptr;
  for (const task_func* tf : *p->Task_funcs()) {
    const function* f = any_cast<const function*>(tf);
    if (f == nullptr) continue;
    if (f->VpiName() == "div_ceil") divCeil = f;
    if (f->VpiName() == "sel" && f->Io_decls() && f->Io_decls()->size() == 3) {
      const io_decl* t = f->Io_decls()->at(1);
      if (t->Typespec() && t->Typespec()->Actual_typespec() &&
          lower(t->Typespec()->Actual_typespec()->VpiName()) == "integer")
        selInt = f;
    }
  }
  ASSERT_NE(divCeil, nullptr);
  ASSERT_NE(selInt, nullptr);
  const func_call* call = nullptr;
  std::function<void(const any*)> find = [&](const any* a) {
    if (a == nullptr || call) return;
    if (const func_call* fc = any_cast<const func_call*>(a)) {
      if (fc->VpiName() == "sel") call = fc;
      return;
    }
    if (const operation* op = any_cast<const operation*>(a)) {
      if (op->Operands())
        for (const any* o : *op->Operands()) find(o);
    } else if (const return_stmt* r = any_cast<const return_stmt*>(a)) {
      find(r->VpiCondition());
    } else if (const begin* b = any_cast<const begin*>(a)) {
      if (b->Stmts())
        for (const any* st : *b->Stmts()) find(st);
    }
  };
  find(divCeil->Stmt());
  ASSERT_NE(call, nullptr);
  EXPECT_EQ(call->Function(), selInt);
}

TEST(VhdlUhdmBuilder, PredefinedMaximumOfLengths) {
  // MAXIMUM(L'length, R'length) inside numeric_std's MAXIMUM(L, R :
  // UNSIGNED) is the predefined maximum of integers (LRM 5.2.6), not the
  // vector overload itself: bound to itself, its evaluation recursed until
  // the stack ran out.
  VhdlDesign d(std::vector<std::string_view>{R"(
library ieee;
use ieee.std_logic_1164.all;
package p is
  function maximum(l, r : std_logic_vector) return std_logic_vector;
end package;
package body p is
  function maximum(l, r : std_logic_vector) return std_logic_vector is
    constant n : natural := maximum(l'length, r'length);
    constant h : integer := minimum(l'high, r'high);
    variable lv : std_logic_vector(n - 1 downto 0);
  begin
    lv := l;
    if l < r then return r; end if;
    return lv;
  end function;
end package body;
)"});
  ASSERT_NE(d.get(), nullptr);
  const package* p = findNamed<package>(d.get()->AllPackages(), "p");
  ASSERT_NE(p, nullptr);
  ASSERT_NE(p->Task_funcs(), nullptr);
  const function* mx = nullptr;
  for (const task_func* tf : *p->Task_funcs())
    if (const function* f = any_cast<const function*>(tf))
      if (f->VpiName() == "maximum") mx = f;
  ASSERT_NE(mx, nullptr);
  ASSERT_NE(mx->Param_assigns(), nullptr);
  int calls = 0;
  for (const param_assign* pa : *mx->Param_assigns())
    if (const func_call* fc = any_cast<const func_call*>(pa->Rhs())) {
      calls++;
      EXPECT_EQ(fc->Function(), nullptr) << fc->VpiName();
    }
  EXPECT_EQ(calls, 2);
}

}  // namespace SURELOG
