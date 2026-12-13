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
 * File:   Compiler.h
 * Author: alain
 *
 * Created on March 4, 2017, 5:16 PM
 */

#ifndef SURELOG_COMPILER_H
#define SURELOG_COMPILER_H
#pragma once

#include <Surelog/Common/PathId.h>
#include <Surelog/Common/SymbolId.h>
#include <Surelog/DesignCompile/VhdlUhdmBuilder.h>
#include <Surelog/ErrorReporting/ErrorContainer.h>
#include <Surelog/SourceCompile/CompileSourceFile.h>
#include <Surelog/SourceCompile/PreprocessFile.h>
#include <uhdm/vpi_user.h>

#include <string_view>

#ifdef USETBB
#include <tbb/task.h>
#include <tbb/task_group.h>
#include <tbb/task_scheduler_init.h>
#endif

#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace SURELOG {

class VhdlParseFile;

class CommandLineParser;
class CompileDesign;
class ConfigSet;
class Design;
class ErrorContainer;
class FileContent;
class LibrarySet;
class PreprocessFile;
class SymbolTable;

class Compiler {
 public:
  // The parsed VHDL design files, in command-line order.
  std::vector<VhdlParseFile*> getVhdlParseFiles() const;
  // Whether a module name (work@top::name, work@name or name) designates a
  // VHDL entity: a SystemVerilog instance of it is bound by the VHDL builder.
  bool isVhdlEntity(std::string_view moduleName) const;
  // The generics of that VHDL entity, in declaration order: the formals of
  // a positional parameter override of a SystemVerilog instance of it.
  const std::vector<std::string>* vhdlEntityGenerics(
      std::string_view moduleName) const;
  // The SystemVerilog instances of the VHDL design, in the generated
  // source of VhdlUhdmBuilder::kSvBindModule: request key -> instance name.
  const std::multimap<std::string, std::string>& getVhdlSvInstances() const {
    return m_vhdlSvInstances;
  }
  // That generated source, BadPathId when there is none.
  PathId getVhdlSvBindFileId() const { return m_vhdlSvBindFileId; }
  // What the VHDL builder asked of that source (VhdlUhdmBuilder::
  // askedSvRequests), recorded by the UHDM writer.
  void setVhdlAskedSvRequests(std::vector<VhdlUhdmBuilder::SvRequest> asked) {
    m_vhdlAskedSvRequests = std::move(asked);
    m_vhdlAskedSvRequestsSet = true;
  }

  using PPFileMap =
      std::map<PathId, std::vector<PathId>, PathIdLessThanComparer>;
  Compiler(CommandLineParser* commandLineParser, ErrorContainer* errors,
           SymbolTable* symbolTable);
  Compiler(CommandLineParser* commandLineParser, ErrorContainer* errors,
           SymbolTable* symbolTable, std::string_view text);
  Compiler(const Compiler& orig) = delete;
  virtual ~Compiler();

  bool compile();
  void purgeParsers();
  CommandLineParser* getCommandLineParser() const {
    return m_commandLineParser;
  }
  SymbolTable* getSymbolTable() const { return m_symbolTable; }
  ErrorContainer* getErrorContainer() const { return m_errors; }
  std::vector<CompileSourceFile*>& getCompileSourceFiles() {
    return m_compilers;
  }
  const std::map<SymbolId, PreprocessFile::AntlrParserHandler*,
                 SymbolIdLessThanComparer>&
  getPpAntlrHandlerMap() const {
    return m_antlrPpMap;
  }
  void registerAntlrPpHandlerForId(SymbolId id,
                                   PreprocessFile::AntlrParserHandler* pp);
  PreprocessFile::AntlrParserHandler* getAntlrPpHandlerForId(SymbolId);

  // TODO: this should return a const Design, but can't be because
  // of Design having a bunch of non-const accessors. Address
  // these first.
  // All _modifying_ operations should be calls on the Compiler,
  // not on the handed out Design object, as the Compiler is owner
  // of the design.
  Design* getDesign() const { return m_design; }

  vpiHandle getUhdmDesign() const { return m_uhdmDesign; }
  CompileDesign* getCompileDesign() const { return m_compileDesign; }
  ErrorContainer::Stats getErrorStats() const;
  bool isLibraryFile(PathId id) const;
  const PPFileMap& getPPFileMap() { return m_ppFileMap; }
#ifdef USETBB
  tbb::task_group& getTaskGroup() { return m_taskGroup; }
#endif

 private:
  bool parseLibrariesDef_();

  bool ppinit_();
  bool createFileList_();
  bool createMultiProcessPreProcessor_();
  bool parseinit_();
  bool pythoninit_();
  bool compileFileSet_(CompileSourceFile::Action action, bool allowMultithread,
                       std::vector<CompileSourceFile*>& container);
  bool compileOneFile_(CompileSourceFile* compileSource,
                       CompileSourceFile::Action action);
  bool cleanup_();

  CommandLineParser* const m_commandLineParser;
  ErrorContainer* const m_errors;
  SymbolTable* const m_symbolTable;
  CompilationUnit* m_commonCompilationUnit;
  std::map<SymbolId, PreprocessFile::AntlrParserHandler*,
           SymbolIdLessThanComparer>
      m_antlrPpMap;
  std::vector<CompileSourceFile*> m_compilers;
  std::vector<CompileSourceFile*> m_compilersChunkFiles;
  std::vector<CompileSourceFile*> m_compilersParentFiles;
  // VHDL source files: they bypass the SystemVerilog preprocessor and parser.
  std::vector<PathId> m_vhdlFiles;
  std::vector<std::unique_ptr<VhdlParseFile>> m_vhdlParseFiles;
  std::set<std::string, std::less<>> m_vhdlEntities;
  std::map<std::string, std::vector<std::string>, std::less<>>
      m_vhdlEntityGenerics;
  std::multimap<std::string, std::string> m_vhdlSvInstances;
  PathId m_vhdlSvBindFileId;
  void addVhdlFile_(PathId fileId);
  bool parseVhdl_();
  bool addVhdlSvBind_();
  void scanSvSources_(VhdlUhdmBuilder::SvMirror& scan) const;
  bool vhdlSvBindNeedsPreRun_(
      const std::vector<VhdlUhdmBuilder::SvRequest>& requests,
      const VhdlUhdmBuilder::SvMirror& scan) const;
  bool preRunVhdlSvBind_(
      const std::vector<VhdlUhdmBuilder::SvRequest>& requests,
      std::vector<VhdlUhdmBuilder::SvRequest>& asked);
  // A compilation run by preRunVhdlSvBind_: the requests it generates the
  // source from, instead of probing.
  const std::vector<VhdlUhdmBuilder::SvRequest>* m_vhdlForcedSvRequests =
      nullptr;
  // The SystemVerilog mirror of the VHDL packages SystemVerilog imports
  // (VhdlUhdmBuilder::SvMirror), at the head of the generated source.
  std::string m_vhdlForcedMirror;
  std::vector<VhdlUhdmBuilder::SvRequest> m_vhdlAskedSvRequests;
  bool m_vhdlAskedSvRequestsSet = false;
  void addSourceFile_(PathId sourceFileId, CompilationUnit*& comp_unit);
  std::vector<CompilationUnit*> m_compilationUnits;
  std::vector<SymbolTable*> m_symbolTables;
  std::vector<ErrorContainer*> m_errorContainers;
  LibrarySet* const m_librarySet;
  ConfigSet* const m_configSet;
  Design* const m_design;
  vpiHandle m_uhdmDesign;
  PathIdSet m_libraryFiles;  // -v <file>
  std::string m_text;        // unit tests
  CompileDesign* m_compileDesign;
  PPFileMap m_ppFileMap;
#ifdef USETBB
  tbb::task_group m_taskGroup;
#endif
};

};  // namespace SURELOG

#endif /* SURELOG_COMPILER_H */
