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
 * File:   VhdlUhdmBuilder.h
 *
 * Builds the UHDM model of the VHDL design units Surelog parsed
 * (VhdlParseFile), following the mapping of UHDM's docs/vhdl.md: a VHDL
 * construct whose meaning matches an existing UHDM class IS that class.
 *
 *   entity + architecture  -> module_inst (AllModules: the definition,
 *                             TopModules: the elaborated instance tree)
 *   generic / constant     -> parameter + param_assign
 *   port / signal          -> port + net
 *   process                -> always (process_stmt)
 *   concurrent assignment  -> cont_assign
 *   for / if generate      -> gen_scope_array (unrolled per instance)
 *   package                -> package
 *   subprogram             -> function / task
 *
 * The definition of an entity is its architecture elaborated with the
 * generic defaults; an elaborated instance is elaborated with its actual
 * generics, so widths, loop bounds and if-generates are folded per instance.
 */

#ifndef SURELOG_VHDLUHDMBUILDER_H
#define SURELOG_VHDLUHDMBUILDER_H
#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace UHDM {
class Serializer;
class design;
}  // namespace UHDM

namespace SURELOG {

class ErrorContainer;
class SymbolTable;
class VhdlParseFile;

class VhdlUhdmBuilder final {
 public:
  VhdlUhdmBuilder(UHDM::Serializer& serializer, SymbolTable* symbols,
                  ErrorContainer* errors);
  ~VhdlUhdmBuilder();

  // Adds the VHDL design units of `files` to `d`: packages to AllPackages,
  // entity definitions to AllModules and the elaborated hierarchy of every
  // top entity (one not instantiated by any other, or one named in
  // `requestedTops`) to TopModules.  Returns the name of the first top.
  std::string build(UHDM::design* d, const std::vector<VhdlParseFile*>& files,
                    const std::vector<std::string>& requestedTops);

  // VHDL instantiating SystemVerilog.  A VHDL instance of a unit that is not
  // a VHDL entity may be a SystemVerilog module, which only Surelog's
  // elaborator can elaborate with the instance's generics.  Before the
  // SystemVerilog sources are elaborated, probe() lists those instances, and
  // svBindSource() writes a module, kSvBindModule, that instantiates each of
  // them once with its folded generics.  build() then moves each elaborated
  // instance under the VHDL instance it stands for, connects its ports, and
  // drops kSvBindModule.
  struct SvRequest {
    std::string module;  // as the VHDL source names it, lower case
    // (formal, SystemVerilog literal); an empty formal is positional.
    std::vector<std::pair<std::string, std::string>> params;
    std::string key() const;
  };
  static constexpr std::string_view kSvBindModule = "surelog_vhdl_sv_bind";

  // VHDL packages SystemVerilog imports (Questa's -mixedsvvh): each is
  // mirrored as a SystemVerilog package of the same name, its constants as
  // localparams and its record types as packed structs, so that
  // SystemVerilog compiles against it.  The VHDL package itself is the one
  // the model keeps.  `packages`: the names SystemVerilog writes before
  // `::`; `words`: its identifiers, whose spelling a VHDL name -- which has
  // no case -- takes.
  // `declared`: the packages SystemVerilog declares itself, which are not
  // mirrored.
  struct SvMirror {
    std::set<std::string> packages;
    std::set<std::string> words;
    std::set<std::string> declared;
  };

  // Runs the VHDL elaboration without building a model or reporting.  With
  // `mirror`, `mirrorSource` receives the SystemVerilog source of the
  // packages it names that are VHDL ones.  `precompiledDir`, as for
  // setPrecompiledDir: the libraries whose subprograms fold the values of
  // the constants mirrored (to_unsigned, ...).
  static std::vector<SvRequest> probe(
      const std::vector<VhdlParseFile*>& files,
      const std::vector<std::string>& requestedTops,
      const SvMirror* mirror = nullptr, std::string* mirrorSource = nullptr,
      const std::filesystem::path& precompiledDir = {},
      bool garbageCollected = false);

  // The SystemVerilog source of kSvBindModule; `instances` receives, for
  // each request key, the names of the instances standing for it.
  static std::string svBindSource(
      const std::vector<SvRequest>& requests,
      std::multimap<std::string, std::string>& instances);

  // Where precompiled libraries are looked for (<dir>/<lib>/<lib>.uhdm):
  // a package of a library the sources do not provide -- ieee -- is
  // restored from there.  Unset or empty, such a package stays unresolved.
  // With `garbageCollected` (the database is written with -gc), the restored
  // packages the design does not use are dropped, and so is whatever the
  // builder leaves out of the design.
  void setPrecompiledDir(const std::filesystem::path& dir,
                         bool garbageCollected);

  // The instances svBindSource() named, for build() to bind.
  void setSvInstances(const std::multimap<std::string, std::string>* instances);

  // A SystemVerilog defparam that names an object at or below a VHDL
  // instance (Design::collectExternalDefParams): the parameter of a
  // SystemVerilog module VHDL instantiates, or a generic of a VHDL entity.
  // Not standard -- Questa refuses a defparam across the boundary -- but
  // applied as Quartus does.
  struct SvDefparam {
    std::string path;   // as SystemVerilog spells it: work@top.u_v.g[2].u_s.W
    std::string value;  // as UHDM spells a value: UINT:6, STRING:abc, ...
    int32_t size = 0;
    std::string file;  // where the defparam is
    uint32_t line = 0;
    uint16_t column = 0;
  };
  // Applied by build(); one no instance takes is reported.
  void setSvDefparams(std::vector<SvDefparam> defparams);

  // A SystemVerilog bind directive whose target is a VHDL entity:
  // `bind <target>[: <instances>] <module> #(<params>) <name> (<ports>);`.
  // The bound instance is added to every elaborated instance of the entity,
  // or to those `instances` names, its connections resolved in the entity's
  // scope.  Questa-style.
  struct SvBindPort {
    // Empty: positional; "*" stands for `.*`.
    std::string formal;
    // The actual as a VHDL expression (`t(3)`, `v(7 downto 0)`, `r.f`,
    // `(a & b)`, `b"0011"`); empty leaves the port open.
    std::string actual;
    uint32_t line = 0;  // where the actual is
    uint16_t column = 0;
  };
  struct SvBind {
    std::string target;  // the entity, as written
    // The instances of the entity the bind is into, as written (a name, with
    // its constant index); empty: all of them.
    std::vector<std::string> instances;
    std::string module;  // the bound SystemVerilog module
    std::string name;    // its instance name
    // (formal, SystemVerilog literal), as in SvRequest.
    std::vector<std::pair<std::string, std::string>> params;
    std::vector<SvBindPort> ports;
    // A connection that has no VHDL spelling, which is not supported.
    bool unsupportedPort = false;
    std::string file;  // where the bind is
    uint32_t line = 0;
    uint16_t column = 0;
    uint32_t endLine = 0;
    uint16_t endColumn = 0;
  };
  void setSvBinds(std::vector<SvBind> binds);

  // A value as UHDM spells it (UINT:6, STRING:abc, ...) as a SystemVerilog
  // literal of `size` bits; false when it has no such spelling.
  static bool svLiteralOf(std::string_view value, int64_t size,
                          std::string& out);

  // The requests build() made, in order, whether the generated source had an
  // instance for each or not.  A probe sees no SystemVerilog, so the generics
  // SystemVerilog gives a VHDL instance are not its own: a compilation of the
  // design with the probed source tells what the design actually asks for.
  const std::vector<SvRequest>& askedSvRequests() const;

 private:
  class Impl;
  Impl* m_impl;
};

}  // namespace SURELOG

#endif /* SURELOG_VHDLUHDMBUILDER_H */
