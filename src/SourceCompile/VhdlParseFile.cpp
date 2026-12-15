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
 * File:   VhdlParseFile.cpp
 */

#include "Surelog/SourceCompile/VhdlParseFile.h"

#include <antlr4-runtime.h>
#include <parser/VhdlLexer.h>
#include <parser/VhdlParser.h>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "SourceCompile/RdParser/VhdlRdParser.h"
#include "Surelog/CommandLine/CommandLineParser.h"
#include "Surelog/Common/FileSystem.h"
#include "Surelog/Common/SymbolId.h"
#include "Surelog/ErrorReporting/Error.h"
#include "Surelog/ErrorReporting/ErrorContainer.h"
#include "Surelog/ErrorReporting/ErrorDefinition.h"
#include "Surelog/ErrorReporting/Location.h"
#include "Surelog/SourceCompile/RdParser/RdParserBase.h"
#include "Surelog/SourceCompile/RdParser/RdTreeCompare.h"
#include "Surelog/SourceCompile/SymbolTable.h"
#include "Surelog/Utils/StringUtils.h"
#include "Surelog/Utils/Timer.h"

namespace SURELOG {

namespace {
class VhdlErrorListener final : public antlr4::BaseErrorListener {
 public:
  explicit VhdlErrorListener(VhdlParseFile* file) : m_file(file) {}

  // The PSL words, and the four VHDL-2008 reserved for PSL, are identifiers:
  // where one is expected, `expecting {..., BASIC_IDENTIFIER, ...}` (or
  // `missing {...}`) says so without naming each of them.
  static std::string withoutPslWords(const std::string& msg) {
    size_t open = std::string::npos;
    for (const std::string_view key : {"expecting {", "missing {"}) {
      const size_t at = msg.find(key);
      if (at != std::string::npos) open = std::min(open, at + key.size());
    }
    // The last brace: '}' is a token of the set too.
    const size_t close = open == std::string::npos ? open : msg.rfind('}');
    if (close == std::string::npos || close < open ||
        msg.find("BASIC_IDENTIFIER", open) > close)
      return msg;
    std::string out = msg.substr(0, open);
    size_t pos = open;
    bool first = true;
    while (pos < close) {
      size_t end = msg.find(", ", pos);
      if (end == std::string::npos || end > close) end = close;
      const std::string_view token(msg.data() + pos, end - pos);
      if (token.rfind("PSL_", 0) != 0 && token != "KW_DEFAULT" &&
          token != "KW_PROPERTY" && token != "KW_SEQUENCE" &&
          token != "KW_VUNIT" && token != "KW_PARAMETER") {
        if (!first) out += ", ";
        out += token;
        first = false;
      }
      pos = end + 2;
    }
    return out + msg.substr(close);
  }
  void syntaxError(antlr4::Recognizer* recognizer,
                   antlr4::Token* offendingSymbol, size_t line,
                   size_t charPositionInLine, const std::string& msg,
                   std::exception_ptr e) final {
    m_file->incrementSyntaxErrors();
    SymbolId msgId =
        m_file->getSymbolTable()->registerSymbol(withoutPslWords(msg));
    // Columns as AntlrParserErrorListener reports them for SystemVerilog.
    Location loc(m_file->getFileId(), static_cast<uint32_t>(line),
                 static_cast<uint16_t>(charPositionInLine), msgId);
    Error err(ErrorDefinition::PA_SYNTAX_ERROR, loc);
    m_file->getErrorContainer()->addError(err);
  }

 private:
  VhdlParseFile* const m_file;
};

bool isValidUtf8(const std::string& s) {
  size_t i = 0;
  const size_t n = s.size();
  while (i < n) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    size_t len = 0;
    if (c < 0x80) {
      len = 1;
    } else if ((c >> 5) == 0x6) {
      len = 2;
    } else if ((c >> 4) == 0xE) {
      len = 3;
    } else if ((c >> 3) == 0x1E) {
      len = 4;
    } else {
      return false;
    }
    if (i + len > n) return false;
    for (size_t k = 1; k < len; ++k) {
      if ((static_cast<unsigned char>(s[i + k]) >> 6) != 0x2) return false;
    }
    i += len;
  }
  return true;
}
}  // namespace

VhdlParseFile::VhdlParseFile(PathId fileId, SymbolTable* symbolTable,
                             ErrorContainer* errors)
    : m_fileId(fileId), m_symbolTable(symbolTable), m_errors(errors) {}

VhdlParseFile::~VhdlParseFile() = default;

std::string VhdlParseFile::toUtf8(const std::string& text) {
  if (isValidUtf8(text)) return text;
  std::string out;
  out.reserve(text.size() + text.size() / 8);
  for (const char ch : text) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (c < 0x80) {
      out.push_back(ch);
    } else {
      out.push_back(static_cast<char>(0xC0 | (c >> 6)));
      out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
    }
  }
  return out;
}

namespace {
// The condition of a conditional analysis directive: relations between an
// identifier and a string literal, with not / and / or / xor / xnor / nand /
// nor and parentheses.
class DirectiveCondition {
 public:
  DirectiveCondition(std::string_view text,
                     const VhdlParseFile::CondIdentifiers& user)
      : m_text(text), m_user(user) {}

  bool evaluate() {
    const bool v = expression();
    skip();
    return v;
  }

 private:
  static std::string lower(std::string v) {
    for (char& c : v) c = static_cast<char>(tolower(c));
    return v;
  }
  void skip() {
    while (m_pos < m_text.size() && isspace(m_text[m_pos])) m_pos++;
  }
  std::string word() {
    skip();
    const size_t b = m_pos;
    while (m_pos < m_text.size() &&
           (isalnum(m_text[m_pos]) || m_text[m_pos] == '_'))
      m_pos++;
    return lower(std::string(m_text.substr(b, m_pos - b)));
  }
  std::string peekWord() {
    const size_t saved = m_pos;
    std::string w = word();
    m_pos = saved;
    return w;
  }
  bool relation() {
    skip();
    if (m_pos < m_text.size() && m_text[m_pos] == '(') {
      m_pos++;
      const bool v = expression();
      skip();
      if (m_pos < m_text.size() && m_text[m_pos] == ')') m_pos++;
      return v;
    }
    if (peekWord() == "not") {
      word();
      return !relation();
    }
    const std::string lhs = VhdlParseFile::condIdentifierValue(word(), m_user);
    skip();
    std::string op;
    while (m_pos < m_text.size() &&
           (m_text[m_pos] == '=' || m_text[m_pos] == '/' ||
            m_text[m_pos] == '<' || m_text[m_pos] == '>'))
      op.push_back(m_text[m_pos++]);
    skip();
    std::string rhs;
    if (m_pos < m_text.size() && m_text[m_pos] == '"') {
      m_pos++;
      while (m_pos < m_text.size() && m_text[m_pos] != '"')
        rhs.push_back(m_text[m_pos++]);
      if (m_pos < m_text.size()) m_pos++;
    }
    if (op == "=") return lhs == rhs;
    if (op == "/=") return lhs != rhs;
    if (op == "<") return lhs < rhs;
    if (op == "<=") return lhs <= rhs;
    if (op == ">") return lhs > rhs;
    if (op == ">=") return lhs >= rhs;
    return false;
  }
  bool expression() {
    bool v = relation();
    while (true) {
      const std::string op = peekWord();
      if (op == "and") {
        word();
        const bool r = relation();
        v = v && r;
      } else if (op == "or") {
        word();
        const bool r = relation();
        v = v || r;
      } else if (op == "xor") {
        word();
        v = v != relation();
      } else if (op == "xnor") {
        word();
        v = v == relation();
      } else if (op == "nand") {
        word();
        const bool r = relation();
        v = !(v && r);
      } else if (op == "nor") {
        word();
        const bool r = relation();
        v = !(v || r);
      } else {
        return v;
      }
    }
  }

  std::string_view m_text;
  const VhdlParseFile::CondIdentifiers& m_user;
  size_t m_pos = 0;
};

// The message of a `warning / `error directive: its string literal, where
// "" stands for one quote (LRM 15.7).  Without a literal, the rest of the
// line.
std::string directiveMessage(std::string_view rest) {
  const size_t open = rest.find('"');
  // A comment before any literal ends the line.
  if (const size_t c = rest.find("--"); c < open) rest = rest.substr(0, c);
  if (open >= rest.size()) {
    size_t b = 0;
    size_t e = rest.size();
    while (b < e && isspace(static_cast<unsigned char>(rest[b]))) b++;
    while (e > b && isspace(static_cast<unsigned char>(rest[e - 1]))) e--;
    return std::string(rest.substr(b, e - b));
  }
  std::string msg;
  for (size_t i = open + 1; i < rest.size(); i++) {
    if (rest[i] == '"') {
      if (i + 1 < rest.size() && rest[i + 1] == '"') {
        msg.push_back('"');
        i++;
        continue;
      }
      break;
    }
    msg.push_back(rest[i]);
  }
  return msg;
}
}  // namespace

std::string VhdlParseFile::condIdentifierValue(std::string_view name,
                                               const CondIdentifiers& user) {
  std::string key(name);
  for (char& c : key) c = static_cast<char>(tolower(c));
  if (auto it = user.find(key); it != user.end()) return it->second;
  // The standard conditional analysis identifiers (LRM 24.2).
  if (key == "vhdl_version") return "2019";
  if (key == "tool_type") return "SYNTHESIS";
  if (key == "tool_vendor") return "chipsalliance";
  if (key == "tool_name") return "Surelog";
  if (key == "tool_edition") return "";
  if (key == "tool_version")
    return std::string(CommandLineParser::getVersionNumber());
  return "";
}

std::string VhdlParseFile::applyToolDirectives(
    const std::string& text, const CondIdentifiers& user,
    std::vector<DirectiveMessage>* messages) {
  if (text.find('`') == std::string::npos) return text;
  // One entry per open `if: whether its text is analyzed, whether a branch
  // was taken already, whether the enclosing text is analyzed.
  struct Level {
    bool active;
    bool taken;
    bool outer;
  };
  std::vector<Level> levels;
  std::string out;
  out.reserve(text.size());
  size_t pos = 0;
  uint32_t lineNo = 0;
  while (pos < text.size()) {
    lineNo++;
    size_t eol = text.find('\n', pos);
    if (eol == std::string::npos) eol = text.size();
    const std::string_view line(text.data() + pos, eol - pos);
    size_t first = 0;
    while (first < line.size() && (line[first] == ' ' || line[first] == '\t'))
      first++;
    const bool directive = first < line.size() && line[first] == '`';
    bool keep = levels.empty() || levels.back().active;
    if (directive) {
      keep = false;
      size_t p = first + 1;
      while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) p++;
      const size_t b = p;
      while (p < line.size() && isalpha(line[p])) p++;
      std::string kw(line.substr(b, p - b));
      for (char& c : kw) c = static_cast<char>(tolower(c));
      // The condition ends at `then`, or at a comment.
      std::string cond(line.substr(p));
      if (const size_t c = cond.find("--"); c != std::string::npos)
        cond.resize(c);
      std::string lowered = cond;
      for (char& c : lowered) c = static_cast<char>(tolower(c));
      if (const size_t t = lowered.rfind("then"); t != std::string::npos)
        cond.resize(t);
      const bool outer = levels.empty() || levels.back().active;
      if (kw == "if") {
        const bool v = outer && DirectiveCondition(cond, user).evaluate();
        levels.push_back({v, v, outer});
      } else if (kw == "elsif" && !levels.empty()) {
        Level& l = levels.back();
        l.active =
            l.outer && !l.taken && DirectiveCondition(cond, user).evaluate();
        l.taken = l.taken || l.active;
      } else if (kw == "else" && !levels.empty()) {
        Level& l = levels.back();
        l.active = l.outer && !l.taken;
        l.taken = true;
      } else if (kw == "end" && !levels.empty()) {
        levels.pop_back();
      } else if ((kw == "warning" || kw == "error") && outer) {
        if (messages != nullptr)
          messages->push_back({lineNo, static_cast<uint16_t>(first),
                               kw == "error",
                               directiveMessage(line.substr(p))});
      }
      // Any other directive (`protect) is left out.
    }
    if (keep)
      out.append(line);
    else
      out.append(line.size(), ' ');
    if (eol < text.size()) out.push_back('\n');
    pos = eol + 1;
  }
  return out;
}

// Whether `comment` (from its `--`) is a translate_off (1) / translate_on (2)
// pragma, else 0.
static int translatePragma(std::string_view comment) {
  std::string c(comment.substr(2));
  for (char& ch : c) ch = static_cast<char>(tolower(ch));
  std::vector<std::string> words;
  size_t i = 0;
  while (i < c.size() && words.size() < 3) {
    while (i < c.size() && isspace(static_cast<unsigned char>(c[i]))) ++i;
    size_t b = i;
    while (i < c.size() && !isspace(static_cast<unsigned char>(c[i]))) ++i;
    if (i > b) words.emplace_back(c.substr(b, i - b));
  }
  if (words.size() < 2) return 0;
  const std::string& p = words[0];
  const std::string& w = words[1];
  if (p == "pragma" || p == "synthesis" || p == "synopsys") {
    if (w == "translate_off") return 1;
    if (w == "translate_on") return 2;
  } else if (p == "rtl_synthesis") {
    if (w == "off") return 1;
    if (w == "on") return 2;
  }
  return 0;
}

std::string VhdlParseFile::applyTranslateOff(const std::string& text) {
  if (text.find("translate_o") == std::string::npos &&
      text.find("rtl_synthesis") == std::string::npos) {
    std::string lowered = text;
    for (char& ch : lowered) ch = static_cast<char>(tolower(ch));
    if (lowered.find("translate_o") == std::string::npos &&
        lowered.find("rtl_synthesis") == std::string::npos)
      return text;
  }
  std::string out = text;
  bool off = false;
  // The last non-blank character outside a comment: a tick after a name or
  // a closing bracket is an attribute, not a character literal.
  char prev = 0;
  const size_t n = text.size();
  size_t i = 0;
  auto blank = [&](size_t b, size_t e) {
    if (!off) return;
    for (size_t k = b; k < e && k < n; ++k)
      if (out[k] != '\n' && out[k] != '\r') out[k] = ' ';
  };
  while (i < n) {
    const char ch = text[i];
    if (ch == '-' && i + 1 < n && text[i + 1] == '-') {
      size_t e = text.find('\n', i);
      if (e == std::string::npos) e = n;
      const int p = translatePragma(std::string_view(text).substr(i, e - i));
      if (p == 1) {
        off = true;
      } else if (p == 2) {
        off = false;
      } else {
        blank(i, e);
      }
      i = e;
      continue;
    }
    if (ch == '/' && i + 1 < n && text[i + 1] == '*') {
      size_t e = text.find("*/", i + 2);
      e = e == std::string::npos ? n : e + 2;
      blank(i, e);
      i = e;
      continue;
    }
    if (ch == '"') {
      size_t e = i + 1;
      while (e < n && text[e] != '\n') {
        if (text[e] == '"') {
          if (e + 1 < n && text[e + 1] == '"') {
            e += 2;
            continue;
          }
          ++e;
          break;
        }
        ++e;
      }
      blank(i, e);
      prev = '"';
      i = e;
      continue;
    }
    if (ch == '\'' && i + 2 < n && text[i + 2] == '\'' &&
        !(isalnum(static_cast<unsigned char>(prev)) || prev == '_' ||
          prev == ')' || prev == ']')) {
      blank(i, i + 3);
      prev = '\'';
      i += 3;
      continue;
    }
    blank(i, i + 1);
    if (!isspace(static_cast<unsigned char>(ch))) prev = ch;
    ++i;
  }
  return out;
}

bool VhdlParseFile::parse() {
  FileSystem* const fileSystem = FileSystem::getInstance();
  std::string content;
  if (!fileSystem->readContent(m_fileId, content)) {
    Location loc(m_fileId);
    Error err(ErrorDefinition::PA_CANNOT_OPEN_FILE, loc);
    m_errors->addError(err);
    return false;
  }

  std::vector<DirectiveMessage> messages;
  std::string text =
      applyToolDirectives(toUtf8(content), m_condIdentifiers, &messages);
  if (m_filterTranslateOff) text = applyTranslateOff(text);
  bool directiveError = false;
  for (const DirectiveMessage& m : messages) {
    Location loc(m_fileId, m.line, m.column,
                 m_symbolTable->registerSymbol(m.text));
    Error err(m.error ? ErrorDefinition::PA_VHDL_ERROR_DIRECTIVE
                      : ErrorDefinition::PA_VHDL_WARNING_DIRECTIVE,
              loc);
    m_errors->addError(err);
    directiveError |= m.error;
  }

  VhdlErrorListener errorListener(this);
  m_input = std::make_unique<antlr4::ANTLRInputStream>(std::move(text));
  m_lexer = std::make_unique<VhdlLexer>(m_input.get());
  m_lexer->removeErrorListeners();
  m_lexer->addErrorListener(&errorListener);
  m_tokens = std::make_unique<antlr4::CommonTokenStream>(m_lexer.get());
  int rdMode = m_rdParserMode;
  if (rdMode < 0) {
    const char* env = std::getenv("SURELOG_RDPARSER");
    const std::string_view v(env == nullptr ? "" : env);
    rdMode = (v == "off" || v == "0") ? 0 : (v == "check") ? 2 : 1;
  }
  bool parsed = false;
  if (rdMode == 1) {
    // The recursive-descent parser.  It reports the syntax errors itself,
    // at the token where the parse failed, and recovers by deleting the
    // failing statement: ANTLR's parser does not run.  A lexer error was
    // reported by the lexer already.
    m_tokens->fill();
    Timer rdTmr;
    auto rdParser = std::make_unique<rd::VhdlRdParser>(m_tokens.get());
    rdParser->setRecoveryTokens(
        {VhdlParser::SEMI},
        {VhdlParser::KW_BEGIN, VhdlParser::KW_END, VhdlParser::KW_IS});
    antlr4::tree::ParseTree* tree = rdParser->parseRecovering();
    for (antlr4::Token* t : rdParser->syntaxErrors()) {
      const std::string msg = t->getType() == antlr4::Token::EOF
                                  ? std::string("unexpected end of file")
                                  : StrCat("unexpected '", t->getText(), "'");
      errorListener.syntaxError(nullptr, t, t->getLine(),
                                t->getCharPositionInLine(), msg, nullptr);
    }
    antlr4::Token* t = rdParser->failureToken();
    if (std::getenv("SURELOG_RDPARSER_LOG") != nullptr) {
      rd::rdLog(StrCat("RDPARSE ",
                       tree != nullptr       ? "OK "
                       : rdParser->tooDeep() ? "DEEP "
                                             : "INVALID ",
                       fileSystem->toPath(m_fileId), ":",
                       tree == nullptr && t ? t->getLine() : 0,
                       " errors=", rdParser->syntaxErrors().size(),
                       " rd=", rdTmr.elapsed()));
    }
    if (tree == nullptr && rdParser->tooDeep()) {
      // Nested deeper than the stack allows: ANTLR would overflow it.
      Location loc(
          m_fileId, t ? static_cast<uint32_t>(t->getLine()) : 0,
          t ? static_cast<uint16_t>(t->getCharPositionInLine()) : 0,
          m_symbolTable->registerSymbol("nesting too deep for the parser"));
      Error err(ErrorDefinition::PA_SYNTAX_ERROR, loc);
      m_errors->addError(err);
      ++m_syntaxErrors;
    }
    // No deletion made the input valid (or it is too deep): the errors are
    // reported, and the file stands as empty.
    if (tree == nullptr) tree = rdParser->parseEmpty();
    if (tree != nullptr) {
      m_tree = tree;
      m_rdParser = std::move(rdParser);
      parsed = true;
    }
  }
  // ANTLR's parser runs only with -nordparser or -rdparser-check.
  if (!parsed && rdMode != 1) {
    Timer antlrTmr;
    m_parser = std::make_unique<VhdlParser>(m_tokens.get());
    m_parser->removeErrorListeners();
    m_parser->addErrorListener(&errorListener);
    m_tree = m_parser->design_file();
    const double antlrSeconds = antlrTmr.elapsed();
    if (rdMode == 2) {
      Timer rdTmr;
      rd::VhdlRdParser rdParser(m_tokens.get());
      antlr4::tree::ParseTree* tree = rdParser.parse();
      const double rdSeconds = rdTmr.elapsed();
      const bool antlrErrors = m_syntaxErrors > 0;
      std::string status;
      std::string detail;
      antlr4::Token* where = nullptr;
      if (tree == nullptr) {
        where = rdParser.failureToken();
        status = antlrErrors ? "BOTH_REJECT"
                             : (rdParser.tooDeep() ? "DEEP" : "DECLINE");
      } else if (antlrErrors) {
        status = "ANTLR_REJECT";
      } else {
        detail = rd::compareParseTrees(m_tree, tree, m_parser->getRuleNames(),
                                       &where);
        status = detail.empty() ? "SAME" : "DIFF";
      }
      rd::rdLog(StrCat("RDCHECK ", status, " ", fileSystem->toPath(m_fileId),
                       ":", where ? where->getLine() : 0,
                       " vhdl antlr=", antlrSeconds, " rd=", rdSeconds,
                       " retries=", rdParser.retries(),
                       detail.empty() ? "" : " : ", detail));
    }
  }
  // The listener lives on this stack frame.
  m_lexer->removeErrorListeners();
  if (m_parser) m_parser->removeErrorListeners();
  // An `error directive fails the analysis of the file (LRM 24.2): its
  // syntax errors are still reported, but none of its design units is
  // analyzed.
  if (directiveError) {
    m_tree = nullptr;
    return false;
  }
  return m_syntaxErrors == 0;
}

std::vector<std::string> VhdlParseFile::entityNames() const {
  std::vector<std::string> names;
  auto* df = dynamic_cast<VhdlParser::Design_fileContext*>(m_tree);
  if (df == nullptr) return names;
  for (VhdlParser::Design_unitContext* du : df->design_unit()) {
    VhdlParser::Primary_unitContext* pu = du->library_unit()->primary_unit();
    if (pu == nullptr || pu->entity_declaration() == nullptr) continue;
    std::string name = pu->entity_declaration()->identifier(0)->getText();
    if (name.empty() || name[0] != '\\')
      std::transform(name.begin(), name.end(), name.begin(),
                     [](unsigned char c) { return std::tolower(c); });
    names.push_back(name);
  }
  return names;
}

// A VHDL name, lowercase unless it is an extended identifier.
static std::string vhdlKey(std::string name) {
  if (name.empty() || name[0] != '\\')
    std::transform(name.begin(), name.end(), name.begin(),
                   [](unsigned char c) { return std::tolower(c); });
  return name;
}

bool VhdlParseFile::entityGenerics(std::string_view name,
                                   std::vector<std::string>& generics) const {
  auto* df = dynamic_cast<VhdlParser::Design_fileContext*>(m_tree);
  if (df == nullptr) return false;
  for (VhdlParser::Design_unitContext* du : df->design_unit()) {
    VhdlParser::Primary_unitContext* pu = du->library_unit()->primary_unit();
    VhdlParser::Entity_declarationContext* ed =
        pu ? pu->entity_declaration() : nullptr;
    if (ed == nullptr || vhdlKey(ed->identifier(0)->getText()) != name)
      continue;
    generics.clear();
    VhdlParser::Generic_clauseContext* gc = ed->generic_clause();
    if (gc == nullptr) return true;
    for (VhdlParser::Interface_elementContext* ie :
         gc->generic_list()->interface_list()->interface_element()) {
      VhdlParser::Interface_declarationContext* d = ie->interface_declaration();
      std::vector<VhdlParser::IdentifierContext*> ids;
      if (VhdlParser::Interface_object_declarationContext* o =
              d->interface_object_declaration()) {
        if (o->interface_constant_declaration())
          ids = o->interface_constant_declaration()
                    ->identifier_list()
                    ->identifier();
        else if (o->interface_signal_declaration())
          ids = o->interface_signal_declaration()
                    ->identifier_list()
                    ->identifier();
        else if (o->interface_variable_declaration())
          ids = o->interface_variable_declaration()
                    ->identifier_list()
                    ->identifier();
        else if (o->interface_file_declaration())
          ids =
              o->interface_file_declaration()->identifier_list()->identifier();
      } else if (VhdlParser::Interface_type_declarationContext* t =
                     d->interface_type_declaration()) {
        ids = {t->interface_incomplete_type_declaration()->identifier()};
      }
      if (ids.empty()) generics.emplace_back();
      for (VhdlParser::IdentifierContext* id : ids)
        generics.push_back(vhdlKey(id->getText()));
    }
    return true;
  }
  return false;
}

}  // namespace SURELOG
