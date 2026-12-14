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
 * File:   Compiler.cpp
 * Author: alain
 *
 * Created on March 4, 2017, 5:16 PM
 */

#include "Surelog/SourceCompile/Compiler.h"

#include <parser/SV3_1aLexer.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <map>
#include <nlohmann/json.hpp>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "Surelog/API/PythonAPI.h"
#include "Surelog/CommandLine/CommandLineParser.h"
#include "Surelog/Common/FileSystem.h"
#include "Surelog/Common/PathId.h"
#include "Surelog/Common/SymbolId.h"
#include "Surelog/Config/ConfigSet.h"
#include "Surelog/Design/Design.h"
#include "Surelog/Design/FileContent.h"
#include "Surelog/DesignCompile/Builtin.h"
#include "Surelog/DesignCompile/CompileDesign.h"
#include "Surelog/DesignCompile/VhdlUhdmBuilder.h"
#include "Surelog/Library/Library.h"
#include "Surelog/Library/LibrarySet.h"
#include "Surelog/Library/ParseLibraryDef.h"
#include "Surelog/Package/Precompiled.h"
#include "Surelog/SourceCompile/AnalyzeFile.h"
#include "Surelog/SourceCompile/CheckCompile.h"
#include "Surelog/SourceCompile/CompilationUnit.h"
#include "Surelog/SourceCompile/CompileSourceFile.h"
#include "Surelog/SourceCompile/ParseFile.h"
#include "Surelog/SourceCompile/SymbolTable.h"
#include "Surelog/SourceCompile/VhdlParseFile.h"
#include "Surelog/Utils/ContainerUtils.h"
#include "Surelog/Utils/StringUtils.h"
#include "Surelog/Utils/Timer.h"

#if defined(_MSC_VER)
#include <direct.h>
#else
#endif

namespace SURELOG {

namespace fs = std::filesystem;

Compiler::Compiler(CommandLineParser* commandLineParser, ErrorContainer* errors,
                   SymbolTable* symbolTable)
    : m_commandLineParser(commandLineParser),
      m_errors(errors),
      m_symbolTable(symbolTable),
      m_commonCompilationUnit(nullptr),
      m_librarySet(new LibrarySet()),
      m_configSet(new ConfigSet()),
      m_design(new Design(getErrorContainer(), m_librarySet, m_configSet)),
      m_uhdmDesign(nullptr),
      m_compileDesign(nullptr) {
#ifdef USETBB
  if (getCommandLineParser()->useTbb() &&
      (getCommandLineParser()->getNbMaxTreads() > 0))
    tbb::task_scheduler_init init(getCommandLineParser()->getNbMaxTreads());
#endif
}

Compiler::Compiler(CommandLineParser* commandLineParser, ErrorContainer* errors,
                   SymbolTable* symbolTable, std::string_view text)
    : m_commandLineParser(commandLineParser),
      m_errors(errors),
      m_symbolTable(symbolTable),
      m_commonCompilationUnit(nullptr),
      m_librarySet(new LibrarySet()),
      m_configSet(new ConfigSet()),
      m_design(new Design(getErrorContainer(), m_librarySet, m_configSet)),
      m_uhdmDesign(nullptr),
      m_text(text),
      m_compileDesign(nullptr) {}

Compiler::~Compiler() {
  for (auto& entry : m_antlrPpMap) {
    delete entry.second;
  }

  m_antlrPpMap.clear();
  delete m_design;
  delete m_configSet;
  delete m_librarySet;
  delete m_commonCompilationUnit;

  cleanup_();
}

void Compiler::purgeParsers() {
  for (auto& entry : m_antlrPpMap) {
    delete entry.second;
  }

  m_antlrPpMap.clear();
  DeleteContainerPointersAndClear(&m_compilers);
}

struct FunctorCompileOneFile {
  FunctorCompileOneFile(CompileSourceFile* compileSource,
                        CompileSourceFile::Action action)
      : m_compileSourceFile(compileSource), m_action(action) {}

  int32_t operator()() const {
#ifdef SURELOG_WITH_PYTHON
    if (m_compileSourceFile->getCommandLineParser()->pythonListener() ||
        m_compileSourceFile->getCommandLineParser()
            ->pythonEvalScriptPerFile()) {
      PyThreadState* interpState = PythonAPI::initNewInterp();
      m_compileSourceFile->setPythonInterp(interpState);
    }
#endif
    return m_compileSourceFile->compile(m_action);
  }

 private:
  CompileSourceFile* m_compileSourceFile;
  CompileSourceFile::Action m_action;
};

bool Compiler::compileOneFile_(CompileSourceFile* compiler,
                               CompileSourceFile::Action action) {
  bool status = compiler->compile(action);
  return status;
}

bool Compiler::isLibraryFile(PathId id) const {
  return (m_libraryFiles.find(id) != m_libraryFiles.end());
}

void Compiler::addSourceFile_(PathId sourceFileId,
                              CompilationUnit*& comp_unit) {
  SymbolTable* symbols = m_symbolTable;
  if (m_commandLineParser->fileunit()) {
    comp_unit = new CompilationUnit(true);
    if (m_commandLineParser->parseBuiltIn()) {
      Builtin* builtin = new Builtin(nullptr, nullptr);
      builtin->addBuiltinMacros(comp_unit);
    }
    m_compilationUnits.push_back(comp_unit);
    symbols = m_commandLineParser->getSymbolTable()->CreateSnapshot();
    m_symbolTables.push_back(symbols);
  }
  ErrorContainer* errors =
      new ErrorContainer(symbols, m_errors->getLogListener());
  m_errorContainers.push_back(errors);
  errors->registerCmdLine(m_commandLineParser);

  Library* library = m_librarySet->getLibrary(sourceFileId);
  CompileSourceFile* compiler =
      new CompileSourceFile(sourceFileId, m_commandLineParser, errors, this,
                            symbols, comp_unit, library);
  m_compilers.push_back(compiler);
}

bool Compiler::ppinit_() {
  FileSystem* const fileSystem = FileSystem::getInstance();
  if (!m_commandLineParser->fileunit()) {
    m_commonCompilationUnit = new CompilationUnit(false);
    if (m_commandLineParser->parseBuiltIn()) {
      Builtin* builtin = new Builtin(nullptr, nullptr);
      builtin->addBuiltinMacros(m_commonCompilationUnit);
    }
  }

  CompilationUnit* comp_unit = m_commonCompilationUnit;

  // Source files (.v, .sv on the command line)
  PathIdSet sourceFiles;
  for (const PathId& sourceFileId : m_commandLineParser->getSourceFiles()) {
    if (m_commandLineParser->isVhdlFile(sourceFileId)) {
      addVhdlFile_(sourceFileId);
      sourceFiles.insert(sourceFileId);
      continue;
    }
    sourceFiles.insert(sourceFileId);
    addSourceFile_(sourceFileId, comp_unit);
  }

  if (!m_text.empty()) {
    Library* library = new Library("UnitTest", m_symbolTable);
    CompileSourceFile* compiler =
        new CompileSourceFile(BadPathId, m_commandLineParser, m_errors, this,
                              m_symbolTable, comp_unit, library, m_text);
    m_compilers.push_back(compiler);
  }

  // Library files
  PathIdSet libFileIdSet;
  // (-v <file>)
  const auto& libFiles = m_commandLineParser->getLibraryFiles();
  std::copy_if(libFiles.begin(), libFiles.end(),
               std::inserter(libFileIdSet, libFileIdSet.end()),
               [&sourceFiles](const PathId& libFileId) {
                 return sourceFiles.find(libFileId) == sourceFiles.end();
               });

  // (-y <path> +libext+<ext>)
  for (const PathId& libFileId : m_commandLineParser->getLibraryPaths()) {
    for (const SymbolId& ext : m_commandLineParser->getLibraryExtensions()) {
      PathIdVector fileIds;
      fileSystem->collect(libFileId,
                          m_commandLineParser->getSymbolTable()->getSymbol(ext),
                          m_commandLineParser->getSymbolTable(), fileIds);
      std::copy_if(fileIds.begin(), fileIds.end(),
                   std::inserter(libFileIdSet, libFileIdSet.end()),
                   [&](const PathId& libFileId) {
                     if (sourceFiles.find(libFileId) == sourceFiles.end()) {
                       bool fileContainsModuleOfSameName = false;
                       std::filesystem::path dir_entry =
                           fileSystem->toPath(libFileId);
                       std::ifstream ifs(dir_entry.string());
                       if (ifs.good()) {
                         std::stringstream buffer;
                         buffer << ifs.rdbuf();
                         std::string moduleName = dir_entry.stem().string();
                         if (m_commandLineParser->isVhdlFile(libFileId)) {
                           // A VHDL library directory holds an entity in
                           // the file of its name.  Identifiers are case
                           // insensitive, and a package beside it is fine:
                           // VHDL units are found across all files.
                           const std::regex regexpEnt{
                               "(^|[^a-zA-Z0-9_])entity[ \t\r\n]+" +
                                   moduleName + "[ \t\r\n]+is([^a-zA-Z0-9_]|$)",
                               std::regex::icase};
                           ifs.close();
                           return std::regex_search(buffer.str(), regexpEnt);
                         }
                         const std::regex regexpMod{"(module)[ \t]+(" +
                                                    moduleName + ")"};
                         if (std::regex_search(buffer.str(), regexpMod)) {
                           fileContainsModuleOfSameName = true;
                         }
                         const std::regex regexpPrim{"(primitive)[ \t]+(" +
                                                     moduleName + ")"};
                         if (std::regex_search(buffer.str(), regexpPrim)) {
                           fileContainsModuleOfSameName = true;
                         }
                         const std::regex regexpPack{"(package)[ \t]"};
                         if (std::regex_search(buffer.str(), regexpPack)) {
                           // Files containing packages cannot be imported with
                           // -y
                           fileContainsModuleOfSameName = false;
                         }
                       }
                       ifs.close();
                       return fileContainsModuleOfSameName;
                     } else {
                       return false;
                     }
                   });
    }
  }
  for (const auto& libFileId : libFileIdSet) {
    SymbolTable* symbols = m_symbolTable;
    if (m_commandLineParser->fileunit()) {
      comp_unit = new CompilationUnit(true);
      m_compilationUnits.push_back(comp_unit);
      symbols = m_commandLineParser->getSymbolTable()->CreateSnapshot();
      m_symbolTables.push_back(symbols);
    }
    ErrorContainer* errors =
        new ErrorContainer(symbols, m_errors->getLogListener());
    m_errorContainers.push_back(errors);
    errors->registerCmdLine(m_commandLineParser);

    // This line registers the file in the "work" library:
    /*Library* library  = */ m_librarySet->getLibrary(libFileId);
    m_libraryFiles.insert(libFileId);
    // No need to register a compiler
    // CompileSourceFile* compiler = new CompileSourceFile
    // (m_commandLineParser->getLibraryFiles ()[i],
    //                                                     m_commandLineParser,
    //                                                     errors, this,
    //                                                     symbols, comp_unit,
    //                                                     library);
    // m_compilers.push_back (compiler);
  }

  // Libraries (.map)
  for (auto& lib : m_librarySet->getLibraries()) {
    for (const PathId& id : lib.getFiles()) {
      if (sourceFiles.find(id) != sourceFiles.end()) {
        // These files are already included in the command line
        continue;
      }

      std::string_view type =
          std::get<1>(fileSystem->getType(id, lib.getSymbols()));
      if (type == ".map") {
        // .map files are not parsed with the regular parser
        continue;
      }
      if (m_commandLineParser->isVhdlFile(id)) {
        addVhdlFile_(id);
        continue;
      }
      SymbolTable* symbols = m_symbolTable;
      if (m_commandLineParser->fileunit()) {
        comp_unit = new CompilationUnit(true);
        m_compilationUnits.push_back(comp_unit);
        symbols = m_commandLineParser->getSymbolTable()->CreateSnapshot();
        m_symbolTables.push_back(symbols);
      }
      ErrorContainer* errors =
          new ErrorContainer(symbols, m_errors->getLogListener());
      m_errorContainers.push_back(errors);
      errors->registerCmdLine(m_commandLineParser);

      CompileSourceFile* compiler = new CompileSourceFile(
          id, m_commandLineParser, errors, this, symbols, comp_unit, &lib);
      m_compilers.push_back(compiler);
    }
  }
  return true;
}

bool Compiler::createFileList_() {
  if (!((m_commandLineParser->writePpOutput() ||
         m_commandLineParser->writePpOutputFileId()) &&
        (!m_commandLineParser->parseOnly()))) {
    return true;
  }
  FileSystem* const fileSystem = FileSystem::getInstance();
  SymbolTable* symbolTable = getSymbolTable();
  {
    PathId fileId = fileSystem->getChild(m_commandLineParser->getCompileDirId(),
                                         "file.lst", symbolTable);
    std::ostream& ofs = fileSystem->openForWrite(fileId);
    if (ofs.good()) {
      for (CompileSourceFile* sourceFile : m_compilers) {
        m_ppFileMap[sourceFile->getFileId()].emplace_back(
            sourceFile->getPpOutputFileId());

        ofs << fileSystem->toPath(sourceFile->getPpOutputFileId()) << std::endl;
      }
      ofs.flush();
      fileSystem->close(ofs);
    } else {
      std::cerr << "Could not create filelist: " << PathIdPP(fileId)
                << std::endl;
    }
  }
  {
    PathId fileId = fileSystem->getChild(m_commandLineParser->getCompileDirId(),
                                         "file_map.lst",
                                         m_commandLineParser->getSymbolTable());
    std::ostream& ofs = fileSystem->openForWrite(fileId);
    if (ofs.good()) {
      for (CompileSourceFile* sourceFile : m_compilers) {
        ofs << fileSystem->toPath(sourceFile->getPpOutputFileId()) << " "
            << fileSystem->toPath(sourceFile->getFileId()) << std::endl;
      }
      ofs.flush();
      fileSystem->close(ofs);
    } else {
      std::cerr << "Could not create filelist: " << PathIdPP(fileId)
                << std::endl;
    }
  }
  {
    if (m_commandLineParser->sepComp()) {
      // The VHDL files are recorded too, with the library each is analyzed
      // into and the conditional analysis identifiers in effect: -link
      // analyzes them again into the same libraries, under the same
      // conditions.  The SystemVerilog source generated for the modules VHDL
      // instantiates is not: -link generates it for the whole design.
      std::vector<CompileSourceFile*> svFiles;
      for (CompileSourceFile* sourceFile : m_compilers)
        if (sourceFile->getFileId() != m_vhdlSvBindFileId)
          svFiles.push_back(sourceFile);
      std::ostringstream concatFiles;
      for (CompileSourceFile* sourceFile : svFiles) {
        const PathId sourceFileId = sourceFile->getFileId();
        concatFiles << fileSystem->toPath(sourceFileId) << "|";
      }
      for (const PathId& vhdlFileId : m_vhdlFiles)
        concatFiles << fileSystem->toPath(vhdlFileId) << "|";
      std::size_t val = std::hash<std::string>{}(concatFiles.str());
      {
        std::string hashedName = std::to_string(val) + ".sep_lst";
        PathId fileId = fileSystem->getChild(
            m_commandLineParser->getCompileDirId(), hashedName,
            m_commandLineParser->getSymbolTable());
        std::ostream& ofs = fileSystem->openForWrite(fileId);
        if (ofs.good()) {
          for (CompileSourceFile* sourceFile : svFiles) {
            ofs << fileSystem->toPath(sourceFile->getFileId()) << " ";
          }
          for (const PathId& vhdlFileId : m_vhdlFiles)
            ofs << fileSystem->toPath(vhdlFileId) << " ";
          fileSystem->close(ofs);
        } else {
          std::cerr << "Could not create filelist: " << PathIdPP(fileId)
                    << std::endl;
        }
      }
      {
        std::string hashedName = std::to_string(val) + ".sepcmd.json";
        PathId fileId = fileSystem->getChild(
            m_commandLineParser->getCompileDirId(), hashedName,
            m_commandLineParser->getSymbolTable());
        nlohmann::json sources;
        for (CompileSourceFile* sourceFile : svFiles) {
          auto [prefix, suffix] =
              fileSystem->toSplitPlatformPath(sourceFile->getFileId());
          nlohmann::json entry;
          entry["base_directory"] = prefix;
          entry["relative_filepath"] = suffix;
          sources.emplace_back(entry);
        }
        for (const PathId& vhdlFileId : m_vhdlFiles) {
          auto [prefix, suffix] = fileSystem->toSplitPlatformPath(vhdlFileId);
          nlohmann::json entry;
          entry["base_directory"] = prefix;
          entry["relative_filepath"] = suffix;
          const Library* library = m_librarySet->getLibrary(vhdlFileId);
          entry["vhdl_library"] =
              library ? std::string(library->getName()) : std::string("work");
          nlohmann::json conds = nlohmann::json::object();
          for (const auto& [name, value] :
               m_commandLineParser->getVhdlCondIdentifiers())
            conds[name] = value;
          entry["vhdl_conditions"] = conds;
          sources.emplace_back(entry);
        }

        nlohmann::json workingDirectories;
        for (const auto& wd : fileSystem->getWorkingDirs()) {
          workingDirectories.emplace_back(wd);
        }

        // The position of this step among the -sepcomp steps: -link reads
        // them in that order, so a package is analyzed before the steps
        // that import it (#3846).  A step compiled again keeps its place.
        int64_t order = -1;
        int64_t last = 0;
        {
          PathIdVector steps;
          fileSystem->collect(m_commandLineParser->getCompileDirId(),
                              ".sepcmd.json",
                              m_commandLineParser->getSymbolTable(), steps);
          for (const PathId& stepId : steps) {
            nlohmann::json step;
            std::istream& ifs = fileSystem->openForRead(stepId);
            if (ifs.good()) {
              step = nlohmann::json::parse(ifs, nullptr, false);
            }
            fileSystem->close(ifs);
            if (!step.is_object() || !step.contains("order") ||
                !step["order"].is_number_integer())
              continue;
            const int64_t o = step["order"].get<int64_t>();
            if (fileSystem->toPath(stepId) == fileSystem->toPath(fileId))
              order = o;
            last = std::max(last, o);
          }
        }
        if (order < 0) order = last + 1;

        std::ostream& ofs = fileSystem->openForWrite(fileId);
        if (ofs.good()) {
          nlohmann::json table;
          table["order"] = order;
          table["sources"] = sources;
          table["working_directories"] = fileSystem->getWorkingDirs();
          // workingDirectories;
          ofs << std::setw(2) << table << std::endl;
          fileSystem->close(ofs);
        } else {
          std::cerr << "Could not create filelist: " << PathIdPP(fileId)
                    << std::endl;
        }
      }
    }
  }
  return true;
}

bool Compiler::createMultiProcessPreProcessor_() {
  uint32_t nbProcesses = m_commandLineParser->getNbMaxProcesses();
  if (nbProcesses == 0) return true;

  if (!(m_commandLineParser->writePpOutput() ||
        m_commandLineParser->writePpOutputFileId())) {
    return true;
  }

  FileSystem* const fileSystem = FileSystem::getInstance();
  SymbolTable* symbolTable = getSymbolTable();

  const bool muted = m_commandLineParser->muteStdout();
  const fs::path workingDir = fileSystem->getWorkingDir();
  const fs::path outputDir =
      fileSystem->toPlatformAbsPath(m_commandLineParser->getOutputDirId());
  const fs::path programPath =
      fileSystem->toPlatformAbsPath(m_commandLineParser->getProgramId());
  const std::string_view profile =
      m_commandLineParser->profile() ? " -profile " : " ";
  const std::string_view sverilog =
      m_commandLineParser->fullSVMode() ? " -sverilog " : " ";
  const std::string_view fileUnit =
      m_commandLineParser->fileunit() ? " -fileunit " : " ";
  std::string synth =
      m_commandLineParser->reportNonSynthesizable() ? " -synth " : " ";
  synth += m_commandLineParser->reportNonSynthesizableWithFormal() ? " -formal "
                                                                   : " ";
  const std::string_view noHash =
      m_commandLineParser->noCacheHash() ? " -nohash " : " ";

  std::string fileList;
  // +define+
  for (const auto& [id, value] : m_commandLineParser->getDefineList()) {
    const std::string_view defName =
        m_commandLineParser->getSymbolTable()->getSymbol(id);
    std::string val = StringUtils::replaceAll(value, "#", "\\#");
    StrAppend(&fileList, " -D", defName, "=", val);
  }

  // Source files (.v, .sv on the command line)
  for (const PathId& id : m_commandLineParser->getSourceFiles()) {
    std::string_view svFile = m_commandLineParser->isSVFile(id) ? " -sv " : " ";
    StrAppend(&fileList, svFile, fileSystem->toPath(id));
  }
  // Library files (-v <file>)
  for (const PathId& id : m_commandLineParser->getLibraryFiles()) {
    StrAppend(&fileList, " -v ", fileSystem->toPath(id));
  }
  // (-y <path> +libext+<ext>)
  for (const PathId& id : m_commandLineParser->getLibraryPaths()) {
    StrAppend(&fileList, " -y ", fileSystem->toPath(id));
  }
  // +libext+
  for (const SymbolId& id : m_commandLineParser->getLibraryExtensions()) {
    const std::string_view extName =
        m_commandLineParser->getSymbolTable()->getSymbol(id);
    StrAppend(&fileList, " +libext+", extName);
  }
  // Include dirs
  for (const PathId& id : m_commandLineParser->getIncludePaths()) {
    StrAppend(&fileList, " -I", fileSystem->toPath(id));
  }

  // The child preprocesses AND parses, writing both caches for this process
  // to restore (so under -lowmem the parse trees never live here).  It used
  // to pass -noparse, which the `-o` added to its command line overrode: it
  // parsed anyway, and the parsing children then parsed everything again.
  //
  // -nobuiltin is forwarded only when this process has it: it drops the
  // builtin MACROS (SURELOG, SV_COV_*) as well as the builtin classes, and the
  // child is the one preprocessing, so an unconditional -nobuiltin took the
  // other branch of every `ifdef SURELOG under -lowmem / -mp.
  const std::string_view noBuiltin =
      m_commandLineParser->parseBuiltIn() ? " " : " -nobuiltin ";
  std::string batchCmd =
      StrCat(profile, fileUnit, sverilog, synth, noHash, noBuiltin,
             " -writepp -mt 0 -mp 0 -parse "
             "-nocomp -nostdout -l preprocessing.log -cd ",
             workingDir, fileList);
  for (const std::string& wd : fileSystem->getWorkingDirs()) {
    StrAppend(&batchCmd, " -wd ", wd);
  }

  const PathId dirId = fileSystem->getParserMultiprocessingDir(
      m_commandLineParser->fileunit(), symbolTable);
  fileSystem->mkdirs(dirId);

  if (nbProcesses == 1) {
    // Single child process
    const PathId fileId =
        fileSystem->getChild(dirId, "pp_batch.txt", symbolTable);
    if (!fileSystem->writeContent(fileId, batchCmd)) {
      std::cerr << "FATAL: Could not create file: " << PathIdPP(fileId)
                << std::endl;
      return false;
    }
    std::string command =
        StrCat("cd ", workingDir, "; ", programPath, " -o ", outputDir,
               " -nostdout -batch ", fileSystem->toPath(fileId));
    if (!muted) std::cout << "Running: " << command << std::endl << std::flush;
    int32_t result = system(command.c_str());
    if (!muted) std::cout << "Surelog preproc status: " << result << std::endl;
    if (!result) return false;
  } else {
    // Create CMakeLists.txt
    StrAppend(&batchCmd, " -o ", outputDir);

    const PathId fileId =
        fileSystem->getChild(dirId, "CMakeLists.txt", symbolTable);
    std::ostream& ofs = fileSystem->openForWrite(fileId);
    if (ofs.good()) {
      ofs << "cmake_minimum_required (VERSION 3.0)" << std::endl;
      ofs << "# Auto generated by Surelog" << std::endl;
      ofs << "project(SurelogPreprocessing NONE)" << std::endl << std::endl;
      ofs << "add_custom_command(OUTPUT preprocessing" << std::endl;
      ofs << "  COMMAND " << programPath << batchCmd << std::endl;
      ofs << "  WORKING_DIRECTORY " << workingDir << std::endl;
      ofs << ")" << std::endl << std::endl;
      ofs << "add_custom_target(Parse ALL DEPENDS preprocessing)" << std::endl;
      ofs << std::flush;
      fileSystem->close(ofs);
    } else {
      std::cerr << "FATAL: Could not create file: " << PathIdPP(fileId)
                << std::endl;
      return false;
    }

    std::string command =
        StrCat("cd ", fileSystem->toPath(dirId),
               "; cmake -G \"Unix Makefiles\" .; make -j ", nbProcesses);
    if (!muted) std::cout << "Running: " << command << std::endl << std::flush;
    int32_t result = system(command.c_str());
    if (!muted) std::cout << "Surelog preproc status: " << result << std::endl;
    if (!result) return false;
  }

  return true;
}

static int32_t calculateEffectiveThreads(int32_t nbThreads) {
  if (nbThreads <= 4) return nbThreads;
  return (int32_t)(log(((float)nbThreads + 1.0) / 4.0) * 10.0);
}

bool Compiler::parseinit_() {
  Precompiled* const prec = Precompiled::getSingleton();

  // Single out the large files.
  // Small files are going to be scheduled in multiple threads based on size.
  // Large files are going to be compiled in a different batch in multithread

  if (!m_commandLineParser->fileunit()) {
    DeleteContainerPointersAndClear(&m_symbolTables);
    DeleteContainerPointersAndClear(&m_errorContainers);
  }

  std::vector<CompileSourceFile*> tmp_compilers;
  for (CompileSourceFile* const compiler : m_compilers) {
    const uint32_t nbThreads =
        prec->isFilePrecompiled(compiler->getPpOutputFileId(),
                                compiler->getSymbolTable())
            ? 0
            : m_commandLineParser->getNbMaxTreads();

    const int32_t effectiveNbThreads = calculateEffectiveThreads(nbThreads);

    AnalyzeFile* const fileAnalyzer = new AnalyzeFile(
        m_commandLineParser, m_design, compiler->getPpOutputFileId(),
        compiler->getFileId(), effectiveNbThreads, m_text);
    fileAnalyzer->analyze();
    compiler->setFileAnalyzer(fileAnalyzer);
    if (fileAnalyzer->getSplitFiles().size() > 1) {
      // Schedule parent
      m_compilersParentFiles.push_back(compiler);
      compiler->initParser();

      if (!m_commandLineParser->fileunit()) {
        SymbolTable* symbols =
            m_commandLineParser->getSymbolTable()->CreateSnapshot();
        m_symbolTables.push_back(symbols);
        compiler->setSymbolTable(symbols);
        // fileContent->setSymbolTable(symbols);
        ErrorContainer* errors =
            new ErrorContainer(symbols, m_errors->getLogListener());
        m_errorContainers.push_back(errors);
        errors->registerCmdLine(m_commandLineParser);
        compiler->setErrorContainer(errors);
      }

      compiler->getParser()->setFileContent(new FileContent(
          compiler->getParser()->getFileId(0),
          compiler->getParser()->getLibrary(), compiler->getSymbolTable(),
          compiler->getErrorContainer(), nullptr, BadPathId));

      int32_t j = 0;
      for (const auto& ppId : fileAnalyzer->getSplitFiles()) {
        SymbolTable* symbols =
            m_commandLineParser->getSymbolTable()->CreateSnapshot();
        m_symbolTables.push_back(symbols);
        CompileSourceFile* chunkCompiler = new CompileSourceFile(
            compiler, ppId, fileAnalyzer->getLineOffsets()[j]);
        // Schedule chunk
        tmp_compilers.push_back(chunkCompiler);

        chunkCompiler->setSymbolTable(symbols);
        ErrorContainer* errors =
            new ErrorContainer(symbols, m_errors->getLogListener());
        m_errorContainers.push_back(errors);
        errors->registerCmdLine(m_commandLineParser);
        chunkCompiler->setErrorContainer(errors);
        // chunkCompiler->getParser ()->setFileContent (fileContent);

        FileContent* const chunkFileContent =
            new FileContent(compiler->getParser()->getFileId(0),
                            compiler->getParser()->getLibrary(), symbols,
                            errors, nullptr, ppId);
        chunkCompiler->getParser()->setFileContent(chunkFileContent);
        getDesign()->addFileContent(compiler->getParser()->getFileId(0),
                                    chunkFileContent);

        j++;
      }
    } else {
      if ((!m_commandLineParser->fileunit()) && m_text.empty()) {
        SymbolTable* symbols =
            m_commandLineParser->getSymbolTable()->CreateSnapshot();
        m_symbolTables.push_back(symbols);
        compiler->setSymbolTable(symbols);
        ErrorContainer* errors =
            new ErrorContainer(symbols, m_errors->getLogListener());
        m_errorContainers.push_back(errors);
        errors->registerCmdLine(m_commandLineParser);
        compiler->setErrorContainer(errors);
      }

      tmp_compilers.push_back(compiler);
    }
  }
  m_compilers = tmp_compilers;

  return true;
}

bool Compiler::pythoninit_() { return parseinit_(); }

void Compiler::addVhdlFile_(PathId fileId) {
  if (std::find(m_vhdlFiles.begin(), m_vhdlFiles.end(), fileId) ==
      m_vhdlFiles.end())
    m_vhdlFiles.push_back(fileId);
}

bool Compiler::parseVhdl_() {
  bool ok = true;
  for (const PathId& fileId : m_vhdlFiles) {
    if (m_commandLineParser->verbose()) {
      Location loc(fileId);
      Error err(ErrorDefinition::PA_PROCESSING_SOURCE_FILE, loc);
      m_errors->printMessage(m_errors->addError(err, true));
    }
    auto parser =
        std::make_unique<VhdlParseFile>(fileId, m_symbolTable, m_errors);
    if (const Library* library = m_librarySet->getLibrary(fileId))
      parser->setLibrary(library->getName());
    parser->setLibraryCell(isLibraryFile(fileId));
    const auto* conds = m_commandLineParser->getVhdlFileConditions(fileId);
    parser->setCondIdentifiers(
        conds ? *conds : m_commandLineParser->getVhdlCondIdentifiers());
    parser->setFilterTranslateOff(
        m_commandLineParser->reportNonSynthesizable() ||
        m_commandLineParser->filterProtectedRegions());
    switch (m_commandLineParser->rdParserMode()) {
      case CommandLineParser::RdParserMode::Off:
        parser->setRdParserMode(0);
        break;
      case CommandLineParser::RdParserMode::On:
        parser->setRdParserMode(1);
        break;
      case CommandLineParser::RdParserMode::Check:
        parser->setRdParserMode(2);
        break;
    }
    ok &= parser->parse();
    for (const std::string& name : parser->entityNames()) {
      m_vhdlEntities.insert(name);
      // (The first entity of that name, as for a library-less name.)
      if (m_vhdlEntityGenerics.count(name) == 0)
        parser->entityGenerics(name, m_vhdlEntityGenerics[name]);
    }
    m_vhdlParseFiles.push_back(std::move(parser));
  }
  return ok;
}

bool Compiler::isVhdlEntity(std::string_view moduleName) const {
  if (m_vhdlEntities.empty()) return false;
  std::string_view base = moduleName;
  if (size_t p = base.rfind("::"); p != std::string_view::npos)
    base = base.substr(p + 2);
  if (size_t p = base.rfind('@'); p != std::string_view::npos)
    base = base.substr(p + 1);
  std::string name(base);
  std::transform(name.begin(), name.end(), name.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return m_vhdlEntities.find(name) != m_vhdlEntities.end();
}

const std::vector<std::string>* Compiler::vhdlEntityGenerics(
    std::string_view moduleName) const {
  if (!isVhdlEntity(moduleName)) return nullptr;
  std::string_view base = moduleName;
  if (size_t p = base.rfind("::"); p != std::string_view::npos)
    base = base.substr(p + 2);
  if (size_t p = base.rfind('@'); p != std::string_view::npos)
    base = base.substr(p + 1);
  std::string name(base);
  std::transform(name.begin(), name.end(), name.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  auto it = m_vhdlEntityGenerics.find(name);
  return it == m_vhdlEntityGenerics.end() ? nullptr : &it->second;
}

// Whether `name` is a SystemVerilog keyword, which a module can be named only
// as an escaped identifier.
static bool isSvKeyword(std::string_view name) {
  static const std::set<std::string, std::less<>> keywords = [] {
    std::set<std::string, std::less<>> out;
    antlr4::ANTLRInputStream input("");
    SV3_1aLexer lexer(&input);
    const antlr4::dfa::Vocabulary& vocab = lexer.getVocabulary();
    for (size_t type = 0; type <= vocab.getMaxTokenType(); ++type) {
      std::string_view lit = vocab.getLiteralName(type);
      if (lit.size() > 2 && lit.front() == '\'' && lit.back() == '\'')
        out.emplace(lit.substr(1, lit.size() - 2));
    }
    return out;
  }();
  return keywords.find(name) != keywords.end();
}

// A request SystemVerilog cannot express: a unit named by a keyword is no
// SystemVerilog module this source can name; its instance stays an
// unresolved reference.
static void dropKeywordRequests(
    std::vector<VhdlUhdmBuilder::SvRequest>& requests) {
  requests.erase(std::remove_if(requests.begin(), requests.end(),
                                [](const VhdlUhdmBuilder::SvRequest& r) {
                                  return isSvKeyword(r.module) ||
                                         std::any_of(
                                             r.params.begin(), r.params.end(),
                                             [](const auto& p) {
                                               return isSvKeyword(p.first);
                                             });
                                }),
                 requests.end());
}

static std::vector<std::string> requestKeys(
    const std::vector<VhdlUhdmBuilder::SvRequest>& requests) {
  std::vector<std::string> keys;
  keys.reserve(requests.size());
  for (const VhdlUhdmBuilder::SvRequest& r : requests) keys.push_back(r.key());
  std::sort(keys.begin(), keys.end());
  return keys;
}

// The probe elaborates the VHDL design alone: a VHDL entity instantiated
// from SystemVerilog is elaborated with its generic defaults, not with the
// values SystemVerilog gives it, and the defparams and binds of the
// SystemVerilog sources are not seen.  Only a compilation of the whole design
// tells what it asks for, and it is needed only when a SystemVerilog source
// names a VHDL entity.
// The identifiers of the SystemVerilog sources, and those written before
// `::` (a package or a class).  Comments and strings are not skipped: a
// name there only costs a compilation that changes nothing.
void Compiler::scanSvSources_(VhdlUhdmBuilder::SvMirror& scan) const {
  FileSystem* const fileSystem = FileSystem::getInstance();
  for (const PathId& fileId : m_commandLineParser->getSourceFiles()) {
    if (std::find(m_vhdlFiles.begin(), m_vhdlFiles.end(), fileId) !=
        m_vhdlFiles.end())
      continue;
    std::string text;
    if (!fileSystem->readContent(fileId, text)) continue;
    std::string previous;
    for (size_t i = 0; i < text.size();) {
      const unsigned char c = text[i];
      if (!(std::isalpha(c) || c == '_')) {
        ++i;
        continue;
      }
      size_t j = i;
      while (j < text.size() &&
             (std::isalnum(static_cast<unsigned char>(text[j])) ||
              text[j] == '_' || text[j] == '$'))
        ++j;
      std::string word = text.substr(i, j - i);
      size_t k = j;
      while (k < text.size() && (text[k] == ' ' || text[k] == '\t')) ++k;
      if (text.compare(k, 2, "::") == 0) scan.packages.insert(word);
      if (previous == "package") scan.declared.insert(word);
      scan.words.insert(word);
      previous = std::move(word);
      i = j;
    }
  }
}

// The probe elaborates the VHDL design alone: a VHDL entity instantiated
// from SystemVerilog is elaborated with its generic defaults, not with the
// values SystemVerilog gives it, and the defparams and binds of the
// SystemVerilog sources are not seen.  Only a compilation of the whole design
// tells what it asks for, and it is needed only when a SystemVerilog source
// names a VHDL entity.
bool Compiler::vhdlSvBindNeedsPreRun_(
    const std::vector<VhdlUhdmBuilder::SvRequest>& requests,
    const VhdlUhdmBuilder::SvMirror& scan) const {
  (void)requests;
  if (m_commandLineParser->link() || m_commandLineParser->sepComp())
    return false;
  // Whenever SystemVerilog names a VHDL entity, even when the probe asked
  // for nothing: an entity instantiated only from SystemVerilog with a
  // generic that has no default (a generic type, #2052) or an unconstrained
  // port is no root of a VHDL hierarchy, so the probe never elaborates it
  // nor sees the SystemVerilog instances inside it.  Only the run in the
  // SystemVerilog context does.  (A bind names its target entity too.)
  for (const std::string& word : scan.words) {
    std::string w = word;
    std::transform(w.begin(), w.end(), w.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    if (m_vhdlEntities.find(w) != m_vhdlEntities.end()) return true;
  }
  return false;
}

// Compiles the design, quietly and in memory, with the source generated from
// `requests`; `asked` receives what its VHDL elaboration asked for.
bool Compiler::preRunVhdlSvBind_(
    const std::vector<VhdlUhdmBuilder::SvRequest>& requests,
    std::vector<VhdlUhdmBuilder::SvRequest>& asked) {
  ErrorContainer errors(m_symbolTable);
  std::unique_ptr<CommandLineParser> clp =
      m_commandLineParser->quietCopy(&errors);
  errors.registerCmdLine(clp.get());
  Compiler nested(clp.get(), &errors, m_symbolTable);
  nested.m_vhdlForcedSvRequests = &requests;
  nested.m_vhdlForcedMirror = m_vhdlForcedMirror;
  const bool ok = nested.compile();
  if (CompileDesign* comp = nested.m_compileDesign) {
    comp->getSerializer().Purge();
    delete comp;
    nested.m_compileDesign = nullptr;
  }
  if (!ok || !nested.m_vhdlAskedSvRequestsSet) return false;
  asked = std::move(nested.m_vhdlAskedSvRequests);
  return true;
}

bool Compiler::addVhdlSvBind_() {
  if (m_vhdlParseFiles.empty() || !m_commandLineParser->elaborate())
    return true;
  // A parse tree recovered from a syntax error is never built.
  if (m_errors->getErrorStats().nbSyntax != 0) return true;
  auto& userTops = m_commandLineParser->getTopLevelModules();
  std::vector<VhdlUhdmBuilder::SvRequest> requests;
  std::string mirror;
  if (m_vhdlForcedSvRequests != nullptr) {
    requests = *m_vhdlForcedSvRequests;
    mirror = m_vhdlForcedMirror;
  } else {
    VhdlUhdmBuilder::SvMirror scan;
    scanSvSources_(scan);
    const bool precompiled = m_commandLineParser->precompiledCacheAllowed() &&
                             m_commandLineParser->getPrecompiledDirId();
    requests = VhdlUhdmBuilder::probe(
        getVhdlParseFiles(),
        std::vector<std::string>(userTops.begin(), userTops.end()), &scan,
        &mirror,
        precompiled ? FileSystem::getInstance()->toPlatformAbsPath(
                          m_commandLineParser->getPrecompiledDirId())
                    : std::filesystem::path(),
        m_commandLineParser->gc());
    m_vhdlForcedMirror = mirror;
    dropKeywordRequests(requests);
    if (vhdlSvBindNeedsPreRun_(requests, scan)) {
      // Each round elaborates what the previous one asked for, which may
      // ask for more: a chain SystemVerilog -> VHDL -> SystemVerilog ->
      // VHDL -> ... settles in one round per crossing.
      constexpr int kMaxRounds = 4;
      for (int round = 0; round < kMaxRounds; ++round) {
        std::vector<VhdlUhdmBuilder::SvRequest> asked;
        if (!preRunVhdlSvBind_(requests, asked)) break;
        dropKeywordRequests(asked);
        const bool settled = requestKeys(asked) == requestKeys(requests);
        requests = std::move(asked);
        if (settled) break;
      }
    }
  }
  if (requests.empty() && mirror.empty()) return true;
  FileSystem* const fileSystem = FileSystem::getInstance();
  const PathId dirId = m_commandLineParser->getCompileDirId();
  fileSystem->mkdirs(dirId);
  const PathId fileId =
      fileSystem->getChild(dirId, "vhdl_sv_bind.sv", m_symbolTable);
  std::string source = mirror;
  if (!requests.empty())
    source += VhdlUhdmBuilder::svBindSource(requests, m_vhdlSvInstances);
  if (!fileSystem->writeContent(fileId, source)) return false;
  m_vhdlSvBindFileId = fileId;
  // With explicit tops, the bind module must be elaborated too.
  if (!userTops.empty() && !requests.empty())
    m_commandLineParser->setTopLevelModule(VhdlUhdmBuilder::kSvBindModule);
  CompilationUnit* compUnit = m_commonCompilationUnit;
  addSourceFile_(fileId, compUnit);
  return true;
}

std::vector<VhdlParseFile*> Compiler::getVhdlParseFiles() const {
  std::vector<VhdlParseFile*> files;
  files.reserve(m_vhdlParseFiles.size());
  for (const auto& f : m_vhdlParseFiles) files.push_back(f.get());
  return files;
}

ErrorContainer::Stats Compiler::getErrorStats() const {
  ErrorContainer::Stats stats;
  for (const auto& s : m_errorContainers) {
    stats += s->getErrorStats();
  }

  return stats;
}

bool Compiler::cleanup_() {
  DeleteContainerPointersAndClear(&m_compilers);
  DeleteContainerPointersAndClear(&m_compilationUnits);
  DeleteContainerPointersAndClear(&m_symbolTables);
  DeleteContainerPointersAndClear(&m_errorContainers);
  return true;
}

bool Compiler::compileFileSet_(CompileSourceFile::Action action,
                               bool allowMultithread,
                               std::vector<CompileSourceFile*>& container) {
  FileSystem* const fileSystem = FileSystem::getInstance();
  const uint16_t maxThreadCount =
      allowMultithread ? m_commandLineParser->getNbMaxTreads() : 0;

  if (maxThreadCount < 1) {
    // Single thread
    for (CompileSourceFile* const source : container) {
#ifdef SURELOG_WITH_PYTHON
      source->setPythonInterp(PythonAPI::getMainInterp());
#endif
      bool status = compileOneFile_(source, action);
      m_errors->appendErrors(*source->getErrorContainer());
      m_errors->printMessages(m_commandLineParser->muteStdout());
      if ((!status) || source->getErrorContainer()->hasFatalErrors()) {
        return false;
      }
    }
  } else if (getCommandLineParser()->useTbb() &&
             (action != CompileSourceFile::Action::Parse)) {
#ifdef USETBB
    // TBB Thread management
    if (maxThreadCount) {
      for (CompileSourceFile* const source : container) {
        m_taskGroup.run(FunctorCompileOneFile(source, action));
      }
      m_taskGroup.wait();
      bool fatalErrors = false;
      for (CompileSourceFile* const source : container) {
        // Promote report to master error container
        m_errors->appendErrors(*source->getErrorContainer());
        if (source->getErrorContainer()->hasFatalErrors()) {
          fatalErrors = true;
        }
        if (getCommandLineParser()->pythonListener()) {
          source->shutdownPythonInterp();
        }
        m_errors->printMessages(m_commandLineParser->muteStdout());
      }
      if (fatalErrors) return false;
    } else {
      for (CompileSourceFile* const source : container) {
        source->setPythonInterp(PythonAPI::getMainInterp());
        bool status = compileOneFile_(source, action);
        m_errors->appendErrors(*souirce->getErrorContainer());
        m_errors->printMessages(m_commandLineParser->muteStdout());
        if ((!status) || source->getErrorContainer()->hasFatalErrors())
          return false;
      }
    }
#endif
  } else {
    // Custom Thread management

    // Optimize the load balance, try to even out the work in each thread by the
    // size of the files
    std::vector<std::vector<CompileSourceFile*>> jobArray(maxThreadCount);
    std::vector<uint64_t> jobSize(maxThreadCount, 0);

    for (CompileSourceFile* const source : container) {
      const uint32_t size = source->getJobSize(action);
      uint32_t newJobIndex = 0;
      uint64_t minJobQueue = ULLONG_MAX;
      for (uint16_t ii = 0; ii < maxThreadCount; ii++) {
        if (jobSize[ii] < minJobQueue) {
          newJobIndex = ii;
          minJobQueue = jobSize[ii];
        }
      }

      jobSize[newJobIndex] += size;
      jobArray[newJobIndex].push_back(source);
    }

    if (getCommandLineParser()->profile()) {
      if (action == CompileSourceFile::Preprocess)
        std::cout << "Preprocessing task" << std::endl;
      else if (action == CompileSourceFile::Parse)
        std::cout << "Parsing task" << std::endl;
      else
        std::cout << "Misc Task" << std::endl;
      for (uint16_t i = 0; i < maxThreadCount; i++) {
        std::cout << "Thread " << i << " : " << std::endl;
        int32_t sum = 0;
        for (const CompileSourceFile* job : jobArray[i]) {
          PathId fileId;
          if (job->getPreprocessor())
            fileId = job->getPreprocessor()->getFileId(0);
          else if (job->getParser())
            fileId = job->getParser()->getFileId(0);
          sum += job->getJobSize(action);
          std::cout << job->getJobSize(action) << " "
                    << fileSystem->toPath(fileId) << std::endl;
        }
        std::cout << ", Total: " << sum << std::endl << std::flush;
      }
    }

    // Create the threads with their respective workloads
    std::vector<std::thread*> threads;
    for (uint16_t i = 0; i < maxThreadCount; i++) {
      std::thread* th = new std::thread([=] {
        for (CompileSourceFile* job : jobArray[i]) {
#ifdef SURELOG_WITH_PYTHON
          if (getCommandLineParser()->pythonListener() ||
              getCommandLineParser()->pythonEvalScriptPerFile()) {
            PyThreadState* interpState = PythonAPI::initNewInterp();
            job->setPythonInterp(interpState);
          }
#endif
          job->compile(action);
#ifdef SURELOG_WITH_PYTHON
          if (getCommandLineParser()->pythonListener() ||
              getCommandLineParser()->pythonEvalScriptPerFile()) {
            job->shutdownPythonInterp();
          }
#endif
        }
      });
      threads.push_back(th);
    }

    // Wait for all of them to finish
    for (auto& t : threads) {
      t->join();
    }

    // Delete the threads
    DeleteContainerPointersAndClear(&threads);

    // Promote report to master error container
    bool fatalErrors = false;
    for (CompileSourceFile* const source : container) {
      m_errors->appendErrors(*source->getErrorContainer());
      if (source->getErrorContainer()->hasFatalErrors()) {
        fatalErrors = true;
      }
    }
    m_errors->printMessages(m_commandLineParser->muteStdout());

    if (fatalErrors) return false;
  }
  return true;
}

bool Compiler::compile() {
  FileSystem* const fileSystem = FileSystem::getInstance();
  std::string profile;
  Timer tmr;
  Timer tmrTotal;
  // Scan the libraries definition
  if (!parseLibrariesDef_()) return false;

  if (m_commandLineParser->profile()) {
    std::string msg = "Scan libraries took " +
                      StringUtils::to_string(tmr.elapsed_rounded()) + "s\n";
    std::cout << msg << std::endl;
    profile += msg;
    tmr.reset();
  }

  // Preprocess
  ppinit_();
  // The VHDL units are parsed first: the SystemVerilog modules they
  // instantiate are elaborated through a generated source (addVhdlSvBind_).
  const bool parsing = m_commandLineParser->parse() ||
                       m_commandLineParser->pythonListener() ||
                       m_commandLineParser->pythonEvalScriptPerFile() ||
                       m_commandLineParser->pythonEvalScript();
  if (parsing) {
    parseVhdl_();
    if (!addVhdlSvBind_()) return false;
  }
  createMultiProcessPreProcessor_();
  if (!compileFileSet_(CompileSourceFile::Preprocess,
                       m_commandLineParser->fileunit(), m_compilers)) {
    return false;
  }
  // Single thread post Preprocess
  if (!compileFileSet_(CompileSourceFile::PostPreprocess, false, m_compilers)) {
    return false;
  }

  if (m_commandLineParser->profile()) {
    std::string msg = "Preprocessing took " +
                      StringUtils::to_string(tmr.elapsed_rounded()) + "s\n";
    std::cout << msg << std::endl;
    for (const CompileSourceFile* compiler : m_compilers) {
      msg += compiler->getPreprocessor()->getProfileInfo();
    }
    std::cout << msg << std::endl;
    profile += msg;
    tmr.reset();
  }

  // Parse
  bool parserInitialized = false;
  if (m_commandLineParser->parse() || m_commandLineParser->pythonListener() ||
      m_commandLineParser->pythonEvalScriptPerFile() ||
      m_commandLineParser->pythonEvalScript()) {
    parseinit_();
    createFileList_();
    // No separate parsing children: in multi-process mode (-mp N, -lowmem)
    // the preprocessing child also parses every file into the parse cache
    // restored below.  The `-parseonly` children that used to follow parsed
    // the preprocessed OUTPUT files again and cached them under keys this
    // process never looks up, so their work was always discarded.
    parserInitialized = true;
    if (!compileFileSet_(CompileSourceFile::Parse, true, m_compilers)) {
      return false;  // Small files and large file chunks
    }
    if (!compileFileSet_(CompileSourceFile::Parse, true,
                         m_compilersParentFiles)) {
      return false;  // Recombine chunks
    }
  } else {
    createFileList_();
  }

  if (m_commandLineParser->profile()) {
    std::string msg =
        "Parsing took " + StringUtils::to_string(tmr.elapsed_rounded()) + "s\n";
    for (const CompileSourceFile* compilerParent : m_compilersParentFiles) {
      msg += compilerParent->getParser()->getProfileInfo();
    }
    for (const CompileSourceFile* compiler : m_compilers) {
      msg += compiler->getParser()->getProfileInfo();
    }

    std::cout << msg << std::endl;
    profile += msg;
    tmr.reset();
  }

  // Check Parsing
  CheckCompile* checkComp = new CheckCompile(this);
  bool parseOk = checkComp->check();
  delete checkComp;
  m_errors->printMessages(m_commandLineParser->muteStdout());

  // Python Listener
  if (parseOk && (m_commandLineParser->pythonListener() ||
                  m_commandLineParser->pythonEvalScriptPerFile())) {
    if (!parserInitialized) pythoninit_();
    if (!compileFileSet_(CompileSourceFile::PythonAPI, true, m_compilers))
      return false;
    if (!compileFileSet_(CompileSourceFile::PythonAPI, true,
                         m_compilersParentFiles))
      return false;

    if (m_commandLineParser->profile()) {
      std::string msg = "Python file processing took " +
                        StringUtils::to_string(tmr.elapsed_rounded()) + "s\n";
      std::cout << msg << std::endl;
      profile += msg;
      tmr.reset();
    }
  }

  if (parseOk && m_commandLineParser->compile()) {
    // Compile Design, has its own thread management
    m_compileDesign = new CompileDesign(this);
    m_compileDesign->compile();
    m_errors->printMessages(m_commandLineParser->muteStdout());

    if (m_commandLineParser->profile()) {
      std::string msg = "Compilation took " +
                        StringUtils::to_string(tmr.elapsed_rounded()) + "s\n";
      std::cout << msg << std::endl;
      profile += msg;
      tmr.reset();
    }

    m_compileDesign->purgeParsers();

    if (m_commandLineParser->elaborate()) {
      m_compileDesign->elaborate();
      m_errors->printMessages(m_commandLineParser->muteStdout());

      if (m_commandLineParser->profile()) {
        std::string msg = "Elaboration took " +
                          StringUtils::to_string(tmr.elapsed_rounded()) + "s\n";
        std::cout << msg << std::endl;
        profile += msg;
        tmr.reset();
      }

      if (m_commandLineParser->pythonEvalScript()) {
        PythonAPI::evalScript(
            fileSystem->toPath(m_commandLineParser->pythonEvalScriptId()),
            m_design);
        if (m_commandLineParser->profile()) {
          std::string msg = "Python design processing took " +
                            StringUtils::to_string(tmr.elapsed_rounded()) +
                            "s\n";
          profile += msg;
          std::cout << msg << std::endl;
          tmr.reset();
        }
      }
      m_errors->printMessages(m_commandLineParser->muteStdout());
    }

    PathId uhdmFileId = fileSystem->getChild(
        m_commandLineParser->getCompileDirId(), "surelog.uhdm",
        m_compileDesign->getCompiler()->getSymbolTable());
    m_uhdmDesign = m_compileDesign->writeUHDM(uhdmFileId);
    // Do not delete as now UHDM has to live past the compilation step
    // delete compileDesign;
  }
  if (m_commandLineParser->profile()) {
    std::string msg = "Total time " +
                      StringUtils::to_string(tmrTotal.elapsed_rounded()) +
                      "s\n";
    profile += msg;
    profile = std::string("==============\n") + "PROFILE\n" +
              std::string("==============\n") + profile + "==============\n";
    std::cout << profile << std::endl;
    m_errors->printToLogFile(profile);
  }
  return true;
}

void Compiler::registerAntlrPpHandlerForId(
    SymbolId id, PreprocessFile::AntlrParserHandler* pp) {
  std::map<SymbolId, PreprocessFile::AntlrParserHandler*>::iterator itr =
      m_antlrPpMap.find(id);
  if (itr != m_antlrPpMap.end()) {
    delete (*itr).second;
    m_antlrPpMap.erase(itr);
    m_antlrPpMap.emplace(id, pp);
    return;
  }
  m_antlrPpMap.emplace(id, pp);
}

PreprocessFile::AntlrParserHandler* Compiler::getAntlrPpHandlerForId(
    SymbolId id) {
  std::map<SymbolId, PreprocessFile::AntlrParserHandler*>::iterator itr =
      m_antlrPpMap.find(id);
  if (itr != m_antlrPpMap.end()) {
    PreprocessFile::AntlrParserHandler* ptr = (*itr).second;
    return ptr;
  }
  return nullptr;
}

bool Compiler::parseLibrariesDef_() {
  ParseLibraryDef* libParser = new ParseLibraryDef(
      m_commandLineParser, m_errors, m_symbolTable, m_librarySet, m_configSet);
  bool result = libParser->parseLibrariesDefinition();
  delete libParser;
  return result;
}
}  // namespace SURELOG
