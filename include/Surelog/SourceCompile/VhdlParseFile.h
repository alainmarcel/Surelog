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
 * File:   VhdlParseFile.h
 *
 * Parses one VHDL (IEEE 1076-2019) design file with grammar/VhdlParser.g4.
 * VHDL has no preprocessor in the SystemVerilog sense, so a VHDL file
 * bypasses PreprocessFile and ParseFile entirely.
 */

#ifndef SURELOG_VHDLPARSEFILE_H
#define SURELOG_VHDLPARSEFILE_H
#pragma once

#include <Surelog/Common/PathId.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace antlr4 {
class ANTLRInputStream;
class CommonTokenStream;
namespace tree {
class ParseTree;
}
}  // namespace antlr4

namespace SURELOG {
namespace rd {
class RdParserBase;
}

class ErrorContainer;
class SymbolTable;
class VhdlLexer;
class VhdlParser;

class VhdlParseFile final {
 public:
  VhdlParseFile(PathId fileId, SymbolTable* symbolTable,
                ErrorContainer* errors);
  ~VhdlParseFile();

  // Reads, lexes and parses the file; syntax errors are reported to the
  // error container as PA_SYNTAX_ERROR.  Returns false if the file cannot be
  // read, does not parse, or an `error directive fails its analysis.
  bool parse();

  // The VHDL source character set is ISO/IEC 8859-1 (LRM 15.2), and the IEEE
  // library sources themselves carry 8859-1 bytes.  ANTLR reads UTF-8, so
  // text that is not valid UTF-8 is converted from 8859-1.
  static std::string toUtf8(const std::string& text);

  // The values of conditional analysis identifiers set by the user
  // (-vhdlcond NAME=VALUE), keyed by lowercase name.  They come before the
  // standard ones (LRM 24.2), which they can override.
  using CondIdentifiers = std::map<std::string, std::string, std::less<>>;

  // A `warning or `error tool directive met in text that is analyzed.
  struct DirectiveMessage {
    uint32_t line = 0;    // 1-based
    uint16_t column = 0;  // 0-based, of the '`'
    bool error = false;
    std::string text;  // the string literal, without its quotes
  };

  // The value of a conditional analysis identifier (any case): the user's,
  // else the standard one (LRM 24.2), else "".
  static std::string condIdentifierValue(std::string_view name,
                                         const CondIdentifiers& user = {});

  // Conditional analysis (VHDL-2019, LRM 24.2): `if / `elsif / `else / `end
  // select the text that is analyzed.  The text left out, and the directive
  // lines themselves, are blanked, so that every line keeps its number.  The
  // `warning and `error directives of the text analyzed are appended to
  // `messages`, if given.
  static std::string applyToolDirectives(
      const std::string& text, const CondIdentifiers& user = {},
      std::vector<DirectiveMessage>* messages = nullptr);

  void setCondIdentifiers(const CondIdentifiers& user) {
    m_condIdentifiers = user;
  }

  // Synthesis pragmas: the text between a `-- pragma translate_off` comment
  // (or the `synthesis` / `synopsys` prefix, or `-- rtl_synthesis off`, IEEE
  // 1076.6) and the matching `translate_on` / `rtl_synthesis on` comment is
  // blanked, newlines kept, so that every line keeps its number.  The
  // comments themselves stay.  A `--` inside a string or character literal
  // is not a comment.  Applied under -synth and -filterprotected, as the
  // SystemVerilog preprocessor does.
  static std::string applyTranslateOff(const std::string& text);
  void setFilterTranslateOff(bool filter) { m_filterTranslateOff = filter; }

  // The recursive-descent parser (-rdparser / -rdparser-check, or
  // SURELOG_RDPARSER=on|check when not set): 0 off, 1 on, 2 check.
  void setRdParserMode(int mode) { m_rdParserMode = mode; }

  PathId getFileId() const { return m_fileId; }
  SymbolTable* getSymbolTable() const { return m_symbolTable; }
  ErrorContainer* getErrorContainer() const { return m_errors; }
  uint32_t getSyntaxErrorCount() const { return m_syntaxErrors; }
  void incrementSyntaxErrors() { ++m_syntaxErrors; }

  // The library the file's design units are analyzed into (LRM 13.2): the
  // library of the file in the -map library mapping, `work` by default.
  const std::string& getLibrary() const { return m_library; }
  void setLibrary(std::string_view library) { m_library = library; }

  // A library cell file (-v <file>, or -y <dir> +libext+.vhd): its
  // entities are bound when instantiated, never implicit tops.
  bool isLibraryCell() const { return m_libraryCell; }
  void setLibraryCell(bool cell) { m_libraryCell = cell; }

  // The (lowercase) names of the entities the file declares.
  std::vector<std::string> entityNames() const;
  // The (lowercase) names of the generics of the entity `name` declares,
  // in declaration order (empty for a generic that is a subprogram or a
  // package); false when the file declares no such entity.
  bool entityGenerics(std::string_view name,
                      std::vector<std::string>& generics) const;

  // The parse tree, owned by the parser; nullptr before parse(), and after
  // an `error directive failed the analysis.
  antlr4::tree::ParseTree* getTree() const { return m_tree; }

 private:
  const PathId m_fileId;
  SymbolTable* const m_symbolTable;
  ErrorContainer* const m_errors;
  uint32_t m_syntaxErrors = 0;
  std::string m_library = "work";
  bool m_libraryCell = false;
  bool m_filterTranslateOff = false;
  CondIdentifiers m_condIdentifiers;

  std::unique_ptr<antlr4::ANTLRInputStream> m_input;
  std::unique_ptr<VhdlLexer> m_lexer;
  std::unique_ptr<antlr4::CommonTokenStream> m_tokens;
  std::unique_ptr<VhdlParser> m_parser;
  // Owns m_tree when the recursive-descent parser built it.
  std::unique_ptr<rd::RdParserBase> m_rdParser;
  int m_rdParserMode = -1;
  antlr4::tree::ParseTree* m_tree = nullptr;
};

}  // namespace SURELOG

#endif /* SURELOG_VHDLPARSEFILE_H */
