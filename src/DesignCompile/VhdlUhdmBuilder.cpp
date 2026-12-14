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
 * File:   VhdlUhdmBuilder.cpp
 */

#include "Surelog/DesignCompile/VhdlUhdmBuilder.h"

#include <antlr4-runtime.h>
#include <parser/VhdlLexer.h>
#include <parser/VhdlParser.h>
#include <uhdm/UhdmListener.h>
#include <uhdm/uhdm.h>
#include <uhdm/vhpi_user.h>
#include <uhdm/vpi_user.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <sys/resource.h>
#endif

#include "Surelog/Common/FileSystem.h"
#include "Surelog/Common/PathId.h"
#include "Surelog/Common/SymbolId.h"
#include "Surelog/ErrorReporting/Error.h"
#include "Surelog/ErrorReporting/ErrorContainer.h"
#include "Surelog/ErrorReporting/ErrorDefinition.h"
#include "Surelog/ErrorReporting/Location.h"
#include "Surelog/SourceCompile/SymbolTable.h"
#include "Surelog/SourceCompile/VhdlParseFile.h"
#include "Surelog/Utils/StringUtils.h"

namespace SURELOG {

using namespace UHDM;  // NOLINT
using VP = VhdlParser;
using Ctx = antlr4::ParserRuleContext;

namespace {

// A 128-bit two's complement integer: what the static evaluator computes
// past the 64 bits of a VHDL integer or of a numeric_std vector, before it
// checks the result fits.  Portable: MSVC has no __int128 (#4495).  Every
// operation wraps modulo 2^128, as unsigned arithmetic does.
struct Wide {
  uint64_t lo = 0;
  uint64_t hi = 0;
  constexpr Wide() = default;
  constexpr Wide(int64_t v)  // NOLINT(google-explicit-constructor)
      : lo(static_cast<uint64_t>(v)), hi(v < 0 ? ~uint64_t{0} : 0) {}
  static Wide fromUnsigned(uint64_t v) {
    Wide w;
    w.lo = v;
    return w;
  }
  explicit operator int64_t() const { return static_cast<int64_t>(lo); }
  bool negative() const { return (hi >> 63) != 0; }

  friend Wide operator+(Wide a, Wide b) {
    Wide r;
    r.lo = a.lo + b.lo;
    r.hi = a.hi + b.hi + (r.lo < a.lo ? 1 : 0);
    return r;
  }
  friend Wide operator-(Wide a) {
    Wide r;
    r.lo = ~a.lo + 1;
    r.hi = ~a.hi + (r.lo == 0 ? 1 : 0);
    return r;
  }
  friend Wide operator-(Wide a, Wide b) { return a + -b; }
  friend Wide operator*(Wide a, Wide b) {
    // The low 128 bits of the product: a.lo * b.lo in full, the cross
    // terms in the high half only.
    const uint64_t a0 = a.lo & 0xffffffffU, a1 = a.lo >> 32;
    const uint64_t b0 = b.lo & 0xffffffffU, b1 = b.lo >> 32;
    const uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    const uint64_t mid =
        (p00 >> 32) + (p01 & 0xffffffffU) + (p10 & 0xffffffffU);
    Wide r;
    r.lo = (mid << 32) | (p00 & 0xffffffffU);
    r.hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32) + a.lo * b.hi +
           a.hi * b.lo;
    return r;
  }
  Wide& operator*=(Wide b) { return *this = *this * b; }
  friend Wide operator<<(Wide a, int64_t k) {
    Wide r;
    if (k <= 0) return k == 0 ? a : r;
    if (k >= 128) return r;
    if (k >= 64) {
      r.hi = a.lo << (k - 64);
    } else {
      r.hi = (a.hi << k) | (a.lo >> (64 - k));
      r.lo = a.lo << k;
    }
    return r;
  }
  // Arithmetic: the sign fills the vacated bits.
  friend Wide operator>>(Wide a, int64_t k) {
    const uint64_t fill = a.negative() ? ~uint64_t{0} : 0;
    Wide r;
    if (k <= 0) return a;
    if (k >= 128) {
      r.lo = r.hi = fill;
    } else if (k >= 64) {
      r.hi = fill;
      r.lo = k == 64 ? a.hi : (a.hi >> (k - 64)) | (fill << (128 - k));
    } else {
      r.lo = (a.lo >> k) | (a.hi << (64 - k));
      r.hi = (a.hi >> k) | (fill << (64 - k));
    }
    return r;
  }
  friend Wide operator&(Wide a, Wide b) {
    Wide r;
    r.lo = a.lo & b.lo;
    r.hi = a.hi & b.hi;
    return r;
  }
  friend bool operator==(Wide a, Wide b) {
    return a.lo == b.lo && a.hi == b.hi;
  }
  friend bool operator!=(Wide a, Wide b) { return !(a == b); }
  friend bool operator<(Wide a, Wide b) {
    if (a.hi != b.hi)
      return static_cast<int64_t>(a.hi) < static_cast<int64_t>(b.hi);
    return a.lo < b.lo;
  }
  friend bool operator>(Wide a, Wide b) { return b < a; }
  friend bool operator<=(Wide a, Wide b) { return !(b < a); }
  friend bool operator>=(Wide a, Wide b) { return !(a < b); }
};

std::string lower(std::string_view s) {
  std::string r(s);
  std::transform(r.begin(), r.end(), r.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return r;
}

// VHDL identifiers are case-insensitive, extended identifiers (\Foo\) are not.
std::string idOf(antlr4::tree::ParseTree* t) {
  if (t == nullptr) return "";
  const std::string text = t->getText();
  if (!text.empty() && text[0] == '\\') return text;
  return lower(text);
}

// Whether `id` is an extended identifier (\Foo\).
bool isExtendedId(std::string_view id) {
  return id.size() >= 2 && id.front() == '\\' && id.back() == '\\';
}

// The name a VHDL identifier designates in SystemVerilog: an extended
// identifier its characters, case kept (\\ is one backslash), a basic one
// as it is spelled.
std::string svNameOf(std::string_view id) {
  if (!isExtendedId(id)) return std::string(id);
  std::string out;
  for (size_t k = 1; k + 1 < id.size(); k++) {
    out.push_back(id[k]);
    if (id[k] == '\\' && k + 2 < id.size() && id[k + 1] == '\\') k++;
  }
  return out;
}

// Whether the SystemVerilog name `sv` is the one the VHDL identifier `id`
// (as idOf spells it) designates: exactly for an extended identifier,
// without case for a basic one.
bool svNameIs(std::string_view sv, std::string_view id) {
  return isExtendedId(id) ? sv == svNameOf(id) : lower(sv) == id;
}

struct PackageInfo;
struct GenericSubprogram;

// A value of the static evaluator (LRM 9.4): what an expression of a constant
// function, a constant or a generic computes at elaboration.
//   Int     an integer, a boolean (0 / 1) or the position of an enumeration
//           literal that is an identifier;
//   Real    a floating point number;
//   Char    a character literal of an enumeration type (bit, std_ulogic,
//           character, a type of the design), kept as the character;
//   Array   its elements, leftmost first, with the left bound and the
//           direction of its index range (an array of arrays for more than
//           one dimension);
//   Record  its elements, in the order of the declaration.
// A Val is also the prototype of a subtype: its default value, with the
// constraints an assignment checks.
struct Val {
  enum Kind { Int, Real, Char, Array, Record };
  enum Cls { Unknown, Bit, Logic, Character, Enum };
  Kind kind = Int;
  int64_t i = 0;  // Int: the value; Char: the character
  // Int: the range of the subtype, and whether it is boolean.
  int64_t lo = INT64_MIN;
  int64_t hi = INT64_MAX;
  bool boolean = false;
  double r = 0;
  Cls cls = Unknown;  // Char: the type it is a literal of
  // The enumeration type of an Int or a Char that is of one the design
  // declares.
  const UHDM::enum_typespec* et = nullptr;
  std::vector<Val> elems;
  std::vector<std::string> names;  // Record: the element names
  // Array: the index range is `left` to / downto, known when `bounded`.
  // When not, `norm` tells that the value takes the left bound of the index
  // subtype, ascending, where it meets a type (a literal, an aggregate, a
  // concatenation: LRM 9.2.5, 9.3.2), and `hasIdx` that `left` is that
  // bound (in the prototype of an unconstrained type).
  int64_t left = 0;
  bool down = false;
  bool bounded = false;
  bool norm = false;
  bool hasIdx = false;
  // Array: 1 an UNSIGNED and 2 a SIGNED of ieee.numeric_std, whose
  // operators are arithmetic; 3 a number of another package, whose
  // operators are not known here.
  int num = 0;
  std::shared_ptr<const Val> elem;  // Array: the prototype of an element

  int64_t right() const {
    const int64_t n = static_cast<int64_t>(elems.size());
    return down ? left - (n - 1) : left + (n - 1);
  }
};

// The value of a constant, computed when first read and kept with the
// declaration.
struct ValCell {
  int64_t epoch = -1;
  bool ok = false;
  bool busy = false;
  Val v;
};

// The value of a shared variable while the declarative part that declares
// it is elaborated (LRM 14.4.2.1: its declarations in order), which the
// impure functions that part calls may read and write.  Dead once its value
// is no longer known: past that part, or after a declaration that may have
// changed it without being interpreted.
struct ElabVar {
  Val v;
  bool live = true;
};

// A named entity visible in a declarative region.
struct Sym {
  enum Kind {
    Object,
    Type,
    EnumLit,
    Subprogram,
    Component,
    Package,
    View,
    // An uninstantiated generic subprogram (LRM 4.2.1): nothing a call
    // binds to, only what `is new` instantiates.
    GenericSub
  };
  Kind kind = Object;
  // net, variable, parameter, enum_const, task_func, mode_view
  any* obj = nullptr;
  typespec* ts = nullptr;  // the object's type, or the type itself
  bool hasValue = false;   // folded value of a constant, generic or genvar
  int64_t value = 0;
  // The value of a constant or generic that is a string literal.
  bool hasStr = false;
  std::string str;
  // The value of a constant or generic of a composite type, as written: the
  // expression and the region it is read in (the constant's own, or the one
  // that instantiates the generic's unit).  An element of it may be static
  // where the whole is not a scalar (`EN_LIST(i)`, `cfg.width`).
  VhdlParser::ExpressionContext* init = nullptr;
  struct VScope* initScope = nullptr;
  // The value of a variable, a constant or a formal of a function being
  // interpreted; and the computed value of `init` (see ValCell).
  std::shared_ptr<Val> val;
  mutable std::shared_ptr<ValCell> cell;
  // A shared variable of the declarative part being elaborated.
  std::shared_ptr<ElabVar> elab;
  bool isFunction = false;
  VP::Interface_listContext* formals = nullptr;
  // A subprogram's signature (LRM 4.5.3): the names of its formals, the
  // type marks of their types and of its result, lowercase.  A body
  // completes the declaration with the same signature; a call picks the
  // overload whose formal types its actuals fit.
  bool hasSignature = false;
  std::vector<std::string> formalNames;
  std::vector<std::string> formalTypes;
  std::string returnType;
  VP::Component_declarationContext* comp = nullptr;
  // An object alias: the name of the object it renames, used in its place.
  std::string alias;
  // An alias of a selection (`alias hi is x(7 downto 4)`): the name it
  // stands for and the scope that name is written in.
  VP::NameContext* aliasOf = nullptr;
  struct VScope* aliasScope = nullptr;
  // ...and, when it is a static slice of a plain object, what a selection
  // of the alias needs: the object, the slice's bounds and the alias's own.
  bool aliasSlice = false;
  std::string aliasBase;
  any* aliasBaseObj = nullptr;
  int64_t aliasTl = 0, aliasTr = 0, aliasAl = 0, aliasAr = 0;
  // An alias that keeps the indices of what it names (no subtype of its
  // own, or the range of the name itself): a selection of the alias is the
  // same selection of that name.
  bool aliasTransparent = false;
  // An alias of a whole array under bounds of its own that are not static
  // (`alias n : t(1 to a'length) is a`, LRM 6.6.2): the range it declares
  // and the type of the object, whose bounds an index is translated to.
  VP::Explicit_rangeContext* aliasRange = nullptr;
  typespec* aliasTargetTs = nullptr;
  // An alias of a constant under bounds of its own, which is a constant of
  // those bounds: the range it declares, for an alias declared over
  // `n'range` in the same region (aliasScope).
  VP::Explicit_rangeContext* constAliasRange = nullptr;
  PackageInfo* pkg = nullptr;
  GenericSubprogram* generic = nullptr;
  // A subtype of an enumeration or character type: its range, which the
  // typespec (the base type's own) cannot carry.
  range* subRange = nullptr;
  // A port of an entity or a block: its direction (vpiInput, ...); 0 for
  // any other object.
  int portDir = 0;
  // A subtype declared with a range (`subtype hi is natural range n - 1
  // downto n / 2`): the range as written and the region it is written in.
  // Its name used as a discrete range is that range, bounds that are not
  // static included.
  VhdlParser::Explicit_rangeContext* subRangeCtx = nullptr;
  struct VScope* subScope = nullptr;
  // A subtype declared with a resolution function (`subtype rbit is
  // wired_or bit`): the function's name.
  std::string resolution;
};

struct VConfig;

struct VScope {
  VScope* parent = nullptr;
  std::string fullName;
  std::unordered_map<std::string, std::vector<Sym>> syms;
  // A package body's own declarations (LRM 4.8): visible inside the package,
  // never through `use pkg.all` or `pkg.item`.  std_logic_1164's body
  // declares `type MVL9plus is ('U', 'X', '0', '1', ...)`; leaked, its
  // literals shadowed std_ulogic's in every design that uses the package.
  std::unordered_map<std::string, std::vector<Sym>> bodySyms;
  bool inBody = false;  // add() declares into bodySyms
  // The configuration specifications of this declarative region
  // (`for u1, u2 : comp use entity work.e(a);`), in declaration order.
  struct Binding {
    std::vector<std::string> labels;  // empty: `all` or `others`
    std::string comp;
    VhdlParser::Binding_indicationContext* bi = nullptr;
    // From a configuration declaration: after the region's own.
    bool fromConfig = false;
    // ...and the file that declaration is in, which a report on the
    // binding names.
    std::string file;
    PathId fileId;
    // The block configuration a component configuration gives the
    // architecture of the entity it binds (`for u : c use entity work.e(a);
    // for a ... end for; end for;`).
    const VConfig* config = nullptr;
  };
  std::vector<Binding> bindings;
  std::vector<PackageInfo*> used;  // use <pkg>.all
  // `alias fee is ieee;`: the library each alias of this region denotes.
  std::unordered_map<std::string, std::string> libraryAliases;
  // PSL: the named properties and sequences of this region, and its
  // default clock.
  struct PslDecl {
    bool sequence = false;
    // A property that holds on every cycle: `always` or `never` leads it.
    bool invariant = false;
    any* decl = nullptr;  // null: declared, but not representable
  };
  std::unordered_map<std::string, PslDecl> psl;
  VhdlParser::ExpressionContext* pslClock = nullptr;

  // The user-defined attributes of this region (LRM 6.7, 7.2): the type
  // mark of each `attribute a : t;` it declares, and what each `attribute a
  // of x : class is v;` specifies, under "x'a" -- or "x[signature]'a".
  struct AttrDecl {
    VhdlParser::Type_markContext* mark = nullptr;
    std::string file;
    PathId fileId;
  };
  std::unordered_map<std::string, AttrDecl> attrDecls;
  std::unordered_map<std::string, struct UserAttr*> userAttrs;

  // A generic subprogram stays behind the declarations a name can denote:
  // its instance may bear its name (`function f is new f generic map ...`).
  void add(const std::string& name, const Sym& s) {
    std::vector<Sym>& v = (inBody ? bodySyms : syms)[name];
    auto at = v.end();
    if (s.kind != Sym::GenericSub)
      while (at != v.begin() && std::prev(at)->kind == Sym::GenericSub) --at;
    v.insert(at, s);
  }
  // The declarations of `name` in this scope itself, public ones first.
  std::vector<Sym>* own(const std::string& name) {
    for (auto* m : {&syms, &bodySyms}) {
      auto it = m->find(name);
      if (it != m->end() && !it->second.empty()) return &it->second;
    }
    return nullptr;
  }
  const std::vector<Sym>* own(const std::string& name) const {
    return const_cast<VScope*>(this)->own(name);
  }
  const std::vector<Sym>* findAll(const std::string& name) const;
  // Every declaration set of `name` visible from here, innermost first:
  // findAll returns the first of them.
  std::vector<const std::vector<Sym>*> findVisible(
      const std::string& name) const;
  const Sym* find(const std::string& name) const {
    const std::vector<Sym>* v = findAll(name);
    return (v && !v->empty()) ? &v->front() : nullptr;
  }
};

// A configuration: the entity and the architecture it is of, and the
// bindings it gives the component instances of that architecture.  One a
// configuration declaration declares, or the block configuration nested in a
// component configuration, which is of the architecture bound there.
struct VConfig {
  std::string entity;
  std::string library = "work";  // of the configuration, and its entity's
  std::string arch;
  std::vector<VScope::Binding> bindings;
};

// The value an attribute specification gives a named entity (LRM 7.2):
// `attribute a of x : signal is v;` makes x'a a constant of the attribute's
// type and that value.  The constant is built when x'a is first read, in the
// region and the file of the specification.
struct UserAttr {
  std::string name;  // "x'a": what the constant is called
  std::string attr;
  VhdlParser::Attribute_specificationContext* spec = nullptr;
  VScope* scope = nullptr;
  UHDM::scope* target = nullptr;
  std::string file;
  PathId fileId;
  bool built = false;
  std::vector<Sym> syms;  // the constant, once built
};

struct PackageInfo {
  std::string name;
  std::string library = "work";  // the library it is analyzed into
  // Restored from a precompiled library rather than built: its scope is
  // made from its UHDM, and it joins the design when first used.
  bool precompiled = false;
  bool adopted = false;
  VP::Package_declarationContext* decl = nullptr;
  VP::Package_bodyContext* body = nullptr;
  // The context clause of the body: its use clauses hold in the body only.
  VP::Context_clauseContext* bodyContext = nullptr;
  VP::Context_clauseContext* context = nullptr;
  std::string file;
  PathId fileId;
  std::string bodyFile;
  PathId bodyFileId;
  VScope scope;
  UHDM::package* uhdm = nullptr;
  bool built = false;
  bool building = false;
  // An instance of a generic package (`package p is new g generic map
  // (...)`, LRM 4.9): built from the declaration and body of g with these
  // actuals, which are read in the instance's own context -- or, for an
  // instance declared inside a unit, in the scope that declares it.
  VP::Package_instantiation_declarationContext* inst = nullptr;
  // The formal generic package of a unit that is not instantiated
  // (`generic (package p is new g generic map (<>))`, LRM 6.5.5): g with
  // the generics its map leaves open still formal.
  VP::Interface_package_declarationContext* formal = nullptr;
  VP::Context_clauseContext* instContext = nullptr;
  VScope* instScope = nullptr;
  // A package declared inside a unit: the scope that declares it.
  VScope* declScope = nullptr;
  std::string instFile;
  PathId instFileId;
  // The name its objects are under: the scope's for a local instance.
  std::string qualName;
};

const std::vector<Sym>* VScope::findAll(const std::string& name) const {
  for (const VScope* sc = this; sc; sc = sc->parent) {
    if (const std::vector<Sym>* v = sc->own(name)) return v;
    for (PackageInfo* p : sc->used) {
      auto pit = p->scope.syms.find(name);
      if (pit != p->scope.syms.end() && !pit->second.empty())
        return &pit->second;
    }
  }
  return nullptr;
}

std::vector<const std::vector<Sym>*> VScope::findVisible(
    const std::string& name) const {
  std::vector<const std::vector<Sym>*> sets;
  for (const VScope* sc = this; sc; sc = sc->parent) {
    for (auto* m : {&sc->syms, &sc->bodySyms}) {
      auto it = m->find(name);
      if (it != m->end() && !it->second.empty()) sets.push_back(&it->second);
    }
    for (PackageInfo* p : sc->used) {
      auto pit = p->scope.syms.find(name);
      if (pit != p->scope.syms.end() && !pit->second.empty())
        sets.push_back(&pit->second);
    }
  }
  return sets;
}

struct ArchInfo {
  std::string name;
  VP::Architecture_bodyContext* ctx = nullptr;
  VP::Context_clauseContext* context = nullptr;
  std::string file;
  PathId fileId;
};

struct EntityInfo {
  std::string name;
  std::string library;
  VP::Entity_declarationContext* ctx = nullptr;
  VP::Context_clauseContext* context = nullptr;
  std::string file;
  PathId fileId;
  bool libraryCell = false;  // from a -v / -y file: never an implicit top
  std::vector<ArchInfo>
      archs;  // in analysis order: the last one is the default
};

// A generic's actual: a folded value, or an expression that does not fold.
struct GenericActual {
  bool hasValue = false;
  int64_t value = 0;
  // A string actual, with `ex`.
  bool hasStr = false;
  std::string str;
  expr* ex = nullptr;
  // The actual as written, and the region it is written in: alive while
  // the unit it is the actual of is elaborated.
  VhdlParser::ExpressionContext* init = nullptr;
  VScope* initScope = nullptr;
  // The actual of a generic type.
  typespec* type = nullptr;
  // The actual of a generic subprogram: the subprograms of that name.
  std::vector<Sym> subprograms;
  // The actual of a generic package: the instance it names.
  PackageInfo* pkg = nullptr;
  // A generic associated piece by piece (`g(0) => 1, g(1) => 2`, LRM
  // 6.5.7.1): the elements, and the region they are written in.  The value
  // is assembled once the generic's type is known.
  std::vector<VhdlParser::Association_elementContext*> pieces;
  VScope* piecesScope = nullptr;
};

// The kind of generic an interface declaration of a generic list declares.
enum class GenericKind { Constant, Type, Subprogram, Package };

// A generic subprogram: its specification and body, from which each
// instantiation builds a subprogram of its own, read in the region that
// declares the generic.
struct GenericSubprogram {
  bool isFunction = false;
  VP::Subprogram_specificationContext* spec = nullptr;
  VP::Subprogram_bodyContext* body = nullptr;
  VScope* scope = nullptr;
  std::string file;
  PathId fileId;
  std::string bodyFile;
  PathId bodyFileId;
  // The instances made before the body was seen: completed by it.
  struct Pending {
    task_func* tf = nullptr;
    VScope* scope = nullptr;  // of the instance's formals
  };
  std::vector<Pending> pending;
};

// An instantiation being built: the name it declares, the scope of its
// generics and the region it is declared in.
struct SubprogramInstance {
  GenericSubprogram* generic = nullptr;
  std::string name;
  VScope* into = nullptr;
  std::map<std::string, GenericActual> actuals;
};

}  // namespace

class VhdlUhdmBuilder::Impl {
 public:
  Impl(Serializer& s, SymbolTable* symbols, ErrorContainer* errors)
      : s(s), m_symbols(symbols), m_errors(errors) {}

 private:
  Serializer& s;
  SymbolTable* m_symbols;
  ErrorContainer* m_errors;
  design* m_design = nullptr;

  // Keyed by "<library>.<package>" (packageKey): two libraries may each
  // have a package of the same name.
  std::map<std::string, PackageInfo> m_packages;
  // Package instances declared inside a unit; found through their scope.
  std::deque<PackageInfo> m_localPackages;
  // The generic subprograms, and the scopes of their instances' generics
  // and formals, which a body seen later still completes.
  std::deque<GenericSubprogram> m_genericSubprograms;
  std::deque<VScope> m_instanceScopes;
  // The attribute specifications, and those of an object by the object:
  // a name that reaches it through a use clause or a selected name finds
  // its attributes without the region that specifies them.
  std::deque<UserAttr> m_userAttrs;
  // Some attribute was declared or specified: a name may read one.
  bool m_userAttrDeclared = false;
  std::map<std::pair<const any*, std::string>, UserAttr*> m_objectAttrs;
  std::map<std::string, PackageInfo*> m_localByName;
  // The libraries the analyzed files belong to, `work` and `ieee`.
  std::set<std::string> m_libraries{"work", "ieee", "std"};
  // The context declarations, by library and name: their clauses.
  std::map<std::string, VP::Context_clauseContext*> m_contexts;

  static std::string packageKey(const std::string& library,
                                const std::string& name) {
    return library + "." + name;
  }
  // The package `name` of `library`; with no library, the one in `work`,
  // else the first library that has one.
  PackageInfo* findPackage(const std::string& library,
                           const std::string& name) {
    if (!library.empty()) {
      auto it = m_packages.find(packageKey(library, name));
      if (it == m_packages.end() && loadPrecompiled(library))
        it = m_packages.find(packageKey(library, name));
      if (it == m_packages.end() && loadStdSource(library, name))
        it = m_packages.find(packageKey(library, name));
      if (it == m_packages.end())
        return library == "work" ? svPackage(name) : nullptr;
      adopt(it->second);
      return &it->second;
    }
    auto it = m_packages.find(packageKey("work", name));
    if (it != m_packages.end()) return &it->second;
    for (auto& [key, p] : m_packages)
      if (p.name == name) return &p;
    return svPackage(name);
  }

  // A SystemVerilog package of the design, named from VHDL (`use
  // work.pkg.all`, as Questa's -mixedsvvh allows): its declarations --
  // parameters with their values, types, subprograms -- are visible as a
  // VHDL package's, read from its UHDM as a precompiled package's are.  The
  // package is in the design already.  SystemVerilog names are
  // case-sensitive: a name two packages spell alike but for case is
  // ambiguous, and not taken.
  PackageInfo* svPackage(const std::string& name) {
    if (m_design == nullptr || m_design->AllPackages() == nullptr)
      return nullptr;
    package* found = nullptr;
    for (package* pk : *m_design->AllPackages()) {
      if (pk->VpiLanguage() == vpiVhdlLanguage ||
          lower(pk->VpiName()) != name || pk->VpiName() == "builtin")
        continue;
      if (found) return nullptr;
      found = pk;
    }
    if (found == nullptr) return nullptr;
    PackageInfo& p = m_packages[packageKey("work", name)];
    p.name = name;
    p.uhdm = found;
    p.built = true;
    p.scope.parent = &m_global;
    p.scope.fullName = std::string(found->VpiName());
    scopeFromUhdm(found, p.scope);
    return &p;
  }
  bool isLibrary(const std::string& name) const {
    return m_libraries.count(name) != 0;
  }
  // The library `name` denotes in `sc`: the one an alias of it stands for,
  // else itself.
  static std::string libraryName(const std::string& name, const VScope& sc) {
    for (const VScope* p = &sc; p; p = p->parent)
      if (auto it = p->libraryAliases.find(name); it != p->libraryAliases.end())
        return it->second;
    return name;
  }

  // ------------------------------------------------- precompiled libraries
  // A library the sources do not provide (the IEEE packages) may be
  // precompiled: <precompiled dir>/<lib>/<lib>.uhdm, the UHDM of its
  // packages, written by the PrecompileIEEE build step.  It is restored
  // into this serializer when the design first names a package of it.
  std::filesystem::path m_precompiledDir;
  bool m_garbageCollected = false;
  std::set<std::string> m_precompiledTried;

  // A restored package the design does not use is not part of it.  The
  // collection when the database is written takes what nothing reaches,
  // but never a package: the package goes here, its contents with the
  // collection.  Without one, it stays whole.
  void dropUnusedPrecompiled() {
    if (!m_garbageCollected) return;
    for (auto& [key, p] : m_packages)
      if (p.precompiled && !p.adopted && p.uhdm) {
        s.Erase(p.uhdm);
        p.uhdm = nullptr;
      }
  }

  // A package of a standard library that is not precompiled and that the
  // design does not provide: <precompiled dir>/<library>/<name>.vhdl, its
  // declaration, and <name>-body.vhdl, its body if it has one, analyzed when
  // the design first names it.  These are the packages of library `std`
  // that have no body in VHDL -- what they declare is implemented by the
  // tool (std.reflection): declarations only, so there is nothing to
  // precompile -- and the generic packages of library `ieee`
  // (fixed_generic_pkg, float_generic_pkg), which only an instantiation
  // with its own actuals builds, from the parse tree a precompiled library
  // does not keep.
  std::set<std::string> m_stdSourceTried;
  std::vector<std::shared_ptr<const VhdlParseFile>> m_stdSources;

  // The parse of a standard-library source, made once per process: a batch
  // (-batch) runs many designs in one process, and the generic packages
  // (fixed_generic_pkg, float_generic_pkg) take a second each to parse.  The
  // parse tree depends on the file alone and the builder only reads it.  A
  // file that does not parse is not kept, so its errors are reported again
  // by every design that names it.  The cached file's symbol table and error
  // container are those of the design that parsed it first: they serve the
  // parse only, which is over.
  static std::shared_ptr<const VhdlParseFile> parseStdSource(
      const std::filesystem::path& file, PathId fileId, SymbolTable* symbols,
      ErrorContainer* errors) {
    static std::mutex mutex;
    static std::map<std::string, std::shared_ptr<const VhdlParseFile>> cache;
    const std::string key = file.string();
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (auto it = cache.find(key); it != cache.end()) return it->second;
    }
    auto parsed = std::make_shared<VhdlParseFile>(fileId, symbols, errors);
    if (!parsed->parse()) return nullptr;
    std::lock_guard<std::mutex> lock(mutex);
    return cache.emplace(key, std::move(parsed)).first->second;
  }

  bool loadStdSource(const std::string& library, const std::string& name) {
    if ((library != "std" && library != "ieee") || m_precompiledDir.empty() ||
        m_design == nullptr ||
        !m_stdSourceTried.insert(packageKey(library, name)).second)
      return false;
    const std::filesystem::path file =
        m_precompiledDir / library / (name + ".vhdl");
    std::error_code ec;
    if (!std::filesystem::exists(file, ec)) return false;
    const PathId fileId =
        FileSystem::getInstance()->toPathId(file.string(), m_symbols);
    std::shared_ptr<const VhdlParseFile> parsed =
        parseStdSource(file, fileId, m_symbols, m_errors);
    if (parsed == nullptr) return false;
    auto* df = dynamic_cast<VP::Design_fileContext*>(parsed->getTree());
    if (df == nullptr) return false;
    bool found = false;
    // The body, beside the declaration.
    const std::filesystem::path bodyFile =
        m_precompiledDir / library / (name + "-body.vhdl");
    std::shared_ptr<const VhdlParseFile> parsedBody;
    VP::Package_bodyContext* body = nullptr;
    VP::Context_clauseContext* bodyContext = nullptr;
    PathId bodyFileId;
    if (std::filesystem::exists(bodyFile, ec)) {
      bodyFileId =
          FileSystem::getInstance()->toPathId(bodyFile.string(), m_symbols);
      parsedBody = parseStdSource(bodyFile, bodyFileId, m_symbols, m_errors);
      auto* bf =
          parsedBody
              ? dynamic_cast<VP::Design_fileContext*>(parsedBody->getTree())
              : nullptr;
      if (bf)
        for (VP::Design_unitContext* du : bf->design_unit()) {
          VP::Secondary_unitContext* su = du->library_unit()->secondary_unit();
          VP::Package_bodyContext* pb = su ? su->package_body() : nullptr;
          if (pb == nullptr || idOf(pb->identifier(0)) != name) continue;
          body = pb;
          bodyContext = du->context_clause();
        }
    }
    for (VP::Design_unitContext* du : df->design_unit()) {
      VP::Primary_unitContext* pu = du->library_unit()->primary_unit();
      VP::Package_declarationContext* pd =
          pu ? pu->package_declaration() : nullptr;
      // An instance of one of them (ieee.fixed_pkg).
      if (VP::Package_instantiation_declarationContext* pi =
              pu ? pu->package_instantiation_declaration() : nullptr;
          pi && idOf(pi->identifier()) == name) {
        PackageInfo& p = m_packages[packageKey(library, name)];
        p.name = name;
        p.library = library;
        p.inst = pi;
        p.instContext = du->context_clause();
        p.instFile = std::string(FileSystem::getInstance()->toPath(fileId));
        p.instFileId = fileId;
        found = true;
        continue;
      }
      if (pd == nullptr || idOf(pd->identifier(0)) != name) continue;
      PackageInfo& p = m_packages[packageKey(library, name)];
      p.name = name;
      p.library = library;
      p.decl = pd;
      p.context = du->context_clause();
      p.file = std::string(FileSystem::getInstance()->toPath(fileId));
      p.fileId = fileId;
      if (body) {
        p.body = body;
        p.bodyContext = bodyContext;
        p.bodyFile = std::string(FileSystem::getInstance()->toPath(bodyFileId));
        p.bodyFileId = bodyFileId;
      }
      found = true;
    }
    if (found) {
      m_stdSources.push_back(std::move(parsed));
      if (body) m_stdSources.push_back(std::move(parsedBody));
    }
    return found;
  }

  bool loadPrecompiled(const std::string& library) {
    if (m_precompiledDir.empty() || m_design == nullptr ||
        !m_precompiledTried.insert(library).second)
      return false;
    const std::filesystem::path file =
        m_precompiledDir / library / (library + ".uhdm");
    std::error_code ec;
    if (!std::filesystem::exists(file, ec)) return false;
    bool found = false;
    for (vpiHandle h : s.RestoreAppend(file)) {
      design* cd = static_cast<design*>(
          const_cast<void*>(reinterpret_cast<const uhdm_handle*>(h)->object));
      if (cd->AllPackages())
        for (package* pk : *cd->AllPackages()) {
          if (lower(pk->VpiLibrary()) != library) continue;
          const std::string name = lower(pk->VpiName());
          // A package the sources provide wins over the precompiled one.
          if (m_packages.count(packageKey(library, name))) continue;
          PackageInfo& p = m_packages[packageKey(library, name)];
          p.name = name;
          p.library = library;
          p.uhdm = pk;
          p.precompiled = true;
          p.built = true;
          p.scope.parent = &m_global;
          p.scope.fullName = StrCat(library, "@", name);
          scopeFromUhdm(pk, p.scope);
          found = true;
        }
      // The restored design itself is not part of this one: what hangs
      // from it -- its packages, the predefined types they use -- moves
      // to this design before it goes.
      if (cd->Typespecs()) {
        if (m_design->Typespecs() == nullptr)
          m_design->Typespecs(s.MakeTypespecVec());
        for (typespec* ts : *cd->Typespecs()) {
          ts->VpiParent(m_design);
          m_design->Typespecs()->push_back(ts);
        }
      }
      if (cd->AllPackages())
        for (package* pk : *cd->AllPackages()) pk->VpiParent(m_design);
      s.Erase(cd);
      vpi_release_handle(h);
    }
    return found;
  }

  // A precompiled package joins the design when it is first used, with
  // the packages its subprograms reach (numeric_std calls std_logic_1164):
  // whatever the design reaches then has its parent in the design.  The
  // packages nothing uses are dropped when the database is written.
  void adopt(PackageInfo& p) {
    if (!p.precompiled || p.adopted) return;
    p.adopted = true;
    if (m_design->AllPackages() == nullptr)
      m_design->AllPackages(s.MakePackageVec());
    m_design->AllPackages()->push_back(p.uhdm);
    for (const package* dep : packagesReachedFrom(p.uhdm))
      for (auto& [key, q] : m_packages)
        if (q.uhdm == dep) adopt(q);
  }

  // The other packages a package's declarations refer to, in the order
  // they are first reached: they join the design in that order, and an
  // order of addresses is not the same from one run to the next.
  static std::vector<const package*> packagesReachedFrom(const package* pk) {
    struct Reach final : public UhdmListener {
      const package* self = nullptr;
      std::set<const package*> seen;
      std::vector<const package*> found;
      void note(const any* o) {
        for (; o != nullptr; o = o->VpiParent())
          if (const package* p = any_cast<const package*>(o)) {
            if (p != self && seen.insert(p).second) found.push_back(p);
            return;
          }
      }
      void enterFunc_call(const func_call* const c) final {
        note(c->Function());
      }
      void enterTask_call(const task_call* const c) final { note(c->Task()); }
      void enterRef_obj(const ref_obj* const r) final {
        note(r->Actual_group());
      }
      void enterRef_typespec(const ref_typespec* const r) final {
        note(r->Actual_typespec());
      }
    } reach;
    reach.self = pk;
    reach.listenPackage(pk);
    return reach.found;
  }

  // The declarations of a compiled package, as the builder would have
  // registered them: subprograms with their signatures, constants (with
  // their folded value), types and enumeration literals.
  // A declaration of the package body, which the database does not mark:
  // it lies outside the package declaration's own text.
  static bool declaredInBody(const package* pk, const any* o) {
    if (o->VpiFile().empty() || pk->VpiFile().empty()) return false;
    return o->VpiFile() != pk->VpiFile() || o->VpiLineNo() < pk->VpiLineNo() ||
           o->VpiLineNo() > pk->VpiEndLineNo();
  }

  // The body's types and constants go to its own table (see
  // VScope::bodySyms), and so do the subprograms only the body declares,
  // which are marked local when the package is built.
  void scopeFromUhdm(package* pk, VScope& sc) {
    if (pk->Typespecs())
      for (typespec* ts : *pk->Typespecs()) {
        const std::string name = lower(ts->VpiName());
        if (name.empty()) continue;
        sc.inBody = declaredInBody(pk, ts);
        Sym sy;
        sy.kind = Sym::Type;
        sy.ts = ts;
        sc.add(name, sy);
        if (enum_typespec* et = any_cast<enum_typespec*>(ts)) {
          if (et->Enum_consts() == nullptr) continue;
          int64_t pos = 0;
          for (enum_const* ec : *et->Enum_consts()) {
            Sym ly;
            ly.kind = Sym::EnumLit;
            ly.obj = ec;
            ly.ts = et;
            ly.hasValue = true;
            ly.value = pos++;
            sc.add(lower(ec->VpiName()), ly);
          }
        }
      }
    if (pk->Param_assigns())
      for (param_assign* pa : *pk->Param_assigns()) {
        parameter* pm = any_cast<parameter*>(pa->Lhs());
        if (pm == nullptr) continue;
        sc.inBody = declaredInBody(pk, pm);
        Sym sy;
        sy.kind = Sym::Object;
        sy.obj = pm;
        sy.ts = pm->Typespec() ? pm->Typespec()->Actual_typespec() : nullptr;
        if (const constant* c = any_cast<const constant*>(pa->Rhs())) {
          std::string_view v = c->VpiValue();
          const size_t colon = v.find(':');
          int64_t n = 0;
          if (colon != std::string_view::npos &&
              (v.substr(0, colon) == "INT" || v.substr(0, colon) == "UINT") &&
              std::from_chars(v.data() + colon + 1, v.data() + v.size(), n)
                      .ec == std::errc()) {
            sy.hasValue = true;
            sy.value = n;
          } else if (colon != std::string_view::npos &&
                     v.substr(0, colon) == "REAL") {
            // A real constant (ieee.math_real's MATH_PI): its value, for
            // the evaluation on values.
            std::string text(v.substr(colon + 1));
            text.erase(std::remove(text.begin(), text.end(), '_'), text.end());
            char* end = nullptr;
            const double d = std::strtod(text.c_str(), &end);
            if (!text.empty() && end != nullptr && *end == 0 &&
                std::isfinite(d))
              sy.val = std::make_shared<Val>(vReal(d));
          }
        }
        sc.add(lower(pm->VpiName()), sy);
      }
    sc.inBody = false;
    if (pk->Task_funcs())
      for (task_func* tf : *pk->Task_funcs()) {
        Sym sy;
        sy.kind = Sym::Subprogram;
        sy.obj = tf;
        sy.isFunction = tf->UhdmType() == uhdmfunction;
        sy.hasSignature = true;
        if (tf->Io_decls())
          for (io_decl* io : *tf->Io_decls()) {
            sy.formalNames.push_back(lower(io->VpiName()));
            sy.formalTypes.push_back(
                io->Typespec() && io->Typespec()->Actual_typespec()
                    ? lower(io->Typespec()->Actual_typespec()->VpiName())
                    : "");
          }
        if (const function* f = any_cast<const function*>(tf))
          if (f->Return() && f->Return()->Typespec() &&
              f->Return()->Typespec()->Actual_typespec())
            sy.returnType =
                lower(f->Return()->Typespec()->Actual_typespec()->VpiName());
        sc.inBody = tf->VpiVisibility() == vpiLocalVis;
        sc.add(lower(tf->VpiName()), sy);
      }
    sc.inBody = false;
  }
  // The library and name of the package being built, while one is.
  std::string m_unitLibrary;
  std::string m_unitPackage;
  // A declared subtype's type mark -> its base's; a constrained typespec ->
  // the type mark it constrains: the families overload resolution compares.
  std::unordered_map<std::string, std::string> m_subtypeFamily;
  std::unordered_map<const typespec*, std::string> m_tsFamily;

  // std_logic_1164 and numeric_std declare the logic types the builder
  // predefines (std_ulogic, std_logic, their vectors, signed, unsigned).
  // When those packages are analyzed into `ieee`, a declaration of one of
  // them is the predefined type: the design and the packages' own
  // subprograms then share one typespec, and the enumeration literals
  // stay the folded '0' / '1' / 'X' / 'Z'.  (numeric_bit's UNSIGNED and
  // SIGNED are arrays of BIT: they keep their own declaration.)  The
  // Synopsys std_logic_arith declares its own UNSIGNED and SIGNED, arrays of
  // STD_LOGIC as numeric_std's: they are the predefined ones too, so that a
  // signed operand is a signed number.
  bool registerIeeeBuiltin(const std::string& name, VScope& sc) {
    if (m_unitLibrary != "ieee") return false;
    if (m_unitPackage == "std_logic_arith") {
      if (name != "signed" && name != "unsigned") return false;
    } else if (m_unitPackage != "std_logic_1164" &&
               m_unitPackage != "numeric_std") {
      return false;
    }
    if (name != "std_ulogic" && name != "std_logic" && !isLogicVector(name))
      return false;
    Sym sy;
    sy.kind = Sym::Type;
    sy.ts = builtinType(name);
    sc.add(name, sy);
    return true;
  }
  // The entities, by `<library>@<name>`: two libraries can each declare an
  // entity of one name, and `entity lib.e` designates one of them.
  std::map<std::string, EntityInfo> m_entities;
  std::vector<std::string> m_entityOrder;  // keys, in analysis order
  static std::string entityKey(const std::string& library,
                               const std::string& name) {
    return StrCat(library, "@", name);
  }
  // The library `work` denotes here: the one of the unit being built.
  std::string currentLibrary() const {
    return m_unitLibrary.empty() ? std::string("work") : m_unitLibrary;
  }
  // The entity `name` designates: in `library` when the name has one
  // (`entity lib.e`; `work` is the current library), otherwise the one of
  // the current library, then of work, then the only one of that name.
  EntityInfo* findEntity(const std::string& name,
                         std::string library = std::string()) {
    if (library == "work") library = currentLibrary();
    if (!library.empty()) {
      auto it = m_entities.find(entityKey(library, name));
      return it == m_entities.end() ? nullptr : &it->second;
    }
    for (const std::string& lib : {currentLibrary(), std::string("work")}) {
      auto it = m_entities.find(entityKey(lib, name));
      if (it != m_entities.end()) return &it->second;
    }
    EntityInfo* found = nullptr;
    for (auto& [key, e] : m_entities)
      if (e.name == name) {
        if (found) return nullptr;  // ambiguous: in several libraries
        found = &e;
      }
    return found;
  }
  // The library a name's prefix designates (`lib.e`), "" without one.
  std::string libraryPrefix(VP::NameContext* n, const VScope& sc) const {
    // `lib.e(arch)`: the architecture follows the selected name.
    while (n && n->suffix() == nullptr && n->name_literal() == nullptr)
      n = n->name();
    if (n == nullptr || n->suffix() == nullptr || n->name() == nullptr)
      return "";
    VP::NameContext* pre = n->name();
    if (pre->name_literal() == nullptr || pre->name() != nullptr) return "";
    const std::string lib = libraryName(idOf(pre->name_literal()), sc);
    return isLibrary(lib) ? lib : "";
  }
  VScope m_global;

  // Where the unit being built comes from.
  std::string m_file;
  PathId m_fileId;
  bool m_elab = false;
  std::set<std::string> m_reported;

  // VHDL instantiating SystemVerilog (see VhdlUhdmBuilder.h).  In a probe
  // the requests are collected; in a build the elaborated SystemVerilog
  // instances are taken from kSvBindModule, each at most once.
  bool m_probe = false;
  // The instance being built names a unit that exists nowhere: its pieces
  // (`bus(0) => a`) are not reported one by one, the unit is.
  bool m_unitMissing = false;
  // Nonzero while a unit is elaborated under an error already reported on
  // the instance (a generic without an actual, a generic map naming no
  // formal) or on the top: the generates its generics or its unconstrained
  // ports leave undecided are that error, not another one.
  int m_quietUndecidable = 0;
  // By entity, the first port that is unconstrained and has no default:
  // the entity cannot be at the top of a design (LRM 14.2).  Read from the
  // definitions.
  struct UnconstrainedPort {
    VP::IdentifierContext* id = nullptr;
    std::string file;
    PathId fileId;
  };
  std::map<std::string, UnconstrainedPort> m_unconstrainedPorts;
  std::vector<SvRequest> m_requests;
  // Calls of a subprogram declared but whose body comes later in the
  // region: by the declaration (its formal list, one per declaration), bound
  // when the body completes it.
  std::map<const void*, std::vector<func_call*>> m_callsBeforeBody;
  const std::multimap<std::string, std::string>* m_svInstances = nullptr;
  // The instances of kSvBindModule not taken yet, by request key, in the
  // order of m_svInstances; filled the first time a key is asked for.
  std::unordered_map<std::string, std::deque<const std::string*>> m_svFree;
  module_inst* m_svBind = nullptr;
  struct SvDefparamUse {
    SvDefparam d;
    std::string lowerPath;
    bool used = false;
  };
  std::vector<SvDefparamUse> m_svDefparams;
  std::vector<SvBind> m_svBinds;
  // The target instances of m_svBinds[i] some instance of the entity took.
  std::vector<std::set<std::string>> m_svBindHits;

  // A VHDL expression parsed from `text`, its tokens at `line`:`column`;
  // null when it is not one.  The parse lives as long as the builder.
  struct Snippet {
    std::unique_ptr<antlr4::ANTLRInputStream> input;
    std::unique_ptr<VhdlLexer> lexer;
    std::unique_ptr<antlr4::CommonTokenStream> tokens;
    std::unique_ptr<VhdlParser> parser;
  };
  std::vector<std::unique_ptr<Snippet>> m_snippets;
  VP::ExpressionContext* parseExpression(const std::string& text, uint32_t line,
                                         uint16_t column) {
    std::string padded(line > 1 ? line - 1 : 0, '\n');
    padded.append(column > 1 ? column - 1 : 0, ' ');
    padded += text;
    auto sn = std::make_unique<Snippet>();
    sn->input = std::make_unique<antlr4::ANTLRInputStream>(padded);
    sn->lexer = std::make_unique<VhdlLexer>(sn->input.get());
    sn->lexer->removeErrorListeners();
    sn->tokens = std::make_unique<antlr4::CommonTokenStream>(sn->lexer.get());
    sn->parser = std::make_unique<VhdlParser>(sn->tokens.get());
    sn->parser->removeErrorListeners();
    VP::ExpressionContext* x = sn->parser->expression();
    if (x == nullptr || sn->parser->getNumberOfSyntaxErrors() != 0 ||
        sn->tokens->LA(1) != antlr4::Token::EOF)
      return nullptr;
    m_snippets.push_back(std::move(sn));
    return x;
  }

  // The defparams naming a parameter or generic of the instance `fullName`:
  // the name as the defparam spells it.  Instance names compare as VHDL
  // compares them, without case.
  std::vector<std::pair<std::string, SvDefparamUse*>> defparamsOf(
      std::string_view fullName) {
    std::vector<std::pair<std::string, SvDefparamUse*>> out;
    if (m_svDefparams.empty() || m_probe) return out;
    const std::string prefix = lower(fullName) + ".";
    for (SvDefparamUse& dp : m_svDefparams) {
      if (dp.lowerPath.rfind(prefix, 0) != 0) continue;
      std::string_view rest = std::string_view(dp.d.path).substr(prefix.size());
      if (rest.empty() || rest.find_first_of(".[") != std::string_view::npos)
        continue;
      out.emplace_back(std::string(rest), &dp);
    }
    return out;
  }

  // A defparam's value as the actual of a generic.
  bool genericOfValue(const SvDefparam& d, GenericActual& ga) {
    const std::string_view v = d.value;
    const size_t colon = v.find(':');
    if (colon == std::string_view::npos) return false;
    const std::string_view kind = v.substr(0, colon);
    int type = 0;
    if (kind == "INT")
      type = vpiIntConst;
    else if (kind == "UINT")
      type = vpiUIntConst;
    else if (kind == "DEC")
      type = vpiDecConst;
    else if (kind == "REAL")
      type = vpiRealConst;
    else if (kind == "BIN")
      type = vpiBinaryConst;
    else if (kind == "HEX")
      type = vpiHexConst;
    else if (kind == "OCT")
      type = vpiOctConst;
    else if (kind == "STRING")
      type = vpiStringConst;
    else
      return false;
    constant* k = s.MakeConstant();
    k->VpiValue(d.value);
    k->VpiDecompile(std::string(v.substr(colon + 1)));
    k->VpiConstType(type);
    k->VpiSize(d.size);
    k->VpiFile(d.file);
    k->VpiLineNo(d.line);
    k->VpiColumnNo(d.column);
    ga.ex = k;
    if (type == vpiStringConst) {
      ga.hasStr = true;
      ga.str = std::string(v.substr(colon + 1));
    } else if (type != vpiRealConst && constValue(k, ga.value)) {
      ga.hasValue = true;
    }
    return true;
  }

  // A target instance of a bind no instance of its entity took.
  void reportUnmatchedBindInstances() {
    if (m_probe) return;
    for (size_t i = 0; i < m_svBinds.size(); i++)
      for (const std::string& inst : m_svBinds[i].instances) {
        if (m_svBindHits[i].count(lower(inst))) continue;
        const SvBind& b = m_svBinds[i];
        Location l(FileSystem::getInstance()->toPathId(b.file, m_symbols),
                   b.line, b.column,
                   m_symbols->registerSymbol(StrCat(b.target, ":", inst)));
        Error err(ErrorDefinition::ELAB_UNMATCHED_BIND_INSTANCE, l);
        m_errors->addError(err);
      }
  }

  // A defparam no instance took names nothing.
  void reportUnusedDefparams() {
    if (m_probe) return;
    for (const SvDefparamUse& dp : m_svDefparams) {
      if (dp.used) continue;
      const PathId fileId =
          FileSystem::getInstance()->toPathId(dp.d.file, m_symbols);
      Location l(fileId, dp.d.line, dp.d.column,
                 m_symbols->registerSymbol(dp.d.path));
      Error err(ErrorDefinition::ELAB_UNMATCHED_DEFPARAM, l);
      m_errors->addError(err);
    }
  }
  // Where the objects of a vector of kSvBindModule are, by name: a design
  // with thousands of instances would otherwise scan the vector once per
  // instance.  The last one of a name is the one a scan from the front
  // ends on.
  struct SvNameIndex {
    std::unordered_map<std::string, std::set<size_t>> at;
    size_t size = 0;
    bool built = false;
    void rename(std::string_view from, const std::string& to, size_t pos) {
      if (!built) return;
      if (auto it = at.find(std::string(from)); it != at.end()) {
        it->second.erase(pos);
        if (it->second.empty()) at.erase(it);
      }
      at[to].insert(pos);
    }
  };
  SvNameIndex m_svModuleIndex;
  SvNameIndex m_svUdpIndex;
  static constexpr size_t kNoSvObject = static_cast<size_t>(-1);
  // The position in `v` of the last object named `name` that `pred`
  // accepts, or kNoSvObject.
  template <class V, class Pred>
  static size_t svObjectNamed(SvNameIndex& ix, const V* v,
                              const std::string& name, Pred pred) {
    if (v == nullptr) return kNoSvObject;
    for (int attempt = 0; attempt < 2; attempt++) {
      if (!ix.built || ix.size != v->size()) {
        ix.at.clear();
        for (size_t i = 0; i < v->size(); i++)
          if (pred((*v)[i])) ix.at[std::string((*v)[i]->VpiName())].insert(i);
        ix.size = v->size();
        ix.built = true;
      }
      auto it = ix.at.find(name);
      if (it == ix.at.end()) return kNoSvObject;
      const size_t pos = *it->second.rbegin();
      if (pred((*v)[pos]) && (*v)[pos]->VpiName() == name) return pos;
      ix.built = false;  // renamed behind the index: read the vector again
    }
    return kNoSvObject;
  }
  std::map<std::string, typespec*> m_builtinTypes;
  // The declarations of the packages being built, an instance or a formal
  // of one each.
  std::multiset<const VP::Package_declarationContext*> m_buildingDecls;
  // The range record type of each scalar type (VHDL-2019 X'range'record).
  std::map<const typespec*, struct_typespec*> m_rangeRecords;
  std::map<std::string, Sym> m_builtinEnumLits;
  // `type t;`: the incomplete types, and the access types waiting for one.
  // The signals of kind `bus`: a guarded assignment disconnects its driver.
  std::set<const any*> m_busSignals;
  // A signal of kind `bus` whose subtype has a resolution function of the
  // design's own, declared in the architecture being built or in its
  // entity.  Its value is the function applied to the values of the drivers
  // that are connected (LRM 4.6, 14.7.3.2), a driver being disconnected
  // while the guard of its assignment is false.  That is written out when
  // every driver of the signal is known: each is a guarded concurrent
  // assignment to the whole signal, or a process that assigns the whole
  // signal, and gets a net of its own for the value it drives.  A process
  // is a driver that is never disconnected (it has no guard).
  struct BusDriver {
    Sym guard;
    std::string guardFull;
    bool guarded = true;
    Sym net;
    std::string name;
    std::string full;
  };
  struct ResolvedBus {
    std::string name;
    std::string full;
    std::string fn;  // the resolution function
    Sym sym;
    typespec* nts = nullptr;
    Ctx* decl = nullptr;
    std::function<void(process_stmt*)> addProc;
    int eligible = -1;  // not decided yet
    function* func = nullptr;
    std::vector<BusDriver> drivers;
    std::vector<Ctx*> stmts;
  };
  // The buses are written out in the order of their declarations: the
  // map's own order is that of the signals' addresses, which is not the
  // same from one run to the next (in a -batch run, it depends on the
  // cases built before).
  struct ArchBuses {
    antlr4::tree::ParseTree* arch = nullptr;
    std::map<const any*, ResolvedBus> buses;
    std::vector<const any*> order;  // the keys of `buses`, as declared
    ResolvedBus& add(const any* obj) {
      auto [it, added] = buses.try_emplace(obj);
      if (added) order.push_back(obj);
      return it->second;
    }
  };
  ArchBuses* m_archBuses = nullptr;
  // The buses the entity being built declares: each architecture of it
  // starts from them.
  ArchBuses* m_entityBuses = nullptr;
  // The process being built drives these buses through its own nets.
  std::map<const any*, std::pair<std::string, Sym>> m_processDrivers;
  // The target of the guarded assignment being built for a driver of such
  // a signal: the driver's net stands for it.
  VP::TargetContext* m_driverOf = nullptr;
  std::function<expr*()> m_driverRef;
  // Protected types: the class each is, and the scope of its methods and
  // of its body's declarations.
  struct Protected {
    VScope scope;
    class_defn* cd = nullptr;
  };
  std::map<const typespec*, std::unique_ptr<Protected>> m_protected;
  // The actual parts `n(x)` read as names (actualAsName), and the parse
  // tree nodes made for them, which own none of their children.
  std::map<const VP::Actual_partContext*, VP::NameContext*> m_actualNames;
  std::vector<std::unique_ptr<antlr4::ParserRuleContext>> m_syntheticCtx;
  // A protected type with a generic clause (VHDL-2019, LCS-2016-034): no
  // type an object has, only what `type t is new g generic map (...)`
  // instantiates.  Each instance is a class built from the declaration, and
  // from the body once it is read, with the instance's actuals.
  struct GenericProtected {
    VP::Protected_type_declarationContext* decl = nullptr;
    VScope* scope = nullptr;  // the region that declares it
    VP::Protected_type_bodyContext* body = nullptr;
    VScope* bodyScope = nullptr;
    std::vector<Protected*> instances;
  };
  std::map<const typespec*, GenericProtected> m_genericProtected;
  // The converse of each mode view asked for, and of each converse.
  std::map<const mode_view*, mode_view*> m_converse;
  // PSL verification units, by the entity each is bound to.
  struct VunitInfo {
    VP::Verification_unitContext* ctx = nullptr;
    VP::Context_clauseContext* context = nullptr;
    std::string arch;  // empty: every architecture
    std::string file;
    PathId fileId;
  };
  std::map<std::string, std::vector<VunitInfo>> m_vunits;
  // Every verification unit by its name, for the ones that inherit it, and
  // the names some unit inherits.
  std::map<std::string, VunitInfo> m_vunitByName;
  std::set<std::string> m_inheritedVunits;
  // A PSL property is being built: prev(), rose() ... are its built-in
  // functions, and the formals of its declaration hide what they name.
  bool m_inPsl = false;
  std::set<std::string> m_pslFormals;
  // Configuration declarations by name; the block configurations nested in
  // their component configurations; and, by "entity(architecture)", the
  // configurations that give that architecture bindings -- with whether each
  // is a nested one.
  std::map<std::string, VConfig> m_configs;
  std::deque<VConfig> m_nestedConfigs;
  std::map<std::string, std::vector<std::pair<const VConfig*, bool>>>
      m_archConfigs;
  // The configuration the instance about to be built is elaborated under:
  // the one it instantiates or is bound to, or the block configuration its
  // component configuration nests.  For that unit only.
  const VConfig* m_instConfig = nullptr;
  // The depth of the instance being elaborated, and its limit.
  static constexpr int kMaxInstDepth = 256;
  int m_instDepth = 0;
  std::set<std::string> m_incompleteTypes;
  std::map<std::string, std::vector<access_typespec*>> m_pendingAccess;

  // ---------------------------------------------------------------- helpers
  template <class T>
  T* loc(T* o, Ctx* c) {
    if (o == nullptr || c == nullptr) return o;
    o->VpiFile(m_file);
    antlr4::Token* st = c->getStart();
    antlr4::Token* sp = c->getStop();
    if (st) {
      o->VpiLineNo(st->getLine());
      o->VpiColumnNo(st->getCharPositionInLine() + 1);
    }
    if (sp) {
      o->VpiEndLineNo(sp->getLine());
      o->VpiEndColumnNo(sp->getCharPositionInLine() + 1 + sp->getText().size());
    }
    return o;
  }

  // Reported with the text of `c`, or with `why` when it says more.
  void unsupported(Ctx* c, ErrorDefinition::ErrorType type,
                   const std::string& why = std::string()) {
    if (c == nullptr) return;
    std::string text = c->getText();
    if (text.size() > 60) text = text.substr(0, 57) + "...";
    report(c, type, why.empty() ? text : why);
  }

  // Reported at `c` with `text`, once per line and per `key` (the name the
  // report is about, when one line may make several).
  void report(Ctx* c, ErrorDefinition::ErrorType type, const std::string& text,
              const std::string& key = std::string()) {
    if (c == nullptr || m_probe) return;
    const uint32_t line = c->getStart() ? c->getStart()->getLine() : 0;
    const std::string id = std::to_string((int)type) + m_file + ":" +
                           std::to_string(line) +
                           (key.empty() ? "" : "|" + key);
    if (!m_reported.insert(id).second) return;
    SymbolId msg = m_symbols->registerSymbol(text);
    Location l(m_fileId, line,
               c->getStart() ? c->getStart()->getCharPositionInLine() : 0, msg);
    Error err(type, l);
    m_errors->addError(err);
  }

  // An expression the model does not represent yet: reported, and kept as
  // an unsupported_expr carrying its text so that no parent loses a child.
  expr* unsupportedExpr(Ctx* c) {
    unsupported(c, ErrorDefinition::UHDM_UNSUPPORTED_EXPR);
    unsupported_expr* u = loc(s.MakeUnsupported_expr(), c);
    u->VpiDecompile(c->getText());
    return u;
  }

  // A report on an object built elsewhere (a SystemVerilog instance).
  void reportAt(const any* o, ErrorDefinition::ErrorType type,
                std::string_view text) {
    if (m_probe) return;
    const PathId fileId = FileSystem::getInstance()->toPathId(
        std::string(o->VpiFile()), m_symbols);
    Location l(fileId, o->VpiLineNo(), o->VpiColumnNo(),
               m_symbols->registerSymbol(text));
    Error err(type, l);
    m_errors->addError(err);
  }

  // An instance of a unit nothing defines, reported once per instance as
  // SystemVerilog reports an undefined module.
  void reportMissingUnit(Ctx* c, const std::string& name) {
    if (c == nullptr || m_probe) return;
    const uint32_t line = c->getStart() ? c->getStart()->getLine() : 0;
    const uint32_t col =
        c->getStart() ? c->getStart()->getCharPositionInLine() : 0;
    const std::string key = StrCat("missing:", m_file, ":", line, ":", col);
    if (!m_reported.insert(key).second) return;
    Location l(m_fileId, line, col, m_symbols->registerSymbol(name));
    Error err(ErrorDefinition::ELAB_NO_MODULE_DEFINITION, l);
    m_errors->addError(err);
  }

  // A SystemVerilog module or user-defined primitive of the name `name`
  // (VHDL's, so of any case) is defined.  // An extended identifier names it
  // exactly.
  bool svUnitExists(const std::string& name) const {
    if (m_design == nullptr) return false;
    auto named = [&name](std::string_view def) {
      if (const size_t at = def.find('@'); at != std::string_view::npos)
        def.remove_prefix(at + 1);  // the library
      if (def.find("::") != std::string_view::npos) return false;
      return svNameIs(def, name);
    };
    if (const VectorOfmodule_inst* v = m_design->AllModules())
      for (const module_inst* m : *v)
        if (m->VpiLanguage() != vpiVhdlLanguage && named(m->VpiDefName()))
          return true;
    if (const VectorOfudp_defn* v = m_design->AllUdps())
      for (const udp_defn* u : *v)
        if (named(u->VpiDefName())) return true;
    return false;
  }

  // The SystemVerilog module definition `name` designates, if any.
  const module_inst* svDefinition(const std::string& name) const {
    if (m_design == nullptr || m_design->AllModules() == nullptr)
      return nullptr;
    for (const module_inst* m : *m_design->AllModules()) {
      if (m->VpiLanguage() == vpiVhdlLanguage) continue;
      std::string_view def = m->VpiDefName();
      if (const size_t at = def.find('@'); at != std::string_view::npos)
        def.remove_prefix(at + 1);
      if (def.find("::") == std::string_view::npos && svNameIs(def, name))
        return m;
    }
    return nullptr;
  }

  // logic [w-1:0], w = ceil(log2 n) and at least 1: the base type of an
  // enumeration of n literals.
  logic_typespec* enumBase(int64_t n) {
    int64_t w = 1;
    while (w < 62 && (int64_t{1} << w) < n) w++;
    logic_typespec* t = s.MakeLogic_typespec();
    t->VpiVector(true);
    range* rg =
        makeRange(intConst(w - 1, nullptr), intConst(0, nullptr), nullptr);
    rg->VpiParent(t);
    VectorOfrange* rs = s.MakeRangeVec();
    rs->push_back(rg);
    t->Ranges(rs);
    return t;
  }

  ref_typespec* refTs(typespec* ts, any* parent) {
    if (ts == nullptr) return nullptr;
    ref_typespec* r = s.MakeRef_typespec();
    r->Actual_typespec(ts);
    r->VpiParent(parent);
    if (!ts->VpiName().empty()) r->VpiName(ts->VpiName());
    return r;
  }

  template <class V>
  static V* push(V*& vec, typename V::value_type o,
                 const std::function<V*()>& make) {
    if (vec == nullptr) vec = make();
    vec->push_back(o);
    return vec;
  }

  // ------------------------------------------------------------- constants
  constant* makeConst(std::string_view value, int32_t size, int32_t type,
                      std::string_view decompile, Ctx* c) {
    constant* k = loc(s.MakeConstant(), c);
    k->VpiValue(value);
    k->VpiSize(size);
    k->VpiConstType(type);
    k->VpiDecompile(decompile);
    return k;
  }

  constant* intConst(int64_t v, Ctx* c) {
    if (v < 0)
      return makeConst("INT:" + std::to_string(v), 32, vpiIntConst,
                       std::to_string(v), c);
    return makeConst("UINT:" + std::to_string(v), 32, vpiUIntConst,
                     std::to_string(v), c);
  }

  // std_ulogic value of a CHARACTER or STRING literal's character, or 0 when
  // it is not one.  Character literals are case-sensitive (LRM 15.6): only
  // 'U' 'X' '0' '1' 'Z' 'W' 'L' 'H' '-' are std_ulogic values, never 'x'.
  static char logicChar(char ch) {
    switch (ch) {
      case 'U':
      case 'X':
      case 'Z':
      case 'W':
      case 'L':
      case 'H':
      case '-':
      case '0':
      case '1':
        return logicBit(ch);
      default:
        return 0;
    }
  }

  // std_ulogic value of a bit string literal's digit (any case), or 0 when
  // it is not one.
  static char logicBit(char ch) {
    switch (std::tolower(static_cast<unsigned char>(ch))) {
      case '0':
      case 'l':
        return '0';
      case '1':
      case 'h':
        return '1';
      case 'z':
        return 'z';
      case 'x':
      case 'u':
      case 'w':
      case '-':
        return 'x';
      default:
        return 0;
    }
  }

  expr* charLiteral(const std::string& text, Ctx* c, VScope& sc) {
    // 'c': an enumeration literal of a user type, else a std_ulogic value.
    const std::vector<Sym>* syms = sc.findAll(text);
    if (syms) {
      for (const Sym& sy : *syms) {
        if (sy.kind == Sym::EnumLit) return enumRef(text, sy, c, sc);
      }
    }
    const char ch = text.size() == 3 ? text[1] : 0;
    if (char b = logicChar(ch)) {
      return makeConst(std::string("BIN:") + b, 1, vpiBinaryConst, text, c);
    }
    return makeConst("UINT:" + std::to_string((unsigned char)ch), 8,
                     vpiUIntConst, text, c);
  }

  // `x` where the context requires a value of type family `family` (LRM
  // 9.3.2: the type of a literal is that of its context).  charLiteral()
  // reads '0' as the std_ulogic value BIN:0; where a CHARACTER is required
  // the literal is that character, UINT:48 on 8 bits as any other, and so
  // is one where a STRING is: an operand of its concatenations, an element
  // of its aggregates.  Through the arms of a conditional value; anything
  // else is left as it is, and so is every literal where the type is
  // another or not known here.  (A string literal of std_ulogic values,
  // "01", stays bits: a generic's actual is not typed here, and its
  // default and its comparisons must keep reading as it does.)
  expr* asContextType(expr* x, const std::string& family) {
    if (x == nullptr || (family != "character" && family != "string")) return x;
    if (constant* k = any_cast<constant*>(x)) {
      const std::string_view d = k->VpiDecompile();
      if (k->VpiConstType() != vpiBinaryConst || d.size() < 2 ||
          d.front() != d.back())
        return x;
      if (d.front() == '\'' && d.size() == 3 && k->VpiSize() == 1) {
        k->VpiValue("UINT:" + std::to_string((unsigned char)d[1]));
        k->VpiSize(8);
        k->VpiConstType(vpiUIntConst);
      }
      return x;
    }
    operation* op = any_cast<operation*>(x);
    if (op == nullptr || op->Operands() == nullptr) return x;
    VectorOfany& xs = *op->Operands();
    switch (op->VpiOpType()) {
      case vpiConditionOp:
        if (xs.size() == 3) {
          asContextType(any_cast<expr*>(xs[1]), family);
          asContextType(any_cast<expr*>(xs[2]), family);
        }
        break;
      case vpiConcatOp:
        if (family == "string")
          for (any* o : xs) asContextType(any_cast<expr*>(o), family);
        break;
      case vpiMultiConcatOp:  // (others => c): {n{c}}
        if (family == "string" && xs.size() == 2)
          asContextType(any_cast<expr*>(xs[1]), family);
        break;
      case vpiAssignmentPatternOp:
        if (family == "string")
          for (any* o : xs) {
            if (tagged_pattern* tp = any_cast<tagged_pattern*>(o))
              asContextType(any_cast<expr*>(tp->Pattern()), "character");
            else
              asContextType(any_cast<expr*>(o), "character");
          }
        break;
      default:
        break;
    }
    return x;
  }

  expr* stringLiteral(const std::string& text, Ctx* c) {
    // "0101": a bit string when every character is a std_ulogic value.
    const std::string body = text.substr(1, text.size() - 2);
    std::string bits;
    bool isBits = !body.empty();
    for (char ch : body) {
      char b = logicChar(ch);
      if (!b) {
        isBits = false;
        break;
      }
      bits.push_back(b);
    }
    if (isBits)
      return makeConst("BIN:" + bits, (int32_t)bits.size(), vpiBinaryConst,
                       text, c);
    return makeConst("STRING:" + body, (int32_t)body.size() * 8, vpiStringConst,
                     text, c);
  }

  // Parses all of `text` as an unsigned decimal; false when it is not one
  // or does not fit.
  template <typename T>
  static bool parseUnsigned(std::string_view text, T& out) {
    if (text.empty()) return false;
    const char* last = text.data() + text.size();
    auto [end, ec] = std::from_chars(text.data(), last, out);
    return ec == std::errc() && end == last;
  }

  // The widest bit string literal modelled: beyond it the literal is
  // reported, not expanded (`32222222222sb"1"` would need 32 GB).
  static constexpr int64_t kMaxLiteralBits = int64_t(1) << 20;

  expr* bitStringLiteral(const std::string& text, Ctx* c) {
    // [length] base "digits", base in B O X D UB UO UX SB SO SX (2008).
    const size_t q = text.find('"');
    std::string prefix = lower(text.substr(0, q));
    std::string digits = text.substr(q + 1, text.size() - q - 2);
    digits.erase(std::remove(digits.begin(), digits.end(), '_'), digits.end());
    size_t i = 0;
    while (i < prefix.size() && std::isdigit((unsigned char)prefix[i])) i++;
    int64_t len = -1;
    if (i && (!parseUnsigned(std::string_view(prefix).substr(0, i), len) ||
              len > kMaxLiteralBits))
      return unsupportedExpr(c);
    std::string base = prefix.substr(i);
    const bool isSigned = !base.empty() && base[0] == 's';
    if (!base.empty() && (base[0] == 's' || base[0] == 'u')) base.erase(0, 1);
    std::string bits;
    if (base == "d") {
      // d"" is the empty string (LRM 15.8).  Any number of digits: the
      // value is converted exactly (NvcRegress issue731 has 56 of them).
      if (digits.size() > 4096 ||
          !std::all_of(digits.begin(), digits.end(),
                       [](char ch) { return std::isdigit((unsigned char)ch); }))
        return unsupportedExpr(c);
      std::string dec = digits;
      while (!dec.empty()) {
        // dec /= 2, the remainder is the next bit (LSB first).
        std::string q;
        int rem = 0;
        for (char ch : dec) {
          const int cur = rem * 10 + (ch - '0');
          if (!q.empty() || cur / 2) q.push_back(char('0' + cur / 2));
          rem = cur % 2;
        }
        bits.insert(bits.begin(), rem ? '1' : '0');
        dec = q;
      }
      // A run of zeros is the value 0 (d"0", d"00").
      const size_t one = bits.find('1');
      bits = one == std::string::npos ? std::string(digits.empty() ? "" : "0")
                                      : bits.substr(one);
    } else {
      const int per = base == "x" ? 4 : (base == "o" ? 3 : 1);
      for (char ch : digits) {
        const char lc = std::tolower((unsigned char)ch);
        if (per == 1) {
          char b = logicBit(lc);
          bits.push_back(b ? b : 'x');
          continue;
        }
        if (std::isxdigit((unsigned char)lc)) {
          int v = std::isdigit((unsigned char)lc) ? lc - '0' : lc - 'a' + 10;
          for (int k = per - 1; k >= 0; k--)
            bits.push_back(((v >> k) & 1) ? '1' : '0');
        } else {
          char b = logicBit(lc);
          bits.append(per, b ? b : 'x');
        }
      }
    }
    if (len >= 0) {
      if ((int64_t)bits.size() > len) {
        bits = bits.substr(bits.size() - len);
      } else {
        const char fill = (isSigned && !bits.empty()) ? bits[0] : '0';
        bits.insert(bits.begin(), len - bits.size(), fill);
      }
    }
    return makeConst("BIN:" + bits, (int32_t)bits.size(), vpiBinaryConst, text,
                     c);
  }

  // mant * 10^ex into out; false when it does not fit in 64 bits.
  static bool scaleDecimal(int64_t mant, uint64_t ex, int64_t& out) {
    for (; ex > 0 && mant != 0; ex--) {
      if (mant > INT64_MAX / 10) return false;
      mant *= 10;
    }
    out = mant;
    return true;
  }

  // An integer literal: true with its value.  False with isReal set for a
  // real literal, false with isReal clear for one that does not fit.
  static bool parseDecimal(std::string text, int64_t& out, bool& isReal) {
    text.erase(std::remove(text.begin(), text.end(), '_'), text.end());
    isReal = text.find('.') != std::string::npos;
    if (isReal) return false;
    const size_t e = text.find_first_of("eE");
    const std::string_view sv(text);
    int64_t mant = 0;
    if (!parseUnsigned(sv.substr(0, e), mant)) return false;
    uint64_t ex = 0;
    if (e != std::string::npos) {
      std::string_view es = sv.substr(e + 1);
      if (!es.empty() && es[0] == '-') {
        isReal = true;
        return false;
      }
      if (!es.empty() && es[0] == '+') es.remove_prefix(1);
      if (!parseUnsigned(es, ex)) return false;
    }
    return scaleDecimal(mant, ex, out);
  }

  // base#digits#[exponent]: same contract as parseDecimal.
  static bool parseBased(std::string text, int64_t& out, bool& isReal) {
    text.erase(std::remove(text.begin(), text.end(), '_'), text.end());
    isReal = false;
    const size_t h1 = text.find_first_of("#:");
    const size_t h2 = text.find(text[h1 == std::string::npos ? 0 : h1], h1 + 1);
    if (h1 == std::string::npos || h2 == std::string::npos) return false;
    const std::string_view sv(text);
    int base = 0;
    if (!parseUnsigned(sv.substr(0, h1), base) || base < 2 || base > 16)
      return false;
    const std::string_view digits = sv.substr(h1 + 1, h2 - h1 - 1);
    if (digits.find('.') != std::string_view::npos) {
      isReal = true;
      return false;
    }
    if (digits.empty()) return false;
    int64_t v = 0;
    for (char ch : digits) {
      const char lc = std::tolower((unsigned char)ch);
      if (!std::isxdigit((unsigned char)lc)) return false;
      const int d = std::isdigit((unsigned char)lc) ? lc - '0' : lc - 'a' + 10;
      if (d >= base || v > (INT64_MAX - d) / base) return false;
      v = v * base + d;
    }
    uint64_t ex = 0;
    if (h2 + 1 < text.size()) {
      std::string_view es = sv.substr(h2 + 2);  // past the 'e'
      if (!es.empty() && es[0] == '-') {
        isReal = true;
        return false;
      }
      if (!es.empty() && es[0] == '+') es.remove_prefix(1);
      if (!parseUnsigned(es, ex)) return false;
    }
    // An exponent scales by the base (LRM 15.5.3).
    for (; ex > 0 && v != 0; ex--) {
      if (v > INT64_MAX / base) return false;
      v *= base;
    }
    out = v;
    return true;
  }

  // ------------------------------------------------------------------ types
  static bool isLogicVector(const std::string& n) {
    return n == "std_logic_vector" || n == "std_ulogic_vector" ||
           n == "unsigned" || n == "signed" || n == "unresolved_unsigned" ||
           n == "unresolved_signed" || n == "u_unsigned" || n == "u_signed";
  }

  // The fixed and floating point vectors of ieee.fixed_generic_pkg and
  // ieee.float_generic_pkg: arrays of std_ulogic, as the numeric_std ones.
  static bool isFixedOrFloat(const std::string& n) {
    static const std::set<std::string> kNames = {
        "unresolved_ufixed",   "u_ufixed",   "ufixed",
        "unresolved_sfixed",   "u_sfixed",   "sfixed",
        "unresolved_float",    "u_float",    "float",
        "unresolved_float32",  "u_float32",  "float32",
        "unresolved_float64",  "u_float64",  "float64",
        "unresolved_float128", "u_float128", "float128"};
    return kNames.count(n) != 0;
  }

  // A literal of a predefined enumeration type other than boolean, whose
  // literals are folded where they are used.
  const Sym* builtinEnumLit(const std::string& id) {
    if (m_builtinEnumLits.empty()) builtinType("severity_level");
    // std.standard's range_direction (VHDL-2019), built when named.
    if (id == "ascending" || id == "descending") builtinType("range_direction");
    auto it = m_builtinEnumLits.find(id);
    return it == m_builtinEnumLits.end() ? nullptr : &it->second;
  }

  // A predefined type named in an expression: a conversion, t'attribute.
  // The names std.textio declares are everyday identifiers (a record field
  // `width`, a signal `line`), so they are types only as a type mark.
  typespec* builtinValueType(const std::string& name) {
    if (name == "line" || name == "text" || name == "width" || name == "side" ||
        isStdEnvType(name))
      return nullptr;
    return builtinType(name);
  }

  // The types VHDL-2019 adds to std.env and std.textio: like those of
  // std.textio, everyday identifiers (`directory`, `dayofweek`) that are
  // types only as a type mark.
  static bool isStdEnvType(const std::string& n) {
    static const std::set<std::string> kNames = {
        "dayofweek",         "time_record",       "line_vector",
        "directory_items",   "directory",         "dir_open_status",
        "dir_create_status", "dir_delete_status", "file_delete_status",
        "call_path_element", "call_path_vector",  "call_path_vector_ptr"};
    return kNames.count(n) != 0;
  }

  // A predefined enumeration type.  Its literals are registered unless
  // another predefined type declares the same ones (std.env's STATUS_OK is a
  // literal of four types: which one is meant depends on the context).
  enum_typespec* builtinEnum(const std::vector<const char*>& lits,
                             bool registerLits) {
    enum_typespec* et = s.MakeEnum_typespec();
    VectorOfenum_const* consts = s.MakeEnum_constVec();
    et->Enum_consts(consts);
    int64_t pos = 0;
    for (const char* lit : lits) {
      enum_const* ec = s.MakeEnum_const();
      ec->VpiName(lit);
      ec->VpiValue("UINT:" + std::to_string(pos));
      ec->VpiDecompile(std::to_string(pos));
      ec->VpiSize(32);
      ec->VpiParent(et);
      consts->push_back(ec);
      if (registerLits) {
        Sym sy;
        sy.kind = Sym::EnumLit;
        sy.obj = ec;
        sy.ts = et;
        sy.hasValue = true;
        sy.value = pos;
        m_builtinEnumLits[lit] = sy;
      }
      pos++;
    }
    return et;
  }

  // integer range lo to hi, as an element of a predefined record.
  typespec* builtinIntRange(int64_t lo, int64_t hi) {
    int_typespec* t = s.MakeInt_typespec();
    t->VpiSigned(true);
    t->VpiName("integer");
    range* rg =
        makeRange(intConst(lo, nullptr), intConst(hi, nullptr), nullptr);
    rg->VpiParent(t);
    VectorOfrange* rs = s.MakeRangeVec();
    rs->push_back(rg);
    t->Ranges(rs);
    t->VpiParent(m_design);
    m_design->Typespecs()->push_back(t);
    return t;
  }

  // A predefined record type, from its elements in order.
  struct_typespec* builtinRecord(
      const std::vector<std::pair<const char*, typespec*>>& elems) {
    struct_typespec* st = s.MakeStruct_typespec();
    st->VpiPacked(true);
    VectorOftypespec_member* members = s.MakeTypespec_memberVec();
    st->Members(members);
    for (const auto& [ename, ets] : elems) {
      typespec_member* m = s.MakeTypespec_member();
      m->VpiName(ename);
      m->Typespec(refTs(ets, m));
      m->VpiParent(st);
      members->push_back(m);
    }
    return st;
  }

  // type <name> is array (natural range <>) of <elem>;
  array_typespec* builtinVector(typespec* elem) {
    array_typespec* at = s.MakeArray_typespec();
    at->VhpiIsUnconstrainedP(true);
    VectorOfref_typespec* idx = s.MakeRef_typespecVec();
    idx->push_back(refTs(builtinType("natural"), at));
    at->Index_typespecs(idx);
    at->Elem_typespec(refTs(elem, at));
    return at;
  }

  typespec* builtinType(const std::string& name) {
    auto it = m_builtinTypes.find(name);
    if (it != m_builtinTypes.end()) return it->second;
    typespec* ts = nullptr;
    if (name == "std_logic" || name == "std_ulogic") {
      ts = s.MakeLogic_typespec();
    } else if (isLogicVector(name)) {
      logic_typespec* t = s.MakeLogic_typespec();
      t->VpiVector(true);
      if (name == "signed" || name == "unresolved_signed" || name == "u_signed")
        t->VpiSigned(true);
      ts = t;
    } else if (isFixedOrFloat(name)) {
      // ieee.fixed_generic_pkg, ieee.float_generic_pkg and their instances
      // fixed_pkg / float_pkg:
      //   type unresolved_sfixed is array (integer range <>) of std_ulogic;
      // The index is an integer -- the binary point lies at index 0 -- and
      // only sfixed is a signed number.
      logic_typespec* t = s.MakeLogic_typespec();
      t->VpiVector(true);
      if (name.find("sfixed") != std::string::npos) t->VpiSigned(true);
      // subtype float32 is float (8 downto -23);
      const std::string_view digits = std::string_view(name).substr(
          name.find_last_not_of("0123456789") + 1);
      const int64_t exponent =
          digits == "32" ? 8
                         : (digits == "64" ? 11 : (digits == "128" ? 15 : 0));
      if (exponent != 0) {
        const int64_t fraction =
            exponent == 8 ? 23 : (exponent == 11 ? 52 : 112);
        range* rg = makeRange(intConst(exponent, nullptr),
                              intConst(-fraction, nullptr), nullptr);
        rg->VpiParent(t);
        VectorOfrange* rs = s.MakeRangeVec();
        rs->push_back(rg);
        t->Ranges(rs);
      }
      ts = t;
    } else if (name == "bit" || name == "boolean") {
      ts = s.MakeBit_typespec();
    } else if (name == "bit_vector" || name == "boolean_vector") {
      bit_typespec* t = s.MakeBit_typespec();
      t->VpiVector(true);
      ts = t;
    } else if (name == "integer" || name == "natural" || name == "positive") {
      int_typespec* t = s.MakeInt_typespec();
      t->VpiSigned(true);
      ts = t;
    } else if (name == "real") {
      ts = s.MakeReal_typespec();
    } else if (name == "time" || name == "delay_length" ||
               name == "vitaldelaytype") {
      // ieee.vital_timing: subtype VitalDelayType is time;
      ts = s.MakeTime_typespec();
    } else if (name == "vitaldelaytype01" || name == "vitaldelaytype01z" ||
               name == "vitaldelaytype01zx") {
      // ieee.vital_timing:
      //   type VitalDelayType01 is array (VitalTransitionType range tr01
      //                                    to tr10) of time;
      // and the same to trz0 (01Z) and to trzx (01ZX): one delay for each
      // transition, indexed by its position.
      const int64_t last = name.size() == 16 ? 1 : (name.size() == 17 ? 5 : 11);
      array_typespec* at = s.MakeArray_typespec();
      at->VpiArrayType(vpiStaticArray);
      range* rg =
          makeRange(intConst(0, nullptr), intConst(last, nullptr), nullptr);
      rg->VpiParent(at);
      VectorOfrange* rs = s.MakeRangeVec();
      rs->push_back(rg);
      at->Ranges(rs);
      at->Elem_typespec(refTs(builtinType("time"), at));
      ts = at;
    } else if (name == "vitaltablesymboltype" ||
               name == "vitalstatesymboltype" ||
               name == "vitaltruthsymboltype") {
      // ieee.vital_timing:
      //   type VitalTableSymbolType is ('/', '\', 'P', ..., 'Z', 'S');
      // ieee.vital_primitives, its subtypes:
      //   subtype VitalStateSymbolType is VitalTableSymbolType
      //       range '/' to 'S';
      //   subtype VitalTruthSymbolType is VitalTableSymbolType
      //       range 'X' to 'Z';
      // Its literals are std_ulogic's too ('X', '0', '1', '-', 'Z'), so they
      // are not registered: the context decides.  A subtype of an
      // enumeration is its base type, as a declared one is.
      if (name != "vitaltablesymboltype") {
        ts = builtinType("vitaltablesymboltype");
        m_builtinTypes.emplace(name, ts);
        return ts;
      }
      ts = builtinEnum({"'/'", "'\\'", "'P'", "'N'", "'r'", "'f'", "'p'", "'n'",
                        "'R'", "'F'",  "'^'", "'v'", "'E'", "'A'", "'D'", "'*'",
                        "'X'", "'0'",  "'1'", "'-'", "'B'", "'Z'", "'S'"},
                       false);
    } else if (name == "vitalstatetabletype" || name == "vitaltruthtabletype") {
      // ieee.vital_primitives:
      //   type VitalStateTableType is array (natural range <>,
      //       natural range <>) of VitalStateSymbolType;
      // and VitalTruthTableType, of VitalTruthSymbolType.
      array_typespec* at = s.MakeArray_typespec();
      at->VhpiIsUnconstrainedP(true);
      VectorOfref_typespec* idx = s.MakeRef_typespecVec();
      idx->push_back(refTs(builtinType("natural"), at));
      idx->push_back(refTs(builtinType("natural"), at));
      at->Index_typespecs(idx);
      at->Elem_typespec(refTs(
          builtinType(name == "vitalstatetabletype" ? "vitalstatesymboltype"
                                                    : "vitaltruthsymboltype"),
          at));
      ts = at;
    } else if (name == "string") {
      ts = s.MakeString_typespec();
    } else if (name == "character") {
      ts = s.MakeByte_typespec();
    } else if (name == "line") {
      // std.textio: type line is access string;
      access_typespec* at = s.MakeAccess_typespec();
      at->Elem_typespec(refTs(builtinType("string"), at));
      ts = at;
    } else if (name == "text") {
      // std.textio: type text is file of string;
      file_typespec* ft = s.MakeFile_typespec();
      ft->Elem_typespec(refTs(builtinType("string"), ft));
      ts = ft;
    } else if (name == "width") {
      // std.textio: subtype width is natural;
      int_typespec* t = s.MakeInt_typespec();
      t->VpiSigned(true);
      ts = t;
    } else if (name == "valid_fpstate") {
      // ieee.float_generic_pkg: the class of a floating point number.
      ts = builtinEnum({"nan", "quiet_nan", "neg_inf", "neg_normal",
                        "neg_denormal", "neg_zero", "pos_zero", "pos_denormal",
                        "pos_normal", "pos_inf", "isx"},
                       true);
    } else if (isStdEnvType(name)) {
      if (m_design->Typespecs() == nullptr)
        m_design->Typespecs(s.MakeTypespecVec());
      if (name == "dayofweek") {
        ts = builtinEnum({"sunday", "monday", "tuesday", "wednesday",
                          "thursday", "friday", "saturday"},
                         true);
      } else if (name == "time_record") {
        ts = builtinRecord({{"microsecond", builtinIntRange(0, 999999)},
                            {"second", builtinIntRange(0, 61)},
                            {"minute", builtinIntRange(0, 59)},
                            {"hour", builtinIntRange(0, 23)},
                            {"day", builtinIntRange(1, 31)},
                            {"month", builtinIntRange(0, 11)},
                            {"year", builtinIntRange(1, 4095)},
                            {"weekday", builtinType("dayofweek")},
                            {"dayofyear", builtinIntRange(0, 365)}});
      } else if (name == "line_vector") {
        // std.textio: type line_vector is array (natural range <>) of line;
        ts = builtinVector(builtinType("line"));
      } else if (name == "directory_items") {
        access_typespec* at = s.MakeAccess_typespec();
        at->Elem_typespec(refTs(builtinType("line_vector"), at));
        ts = at;
      } else if (name == "directory") {
        ts = builtinRecord({{"name", builtinType("line")},
                            {"items", builtinType("directory_items")}});
      } else if (name == "dir_open_status") {
        ts =
            builtinEnum({"status_ok", "status_not_found", "status_no_directory",
                         "status_access_denied", "status_error"},
                        false);
      } else if (name == "dir_create_status") {
        ts = builtinEnum({"status_ok", "status_item_exists",
                          "status_access_denied", "status_error"},
                         false);
      } else if (name == "dir_delete_status") {
        ts =
            builtinEnum({"status_ok", "status_no_directory", "status_not_empty",
                         "status_access_denied", "status_error"},
                        false);
      } else if (name == "file_delete_status") {
        ts = builtinEnum({"status_ok", "status_no_file", "status_access_denied",
                          "status_error"},
                         false);
      } else if (name == "call_path_element") {
        ts = builtinRecord({{"name", builtinType("line")},
                            {"file_name", builtinType("line")},
                            {"file_path", builtinType("line")},
                            {"file_line", builtinType("positive")}});
      } else if (name == "call_path_vector") {
        ts = builtinVector(builtinType("call_path_element"));
      } else {
        access_typespec* at = s.MakeAccess_typespec();
        at->Elem_typespec(refTs(builtinType("call_path_vector"), at));
        ts = at;
      }
    } else if (name == "severity_level" || name == "side" ||
               name == "file_open_kind" || name == "file_open_state" ||
               name == "file_open_status" || name == "fixed_round_style_type" ||
               name == "fixed_overflow_style_type" || name == "round_type" ||
               name == "vitaltransitiontype" || name == "range_direction") {
      // type severity_level is (note, warning, error, failure);
      static const std::map<std::string, std::vector<const char*>> kLits = {
          {"severity_level", {"note", "warning", "error", "failure"}},
          {"side", {"right", "left"}},
          {"file_open_kind", {"read_mode", "write_mode", "append_mode"}},
          {"file_open_state", {"state_open", "state_closed"}},
          {"file_open_status",
           {"open_ok", "status_error", "name_error", "mode_error"}},
          // ieee.fixed_float_types
          {"fixed_round_style_type", {"fixed_round", "fixed_truncate"}},
          {"fixed_overflow_style_type", {"fixed_saturate", "fixed_wrap"}},
          {"round_type",
           {"round_nearest", "round_inf", "round_neginf", "round_zero"}},
          // ieee.vital_timing
          {"vitaltransitiontype",
           {"tr01", "tr10", "tr0z", "trz1", "tr1z", "trz0", "tr0x", "trx1",
            "tr1x", "trx0", "trxz", "trzx"}},
          // std.standard, VHDL-2019: the direction of a range record.
          {"range_direction", {"ascending", "descending"}}};
      ts = builtinEnum(kLits.at(name), true);
    } else if (name == "integer_vector" || name == "real_vector" ||
               name == "time_vector") {
      // type integer_vector is array (natural range <>) of integer;
      array_typespec* at = s.MakeArray_typespec();
      at->VhpiIsUnconstrainedP(true);
      VectorOfref_typespec* idx = s.MakeRef_typespecVec();
      idx->push_back(refTs(builtinType("natural"), at));
      at->Index_typespecs(idx);
      at->Elem_typespec(
          refTs(builtinType(name.substr(0, name.size() - 7)), at));
      ts = at;
    }
    if (ts) {
      // The predefined types belong to the design, as SystemVerilog's do.
      ts->VpiName(name);
      ts->VpiParent(m_design);
      if (m_design->Typespecs() == nullptr)
        m_design->Typespecs(s.MakeTypespecVec());
      m_design->Typespecs()->push_back(ts);
    }
    m_builtinTypes.emplace(name, ts);
    return ts;
  }

  // The simple name a type mark designates: the last selected suffix.
  static std::string typeMarkName(VP::NameContext* n) {
    if (n == nullptr) return "";
    if (n->suffix()) return idOf(n->suffix());
    if (n->name_literal()) return idOf(n->name_literal());
    if (n->name()) return typeMarkName(n->name());
    return idOf(n);
  }

  typespec* resolveType(VP::NameContext* n, VScope& sc) {
    {
      // x'subtype(0 to 3): the constraints follow the attribute.
      VP::NameContext* m = n;
      while (m && m->name() && (m->name_slice_part() || m->association_list()))
        m = m->name();
      VP::NameContext* prefix = nullptr;
      std::string attr;
      int64_t dim = 1;
      // x'index(2): the index it names.
      if (m != n && n->name() == m && n->association_list() &&
          m->name_attribute_part() &&
          idOf(m->name_attribute_part()->attribute_designator()) == "index") {
        typespec* ts = attributeOf(n, sc, prefix, attr, dim)
                           ? attributeType(m, sc, dim)
                           : nullptr;
        if (ts) return ts;
        // Not an index of that array.
        unsupported(n, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
        logic_typespec* t = loc(s.MakeLogic_typespec(), n);
        t->VpiName(typeMarkName(n));
        return t;
      } else if (typespec* ts = attributeType(m, sc)) {
        return ts;
      }
    }
    const std::string name = typeMarkName(n);
    {
      // pkg.t, lib.pkg.t: the type that package declares, whether or not
      // a use clause makes it visible.
      std::vector<VP::NameContext*> chain;
      nameChain(n, chain);
      if (chain.size() >= 2 && chain[0]->name_literal() &&
          chain[0]->name_literal()->identifier()) {
        std::string id;
        const std::vector<Sym>* syms = nullptr;
        resolveBase(chain, sc, id, syms);
        if (syms && id == name)
          for (const Sym& sy : *syms)
            if (sy.kind == Sym::Type) return sy.ts;
      }
    }
    if (const std::vector<Sym>* syms = sc.findAll(name)) {
      for (const Sym& sy : *syms)
        if (sy.kind == Sym::Type) return sy.ts;
    }
    if (typespec* ts = builtinType(name)) return ts;
    unsupported(n, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
    logic_typespec* t = loc(s.MakeLogic_typespec(), n);
    t->VpiName(name);
    return t;
  }

  // Reads the folded bounds of the first range of a typespec.
  static bool constValue(const any* e, int64_t& v) {
    const constant* k = any_cast<const constant*>(e);
    if (k == nullptr) return false;
    std::string_view val = k->VpiValue();
    if (val.rfind("UINT:", 0) == 0 || val.rfind("INT:", 0) == 0) {
      val.remove_prefix(val.find(':') + 1);
      auto [end, ec] = std::from_chars(val.data(), val.data() + val.size(), v);
      return ec == std::errc() && end == val.data() + val.size();
    }
    if (val.rfind("BIN:", 0) == 0) {
      val.remove_prefix(4);
      if (val.empty() || val.size() > 62 ||
          val.find_first_not_of("01") != std::string_view::npos)
        return false;
      std::from_chars(val.data(), val.data() + val.size(), v, 2);
      return true;
    }
    return false;
  }

  static const VectorOfrange* rangesOf(const typespec* ts) {
    if (ts == nullptr) return nullptr;
    if (auto t = any_cast<const logic_typespec*>(ts)) return t->Ranges();
    if (auto t = any_cast<const bit_typespec*>(ts)) return t->Ranges();
    if (auto t = any_cast<const array_typespec*>(ts)) return t->Ranges();
    if (auto t = any_cast<const int_typespec*>(ts)) return t->Ranges();
    if (auto t = any_cast<const physical_typespec*>(ts)) return t->Ranges();
    return nullptr;
  }

  static bool rangeBounds(const typespec* ts, int64_t& l, int64_t& r) {
    const VectorOfrange* rs = rangesOf(ts);
    if (rs == nullptr || rs->empty()) return false;
    const range* rg = rs->front();
    return constValue(rg->Left_expr(), l) && constValue(rg->Right_expr(), r);
  }

  // A copy of a range bound for a second parent: constants are duplicated.
  expr* dup(const expr* e) {
    if (const constant* k = any_cast<const constant*>(e)) {
      constant* c = s.MakeConstant();
      c->VpiValue(k->VpiValue());
      c->VpiSize(k->VpiSize());
      c->VpiConstType(k->VpiConstType());
      c->VpiDecompile(k->VpiDecompile());
      c->VpiFile(k->VpiFile());
      c->VpiLineNo(k->VpiLineNo());
      c->VpiColumnNo(k->VpiColumnNo());
      c->VpiEndLineNo(k->VpiEndLineNo());
      c->VpiEndColumnNo(k->VpiEndColumnNo());
      return c;
    }
    return const_cast<expr*>(e);
  }

  range* makeRange(expr* left, expr* right, Ctx* c) {
    range* rg = loc(s.MakeRange(), c);
    rg->Left_expr(left);
    rg->Right_expr(right);
    if (left) left->VpiParent(rg);
    if (right) right->VpiParent(rg);
    return rg;
  }

  expr* foldedSimple(VP::Simple_expressionContext* e, VScope& sc) {
    int64_t v;
    if (evalStaticSimple(e, sc, v)) return intConst(v, e);
    return buildSimple(e, sc);
  }

  range* buildExplicitRange(VP::Explicit_rangeContext* r, VScope& sc) {
    return makeRange(foldedSimple(r->simple_expression(0), sc),
                     foldedSimple(r->simple_expression(1), sc), r);
  }

  // X'attr or X'attr(N): the attribute, its prefix and the index N it names
  // (1 when not given).  `x'range(2)` parses as the call of `x'range`.
  bool attributeOf(VP::NameContext* n, VScope& sc, VP::NameContext*& prefix,
                   std::string& attr, int64_t& dim) {
    dim = 1;
    if (n == nullptr) return false;
    if (n->association_list() && n->name() &&
        n->name()->name_attribute_part()) {
      const std::vector<VP::Association_elementContext*> els =
          n->association_list()->association_element();
      VP::Actual_designatorContext* ad =
          (els.size() == 1 && els[0]->actual_part() &&
           els[0]->formal_part() == nullptr)
              ? els[0]->actual_part()->actual_designator()
              : nullptr;
      if (ad == nullptr || ad->expression() == nullptr ||
          !evalExpr(ad->expression(), sc, dim) || dim < 1)
        return false;
      n = n->name();
    }
    if (n->name_attribute_part() == nullptr || n->name() == nullptr)
      return false;
    prefix = n->name();
    attr = idOf(n->name_attribute_part()->attribute_designator());
    return true;
  }

  // prefix'attr, or prefix'attr(dim) past the first index.
  expr* prefixAttribute(const char* attr, VP::NameContext* prefix, int64_t dim,
                        Ctx* c, VScope& sc) {
    attribute_name* a = loc(s.MakeAttribute_name(), c);
    a->VpiName(attr);
    if (expr* pre = buildName(prefix, sc)) {
      pre->VpiParent(a);
      a->Prefix(pre);
    }
    if (dim > 1) {
      VectorOfexpr* xs = s.MakeExprVec();
      expr* d = intConst(dim, c);
      d->VpiParent(a);
      xs->push_back(d);
      a->Arguments(xs);
    }
    return a;
  }

  // The type of the prefix of an attribute: a type, or an object --
  // `object` tells which.  Null when the prefix is not known.
  typespec* attributePrefixType(VP::NameContext* p, VScope& sc, bool& object) {
    object = false;
    typespec* ts = attributeType(p, sc);
    if (ts == nullptr && p->name_literal() == nullptr) {
      // r.field'subtype, a(0)'subtype: the selected element is an object.
      ts = selectedType(p, sc);
      object = ts != nullptr;
    } else if (ts == nullptr) {
      const std::string name = idOf(p->name_literal());
      if (const Sym* sy = sc.find(name)) {
        ts = sy->ts;
        object = sy->kind == Sym::Object;
        // alias a is r.field: the alias names the selected element.
        if (ts == nullptr && object && sy->aliasOf && sy->aliasScope)
          ts = selectedType(sy->aliasOf, *sy->aliasScope);
      } else {
        ts = builtinType(name);
      }
    }
    return ts;
  }

  // The subtype of index `dim` of the array type `ts`; null when `ts` is
  // not an array or has no such index.
  typespec* indexSubtype(const typespec* ts, int64_t dim) {
    if (dim < 1) return nullptr;
    if (const array_typespec* at = any_cast<const array_typespec*>(ts)) {
      // v'index(n): a constrained array has the index subtypes of the
      // type it is constrained from.
      at = indexedLike(at);
      const VectorOfref_typespec* idx = at ? at->Index_typespecs() : nullptr;
      if (idx == nullptr || idx->size() < static_cast<size_t>(dim))
        return nullptr;
      return idx->at(dim - 1)->Actual_typespec();
    }
    const logic_typespec* lt = any_cast<const logic_typespec*>(ts);
    const bit_typespec* bt = any_cast<const bit_typespec*>(ts);
    // The predefined vectors are indexed by natural.
    if (dim == 1 && ((lt && lt->VpiVector()) || (bt && bt->VpiVector())) &&
        ts == builtinType(lower(ts->VpiName())) &&
        !isFixedOrFloat(lower(ts->VpiName())))
      return builtinType("natural");
    return nullptr;
  }

  // X'range'record, X'range(dim)'record (VHDL-2019, LCS-2016-099): the
  // range record type of the scalar type of that range -- X itself, or
  // the index subtype of the array X -- a record of its left and right
  // bounds and a std.standard.range_direction.  One for each scalar type.
  // Null when the prefix is not such a range.
  typespec* rangeRecordType(VP::NameContext* n, VScope& sc) {
    VP::NameContext* prefix = nullptr;
    std::string attr;
    int64_t dim = 1;
    if (!attributeOf(n->name(), sc, prefix, attr, dim) || attr != "range")
      return nullptr;
    bool object = false;
    typespec* ts = attributePrefixType(prefix, sc, object);
    if (ts == nullptr) return nullptr;
    const logic_typespec* lt = any_cast<const logic_typespec*>(ts);
    const bit_typespec* bt = any_cast<const bit_typespec*>(ts);
    typespec* scalar = nullptr;
    if (any_cast<const array_typespec*>(ts) || (lt && lt->VpiVector()) ||
        (bt && bt->VpiVector()))
      scalar = indexSubtype(ts, dim);
    else if (dim == 1 && (any_cast<const int_typespec*>(ts) ||
                          any_cast<const enum_typespec*>(ts) ||
                          any_cast<const byte_typespec*>(ts) ||
                          any_cast<const real_typespec*>(ts) ||
                          any_cast<const time_typespec*>(ts) || lt || bt))
      scalar = ts;
    if (scalar == nullptr) return nullptr;
    struct_typespec*& rec = m_rangeRecords[scalar];
    if (rec == nullptr) {
      rec = builtinRecord({{"left", scalar},
                           {"right", scalar},
                           {"direction", builtinType("range_direction")}});
      rec->VpiParent(m_design);
      if (m_design->Typespecs() == nullptr)
        m_design->Typespecs(s.MakeTypespecVec());
      m_design->Typespecs()->push_back(rec);
    }
    return rec;
  }

  // The type X'subtype or X'element names (LRM 16.2.2, 16.2.3): the subtype
  // of the object X -- with X's own bounds when X is an unconstrained formal
  // -- or the element subtype of the array X.  Null for any other name.
  // X'index, X'index(dim): the subtype of an index of the array X;
  // X'designated_subtype: what the access or file type X designates
  // (VHDL-2019, LRM 16.2.2, 16.2.3); X'range'record: the range record type
  // of that range (VHDL-2019).
  typespec* attributeType(VP::NameContext* n, VScope& sc, int64_t dim = 1) {
    if (n == nullptr || n->name_attribute_part() == nullptr ||
        n->name() == nullptr)
      return nullptr;
    const std::string attr =
        idOf(n->name_attribute_part()->attribute_designator());
    if (attr == "record") return rangeRecordType(n, sc);
    if (attr != "subtype" && attr != "element" && attr != "index" &&
        attr != "designated_subtype")
      return nullptr;
    VP::NameContext* p = n->name();
    bool object = false;
    typespec* ts = attributePrefixType(p, sc, object);
    if (ts == nullptr) return nullptr;
    if (attr == "designated_subtype") {
      const ref_typespec* elem = nullptr;
      if (const access_typespec* at = any_cast<const access_typespec*>(ts))
        elem = at->Elem_typespec();
      else if (const file_typespec* ft = any_cast<const file_typespec*>(ts))
        elem = ft->Elem_typespec();
      return elem ? const_cast<typespec*>(elem->Actual_typespec()) : nullptr;
    }
    if (attr == "index") return indexSubtype(ts, dim);
    if (attr == "subtype") {
      const VectorOfrange* rs = rangesOf(ts);
      const logic_typespec* lt = any_cast<const logic_typespec*>(ts);
      const bit_typespec* bt = any_cast<const bit_typespec*>(ts);
      const bool array = any_cast<const array_typespec*>(ts) ||
                         (lt && lt->VpiVector()) || (bt && bt->VpiVector());
      std::vector<range*> ranges;
      if (object && array && (rs == nullptr || rs->empty()) &&
          rangesFromPrefix(p, false, sc, ranges, n, true))
        return constrain(ts, ranges, n);
      return ts;
    }
    if (const array_typespec* at = any_cast<const array_typespec*>(ts))
      return at->Elem_typespec()
                 ? const_cast<typespec*>(at->Elem_typespec()->Actual_typespec())
                 : nullptr;
    if (any_cast<const logic_typespec*>(ts)) return builtinType("std_ulogic");
    if (any_cast<const bit_typespec*>(ts)) return builtinType("bit");
    return nullptr;
  }

  // The type of a name that selects into an object: r.field, a(i),
  // a(i).field.  Null for anything else, a slice included.
  // `subtypes`: the prefix of an attribute, which also selects into a
  // type (rec_t.field, LRM 2019 8.3) and names the element subtype of an
  // array (a'element, arr_t'element.field, LRM 16.2.2).
  typespec* selectedType(VP::NameContext* n, VScope& sc,
                         bool subtypes = false) {
    std::vector<VP::NameContext*> chain;
    nameChain(n, chain);
    if (chain.size() < 2 || chain[0]->name_literal() == nullptr ||
        chain[0]->name_literal()->identifier() == nullptr)
      return nullptr;
    std::string id;
    const std::vector<Sym>* syms = nullptr;
    size_t i = resolveBase(chain, sc, id, syms);
    // x'a, a user-defined attribute, is an object like the ones it is
    // selected from.
    const bool userAttr =
        i == chain.size() && chain[i - 1]->name_attribute_part();
    if (syms == nullptr || syms->empty() || (i == chain.size() && !userAttr) ||
        (syms->front().kind != Sym::Object &&
         !(subtypes && syms->front().kind == Sym::Type)))
      return nullptr;
    typespec* ts = syms->front().ts;
    for (; ts && i < chain.size(); i++) {
      VP::NameContext* part = chain[i];
      if (subtypes && part->name_attribute_part()) {
        const std::string attr =
            idOf(part->name_attribute_part()->attribute_designator());
        if (attr == "element") {
          array_typespec* at = any_cast<array_typespec*>(ts);
          ts = (at && at->Elem_typespec())
                   ? at->Elem_typespec()->Actual_typespec()
                   : nullptr;
        } else if (attr != "subtype") {
          ts = nullptr;
        }
      } else if (part->suffix() && part->suffix()->KW_ALL()) {
        access_typespec* at = any_cast<access_typespec*>(ts);
        ts = (at && at->Elem_typespec())
                 ? at->Elem_typespec()->Actual_typespec()
                 : nullptr;
      } else if (part->suffix()) {
        struct_typespec* st = any_cast<struct_typespec*>(ts);
        ts = nullptr;
        if (st == nullptr || st->Members() == nullptr) break;
        const std::string field = idOf(part->suffix());
        for (typespec_member* m : *st->Members())
          if (lower(m->VpiName()) == field && m->Typespec())
            ts = m->Typespec()->Actual_typespec();
      } else if (part->association_list()) {
        array_typespec* at = any_cast<array_typespec*>(ts);
        ts = (at && at->Elem_typespec())
                 ? at->Elem_typespec()->Actual_typespec()
                 : nullptr;
      } else {
        ts = nullptr;
      }
    }
    return ts;
  }

  // The ranges of x'range / x'reverse_range, or of a type mark.
  // `unconstrained`: an object whose range is known only per call (a
  // formal) gives x'left to x'right, which an index constraint can use as
  // is; a loop needs the direction too (buildAttributeRangeLoop).
  // `dim`: the index the attribute names, x'range(2) (LRM 16.2.3).
  bool rangesFromPrefix(VP::NameContext* prefix, bool reverse, VScope& sc,
                        std::vector<range*>& out, Ctx* c,
                        bool unconstrained = false, int64_t dim = 1) {
    typespec* ts = nullptr;
    const std::string name = typeMarkName(prefix);
    const Sym* sy = nullptr;
    // r.field'range, a(0).field'range: the type of the selected element.
    if (prefix && prefix->name()) ts = selectedType(prefix, sc, true);
    const bool selected = ts != nullptr;
    if (ts == nullptr) {
      sy = sc.find(name);
      if (sy) ts = sy->ts;
      // alias a is r.field; a'range: the range of the element it names.
      if (ts == nullptr && sy && sy->kind == Sym::Object && sy->aliasOf &&
          sy->aliasScope && prefix && prefix->name() == nullptr)
        return rangesFromPrefix(sy->aliasOf, reverse, *sy->aliasScope, out, c,
                                unconstrained, dim);
    }
    if (ts == nullptr) ts = builtinType(name);
    // f'range, f(x)'range: the range of the array the call returns, or of
    // the one the access value it returns designates.  The subtype of the
    // result gives it when it has one; the bounds of an unconstrained
    // result are the call's own.
    bool call = false;
    if (ts == nullptr && !selected && sy && sy->kind == Sym::Subprogram) {
      if (const function* f = any_cast<const function*>(sy->obj))
        if (f->Return() && f->Return()->Typespec())
          ts =
              const_cast<typespec*>(f->Return()->Typespec()->Actual_typespec());
      if (const access_typespec* at = any_cast<const access_typespec*>(ts))
        ts = at->Elem_typespec()
                 ? const_cast<typespec*>(at->Elem_typespec()->Actual_typespec())
                 : nullptr;
      call = ts != nullptr &&
             (any_cast<array_typespec*>(ts) || any_cast<string_typespec*>(ts) ||
              unconstrainedVector(ts));
    }
    const VectorOfrange* rs = rangesOf(ts);
    if ((rs == nullptr || rs->empty()) && dim == 1 && ts != nullptr &&
        ts == builtinType(name) && any_cast<int_typespec*>(ts)) {
      // integer'range, natural'range, positive'range (LRM 16.2.2).
      const int64_t lo =
          name == "natural" ? 0 : (name == "positive" ? 1 : INT32_MIN);
      out.push_back(
          reverse ? makeRange(intConst(INT32_MAX, c), intConst(lo, c), c)
                  : makeRange(intConst(lo, c), intConst(INT32_MAX, c), c));
      return true;
    }
    if ((rs == nullptr || rs->empty()) && dim == 1 && !selected && sy &&
        sy->kind == Sym::Object && sy->hasStr &&
        any_cast<string_typespec*>(ts)) {
      // A string whose value is known: 1 to its length.
      const int64_t n = static_cast<int64_t>(sy->str.size());
      out.push_back(reverse ? makeRange(intConst(n, c), intConst(1, c), c)
                            : makeRange(intConst(1, c), intConst(n, c), c));
      return true;
    }
    if ((rs == nullptr || rs->empty()) && unconstrained &&
        (selected || call ||
         (sy && (sy->kind == Sym::Object ||
                 (sy->kind == Sym::Type &&
                  any_cast<variables*>(sy->obj) != nullptr))))) {
      expr* l = prefixAttribute("left", prefix, dim, prefix, sc);
      expr* r = prefixAttribute("right", prefix, dim, prefix, sc);
      out.push_back(reverse ? makeRange(r, l, c) : makeRange(l, r, c));
      return true;
    }
    if (rs == nullptr || dim < 1 || rs->size() < (size_t)dim) return false;
    const range* rg = rs->at(dim - 1);
    out.push_back(
        reverse ? makeRange(dup(rg->Right_expr()), dup(rg->Left_expr()), c)
                : makeRange(dup(rg->Left_expr()), dup(rg->Right_expr()), c));
    return true;
  }

  bool buildRangeCtx(VP::RangeContext* r, VScope& sc,
                     std::vector<range*>& out) {
    if (r->explicit_range()) {
      out.push_back(buildExplicitRange(r->explicit_range(), sc));
      return true;
    }
    if (VP::Attribute_nameContext* a = r->attribute_name()) {
      const std::string attr =
          idOf(a->name_attribute_part()->attribute_designator());
      int64_t dim = 1;
      if (r->expression() && !evalExpr(r->expression(), sc, dim)) dim = 0;
      if ((attr == "range" || attr == "reverse_range") && dim >= 1 &&
          rangesFromPrefix(a->name(), attr == "reverse_range", sc, out, r, true,
                           dim))
        return true;
    }
    unsupported(r, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
    return false;
  }

  // x'range / x'reverse_range as a discrete range: the grammar reads it as a
  // range attribute or as a subtype indication whose type mark carries it.
  bool rangeAttribute(VP::Discrete_rangeContext* dr, VScope& sc,
                      VP::NameContext*& prefix, std::string& attr, Ctx*& at,
                      int64_t& dim) {
    dim = 1;
    if (VP::RangeContext* r = dr->range()) {
      VP::Attribute_nameContext* an = r->attribute_name();
      if (an == nullptr) return false;
      prefix = an->name();
      attr = idOf(an->name_attribute_part()->attribute_designator());
      at = an;
    } else if (VP::Subtype_indicationContext* si = dr->subtype_indication()) {
      if (si->constraint() || si->resolution_indication()) return false;
      VP::NameContext* n = si->type_mark()->name();
      if (!attributeOf(n, sc, prefix, attr, dim)) return false;
      at = n;
    } else {
      return false;
    }
    return attr == "range" || attr == "reverse_range";
  }

  // x'range / x'reverse_range of an object whose type has no index range:
  // an unconstrained port or generic, constrained by its actual.
  bool rangeOfUnconstrained(VP::Discrete_rangeContext* dr, VScope& sc) {
    VP::NameContext* prefix = nullptr;
    std::string attr;
    Ctx* at = nullptr;
    int64_t dim = 1;
    if (!rangeAttribute(dr, sc, prefix, attr, at, dim) || prefix == nullptr)
      return false;
    const typespec* ts = nullptr;
    if (prefix->name() != nullptr) {
      // p.field'range, p(i).field'range: an element left unconstrained.
      ts = selectedType(prefix, sc);
    } else {
      const Sym* sy = sc.find(typeMarkName(prefix));
      if (sy == nullptr || sy->kind != Sym::Object) return false;
      ts = sy->ts;
    }
    if (ts == nullptr) return false;
    const VectorOfrange* rs = rangesOf(ts);
    return (rs == nullptr || rs->empty()) &&
           (unconstrainedVector(ts) ||
            any_cast<const array_typespec*>(ts) != nullptr);
  }

  // The range a type mark stands for as a discrete range (LRM 5.3.2.2):
  // `array (bit) of t`, `t(idx)`.  A scalar subtype gives its own range, an
  // enumeration its positions.
  bool typeMarkRange(const std::string& mark, typespec* ts, VScope& sc, Ctx* c,
                     std::vector<range*>& out) {
    if (const std::vector<Sym>* syms = sc.findAll(mark)) {
      for (const Sym& sy : *syms) {
        if (sy.kind != Sym::Type || sy.subRange == nullptr) continue;
        out.push_back(makeRange(dup(sy.subRange->Left_expr()),
                                dup(sy.subRange->Right_expr()), c));
        return true;
      }
    }
    if (ts == nullptr) return false;
    const VectorOfrange* rs = rangesOf(ts);
    if (rs && !rs->empty()) {
      const range* rg = rs->front();
      out.push_back(makeRange(dup(rg->Left_expr()), dup(rg->Right_expr()), c));
      return true;
    }
    if (any_cast<int_typespec*>(ts) && ts == builtinType(mark)) {
      // array (integer), array (natural): every value of the type.
      const int64_t lo =
          mark == "natural" ? 0 : (mark == "positive" ? 1 : INT32_MIN);
      out.push_back(makeRange(intConst(lo, c), intConst(INT32_MAX, c), c));
      return true;
    }
    int64_t last = -1;
    if (auto et = any_cast<enum_typespec*>(ts)) {
      if (et->Enum_consts())
        last = static_cast<int64_t>(et->Enum_consts()->size()) - 1;
    } else if (any_cast<bit_typespec*>(ts)) {
      last = 1;  // bit, boolean
    } else if (any_cast<logic_typespec*>(ts)) {
      last = 8;  // std_ulogic: 'U' to '-'
    } else if (any_cast<byte_typespec*>(ts)) {
      last = 255;  // character
    }
    if (last < 0) return false;
    out.push_back(makeRange(intConst(0, c), intConst(last, c), c));
    return true;
  }

  // pkg.t, lib.pkg.t written where a discrete range is, and parsed as an
  // expression: the range of that subtype (`arr_t(work.pkg.idx_t)`).
  bool selectedTypeRange(VP::NameContext* n, VScope& sc, Ctx* c,
                         std::vector<range*>& out) {
    std::vector<VP::NameContext*> chain;
    nameChain(n, chain);
    if (chain.size() < 2 || chain[0]->name_literal() == nullptr ||
        chain[0]->name_literal()->identifier() == nullptr)
      return false;
    for (VP::NameContext* part : chain)
      if (part != chain[0] && part->suffix() == nullptr) return false;
    std::string id;
    const std::vector<Sym>* syms = nullptr;
    if (resolveBase(chain, sc, id, syms) != chain.size() || syms == nullptr)
      return false;
    for (const Sym& sy : *syms) {
      if (sy.kind != Sym::Type) continue;
      if (sy.subRange) {
        out.push_back(makeRange(dup(sy.subRange->Left_expr()),
                                dup(sy.subRange->Right_expr()), c));
        return true;
      }
      return sy.ts != nullptr && typeMarkRange(id, sy.ts, sc, c, out);
    }
    return false;
  }

  // The same for a subtype indication: `character range 'a' to 'd'`.
  bool subtypeRange(VP::Subtype_indicationContext* si, VScope& sc, Ctx* c,
                    std::vector<range*>& out) {
    typespec* ts = buildSubtype(si, sc);
    if (ts == nullptr) return false;
    VP::ConstraintContext* k = si->constraint();
    if (k && k->range_constraint() &&
        (any_cast<enum_typespec*>(ts) || any_cast<byte_typespec*>(ts)))
      return buildRangeCtx(k->range_constraint()->range(), sc, out);
    return typeMarkRange(typeMarkName(si->type_mark()->name()), ts, sc, c, out);
  }

  // `unconstrained`: an index constraint, which takes the range of an
  // unconstrained formal as x'left to x'right (rangesFromPrefix).
  bool buildDiscreteRange(VP::Discrete_rangeContext* dr, VScope& sc,
                          std::vector<range*>& out,
                          bool unconstrained = false) {
    {
      VP::NameContext* prefix = nullptr;
      std::string attr;
      Ctx* at = nullptr;
      int64_t dim = 1;
      if (rangeAttribute(dr, sc, prefix, attr, at, dim) &&
          rangesFromPrefix(prefix, attr == "reverse_range", sc, out, dr,
                           unconstrained, dim))
        return true;
    }
    if (dr->range()) return buildRangeCtx(dr->range(), sc, out);
    if (VP::Subtype_indicationContext* si = dr->subtype_indication()) {
      // bit_vector(r), r of a range record type (VHDL-2019): the range r
      // holds, when it is static.
      if (si->constraint() == nullptr &&
          si->resolution_indication() == nullptr &&
          isRangeRecordObject(si->type_mark()->name(), sc)) {
        VRange d;
        if (valNameRange(si->type_mark()->name(), sc, d)) {
          out.push_back(makeRange(intConst(d.l, dr), intConst(d.r, dr), dr));
          return true;
        }
        unsupported(dr, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
        return false;
      }
      if (subtypeRange(si, sc, dr, out)) return true;
    }
    unsupported(dr, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
    return false;
  }

  // The index type of an array of one dimension, when it is known: of an
  // unconstrained array type, and of what is constrained from one.
  std::map<const typespec*, const typespec*> m_arrayIndex;
  // ...and, for an array of any number of dimensions constrained from an
  // unconstrained type, that type: its index subtypes are the array's.
  std::map<const typespec*, const array_typespec*> m_arrayIndexed;
  const array_typespec* indexedLike(const array_typespec* at) const {
    if (at == nullptr || at->Index_typespecs()) return at;
    auto it = m_arrayIndexed.find(at);
    return it == m_arrayIndexed.end() ? nullptr : it->second;
  }
  const typespec* indexTypeOf(const typespec* ts) const {
    if (const array_typespec* at = any_cast<const array_typespec*>(ts))
      if (at->Index_typespecs() && at->Index_typespecs()->size() == 1)
        return at->Index_typespecs()->front()->Actual_typespec();
    auto it = m_arrayIndex.find(ts);
    return it == m_arrayIndex.end() ? nullptr : it->second;
  }

  // A new typespec of the class of `base`, with `ranges`.
  typespec* constrain(typespec* base, const std::vector<range*>& ranges,
                      Ctx* c) {
    if (ranges.empty()) return base;
    typespec* ts = constrainImpl(base, ranges, c);
    // An anonymous subtype belongs to the unit that declares it.
    if (ts != base && ts->VpiParent() == nullptr) {
      if (scope* sc = dynamic_cast<scope*>(m_unitObj))
        addToScope(s, sc, ts);
      else
        ts->VpiParent(m_unitObj ? m_unitObj : m_design);
    }
    return ts;
  }

  typespec* constrainImpl(typespec* base, const std::vector<range*>& ranges,
                          Ctx* c) {
    auto fill = [&](auto* t) {
      VectorOfrange* rs = s.MakeRangeVec();
      for (range* r : ranges) {
        r->VpiParent(t);
        rs->push_back(r);
      }
      t->Ranges(rs);
      t->VpiName(base->VpiName());
      loc(t, c);
      return t;
    };
    if (auto b = any_cast<logic_typespec*>(base)) {
      logic_typespec* t = fill(s.MakeLogic_typespec());
      t->VpiSigned(b->VpiSigned());
      t->VpiVector(true);
      return t;
    }
    if (any_cast<bit_typespec*>(base)) {
      bit_typespec* t = fill(s.MakeBit_typespec());
      t->VpiVector(true);
      return t;
    }
    if (auto b = any_cast<int_typespec*>(base)) {
      int_typespec* t = fill(s.MakeInt_typespec());
      t->VpiSigned(b->VpiSigned());
      return t;
    }
    if (auto b = any_cast<array_typespec*>(base)) {
      array_typespec* t = fill(s.MakeArray_typespec());
      if (const typespec* it = indexTypeOf(b)) m_arrayIndex[t] = it;
      if (const array_typespec* root = indexedLike(b)) m_arrayIndexed[t] = root;
      t->VpiArrayType(vpiStaticArray);
      if (b->Elem_typespec())
        t->Elem_typespec(refTs(b->Elem_typespec()->Actual_typespec(), t));
      return t;
    }
    if (auto b = any_cast<physical_typespec*>(base)) {
      physical_typespec* t = fill(s.MakePhysical_typespec());
      t->Units(b->Units());
      return t;
    }
    return base;
  }

  // The name an expression is, when it is only a name.
  static VP::NameContext* bareName(VP::ExpressionContext* e) {
    VP::Simple_expressionContext* se = e ? e->simple_expression() : nullptr;
    if (se == nullptr || se->primary().size() != 1 || se->DOUBLESTAR())
      return nullptr;
    VP::Numeric_literalContext* nl = se->primary(0)->numeric_literal();
    if (nl == nullptr || nl->DECIMAL_LITERAL() || nl->BASED_LITERAL())
      return nullptr;
    return nl->name();
  }

  // A subtype indication's typespec; a constrained one keeps the family of
  // the type mark it constrains.
  typespec* buildSubtype(VP::Subtype_indicationContext* si, VScope& sc) {
    typespec* ts = buildSubtypeTs(si, sc);
    if (ts && si) {
      const std::string mark = typeMarkName(si->type_mark()->name());
      if (lower(ts->VpiName()) != mark && m_tsFamily.count(ts) == 0)
        m_tsFamily.emplace(ts, family(mark));
    }
    return ts;
  }

  typespec* buildSubtypeTs(VP::Subtype_indicationContext* si, VScope& sc) {
    if (si == nullptr) return nullptr;
    return buildSubtypeTs(si->type_mark()->name(), si->constraint(), si, sc);
  }

  // The subtype a type mark, with the constraints written in its name, and
  // a constraint after it denote.
  typespec* buildSubtypeTs(VP::NameContext* mark, VP::ConstraintContext* cons,
                           Ctx* si, VScope& sc) {
    typespec* base = resolveType(mark, sc);
    std::vector<range*> ranges;
    // One entry per parenthesized constraint: T(0 to 3)(7 downto 0)
    // constrains the array, then its elements (LRM 6.3, an array element
    // constraint); `open` leaves a level as it is.
    std::vector<std::vector<range*>> levels;
    // A level that is a record: the record with its constrained elements.
    std::map<size_t, typespec*> records;
    // T(15 downto 0) and T(0 to 3, 1 to 2) parse as one name whose slice or
    // association parts are the index constraint.
    {
      std::vector<VP::NameContext*> chain;
      nameChain(mark, chain);
      // The type mark itself may be a selected name: pkg.t, lib.pkg.t.
      size_t first = 1;
      while (first < chain.size() && chain[first]->suffix()) first++;
      // x(0)'subtype, x'subtype(0 to 3): what precedes the attribute names
      // the object.
      for (size_t i = chain.size(); i-- > first;)
        if (chain[i]->name_attribute_part()) {
          first = i + 1;
          // x'index(2): the index it names, not a constraint.
          if (first < chain.size() && chain[first]->association_list() &&
              idOf(chain[i]->name_attribute_part()->attribute_designator()) ==
                  "index")
            first++;
          break;
        }
      for (size_t i = first; i < chain.size(); i++) {
        VP::NameContext* part = chain[i];
        if (i > first) {
          levels.push_back(ranges);
          ranges.clear();
        }
        struct_typespec* rec =
            any_cast<struct_typespec*>(elementAt(base, i - first));
        if (rec && part->association_list()) {
          // A record constraint: rec(a(7 downto 0), b(open)).
          if (typespec* t = recordConstraint(rec, part->association_list(), sc))
            records[i - first] = t;
          else
            unsupported(part, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
        } else if (VP::Name_slice_partContext* sl = part->name_slice_part()) {
          ranges.push_back(buildExplicitRange(sl->explicit_range(), sc));
        } else if (VP::Association_listContext* al = part->association_list()) {
          for (VP::Association_elementContext* ae : al->association_element()) {
            VP::Actual_designatorContext* ad =
                ae->actual_part() ? ae->actual_part()->actual_designator()
                                  : nullptr;
            VP::NameContext* an = nullptr;
            bool isAttr = false;
            {
              // x'range / x'reverse_range.
              if (ad && ad->subtype_indication() &&
                  ad->subtype_indication()->constraint() == nullptr &&
                  ad->subtype_indication()->resolution_indication() == nullptr)
                an = ad->subtype_indication()->type_mark()->name();
              else if (ad && ad->expression())
                an = bareName(ad->expression());
              VP::NameContext* prefix = nullptr;
              std::string attr;
              int64_t dim = 1;
              isAttr = attributeOf(an, sc, prefix, attr, dim);
              // x'range(2) parses as the actual `name ( designator )`.
              VP::NameContext* fn =
                  ae->actual_part() ? ae->actual_part()->name() : nullptr;
              if (fn && fn->name_attribute_part() && fn->name() && ad &&
                  ad->expression() && evalExpr(ad->expression(), sc, dim) &&
                  dim >= 1) {
                prefix = fn->name();
                attr = idOf(fn->name_attribute_part()->attribute_designator());
                isAttr = true;
              }
              if (isAttr && (attr == "range" || attr == "reverse_range") &&
                  rangesFromPrefix(prefix, attr == "reverse_range", sc, ranges,
                                   ae, true, dim))
                continue;
              // bit_vector(r), r of a range record type (VHDL-2019): the
              // range r holds, when it is static.
              if (an && !isAttr && isRangeRecordObject(an, sc)) {
                VRange d;
                if (valNameRange(an, sc, d))
                  ranges.push_back(
                      makeRange(intConst(d.l, ae), intConst(d.r, ae), ae));
                else
                  unsupported(ae, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
                continue;
              }
            }
            // An index subtype: its range.
            if (ad && ad->subtype_indication() &&
                subtypeRange(ad->subtype_indication(), sc, ae, ranges))
              continue;
            if (an && an->name_literal() && !isAttr) {
              // The same, where the type mark parsed as an expression.
              const std::string mark = idOf(an->name_literal());
              typespec* its = nullptr;
              if (const std::vector<Sym>* syms = sc.findAll(mark)) {
                for (const Sym& sy : *syms)
                  if (sy.kind == Sym::Type) its = sy.ts;
              } else {
                its = builtinType(mark);
              }
              if (typeMarkRange(mark, its, sc, ae, ranges)) continue;
            }
            if (an && !isAttr && selectedTypeRange(an, sc, ae, ranges))
              continue;
            // T(open)(...), std_logic_vector(open): this level is not
            // constrained.
            const logic_typespec* lv = any_cast<logic_typespec*>(base);
            const bit_typespec* bv = any_cast<bit_typespec*>(base);
            if (ad && ad->KW_OPEN() && al->association_element().size() == 1 &&
                (any_cast<array_typespec*>(base) || (lv && lv->VpiVector()) ||
                 (bv && bv->VpiVector())))
              continue;
            unsupported(ae, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
          }
        }
      }
    }
    if (VP::ConstraintContext* c = cons) {
      if (c->range_constraint()) {
        buildRangeCtx(c->range_constraint()->range(), sc, ranges);
      } else if (c->element_constraint() &&
                 c->element_constraint()->array_constraint() &&
                 c->element_constraint()
                     ->array_constraint()
                     ->index_constraint()) {
        for (VP::Discrete_rangeContext* dr : c->element_constraint()
                                                 ->array_constraint()
                                                 ->index_constraint()
                                                 ->discrete_range())
          buildDiscreteRange(dr, sc, ranges, true);
      } else {
        unsupported(c, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
      }
    }
    if (levels.empty() && records.empty()) return constrain(base, ranges, si);
    levels.push_back(ranges);
    return constrainLevels(base, levels, 0, si, &records);
  }

  // The type `depth` array levels below `base`.
  static typespec* elementAt(typespec* base, size_t depth) {
    for (; base && depth > 0; depth--) {
      array_typespec* arr = any_cast<array_typespec*>(base);
      base = (arr && arr->Elem_typespec())
                 ? arr->Elem_typespec()->Actual_typespec()
                 : nullptr;
    }
    return base;
  }

  // A record constraint (LRM 6.3): `rec` with the elements named in `al`
  // constrained -- field(7 downto 0), field(open), field(0 to 3)(7 downto 0),
  // field(inner(3 downto 0)).  Null when an element is anything else.
  typespec* recordConstraint(struct_typespec* rec,
                             VP::Association_listContext* al, VScope& sc) {
    std::vector<RecordElem> elems;
    for (VP::Association_elementContext* ae : al->association_element()) {
      if (ae->formal_part() || ae->actual_part() == nullptr) return nullptr;
      elems.push_back({ae->actual_part()->name(),
                       ae->actual_part()->actual_designator(), ae});
    }
    return recordConstraint(rec, elems, al, sc);
  }

  // One element of a record constraint: `field ( designator )` where the
  // grammar reads it so -- field(open), field(inner(7 downto 0)) -- else the
  // designator alone, one name.
  struct RecordElem {
    VP::NameContext* fn;
    VP::Actual_designatorContext* ad;
    Ctx* ae;
  };
  typespec* recordConstraint(struct_typespec* rec,
                             const std::vector<RecordElem>& elems, Ctx* al,
                             VScope& sc) {
    auto member = [&](const std::string& field) -> typespec* {
      typespec* fts = nullptr;
      if (rec->Members())
        for (typespec_member* m : *rec->Members())
          if (lower(m->VpiName()) == field && m->Typespec())
            fts = m->Typespec()->Actual_typespec();
      return fts;
    };
    // The index constraint one designator is: x'range, or an index subtype.
    auto indexRange = [&](VP::Actual_designatorContext* id, Ctx* c,
                          std::vector<range*>& out) -> bool {
      VP::NameContext* an = nullptr;
      if (id->subtype_indication() &&
          id->subtype_indication()->constraint() == nullptr &&
          id->subtype_indication()->resolution_indication() == nullptr)
        an = id->subtype_indication()->type_mark()->name();
      else if (id->expression())
        an = bareName(id->expression());
      VP::NameContext* prefix = nullptr;
      std::string attr;
      int64_t dim = 1;
      if (attributeOf(an, sc, prefix, attr, dim))
        return (attr == "range" || attr == "reverse_range") &&
               rangesFromPrefix(prefix, attr == "reverse_range", sc, out, c,
                                true, dim);
      if (id->subtype_indication() != nullptr)
        return subtypeRange(id->subtype_indication(), sc, c, out);
      if (an == nullptr) return false;
      if (an->name_literal() == nullptr)
        return selectedTypeRange(an, sc, c, out);
      // The type mark read as an expression.
      const std::string mark = idOf(an->name_literal());
      typespec* its = nullptr;
      if (const std::vector<Sym>* syms = sc.findAll(mark)) {
        for (const Sym& sy : *syms)
          if (sy.kind == Sym::Type) its = sy.ts;
      } else {
        its = builtinType(mark);
      }
      return its != nullptr && typeMarkRange(mark, its, sc, c, out);
    };
    // The constraints a record element's name carries after the field,
    // one level each: field(0 to 3)(7 downto 0), field(open)(inner(...)).
    auto elementLevels = [&](const std::vector<VP::NameContext*>& chain,
                             typespec* fts,
                             std::vector<std::vector<range*>>& levels,
                             std::map<size_t, typespec*>& records) -> bool {
      for (size_t i = 1; i < chain.size(); i++) {
        VP::NameContext* part = chain[i];
        levels.emplace_back();
        struct_typespec* inner =
            any_cast<struct_typespec*>(elementAt(fts, i - 1));
        if (inner && part->association_list()) {
          typespec* t = recordConstraint(inner, part->association_list(), sc);
          if (t == nullptr) return false;
          records[i - 1] = t;
        } else if (VP::Name_slice_partContext* sl = part->name_slice_part()) {
          levels.back().push_back(buildExplicitRange(sl->explicit_range(), sc));
        } else if (VP::Association_listContext* il = part->association_list()) {
          // (open), or one index subtype.
          if (il->association_element().size() != 1) return false;
          VP::Association_elementContext* ie = il->association_element(0);
          VP::Actual_designatorContext* id =
              ie->actual_part() ? ie->actual_part()->actual_designator()
                                : nullptr;
          if (id == nullptr || ie->actual_part()->name()) return false;
          if (id->KW_OPEN()) continue;
          if (!indexRange(id, ie, levels.back())) return false;
        } else {
          return false;
        }
      }
      return true;
    };
    std::map<std::string, typespec*> changed;
    for (const RecordElem& el : elems) {
      VP::Actual_designatorContext* ad = el.ad;
      Ctx* ae = el.ae;
      if (VP::NameContext* fn = el.fn) {
        // field(inner(7 downto 0)), field(0 to 3)(inner(7 downto 0)): the
        // designator is the last constraint of a record element, after
        // those its name carries.
        if (ad == nullptr) return nullptr;
        std::vector<VP::NameContext*> chain;
        nameChain(fn, chain);
        if (chain[0]->name_literal() == nullptr) return nullptr;
        const std::string field = idOf(chain[0]);
        typespec* fts = member(field);
        if (fts == nullptr) return nullptr;
        std::vector<std::vector<range*>> levels;
        std::map<size_t, typespec*> records;
        if (!elementLevels(chain, fts, levels, records)) return nullptr;
        const size_t depth = chain.size() - 1;
        if (ad->KW_OPEN() && depth == 0) continue;
        levels.emplace_back();
        if (ad->KW_OPEN()) {
          // field(0 to 3)(open): the elements stay as they are.
        } else if (struct_typespec* inner =
                       any_cast<struct_typespec*>(elementAt(fts, depth))) {
          typespec* t = recordConstraint(inner, {{nullptr, ad, ae}}, ae, sc);
          if (t == nullptr) return nullptr;
          records[depth] = t;
        } else if (!indexRange(ad, ae, levels.back())) {
          // field(x'range), field(index_subtype).
          return nullptr;
        }
        changed[field] = constrainLevels(fts, levels, 0, ae, &records);
        continue;
      }
      VP::NameContext* en = nullptr;
      if (ad && ad->subtype_indication() &&
          ad->subtype_indication()->constraint() == nullptr &&
          ad->subtype_indication()->resolution_indication() == nullptr)
        en = ad->subtype_indication()->type_mark()->name();
      else if (ad && ad->expression())
        en = bareName(ad->expression());
      if (en == nullptr) return nullptr;
      std::vector<VP::NameContext*> chain;
      nameChain(en, chain);
      if (chain.size() < 2 || chain[0]->name_literal() == nullptr ||
          chain[0]->name_literal()->identifier() == nullptr)
        return nullptr;
      const std::string field = idOf(chain[0]->name_literal()->identifier());
      typespec* fts = member(field);
      if (fts == nullptr) return nullptr;
      std::vector<std::vector<range*>> levels;
      std::map<size_t, typespec*> records;
      if (!elementLevels(chain, fts, levels, records)) return nullptr;
      changed[field] = constrainLevels(fts, levels, 0, ae, &records);
    }
    return recordWith(rec, changed, al);
  }

  // The subtype of the record `rec` whose elements named in `changed`
  // (lowercase) have the subtypes given there.
  typespec* recordWith(struct_typespec* rec,
                       const std::map<std::string, typespec*>& changed,
                       Ctx* c) {
    if (changed.empty() || rec->Members() == nullptr) return rec;
    struct_typespec* st = loc(s.MakeStruct_typespec(), c);
    st->VpiName(rec->VpiName());
    st->VpiPacked(rec->VpiPacked());
    VectorOftypespec_member* members = s.MakeTypespec_memberVec();
    st->Members(members);
    for (typespec_member* m : *rec->Members()) {
      typespec_member* mc = s.MakeTypespec_member();
      mc->VpiName(m->VpiName());
      mc->VpiFile(m->VpiFile());
      mc->VpiLineNo(m->VpiLineNo());
      mc->VpiColumnNo(m->VpiColumnNo());
      mc->VpiEndLineNo(m->VpiEndLineNo());
      mc->VpiEndColumnNo(m->VpiEndColumnNo());
      auto it = changed.find(lower(m->VpiName()));
      typespec* mts =
          it != changed.end()
              ? it->second
              : (m->Typespec() ? m->Typespec()->Actual_typespec() : nullptr);
      if (mts) mc->Typespec(refTs(mts, mc));
      mc->VpiParent(st);
      members->push_back(mc);
    }
    if (scope* sp = dynamic_cast<scope*>(m_unitObj))
      addToScope(s, sp, st);
    else
      st->VpiParent(m_unitObj ? m_unitObj : m_design);
    if (auto fam = m_tsFamily.find(rec); fam != m_tsFamily.end())
      m_tsFamily.emplace(st, fam->second);
    return st;
  }

  // `base` with levels[at] as its index constraint and the following ones
  // as the constraints of its elements, level by level.
  typespec* constrainLevels(
      typespec* base, const std::vector<std::vector<range*>>& levels, size_t at,
      Ctx* c, const std::map<size_t, typespec*>* records = nullptr) {
    if (records)
      if (auto it = records->find(at); it != records->end()) return it->second;
    if (base == nullptr || at >= levels.size()) return base;
    array_typespec* arr = any_cast<array_typespec*>(base);
    if (arr == nullptr || at + 1 == levels.size())
      return at + 1 == levels.size() ? constrain(base, levels[at], c) : base;
    typespec* elem = arr->Elem_typespec()
                         ? arr->Elem_typespec()->Actual_typespec()
                         : nullptr;
    typespec* newElem = constrainLevels(elem, levels, at + 1, c, records);
    std::vector<range*> own = levels[at];
    if (own.empty()) {
      if (newElem == elem) return base;
      if (arr->Ranges())
        for (const range* r : *arr->Ranges())
          own.push_back(
              makeRange(dup(r->Left_expr()), dup(r->Right_expr()), c));
    }
    array_typespec* t = any_cast<array_typespec*>(
        own.empty() ? constrain(base, {makeRange(nullptr, nullptr, c)}, c)
                    : constrain(base, own, c));
    if (t == nullptr || t == arr) return base;
    if (own.empty()) t->Ranges(nullptr);
    if (newElem) t->Elem_typespec(refTs(newElem, t));
    return t;
  }

  typespec* buildInterfaceType(VP::Interface_type_indicationContext* ti,
                               VScope& sc) {
    if (ti == nullptr) return nullptr;
    if (ti->subtype_indication())
      return buildSubtype(ti->subtype_indication(), sc);
    // p : type is private, VHDL-2019: the object declares a generic type
    // without a name, whose actual is the subtype of the object it is
    // associated with.  Without one (a definition, a top unit) it stands
    // for a type that is not known, as a generic type does.
    if (ti->anonymous_type_indication()) return loc(s.MakeLogic_typespec(), ti);
    unsupported(ti, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
    return nullptr;
  }

  // A bound of a floating type: a real literal, or an expression over one.
  static bool isRealBound(const any* x) {
    if (x == nullptr) return false;
    if (const constant* c = any_cast<const constant*>(x))
      return c->VpiConstType() == vpiRealConst;
    if (const operation* op = any_cast<const operation*>(x)) {
      if (op->Operands())
        for (const any* o : *op->Operands())
          if (isRealBound(o)) return true;
      return false;
    }
    if (const ref_obj* r = any_cast<const ref_obj*>(x)) {
      const any* a = r->Actual_group();
      const ref_typespec* rt = nullptr;
      if (const parameter* pm = any_cast<const parameter*>(a))
        rt = pm->Typespec();
      else if (const expr* e = any_cast<const expr*>(a))
        rt = e->Typespec();
      return rt && any_cast<const real_typespec*>(rt->Actual_typespec());
    }
    return false;
  }

  // t'range, t'base'range, t being a floating type.
  bool rangeOfRealType(VP::RangeContext* r, VScope& sc) {
    VP::Attribute_nameContext* a = r->attribute_name();
    if (a == nullptr) return false;
    const std::string attr =
        idOf(a->name_attribute_part()->attribute_designator());
    if (attr != "range" && attr != "reverse_range") return false;
    VP::NameContext* p = a->name();
    while (p && p->name() && p->name_attribute_part() &&
           idOf(p->name_attribute_part()->attribute_designator()) == "base")
      p = p->name();
    if (p == nullptr || p->name_literal() == nullptr) return false;
    const std::string name = idOf(p->name_literal());
    const typespec* ts = nullptr;
    if (const std::vector<Sym>* syms = sc.findAll(name)) {
      for (const Sym& sy : *syms)
        if (sy.kind == Sym::Type) ts = sy.ts;
    } else {
      ts = builtinType(name);
    }
    return any_cast<const real_typespec*>(ts) != nullptr;
  }

  // type t is protected ... end protected;  a class: its methods are
  // declared here, its state in the body.  `sc` is the region the type is
  // declared in, `region` the one its declaration is read in: the same,
  // but for an instance of a generic protected type, whose generics have
  // the values of `actuals`.
  typespec* buildProtectedDecl(
      const std::string& name, VP::Full_type_declarationContext* td,
      VP::Protected_type_declarationContext* pdecl, VScope& sc, VScope& region,
      const std::map<std::string, GenericActual>* actuals) {
    class_defn* cd = loc(s.MakeClass_defn(), td);
    cd->VpiName(name);
    cd->VpiFullName(sc.fullName + "." + name);
    cd->VpiParent(m_unitObj);
    if (instance* unit = any_cast<instance*>(m_unitObj)) {
      if (unit->Class_defns() == nullptr)
        unit->Class_defns(s.MakeClass_defnVec());
      unit->Class_defns()->push_back(cd);
    }
    class_typespec* cts = s.MakeClass_typespec();
    cts->Class_defn(cd);
    auto owned = std::make_unique<Protected>();
    Protected* pt = owned.get();
    pt->cd = cd;
    pt->scope.parent = &region;
    pt->scope.fullName = sc.fullName + "." + name;
    m_protected[cts] = std::move(owned);
    if (actuals)
      buildGenericList(genericList(pdecl->generic_clause()), actuals, pt->scope,
                       cd);
    for (VP::Protected_type_declarative_itemContext* it :
         pdecl->protected_type_declarative_item()) {
      if (auto sp = it->subprogram_declaration())
        registerSubprogramDecl(sp, pt->scope);
      else if (auto uc = it->use_clause())
        applyUse(uc, pt->scope);
      else if (auto as = it->attribute_specification())
        registerAttributeSpec(as, pt->scope, cd);
      else if (auto ad = it->alias_declaration())
        buildAlias(ad, pt->scope, cd);
      else if (auto pv = it->private_variable_declaration())
        buildObjectDecls(pv->variable_declaration()->identifier_list(),
                         pv->variable_declaration()->subtype_indication(),
                         pv->variable_declaration()->conditional_expression(),
                         false, true, pv, pt->scope, cd);
      else
        unsupported(it, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
    }
    return cts;
  }

  // type t is protected body ... end protected body;  completes the
  // declaration: its variables are the object's state, its subprogram
  // bodies the methods.
  void buildProtectedBody(Protected& pt, VP::Protected_type_bodyContext* pb,
                          VScope& sc) {
    // The body sees what its own region does: a package body's use
    // clauses, the declarations before it.  The generics of an instance
    // stay those of its own scope.
    pt.scope.parent = &sc;
    VectorOftask_func* savedTf = m_unitTaskFuncs;
    m_unitTaskFuncs = s.MakeTask_funcVec();
    for (VP::Process_declarative_itemContext* it :
         pb->process_declarative_item())
      buildProcessDeclItem(it, pt.scope, pt.cd);
    for (task_func* tf : *m_unitTaskFuncs) tf->VpiParent(pt.cd);
    if (!m_unitTaskFuncs->empty()) pt.cd->Task_funcs(m_unitTaskFuncs);
    m_unitTaskFuncs = savedTf;
  }

  // type <name> is <definition>;
  typespec* buildTypeDecl(VP::Full_type_declarationContext* td, VScope& sc) {
    const std::string name = idOf(td->identifier());
    if (registerIeeeBuiltin(name, sc)) return nullptr;
    VP::Type_definitionContext* def = td->type_definition();
    typespec* ts = nullptr;
    if (VP::Protected_type_definitionContext* pd =
            def->protected_type_definition()) {
      if (VP::Protected_type_bodyContext* pb = pd->protected_type_body()) {
        // The body completes the declaration: its variables are the
        // object's state, its subprogram bodies the methods.
        Protected* pt = nullptr;
        GenericProtected* gp = nullptr;
        if (const std::vector<Sym>* syms = sc.findAll(name))
          for (const Sym& sy : *syms)
            if (sy.kind == Sym::Type) {
              pt = protectedOf(sy.ts);
              auto g = m_genericProtected.find(sy.ts);
              gp = g == m_genericProtected.end() ? nullptr : &g->second;
            }
        if (gp) {
          // The body of a generic protected type: that of each instance,
          // those declared after it included.
          gp->body = pb;
          gp->bodyScope = &sc;
          for (Protected* inst : gp->instances)
            buildProtectedBody(*inst, pb, sc);
          return nullptr;
        }
        if (pt == nullptr) {
          unsupported(def, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
          return nullptr;
        }
        buildProtectedBody(*pt, pb, sc);
        return nullptr;
      }
      VP::Protected_type_declarationContext* pdecl =
          pd->protected_type_declaration();
      if (pdecl->generic_clause()) {
        // A generic map of its own is not read.
        if (pdecl->generic_map_aspect()) {
          unsupported(def, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
          return nullptr;
        }
        // Nothing an object has the type of: what an instantiation names.
        class_typespec* gts = s.MakeClass_typespec();
        gts->VpiName(name);
        loc(gts, td);
        GenericProtected& gp = m_genericProtected[gts];
        gp.decl = pdecl;
        gp.scope = &sc;
        Sym sy;
        sy.kind = Sym::Type;
        sy.ts = gts;
        sc.add(name, sy);
        return nullptr;
      }
      // type t is protected ... end protected;  a class: its methods are
      // declared here, its state in the body.
      ts = buildProtectedDecl(name, td, pdecl, sc, sc, nullptr);
    } else if (VP::Protected_type_instantiation_definitionContext* pi =
                   def->protected_type_instantiation_definition()) {
      // type t is new g generic map (...);  the class the generic protected
      // type g declares, its generics at the actuals given here.
      typespec* gts = resolveType(pi->name(), sc);
      auto g = m_genericProtected.find(gts);
      if (g == m_genericProtected.end()) {
        unsupported(def, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
        return nullptr;
      }
      GenericProtected& gp = g->second;
      const std::map<std::string, GenericActual> actuals = genericActuals(
          genericList(gp.decl->generic_clause()), pi->generic_map_aspect(), sc);
      ts = buildProtectedDecl(name, td, gp.decl, sc, *gp.scope, &actuals);
      Protected* inst = protectedOf(ts);
      gp.instances.push_back(inst);
      if (gp.body) buildProtectedBody(*inst, gp.body, *gp.bodyScope);
    } else if (VP::Scalar_type_definitionContext* sd =
                   def->scalar_type_definition()) {
      if (VP::Enumeration_type_definitionContext* ed =
              sd->enumeration_type_definition()) {
        enum_typespec* et = s.MakeEnum_typespec();
        VectorOfenum_const* consts = s.MakeEnum_constVec();
        et->Enum_consts(consts);
        int64_t pos = 0;
        for (VP::Enumeration_literalContext* lit : ed->enumeration_literal()) {
          const std::string ln =
              lit->identifier() ? idOf(lit->identifier()) : lit->getText();
          enum_const* ec = loc(s.MakeEnum_const(), lit);
          ec->VpiName(ln);
          ec->VpiValue("UINT:" + std::to_string(pos));
          ec->VpiDecompile(std::to_string(pos));
          ec->VpiSize(32);
          ec->VpiParent(et);
          consts->push_back(ec);
          Sym sy;
          sy.kind = Sym::EnumLit;
          sy.obj = ec;
          sy.ts = et;
          sy.hasValue = true;
          sy.value = pos++;
          sc.add(ln, sy);
        }
        // An enumeration is encoded on the fewest bits that number its
        // literals (std_ulogic, declared in ieee, keeps its own shape).
        if (name != "std_ulogic") et->Base_typespec(refTs(enumBase(pos), et));
        ts = et;
      } else if (sd->integer_type_definition()) {
        // `range l to r` declares an integer or a floating type: the type
        // of the bounds tells which (LRM 5.2.3, 5.2.5), and so does the
        // type whose range it takes (real'range, real'base'range).
        VP::RangeContext* rg =
            sd->integer_type_definition()->range_constraint()->range();
        std::vector<range*> ranges;
        if (rangeOfRealType(rg, sc)) {
          ts = s.MakeReal_typespec();
        } else {
          buildRangeCtx(rg, sc, ranges);
          if (ranges.size() == 1 && (isRealBound(ranges[0]->Left_expr()) ||
                                     isRealBound(ranges[0]->Right_expr())))
            ts = s.MakeReal_typespec();
          else
            ts = constrain(builtinType("integer"), ranges, sd);
        }
      } else if (sd->floating_type_definition()) {
        ts = s.MakeReal_typespec();
      } else if (sd->physical_type_definition()) {
        physical_typespec* pt = s.MakePhysical_typespec();
        ts = pt;
      }
    } else if (VP::Composite_type_definitionContext* cd =
                   def->composite_type_definition()) {
      if (VP::Array_type_definitionContext* ad = cd->array_type_definition()) {
        array_typespec* at = s.MakeArray_typespec();
        at->VpiArrayType(vpiStaticArray);
        VP::Subtype_indicationContext* elem = nullptr;
        if (VP::Constrained_array_definitionContext* ca =
                ad->constrained_array_definition()) {
          std::vector<range*> ranges;
          for (VP::Discrete_rangeContext* dr :
               ca->index_constraint()->discrete_range())
            buildDiscreteRange(dr, sc, ranges, true);
          VectorOfrange* rs = s.MakeRangeVec();
          for (range* r : ranges) {
            r->VpiParent(at);
            rs->push_back(r);
          }
          at->Ranges(rs);
          // array (character) of t, array (color range red to blue) of t:
          // the index type is the one the range is written with.
          if (const auto drs = ca->index_constraint()->discrete_range();
              drs.size() == 1 && drs[0]->subtype_indication() &&
              drs[0]->subtype_indication()->resolution_indication() ==
                  nullptr) {
            VP::NameContext* mark =
                drs[0]->subtype_indication()->type_mark()->name();
            if (mark->name() == nullptr && mark->name_literal() &&
                mark->name_literal()->identifier()) {
              const std::string id = idOf(mark->name_literal()->identifier());
              const Sym* isy = sc.find(id);
              if (isy && isy->kind == Sym::Type)
                m_arrayIndex[at] = isy->ts;
              else if (isy == nullptr && builtinType(id))
                m_arrayIndex[at] = builtinType(id);
            }
          }
          elem = ca->subtype_indication();
        } else if (VP::Unbounded_array_definitionContext* ua =
                       ad->unbounded_array_definition()) {
          at->VhpiIsUnconstrainedP(true);
          VectorOfref_typespec* idx = s.MakeRef_typespecVec();
          for (VP::Index_subtype_definitionContext* isd :
               ua->index_subtype_definition())
            idx->push_back(
                refTs(resolveType(isd->type_mark()->name(), sc), at));
          at->Index_typespecs(idx);
          elem = ua->subtype_indication();
        }
        if (elem) at->Elem_typespec(refTs(buildSubtype(elem, sc), at));
        ts = at;
      } else if (VP::Record_type_definitionContext* rd =
                     cd->record_type_definition()) {
        struct_typespec* st = s.MakeStruct_typespec();
        st->VpiPacked(true);
        VectorOftypespec_member* members = s.MakeTypespec_memberVec();
        st->Members(members);
        for (VP::Element_declarationContext* el : rd->element_declaration()) {
          typespec* mts = buildSubtype(
              el->element_subtype_definition()->subtype_indication(), sc);
          for (VP::IdentifierContext* id :
               el->identifier_list()->identifier()) {
            typespec_member* m = loc(s.MakeTypespec_member(), id);
            m->VpiName(idOf(id));
            m->Typespec(refTs(mts, m));
            m->VpiParent(st);
            members->push_back(m);
          }
        }
        ts = st;
      }
    } else if (VP::Access_type_definitionContext* ad =
                   def->access_type_definition()) {
      // type ptr is access t;  t may be an incomplete type, completed later.
      access_typespec* at = s.MakeAccess_typespec();
      VP::Subtype_indicationContext* si = ad->subtype_indication();
      const std::string mark = typeMarkName(si->type_mark()->name());
      // A declared type wins over a predefined one of the same name, and
      // so does an incomplete one (`type directory;`).
      bool known = false;
      if (const std::vector<Sym>* syms = sc.findAll(mark))
        for (const Sym& sy : *syms) known = known || sy.kind == Sym::Type;
      if (!known && m_incompleteTypes.count(mark))
        m_pendingAccess[mark].push_back(at);
      else if (typespec* dts = buildSubtype(si, sc))
        at->Elem_typespec(refTs(dts, at));
      ts = at;
    } else if (VP::File_type_definitionContext* fd =
                   def->file_type_definition()) {
      // type f is file of t;
      file_typespec* ft = s.MakeFile_typespec();
      if (typespec* ets = resolveType(fd->type_mark()->name(), sc))
        ft->Elem_typespec(refTs(ets, ft));
      ts = ft;
    }
    if (ts == nullptr) {
      unsupported(def, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
      return nullptr;
    }
    ts->VpiName(name);
    loc(ts, td);
    Sym sy;
    sy.kind = Sym::Type;
    sy.ts = ts;
    sc.add(name, sy);
    // The access types declared over this type while it was incomplete.
    if (auto pend = m_pendingAccess.find(name); pend != m_pendingAccess.end()) {
      for (access_typespec* at : pend->second) at->Elem_typespec(refTs(ts, at));
      m_pendingAccess.erase(pend);
    }
    return ts;
  }

  // subtype <name> is <subtype_indication>;
  typespec* buildSubtypeDecl(VP::Subtype_declarationContext* sd, VScope& sc) {
    const std::string name = idOf(sd->identifier());
    if (registerIeeeBuiltin(name, sc)) return nullptr;
    m_subtypeFamily[name] =
        family(typeMarkName(sd->subtype_indication()->type_mark()->name()));
    typespec* ts = buildSubtype(sd->subtype_indication(), sc);
    if (ts == nullptr) return nullptr;
    // A subtype with a constraint got a typespec of its own: name it.
    typespec* base =
        resolveType(sd->subtype_indication()->type_mark()->name(), sc);
    Sym sy;
    if (ts != base) {
      ts->VpiName(name);
      loc(ts, sd);
    } else {
      // An enumeration or character subtype keeps its range by name.
      std::vector<range*> sub;
      VP::ConstraintContext* k = sd->subtype_indication()->constraint();
      if (k && k->range_constraint() &&
          (any_cast<enum_typespec*>(ts) || any_cast<byte_typespec*>(ts)))
        buildRangeCtx(k->range_constraint()->range(), sc, sub);
      else if (k == nullptr &&
               (any_cast<enum_typespec*>(ts) || any_cast<byte_typespec*>(ts)))
        typeMarkRange(
            typeMarkName(sd->subtype_indication()->type_mark()->name()),
            nullptr, sc, sd, sub);
      if (!sub.empty()) {
        sy.subRange = sub.front();
        sy.subRange->VpiParent(ts);
      }
    }
    if (VP::ConstraintContext* k = sd->subtype_indication()->constraint();
        k && k->range_constraint() &&
        k->range_constraint()->range()->explicit_range()) {
      sy.subRangeCtx = k->range_constraint()->range()->explicit_range();
      sy.subScope = &sc;
    }
    sy.kind = Sym::Type;
    sy.ts = ts;
    sy.resolution = resolutionOf(sd->subtype_indication(), sc);
    sc.add(name, sy);
    return ts;
  }

  // The resolution function of a subtype indication: the one it names
  // (`wired_or bit`), else the one of the subtype its type mark is.  Empty
  // when there is none, or when it resolves the elements of a composite
  // (`(resolved) t`), which is not one function of the whole.
  std::string resolutionOf(VP::Subtype_indicationContext* si, VScope& sc) {
    if (si == nullptr) return "";
    if (VP::Resolution_indicationContext* ri = si->resolution_indication()) {
      VP::NameContext* n = ri->name();
      if (n == nullptr || n->name() != nullptr ||
          n->name_literal() == nullptr ||
          n->name_literal()->identifier() == nullptr)
        return "";
      return idOf(n->name_literal()->identifier());
    }
    VP::NameContext* mark = si->type_mark()->name();
    if (mark->name() != nullptr || mark->name_literal() == nullptr ||
        mark->name_literal()->identifier() == nullptr)
      return "";
    if (const std::vector<Sym>* syms =
            sc.findAll(idOf(mark->name_literal()->identifier())))
      for (const Sym& sy : *syms)
        if (sy.kind == Sym::Type) return sy.resolution;
    return "";
  }
  // ------------------------------------------------------------ operators
  static int logicalOp(const std::string& op) {
    if (op == "and") return vpiBitAndOp;
    if (op == "or") return vpiBitOrOp;
    if (op == "xor") return vpiBitXorOp;
    if (op == "xnor") return vpiBitXnorOp;
    if (op == "nand") return vpiBitNandOp;
    if (op == "nor") return vpiBitNorOp;
    return 0;
  }
  static int unaryLogicalOp(const std::string& op) {
    if (op == "and") return vpiUnaryAndOp;
    if (op == "or") return vpiUnaryOrOp;
    if (op == "xor") return vpiUnaryXorOp;
    if (op == "xnor") return vpiUnaryXNorOp;
    if (op == "nand") return vpiUnaryNandOp;
    if (op == "nor") return vpiUnaryNorOp;
    return 0;
  }
  static int relationalOp(const std::string& op) {
    if (op == "=") return vpiEqOp;
    if (op == "/=") return vpiNeqOp;
    if (op == "<") return vpiLtOp;
    if (op == "<=") return vpiLeOp;
    if (op == ">") return vpiGtOp;
    if (op == ">=") return vpiGeOp;
    if (op == "?=") return vpiMatchEqOp;
    if (op == "?/=") return vpiMatchNeqOp;
    if (op == "?<") return vpiMatchLtOp;
    if (op == "?<=") return vpiMatchLeOp;
    if (op == "?>") return vpiMatchGtOp;
    if (op == "?>=") return vpiMatchGeOp;
    return 0;
  }
  static int shiftOp(const std::string& op) {
    if (op == "sll") return vpiLShiftOp;
    if (op == "srl") return vpiRShiftOp;
    if (op == "sla") return vpiVhdlSlaOp;
    if (op == "sra") return vpiVhdlSraOp;
    if (op == "rol") return vpiRolOp;
    if (op == "ror") return vpiRorOp;
    return 0;
  }
  static int addingOp(const std::string& op) {
    if (op == "+") return vpiAddOp;
    if (op == "-") return vpiSubOp;
    if (op == "&") return vpiConcatOp;
    return 0;
  }
  static int multiplyingOp(const std::string& op) {
    if (op == "*") return vpiMultOp;
    if (op == "/") return vpiDivOp;
    if (op == "mod") return vpiVhdlModOp;
    if (op == "rem") return vpiModOp;
    return 0;
  }

  static int binaryOpType(const std::string& op) {
    if (op == "**") return vpiPowerOp;
    for (int t : {logicalOp(op), relationalOp(op), shiftOp(op), addingOp(op),
                  multiplyingOp(op)})
      if (t != 0) return t;
    return 0;
  }
  static int unaryOpType(const std::string& op) {
    if (op == "-") return vpiMinusOp;
    if (op == "+") return vpiPlusOp;
    if (op == "abs") return vpiAbsOp;
    if (op == "not") return vpiBitNegOp;
    if (op == "??") return vpiConditionOperatorOp;
    return unaryLogicalOp(op);
  }

  // The operator symbols an alias of a predefined operation bears.
  std::set<std::string> m_operatorAliases;

  // `a op b`, `op a`: the operation `type` -- unless an alias of a predefined
  // operation bears the symbol for operands of these types (`alias "*" is
  // "and" [bit, bit return bit]`, LRM 6.6.3), which makes it that operation.
  expr* applyOperator(const std::string& symbol, int type, expr* a, expr* b,
                      Ctx* c, VScope& sc) {
    if (b && (type == vpiEqOp || type == vpiNeqOp || type == vpiLtOp ||
              type == vpiLeOp || type == vpiGtOp || type == vpiGeOp)) {
      // c = '1': a character literal compared with a character is one.
      asContextType(a, exprFamily(b));
      asContextType(b, exprFamily(a));
    }
    if (m_operatorAliases.count(symbol) != 0) {
      const size_t arity = b ? 2 : 1;
      for (const std::vector<Sym>* set : sc.findVisible(symbol))
        for (const Sym& sy : *set) {
          if (sy.kind != Sym::Subprogram || sy.obj != nullptr ||
              sy.alias.empty() || sy.formalTypes.size() != arity)
            continue;
          // Only operands whose type is known here: one that is not fits
          // any profile.
          const std::string fa = exprFamily(a);
          const std::string fb = b ? exprFamily(b) : std::string("-");
          if (fa.empty() || fb.empty() ||
              !typeFits(family(sy.formalTypes[0]), fa) ||
              (b && !typeFits(family(sy.formalTypes[1]), fb)))
            continue;
          if (const int t = b ? binaryOpType(sy.alias) : unaryOpType(sy.alias))
            return b ? binOp(t, a, b, c) : unOp(t, a, c);
          func_call* fc = loc(s.MakeFunc_call(), c);
          fc->VpiName(sy.alias);
          fc->Tf_call_args(s.MakeAnyVec());
          for (expr* x : {a, b})
            if (x) {
              x->VpiParent(fc);
              fc->Tf_call_args()->push_back(x);
            }
          return fc;
        }
    }
    if (synopsysSigned(symbol, sc)) {
      a = asSigned(a, c);
      if (b) b = asSigned(b, c);
    }
    return b ? binOp(type, a, b, c) : unOp(type, a, c);
  }

  // The Synopsys ieee.std_logic_signed declares the arithmetic and the
  // relational operators on std_logic_vector, as numbers in two's
  // complement: under `use ieee.std_logic_signed.all`, `a < b` on two
  // std_logic_vector is a signed comparison, and `a + b` sign-extends.
  // Whether its declaration of `op` is the one visible (std_logic_unsigned
  // also visible makes the operator ambiguous: left as it is).
  static bool synopsysSigned(const std::string& op, const VScope& sc) {
    static const std::set<std::string> kOps = {"+",  "-", "*",  "abs", "<",
                                               "<=", ">", ">=", "=",   "/="};
    if (kOps.count(op) == 0) return false;
    bool found = false;
    for (const VScope* p = &sc; p; p = p->parent)
      for (const PackageInfo* u : p->used) {
        if (u->library != "ieee") continue;
        if (u->name == "std_logic_unsigned") return false;
        if (u->name == "std_logic_signed") found = true;
      }
    return found;
  }

  // A std_logic_vector operand as std_logic_signed reads it: a conversion
  // to SIGNED, which keeps its width.  Any other operand is left as it is.
  expr* asSigned(expr* x, Ctx* c) {
    if (x == nullptr || exprFamily(x) != "std_ulogic_vector") return x;
    operation* op = makeOp(vpiCastOp, c);
    op->Typespec(refTs(builtinType("signed"), op));
    addOperand(op, x);
    return op;
  }

  operation* makeOp(int type, Ctx* c) {
    operation* op = loc(s.MakeOperation(), c);
    op->VpiOpType(type);
    op->Operands(s.MakeAnyVec());
    return op;
  }

  void addOperand(operation* op, any* o) {
    if (o == nullptr) return;
    o->VpiParent(op);
    op->Operands()->push_back(o);
  }

  expr* binOp(int type, expr* a, expr* b, Ctx* c) {
    operation* op = makeOp(type, c);
    // a & b & c is one concatenation, MSB first, as in SystemVerilog.
    if (type == vpiConcatOp) {
      for (expr* x : {a, b}) {
        operation* sub = any_cast<operation*>(x);
        if (sub && sub->VpiOpType() == vpiConcatOp) {
          for (any* o : *sub->Operands()) addOperand(op, o);
        } else {
          addOperand(op, x);
        }
      }
      return op;
    }
    addOperand(op, a);
    addOperand(op, b);
    return op;
  }

  expr* unOp(int type, expr* a, Ctx* c) {
    operation* op = makeOp(type, c);
    addOperand(op, a);
    return op;
  }

  // ------------------------------------------------------------ folding
  static bool applyBinary(int type, int64_t a, int64_t b, int64_t& v) {
    switch (type) {
      case vpiAddOp:
        v = a + b;
        return true;
      case vpiSubOp:
        v = a - b;
        return true;
      case vpiMultOp:
        v = a * b;
        return true;
      case vpiDivOp:
        if (b == 0) return false;
        v = a / b;
        return true;
      case vpiModOp:
        if (b == 0) return false;
        v = a % b;
        return true;
      case vpiVhdlModOp:
        if (b == 0) return false;
        v = a % b;
        if (v != 0 && ((v < 0) != (b < 0))) v += b;
        return true;
      case vpiPowerOp: {
        if (b < 0) return false;
        int64_t r = 1;
        while (b-- > 0) r *= a;
        v = r;
        return true;
      }
      case vpiEqOp:
        v = a == b;
        return true;
      case vpiNeqOp:
        v = a != b;
        return true;
      case vpiLtOp:
        v = a < b;
        return true;
      case vpiLeOp:
        v = a <= b;
        return true;
      case vpiGtOp:
        v = a > b;
        return true;
      case vpiGeOp:
        v = a >= b;
        return true;
      case vpiBitAndOp:
        v = (a != 0) && (b != 0);
        return true;
      case vpiBitOrOp:
        v = (a != 0) || (b != 0);
        return true;
      case vpiBitXorOp:
        v = (a != 0) != (b != 0);
        return true;
      case vpiBitXnorOp:
        v = (a != 0) == (b != 0);
        return true;
      case vpiBitNandOp:
        v = !((a != 0) && (b != 0));
        return true;
      case vpiBitNorOp:
        v = !((a != 0) || (b != 0));
        return true;
      default:
        return false;
    }
  }

  // The value of a static string expression: a string literal, or a
  // constant or generic whose value is one.
  bool evalString(VP::ExpressionContext* e, VScope& sc, std::string& v) {
    return evalString(bareName(e), sc, v);
  }

  bool evalString(VP::NameContext* n, VScope& sc, std::string& v) {
    if (n == nullptr || n->name_literal() == nullptr) return false;
    VP::Name_literalContext* lit = n->name_literal();
    if (lit->operator_symbol()) {
      const std::string text = lit->operator_symbol()->getText();
      v.clear();
      for (size_t k = 1; k + 1 < text.size(); k++) {
        v.push_back(text[k]);
        if (text[k] == '"') k++;  // "" is one quotation mark
      }
      return true;
    }
    if (lit->identifier() == nullptr) return false;
    const std::vector<Sym>* syms = sc.findAll(idOf(lit->identifier()));
    if (syms == nullptr || syms->empty() || !syms->front().hasStr) return false;
    v = syms->front().str;
    return true;
  }

  bool evalExpr(VP::ExpressionContext* e, VScope& sc, int64_t& v) {
    if (e == nullptr) return false;
    if (e->expression().size() == 2) {
      int64_t a, b;
      if (!evalExpr(e->expression(0), sc, a) ||
          !evalExpr(e->expression(1), sc, b)) {
        // "abc" = S: strings are equal when they are the same characters.
        std::string sa, sb;
        const std::string op =
            e->relational_operator() ? e->relational_operator()->getText() : "";
        if ((op != "=" && op != "/=") ||
            !evalString(e->expression(0), sc, sa) ||
            !evalString(e->expression(1), sc, sb))
          return false;
        v = (sa == sb) == (op == "=");
        return true;
      }
      int type = 0;
      if (e->relational_operator())
        type = relationalOp(lower(e->relational_operator()->getText()));
      else if (e->logical_operator())
        type = logicalOp(lower(e->logical_operator()->getText()));
      return type && applyBinary(type, a, b, v);
    }
    if (e->simple_expression())
      return evalSimple(e->simple_expression(), sc, v);
    return false;
  }

  bool evalSimple(VP::Simple_expressionContext* e, VScope& sc, int64_t& v) {
    if (e == nullptr) return false;
    if (!e->primary().empty()) {
      if (!evalPrimary(e->primary(0), sc, v)) return false;
      if (e->primary().size() == 2) {
        int64_t b;
        if (!evalPrimary(e->primary(1), sc, b)) return false;
        return applyBinary(vpiPowerOp, v, b, v);
      }
      return true;
    }
    if (e->simple_expression().size() == 2) {
      int64_t a, b;
      if (!evalSimple(e->simple_expression(0), sc, a) ||
          !evalSimple(e->simple_expression(1), sc, b))
        return false;
      int type = 0;
      if (e->multiplying_operator())
        type = multiplyingOp(lower(e->multiplying_operator()->getText()));
      else if (e->adding_operator())
        type = addingOp(lower(e->adding_operator()->getText()));
      return type && type != vpiConcatOp && applyBinary(type, a, b, v);
    }
    if (e->simple_expression().size() == 1) {
      if (!evalSimple(e->simple_expression(0), sc, v)) return false;
      if (e->sign()) {
        if (e->sign()->getText() == "-") v = -v;
        return true;
      }
      if (e->KW_ABS()) {
        v = v < 0 ? -v : v;
        return true;
      }
      if (e->KW_NOT()) {
        v = !v;
        return true;
      }
    }
    return false;
  }

  bool evalPrimary(VP::PrimaryContext* p, VScope& sc, int64_t& v) {
    if (VP::Numeric_literalContext* n = p->numeric_literal()) {
      if (n->DECIMAL_LITERAL()) {
        if (n->name()) return false;  // a physical literal
        bool isReal = false;
        return parseDecimal(n->DECIMAL_LITERAL()->getText(), v, isReal);
      }
      if (n->BASED_LITERAL()) {
        if (n->name()) return false;
        bool isReal = false;
        return parseBased(n->BASED_LITERAL()->getText(), v, isReal);
      }
      if (n->name()) return evalName(n->name(), sc, v);
      return false;
    }
    if (VP::AggregateContext* a = p->aggregate()) {
      if (a->element_association().size() == 1 &&
          !a->element_association(0)->choices())
        return evalExpr(a->element_association(0)->expression(), sc, v);
    }
    return false;
  }

  static void nameChain(VP::NameContext* n,
                        std::vector<VP::NameContext*>& chain) {
    while (n != nullptr) {
      chain.push_back(n);
      n = n->name();
    }
    std::reverse(chain.begin(), chain.end());
  }

  // Resolves the leading selected name (lib.pkg.item / pkg.item / item) of a
  // name chain.  Returns the index of the first part not consumed.
  size_t resolveBase(const std::vector<VP::NameContext*>& chain, VScope& sc,
                     std::string& id, const std::vector<Sym>*& syms) {
    const size_t i = resolveNamedEntity(chain, sc, id, syms);
    return userAttribute(chain, i, sc, id, syms);
  }

  // The attribute specification of `attr` for the entity `name` -- with
  // `signature` when the name is written with one -- that is visible from
  // `sc`: in a region around it, or in a package it uses.
  static UserAttr* findUserAttr(const VScope& sc, const std::string& name,
                                const std::string& signature,
                                const std::string& attr) {
    std::vector<std::string> keys;
    if (!signature.empty()) keys.push_back(name + signature + "'" + attr);
    keys.push_back(name + "'" + attr);
    for (const VScope* r = &sc; r; r = r->parent) {
      for (const std::string& key : keys) {
        auto it = r->userAttrs.find(key);
        if (it != r->userAttrs.end()) return it->second;
      }
      for (PackageInfo* p : r->used)
        for (const std::string& key : keys) {
          auto it = p->scope.userAttrs.find(key);
          if (it != p->scope.userAttrs.end()) return it->second;
        }
    }
    return nullptr;
  }

  // The declaration `attribute attr : t;` visible from `sc`, and the region
  // that holds it.
  static const VScope::AttrDecl* findAttrDecl(VScope& sc,
                                              const std::string& attr,
                                              VScope*& region) {
    for (VScope* r = &sc; r; r = r->parent) {
      auto it = r->attrDecls.find(attr);
      if (it != r->attrDecls.end()) {
        region = r;
        return &it->second;
      }
      for (PackageInfo* p : r->used) {
        auto pit = p->scope.attrDecls.find(attr);
        if (pit != p->scope.attrDecls.end()) {
          region = &p->scope;
          return &pit->second;
        }
      }
    }
    return nullptr;
  }

  static std::string signatureKey(VP::SignatureContext* sg) {
    return sg ? lower(sg->getText()) : std::string();
  }

  // x'a, a user-defined attribute of the entity the chain names so far
  // (LRM 8.6): the constant its specification declares, of which what
  // follows in the chain selects like of any other constant.  Any other
  // attribute leaves the chain as it is.
  size_t userAttribute(const std::vector<VP::NameContext*>& chain, size_t i,
                       VScope& sc, std::string& id,
                       const std::vector<Sym>*& syms) {
    if (i >= chain.size() || chain[i]->name_attribute_part() == nullptr ||
        !m_userAttrDeclared)
      return i;
    VP::Name_attribute_partContext* ap = chain[i]->name_attribute_part();
    const std::string attr = idOf(ap->attribute_designator());
    UserAttr* ua = nullptr;
    if (syms && !syms->empty() && syms->front().kind == Sym::Object &&
        syms->front().obj != nullptr) {
      auto it = m_objectAttrs.find({syms->front().obj, attr});
      if (it != m_objectAttrs.end()) ua = it->second;
    }
    const std::string signature = signatureKey(ap->signature());
    if (ua == nullptr) ua = findUserAttr(sc, id, signature, attr);
    if (ua == nullptr) {
      // pkg'a, pkg.x'a: the attributes the package specifies, whether or
      // not a use clause makes them visible.
      std::vector<std::string> owners{id};
      if (i >= 2 && chain[i - 1]->suffix())
        owners.push_back(chain[i - 2]->suffix()
                             ? idOf(chain[i - 2]->suffix())
                             : idOf(chain[i - 2]->name_literal()));
      for (const std::string& owner : owners) {
        PackageInfo* p = ua ? nullptr : findPackage("", owner);
        if (p == nullptr || p->building) continue;
        ensurePackage(*p);
        ua = findUserAttr(p->scope, id, signature, attr);
      }
    }
    if (ua == nullptr) {
      // An attribute the design declares, of an entity no specification
      // that is kept gives it to (one of a configuration, a group, a file).
      // A configuration has no attribute but those it specifies.
      VScope* region = nullptr;
      if (findAttrDecl(sc, attr, region) ||
          (syms == nullptr && i == 1 && m_configs.count(id) != 0 &&
           attr != "simple_name" && attr != "path_name" &&
           attr != "instance_name"))
        unsupported(chain[i], ErrorDefinition::UHDM_UNSUPPORTED_EXPR);
      return i;
    }
    buildUserAttr(*ua);
    if (ua->syms.empty()) return i;
    id = ua->name;
    syms = &ua->syms;
    return i + 1;
  }

  // attribute a of x, y : signal is v;  Each entity named has the attribute
  // from here on; `others` and `all` name the entities of the class that
  // the region itself declares and that have none yet (LRM 7.2).
  void registerAttributeSpec(VP::Attribute_specificationContext* as, VScope& sc,
                             scope* target) {
    VP::Entity_specificationContext* es = as->entity_specification();
    if (es == nullptr || as->expression() == nullptr) return;
    const std::string attr = idOf(as->attribute_designator());
    auto record = [&](const std::string& name, const std::string& signature,
                      const Sym* sy) {
      UserAttr& ua = m_userAttrs.emplace_back();
      m_userAttrDeclared = true;
      ua.name = name + "'" + attr;
      ua.attr = attr;
      ua.spec = as;
      ua.scope = &sc;
      ua.target = target;
      ua.file = m_file;
      ua.fileId = m_fileId;
      if (!signature.empty()) sc.userAttrs[name + signature + "'" + attr] = &ua;
      // A name without a signature denotes the first of its subprograms.
      if (signature.empty())
        sc.userAttrs[ua.name] = &ua;
      else
        sc.userAttrs.emplace(ua.name, &ua);
      if (sy && sy->kind == Sym::Object && sy->obj != nullptr)
        m_objectAttrs[{sy->obj, attr}] = &ua;
    };
    VP::Entity_name_listContext* nl = es->entity_name_list();
    if (!nl->KW_OTHERS() && !nl->KW_ALL()) {
      for (VP::Entity_designatorContext* ed : nl->entity_designator()) {
        const std::string name = idOf(ed->entity_tag());
        const std::vector<Sym>* own = sc.own(name);
        record(name, signatureKey(ed->signature()),
               (own && !own->empty()) ? &own->front() : nullptr);
      }
      return;
    }
    VP::Entity_classContext* ec = es->entity_class();
    auto ofClass = [&](const Sym& sy) {
      const bool object = sy.kind == Sym::Object && sy.obj != nullptr &&
                          sy.alias.empty() && sy.aliasOf == nullptr;
      const bool constant = object && any_cast<parameter*>(sy.obj) != nullptr;
      const bool variable = object && any_cast<variables*>(sy.obj) != nullptr;
      if (ec->KW_CONSTANT()) return constant;
      if (ec->KW_VARIABLE()) return variable;
      if (ec->KW_SIGNAL()) return object && !constant && !variable;
      if (ec->KW_TYPE() || ec->KW_SUBTYPE()) return sy.kind == Sym::Type;
      if (ec->KW_COMPONENT()) return sy.kind == Sym::Component;
      if (ec->KW_LITERAL()) return sy.kind == Sym::EnumLit;
      if (ec->KW_FUNCTION()) return sy.kind == Sym::Subprogram && sy.isFunction;
      if (ec->KW_PROCEDURE())
        return sy.kind == Sym::Subprogram && !sy.isFunction;
      return false;
    };
    std::vector<std::pair<std::string, const Sym*>> named;
    for (auto* m : {&sc.syms, &sc.bodySyms})
      for (const auto& [name, v] : *m)
        if (!v.empty() && ofClass(v.front()) &&
            sc.userAttrs.count(StrCat(name, "'", attr)) == 0)
          named.emplace_back(name, &v.front());
    // By name only: a name both declared and in the body keeps that
    // order, not that of the addresses of its symbols.
    std::stable_sort(
        named.begin(), named.end(),
        [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& [name, sy] : named) record(name, "", sy);
  }

  // The constant an attribute specification declares: of the type of the
  // attribute, with the value of the specification.
  void buildUserAttr(UserAttr& ua) {
    if (ua.built) return;
    ua.built = true;
    const std::string savedFile = m_file;
    const PathId savedFileId = m_fileId;
    VScope& sc = *ua.scope;
    typespec* ts = nullptr;
    VScope* region = nullptr;
    if (const VScope::AttrDecl* ad = findAttrDecl(sc, ua.attr, region)) {
      m_file = ad->file;
      m_fileId = ad->fileId;
      ts = resolveType(ad->mark->name(), *region);
    }
    m_file = ua.file;
    m_fileId = ua.fileId;
    VP::ExpressionContext* value = ua.spec->expression();
    ts = constrainedByValue(ts, value, ua.spec);
    parameter* p = loc(s.MakeParameter(), ua.spec);
    p->VpiName(ua.name);
    p->VpiFullName(sc.fullName + "." + ua.name);
    p->VpiLocalParam(true);
    if (ts) p->Typespec(refTs(ts, p));
    param_assign* pa = loc(s.MakeParam_assign(), ua.spec);
    pa->Lhs(p);
    Sym sy;
    sy.kind = Sym::Object;
    sy.obj = p;
    sy.ts = ts;
    expr* rhs = nullptr;
    int64_t v;
    if (evalExpr(value, sc, v)) {
      sy.hasValue = true;
      sy.value = v;
      rhs = intConst(v, value);
    } else {
      sy.hasStr = evalString(value, sc, sy.str);
      sy.init = value;
      sy.initScope = &sc;
      rhs = buildExpr(value, sc);
    }
    if (rhs) {
      rhs->VpiParent(pa);
      pa->Rhs(rhs);
    }
    addToScope(s, ua.target, p, pa);
    ua.syms.push_back(sy);
    m_file = savedFile;
    m_fileId = savedFileId;
  }

  size_t resolveNamedEntity(const std::vector<VP::NameContext*>& chain,
                            VScope& sc, std::string& id,
                            const std::vector<Sym>*& syms) {
    id = idOf(chain[0]->name_literal()->identifier());
    syms = sc.findAll(id);
    size_t i = 1;
    if (syms && !syms->empty() && syms->front().kind == Sym::Package &&
        syms->front().pkg && chain.size() > 1 && chain[1]->suffix()) {
      // A local package instance: inst.item.
      PackageInfo* p = syms->front().pkg;
      id = designatorKey(chain[1]->suffix());
      auto sit = p->scope.syms.find(id);
      syms = sit != p->scope.syms.end() ? &sit->second : nullptr;
      return nestedPackageItem(chain, 2, id, syms);
    }
    std::string library;  // set once a library name is consumed
    while (syms == nullptr && i < chain.size() && chain[i]->suffix()) {
      // pkg."+": an operator symbol is keyed without its quotes.
      const std::string next = designatorKey(chain[i]->suffix());
      if (PackageInfo* p = findPackage(library, id)) {
        ensurePackage(*p);
        auto sit = p->scope.syms.find(next);
        id = next;
        i++;
        if (sit != p->scope.syms.end()) syms = &sit->second;
        break;
      }
      if (library.empty() && isLibrary(libraryName(id, sc))) {
        library = libraryName(id, sc);
        // work: the library the unit is analyzed into (LRM 13.2).
        if (library == "work" && !m_unitLibrary.empty())
          library = m_unitLibrary;
      }
      id = next;  // past a library name: keep going
      i++;
      syms = sc.findAll(id);
      if (findPackage(library, id)) syms = nullptr;
    }
    return nestedPackageItem(chain, i, id, syms);
  }

  // pkg.inner.item: `syms` names a package declared or instantiated in the
  // package just resolved, and the chain selects from it in turn.
  static size_t nestedPackageItem(const std::vector<VP::NameContext*>& chain,
                                  size_t i, std::string& id,
                                  const std::vector<Sym>*& syms) {
    while (syms && !syms->empty() && syms->front().kind == Sym::Package &&
           syms->front().pkg && i < chain.size() && chain[i]->suffix() &&
           chain[i]->suffix()->KW_ALL() == nullptr) {
      PackageInfo* p = syms->front().pkg;
      id = designatorKey(chain[i]->suffix());
      auto sit = p->scope.syms.find(id);
      syms = sit != p->scope.syms.end() ? &sit->second : nullptr;
      i++;
    }
    return i;
  }

  bool foldAttribute(const std::string& attr, const typespec* ts, int64_t& v) {
    int64_t l, r;
    if (!rangeBounds(ts, l, r)) {
      if (auto et = any_cast<const enum_typespec*>(ts)) {
        if (et->Enum_consts() == nullptr) return false;
        l = 0;
        r = (int64_t)et->Enum_consts()->size() - 1;
      } else if (any_cast<const int_typespec*>(ts) &&
                 ts->VpiName() == "integer") {
        l = INT32_MIN;
        r = INT32_MAX;
      } else if (ts && ts->VpiName() == "natural") {
        l = 0;
        r = INT32_MAX;
      } else if (ts && ts->VpiName() == "positive") {
        l = 1;
        r = INT32_MAX;
      } else {
        return false;
      }
    }
    return foldBounds(attr, l, r, v);
  }

  // An attribute of the range l to/downto r.
  static bool foldBounds(const std::string& attr, int64_t l, int64_t r,
                         int64_t& v) {
    if (attr == "length")
      v = (l > r ? l - r : r - l) + 1;
    else if (attr == "high")
      v = std::max(l, r);
    else if (attr == "low")
      v = std::min(l, r);
    else if (attr == "left")
      v = l;
    else if (attr == "right")
      v = r;
    else if (attr == "ascending")
      v = l < r;
    else
      return false;
    return true;
  }

  bool evalName(VP::NameContext* n, VScope& sc, int64_t& v) {
    std::vector<VP::NameContext*> chain;
    nameChain(n, chain);
    if (chain[0]->name_literal() == nullptr ||
        chain[0]->name_literal()->identifier() == nullptr)
      return false;
    std::string id;
    const std::vector<Sym>* syms = nullptr;
    size_t i = resolveBase(chain, sc, id, syms);
    const Sym* sy = (syms && !syms->empty()) ? &syms->front() : nullptr;
    if (sy == nullptr && i == chain.size()) sy = builtinEnumLit(id);
    typespec* ts = sy ? sy->ts : builtinValueType(id);
    if (sy == nullptr && ts == nullptr) {
      if (i == chain.size() && (id == "true" || id == "false")) {
        v = id == "true";
        return true;
      }
      return false;
    }
    if (i == chain.size()) {
      if (sy && sy->hasValue) {
        v = sy->value;
        return true;
      }
      return false;
    }
    if (i + 1 == chain.size() && chain[i]->name_attribute_part()) {
      const std::string attr =
          idOf(chain[i]->name_attribute_part()->attribute_designator());
      if (sy && sy->kind == Sym::Type && sy->subRange) {
        // A subtype of an enumeration type: the bounds of its own range.
        int64_t l, r;
        return constValue(sy->subRange->Left_expr(), l) &&
               constValue(sy->subRange->Right_expr(), r) &&
               foldBounds(attr, l, r, v);
      }
      if (foldAttribute(attr, ts, v)) return true;
      // A constant or generic of type string whose value is known: its
      // index range is 1 to the length of the value.
      if (sy && sy->kind == Sym::Object && sy->hasStr &&
          any_cast<const string_typespec*>(ts)) {
        const int64_t n = static_cast<int64_t>(sy->str.size());
        if (attr == "length" || attr == "high" || attr == "right")
          v = n;
        else if (attr == "low" || attr == "left" || attr == "ascending")
          v = 1;
        else
          return false;
        return true;
      }
      return false;
    }
    if (i + 2 == chain.size() && chain[i]->name_attribute_part() &&
        chain[i + 1]->association_list() &&
        chain[i + 1]->association_list()->association_element().size() == 1 &&
        (sy == nullptr || sy->kind == Sym::Type) &&
        (any_cast<enum_typespec*>(ts) || any_cast<int_typespec*>(ts) ||
         any_cast<integer_typespec*>(ts))) {
      // T'pos(x), T'val(n): the position of a value of a discrete type and
      // the value at a position are one number here -- an enumeration
      // literal is its position, an integer its own (LRM 16.2.2).
      // T'succ(x), T'pred(x): the next and the previous one.
      const std::string attr =
          idOf(chain[i]->name_attribute_part()->attribute_designator());
      VP::Association_elementContext* ae =
          chain[i + 1]->association_list()->association_element(0);
      const int step = attr == "succ" ? 1 : attr == "pred" ? -1 : 0;
      if ((step != 0 || attr == "pos" || attr == "val") &&
          ae->formal_part() == nullptr &&
          evalActualPart(ae->actual_part(), sc, v)) {
        v += step;
        int64_t lo, hi;
        return !foldAttribute("low", ts, lo) ||
               !foldAttribute("high", ts, hi) || (v >= lo && v <= hi);
      }
      return false;
    }
    if (sy == nullptr && id == "boolean" && i + 1 == chain.size() &&
        chain[i]->association_list() &&
        chain[i]->association_list()->association_element().size() == 1) {
      // boolean(x): only a boolean converts to boolean, and is its value.
      VP::Association_elementContext* ae =
          chain[i]->association_list()->association_element(0);
      return ae->formal_part() == nullptr &&
             evalActualPart(ae->actual_part(), sc, v) && (v == 0 || v == 1);
    }
    if (sy == nullptr &&
        (id == "integer" || id == "natural" || id == "positive") &&
        i + 1 == chain.size() && chain[i]->association_list() &&
        chain[i]->association_list()->association_element().size() == 1) {
      // integer(x): an integer is its own value; a real is rounded to the
      // nearest integer (LRM 9.3.6), as in `natural(ceil(log2(real(N))))`.
      VP::Association_elementContext* ae =
          chain[i]->association_list()->association_element(0);
      if (ae->formal_part() != nullptr) return false;
      if (evalActualPart(ae->actual_part(), sc, v)) return evalTypeHolds(id, v);
      double d = 0;
      if (!evalRealActual(ae->actual_part(), sc, d) ||
          std::fabs(d) > 2147483648.0)
        return false;
      v = static_cast<int64_t>(std::round(d));
      return evalTypeHolds(id, v);
    }
    if (i + 1 == chain.size() && chain[i]->association_list() && sy &&
        sy->kind == Sym::Subprogram)
      return evalCall(id, syms, chain.size() == 2, chain[i]->association_list(),
                      sc, v);
    if (sy && sy->kind == Sym::Object && sy->init && initAlive(*sy, sc))
      return evalElement(sy->init, *sy->initScope, sy->ts, chain, i, sc, v);
    return false;
  }

  // ------------------------------------------------------ static reals
  // A static expression of type real, as far as the sizing idioms need it:
  // real literals, real(<integer>), the arithmetic operators and the
  // one-argument functions of ieee.math_real.  Its value only ever reaches
  // the design through a conversion to an integer type.
  bool evalReal(VP::ExpressionContext* e, VScope& sc, double& v) {
    if (e == nullptr || !e->expression().empty() ||
        e->simple_expression() == nullptr)
      return false;
    return evalRealSimple(e->simple_expression(), sc, v) && std::isfinite(v);
  }

  bool evalRealSimple(VP::Simple_expressionContext* e, VScope& sc, double& v) {
    if (e == nullptr) return false;
    if (!e->primary().empty()) {
      if (!evalRealPrimary(e->primary(0), sc, v)) return false;
      if (e->primary().size() == 2) {
        // real ** integer
        int64_t b;
        if (!evalPrimary(e->primary(1), sc, b)) return false;
        v = std::pow(v, static_cast<double>(b));
      }
      return true;
    }
    if (e->simple_expression().size() == 2) {
      double a, b;
      if (!evalRealSimple(e->simple_expression(0), sc, a) ||
          !evalRealSimple(e->simple_expression(1), sc, b))
        return false;
      const std::string op =
          e->multiplying_operator()
              ? e->multiplying_operator()->getText()
              : (e->adding_operator() ? e->adding_operator()->getText() : "");
      if (op == "+")
        v = a + b;
      else if (op == "-")
        v = a - b;
      else if (op == "*")
        v = a * b;
      else if (op == "/" && b != 0)
        v = a / b;
      else
        return false;
      return true;
    }
    if (e->simple_expression().size() == 1) {
      if (!evalRealSimple(e->simple_expression(0), sc, v)) return false;
      if (e->sign()) {
        if (e->sign()->getText() == "-") v = -v;
        return true;
      }
      if (e->KW_ABS()) {
        v = std::fabs(v);
        return true;
      }
    }
    return false;
  }

  bool evalRealPrimary(VP::PrimaryContext* p, VScope& sc, double& v) {
    if (VP::Numeric_literalContext* n = p->numeric_literal()) {
      if (n->DECIMAL_LITERAL()) {
        if (n->name()) return false;  // a physical literal
        std::string text = n->DECIMAL_LITERAL()->getText();
        text.erase(std::remove(text.begin(), text.end(), '_'), text.end());
        // 8 is an integer, 8.0 a real: no implicit conversion between them.
        if (text.find('.') == std::string::npos) return false;
        char* end = nullptr;
        v = std::strtod(text.c_str(), &end);
        return end != nullptr && *end == 0;
      }
      if (n->BASED_LITERAL() || n->name() == nullptr) return false;
      return evalRealName(n->name(), sc, v);
    }
    if (VP::AggregateContext* a = p->aggregate()) {
      if (a->element_association().size() == 1 &&
          !a->element_association(0)->choices())
        return evalReal(a->element_association(0)->expression(), sc, v);
    }
    return false;
  }

  // Whether `id` names here a function of the package ieee.math_real, not
  // one of the design's: the nearest declaration of that name is the one a
  // use clause of that package makes visible.
  static bool isMathReal(const std::string& id, const VScope& sc) {
    for (const VScope* p = &sc; p; p = p->parent) {
      if (p->own(id)) return false;
      for (const PackageInfo* u : p->used) {
        auto it = u->scope.syms.find(id);
        if (it == u->scope.syms.end() || it->second.empty()) continue;
        return u->library == "ieee" && u->name == "math_real";
      }
    }
    return false;
  }

  bool evalRealName(VP::NameContext* n, VScope& sc, double& v) {
    // A constant or generic of type real whose value is known.
    if (n->association_list() == nullptr && n->name() == nullptr &&
        n->name_literal() && n->name_literal()->identifier()) {
      std::vector<VP::NameContext*> chain{n};
      std::string id;
      const std::vector<Sym>* syms = nullptr;
      if (resolveBase(chain, sc, id, syms) != chain.size() || !syms ||
          syms->empty())
        return false;
      const Sym& sy = syms->front();
      if (sy.kind != Sym::Object) return false;
      if (const parameter* pm = any_cast<const parameter*>(sy.obj)) {
        const std::string_view val = pm->VpiValue();
        if (val.substr(0, 5) == "REAL:") {
          const std::string body(val.substr(5));
          char* end = nullptr;
          v = std::strtod(body.c_str(), &end);
          return end != nullptr && *end == 0 && std::isfinite(v);
        }
      }
      if (sy.init && sy.initScope && any_cast<real_typespec*>(sy.ts))
        return evalReal(sy.init, *sy.initScope, v);
      return false;
    }
    // f(x): a conversion to real, or a function of ieee.math_real.
    if (n->association_list() == nullptr || n->name() == nullptr ||
        n->name()->name() != nullptr || n->name()->name_literal() == nullptr ||
        n->name()->name_literal()->identifier() == nullptr)
      return false;
    const std::vector<VP::Association_elementContext*> args =
        n->association_list()->association_element();
    if (args.size() != 1 || args[0]->formal_part() != nullptr) return false;
    const std::string id = idOf(n->name()->name_literal()->identifier());
    VP::Actual_partContext* ap = args[0]->actual_part();
    if (ap && ap->name() == nullptr && ap->actual_designator())
      return evalRealCall(id, ap->actual_designator()->expression(), sc, v);
    double x;
    return evalRealActual(ap, sc, x) && applyReal(id, x, sc, v);
  }

  // An actual of type real.  The grammar reads f(g(x)) as f of the actual
  // `g(x)`, a conversion g of the designator x.
  bool evalRealActual(VP::Actual_partContext* ap, VScope& sc, double& v) {
    VP::Actual_designatorContext* ad = ap ? ap->actual_designator() : nullptr;
    if (ad == nullptr || ad->expression() == nullptr) return false;
    if (ap->name() == nullptr) return evalReal(ad->expression(), sc, v);
    VP::NameContext* f = ap->name();
    if (f->name() != nullptr || f->name_literal() == nullptr ||
        f->name_literal()->identifier() == nullptr)
      return false;
    return evalRealCall(idOf(f->name_literal()->identifier()), ad->expression(),
                        sc, v);
  }

  // id(arg): real(<integer or real>), or a function of ieee.math_real.
  bool evalRealCall(const std::string& id, VP::ExpressionContext* arg,
                    VScope& sc, double& v) {
    if (arg == nullptr) return false;
    if (id == "real" && sc.find(id) == nullptr) {
      int64_t iv;
      if (evalExpr(arg, sc, iv)) {
        v = static_cast<double>(iv);
        return true;
      }
    }
    double x;
    return evalReal(arg, sc, x) && applyReal(id, x, sc, v);
  }

  bool applyReal(const std::string& id, double x, VScope& sc, double& v) {
    if (id == "real" && sc.find(id) == nullptr) {
      v = x;
      return true;
    }
    if (!isMathReal(id, sc)) return false;
    if (id == "ceil")
      v = std::ceil(x);
    else if (id == "floor")
      v = std::floor(x);
    else if (id == "round")
      v = std::round(x);
    else if (id == "trunc")
      v = std::trunc(x);
    else if (id == "sqrt" && x >= 0)
      v = std::sqrt(x);
    else if (id == "log2" && x > 0)
      v = std::log2(x);
    else if (id == "log10" && x > 0)
      v = std::log10(x);
    else if (id == "log" && x > 0)
      v = std::log(x);
    else if (id == "exp")
      v = std::exp(x);
    else
      return false;
    return std::isfinite(v);
  }

  // ------------------------------------------------ composite constants
  // An element of a constant of a composite type is static when the
  // constant's value is an aggregate that gives it one (LRM 9.4.2):
  // `constant EN : en_list_t := (0 => A_EN, 1 => B_EN)` makes `EN(i)` the
  // condition of a generate.  The aggregate is read as written, in the
  // region of the constant.
  std::vector<const VScope*> m_actualScopes;
  int m_elementDepth = 0;

  bool initAlive(const Sym& sy, const VScope& sc) const {
    if (sy.initScope == nullptr) return false;
    return std::find(m_actualScopes.begin(), m_actualScopes.end(),
                     sy.initScope) != m_actualScopes.end() ||
           scopeAlive(sy.initScope, sc);
  }

  static typespec* elementType(typespec* ts) {
    if (auto at = any_cast<array_typespec*>(ts))
      if (at->Elem_typespec()) return at->Elem_typespec()->Actual_typespec();
    return nullptr;
  }

  // The value of `chain[i...]` selected from the value `e`, of type `ts`,
  // written in `esc`; the indexes are read in `sc`.
  bool evalElement(VP::ExpressionContext* e, VScope& esc, typespec* ts,
                   const std::vector<VP::NameContext*>& chain, size_t i,
                   VScope& sc, int64_t& v) {
    if (e == nullptr || m_elementDepth >= kMaxEvalDepth) return false;
    if (i == chain.size()) return evalExpr(e, esc, v);
    VP::Simple_expressionContext* se = e->simple_expression();
    VP::AggregateContext* ag =
        (se && se->primary().size() == 1 && !se->DOUBLESTAR())
            ? se->primary(0)->aggregate()
            : nullptr;
    if (ag == nullptr) {
      // Another constant, whose value it is.
      VP::NameContext* n = bareName(e);
      if (n == nullptr || n->name() != nullptr ||
          n->name_literal() == nullptr ||
          n->name_literal()->identifier() == nullptr)
        return false;
      const Sym* other = esc.find(idOf(n->name_literal()->identifier()));
      if (other == nullptr || other->kind != Sym::Object ||
          other->init == nullptr || other->init == e || !initAlive(*other, esc))
        return false;
      m_elementDepth++;
      const bool ok = evalElement(other->init, *other->initScope, other->ts,
                                  chain, i, sc, v);
      m_elementDepth--;
      return ok;
    }
    const std::vector<VP::Element_associationContext*> els =
        ag->element_association();
    // (x) is x in parentheses.
    if (els.size() == 1 && els[0]->choices() == nullptr)
      return evalElement(els[0]->expression(), esc, ts, chain, i, sc, v);
    VP::NameContext* part = chain[i];
    VP::Element_associationContext* found = nullptr;
    typespec* ets = nullptr;
    if (part->association_list()) {
      // c(k): the element at index k of an array.
      const std::vector<VP::Association_elementContext*> idx =
          part->association_list()->association_element();
      int64_t k = 0, l = 0, r = 0;
      if (idx.size() != 1 || idx[0]->formal_part() ||
          !evalActualPart(idx[0]->actual_part(), sc, k))
        return false;
      const bool bounded = rangeBounds(ts, l, r);
      if (bounded && (k < std::min(l, r) || k > std::max(l, r))) return false;
      int64_t pos = 0;
      for (VP::Element_associationContext* el : els) {
        if (el->choices() == nullptr) {
          // Positional: from the left bound, in the direction of the range.
          if (!bounded) return false;
          if (k == (l <= r ? l + pos : l - pos)) found = el;
          pos++;
        } else {
          bool folded = true;
          if (choiceMatches(el->choices(), k, esc, folded)) found = el;
          if (!folded) return false;
        }
        if (found) break;
      }
      ets = elementType(ts);
    } else if (part->suffix() && part->suffix()->name_literal() &&
               part->suffix()->name_literal()->identifier()) {
      // c.f: the element f of a record.
      const std::string field = idOf(part->suffix());
      const struct_typespec* st = any_cast<struct_typespec*>(ts);
      size_t pos = 0;
      for (VP::Element_associationContext* el : els) {
        if (el->choices() == nullptr) {
          if (st == nullptr || st->Members() == nullptr ||
              pos >= st->Members()->size())
            return false;
          if (lower(st->Members()->at(pos)->VpiName()) == field) found = el;
          pos++;
        } else {
          for (VP::ChoiceContext* ch : el->choices()->choice())
            if (ch->KW_OTHERS() || idOf(ch) == field) found = el;
        }
        if (found) break;
      }
      if (st && st->Members())
        for (typespec_member* m : *st->Members())
          if (lower(m->VpiName()) == field && m->Typespec())
            ets = m->Typespec()->Actual_typespec();
    }
    if (found == nullptr) return false;
    m_elementDepth++;
    const bool ok =
        evalElement(found->expression(), esc, ets, chain, i + 1, sc, v);
    m_elementDepth--;
    return ok;
  }

  // ------------------------------------------------- constant functions
  // A call of a pure function with static arguments is a static expression
  // (LRM 9.4.3 makes it globally static): `constant LEVELS : natural :=
  // log2ceil(N)` then decides the generates and the ranges that read LEVELS.
  // The body is interpreted from its text, on the values of struct Val;
  // anything the interpreter does not know -- a statement, a type, a
  // subprogram without a body, an operator the design overloads -- leaves
  // the call unfolded, as it was.  It never guesses: a value it is not sure
  // of is no value.
  struct FuncBody {
    VP::Subprogram_bodyContext* body = nullptr;
    VP::Interface_listContext* formals = nullptr;
    VScope* decl = nullptr;  // the region that declares the function
  };
  std::map<const any*, FuncBody> m_funcBodies;
  // The bounds of the interpreter.  A step is a statement, a loop
  // iteration or an array element made or copied: an outermost evaluation
  // has kMaxEvalSteps of them, and fails past that.  Calls nest
  // kMaxEvalDepth deep, expressions kMaxValDepth, and no array has more
  // than kMaxValElems elements.
  int m_evalDepth = 0;
  int64_t m_evalSteps = 0;
  bool m_evalExhausted = false;
  int m_valDepth = 0;
  // Advanced whenever a body or a deferred value becomes known: a constant
  // that could not be computed before may be now.
  int64_t m_valEpoch = 0;
  // The one call a constant declaration makes while its declarative part
  // is elaborated (elabDeclaration): the shared variables of that part
  // (Sym::elab) have a value then, and only then, and its impure function
  // alone may change them.  The values so computed, by initializer.
  bool m_elabCall = false;
  bool m_elabInImpure = false;
  std::map<const VP::ExpressionContext*, int64_t> m_elabFolded;
  static constexpr int kMaxEvalDepth = 64;
  static constexpr int64_t kMaxEvalSteps = 200000;
  static constexpr int kMaxValDepth = 400;
  static constexpr uint64_t kMaxValElems = uint64_t{1} << 16;

  // The stack an evaluation may take: 4 MB, or half the thread's stack
  // when that is smaller.  The depth bounds above count levels, but a
  // level's frames are many times larger in an unoptimised build: a
  // recursion a release build gives up on within 2 MB overflowed the 8 MB
  // stack of a debug one (#4495).  A fixed budget gives the same results on
  // every platform of a release build.
  static size_t evalStackBudget() {
    size_t budget = size_t{4} << 20;
#if !defined(_WIN32)
    struct rlimit rl {};
    if (getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY)
      budget = std::min(budget, static_cast<size_t>(rl.rlim_cur) / 2);
#endif
    return budget;
  }
  const size_t m_stackBudget = evalStackBudget();
  // Where the outermost evaluation started; 0 outside of one.
  uintptr_t m_stackBase = 0;
  static uintptr_t stackHere() {
    char probe = 0;
    return reinterpret_cast<uintptr_t>(&probe);
  }
  // The evaluation has taken its stack: it gives up, as when its steps
  // run out.
  bool stackSpent() {
    if (m_stackBase == 0) return false;
    const uintptr_t here = stackHere();
    const uintptr_t used =
        m_stackBase > here ? m_stackBase - here : here - m_stackBase;
    if (used <= m_stackBudget) return false;
    m_evalExhausted = true;
    return true;
  }

  bool valStep(int64_t n = 1) {
    m_evalSteps += n;
    if (m_evalSteps <= kMaxEvalSteps) return true;
    m_evalExhausted = true;
    return false;
  }

  // One level of evaluation; the outermost one starts the step count.
  struct ValEnter {
    Impl& impl;
    explicit ValEnter(Impl& i) : impl(i) {
      if (impl.m_valDepth++ == 0 && impl.m_evalDepth == 0) {
        impl.m_evalSteps = 0;
        impl.m_evalExhausted = false;
        impl.m_stackBase = stackHere();
      }
    }
    ~ValEnter() {
      if (--impl.m_valDepth == 0 && impl.m_evalDepth == 0) impl.m_stackBase = 0;
    }
    ValEnter(const ValEnter&) = delete;
    ValEnter& operator=(const ValEnter&) = delete;
  };

  // Whether `v` is a value of the predefined integer type `mark` names.
  static bool evalTypeHolds(const std::string& mark, int64_t v) {
    if (mark == "integer") return v >= INT32_MIN && v <= INT32_MAX;
    if (mark == "natural") return v >= 0 && v <= INT32_MAX;
    if (mark == "positive") return v >= 1 && v <= INT32_MAX;
    if (mark == "boolean") return v == 0 || v == 1;
    return false;
  }

  // Whether the region `decl` is alive: one `sc` is nested in or uses, or a
  // package's own.
  bool scopeAlive(const VScope* decl, const VScope& sc) const {
    for (const VScope* p = &sc; p; p = p->parent) {
      if (p == decl) return true;
      for (const PackageInfo* u : p->used)
        if (&u->scope == decl) return true;
    }
    for (const auto& [key, pk] : m_packages)
      if (&pk.scope == decl) return true;
    for (const PackageInfo& pk : m_localPackages)
      if (&pk.scope == decl) return true;
    return false;
  }

  // Whether `sc` is the region of a package, a library unit or not.
  bool isPackageScope(const VScope* sc) const {
    for (const auto& [key, pk] : m_packages)
      if (&pk.scope == sc) return true;
    for (const PackageInfo& pk : m_localPackages)
      if (&pk.scope == sc) return true;
    return false;
  }

  // The regions of the design entities being built (a relative external
  // name starts at the innermost one around it, LRM 8.7), each for as long
  // as it is built.
  std::set<const VScope*> m_unitScopes;
  struct UnitScope {
    UnitScope(Impl& i, const VScope& s) : m_scopes(i.m_unitScopes), m_sc(&s) {
      m_scopes.insert(m_sc);
    }
    ~UnitScope() { m_scopes.erase(m_sc); }
    UnitScope(const UnitScope&) = delete;
    UnitScope& operator=(const UnitScope&) = delete;

   private:
    std::set<const VScope*>& m_scopes;
    const VScope* const m_sc;
  };

  bool evalActualPart(VP::Actual_partContext* ap, VScope& sc, int64_t& v) {
    if (ap == nullptr || ap->name() != nullptr) return false;
    VP::Actual_designatorContext* ad = ap->actual_designator();
    if (ad == nullptr || ad->KW_OPEN() || ad->KW_INERTIAL()) return false;
    if (ad->expression()) return evalExpr(ad->expression(), sc, v);
    if (VP::Subtype_indicationContext* si = ad->subtype_indication())
      if (si->constraint() == nullptr && si->resolution_indication() == nullptr)
        return evalName(si->type_mark()->name(), sc, v);
    return false;
  }

  // f(args) of a discrete type.
  bool evalCall(const std::string& name, const std::vector<Sym>* syms,
                bool simpleName, VP::Association_listContext* al, VScope& sc,
                int64_t& v) {
    Val out;
    if (!valCall(name, syms, simpleName, al->association_element(), nullptr, sc,
                 out) ||
        out.kind != Val::Int)
      return false;
    v = out.i;
    return true;
  }

  // A static expression of a discrete type: the scalar folding first, then
  // the evaluation on values, which also knows vectors, strings, records
  // and the functions that compute on them.
  bool evalStatic(VP::ExpressionContext* e, VScope& sc, int64_t& v) {
    if (e == nullptr) return false;
    m_evalExhausted = false;
    if (evalExpr(e, sc, v)) return true;
    if (m_evalExhausted) return false;  // a call that does not end
    Val x;
    if (!valExpr(e, sc, nullptr, x) || x.kind != Val::Int) return false;
    v = x.i;
    return true;
  }

  // A static condition: an expression of type BOOLEAN, which resolves an
  // operator called by its name by its result.
  bool evalCondition(VP::ExpressionContext* e, VScope& sc, int64_t& v) {
    if (e == nullptr) return false;
    m_evalExhausted = false;
    if (evalExpr(e, sc, v)) return true;
    if (m_evalExhausted) return false;  // a call that does not end
    const Val like = vBool(false);
    Val x;
    if (!valExpr(e, sc, &like, x) || x.kind != Val::Int) return false;
    v = x.i;
    return true;
  }

  bool evalStaticSimple(VP::Simple_expressionContext* e, VScope& sc,
                        int64_t& v) {
    if (e == nullptr) return false;
    m_evalExhausted = false;
    if (evalSimple(e, sc, v)) return true;
    if (m_evalExhausted) return false;
    Val x;
    if (!valSimple(e, sc, nullptr, x) || x.kind != Val::Int) return false;
    v = x.i;
    return true;
  }

  // A static expression of type string, computed.
  bool evalStaticString(VP::ExpressionContext* e, VScope& sc, std::string& v) {
    if (e == nullptr) return false;
    if (evalString(e, sc, v)) return true;
    Val x;
    if (!valExpr(e, sc, nullptr, x) || !valIsString(x)) return false;
    v.clear();
    for (const Val& c : x.elems) v.push_back(static_cast<char>(c.i));
    return true;
  }

  // ------------------------------------------------------------- values
  static Val vInt(int64_t i) {
    Val v;
    v.i = i;
    return v;
  }
  static Val vReal(double d) {
    Val v;
    v.kind = Val::Real;
    v.r = d;
    return v;
  }
  static Val vChar(int64_t c, Val::Cls cls, const enum_typespec* et = nullptr) {
    Val v;
    v.kind = Val::Char;
    v.i = c;
    v.cls = cls;
    v.et = et;
    return v;
  }
  // A string value: 1 to n where it meets the type.
  static Val vString(std::string_view text) {
    Val v;
    v.kind = Val::Array;
    v.norm = true;
    v.elem = std::make_shared<Val>(vChar(0, Val::Character));
    for (const char c : text)
      v.elems.push_back(vChar(static_cast<unsigned char>(c), Val::Character));
    return v;
  }
  static bool valIsString(const Val& v) {
    return v.kind == Val::Array &&
           std::all_of(v.elems.begin(), v.elems.end(), [](const Val& c) {
             return c.kind == Val::Char &&
                    (c.cls == Val::Character || c.cls == Val::Unknown);
           });
  }

  struct VRange {
    int64_t l = 0;
    int64_t r = -1;
    bool down = false;
    int64_t length() const {
      const int64_t n = down ? l - r + 1 : r - l + 1;
      return n < 0 ? 0 : n;
    }
  };

  // A value of a range record type (VHDL-2019): (left, right, direction).
  Val vRangeRecord(const VRange& d) {
    Val v;
    v.kind = Val::Record;
    v.names = {"left", "right", "direction"};
    Val dir = vInt(d.down ? 1 : 0);
    dir.et = any_cast<const enum_typespec*>(builtinType("range_direction"));
    v.elems = {vInt(d.l), vInt(d.r), dir};
    return v;
  }
  // The range a value of a range record type stands for.
  bool valRecordRange(const Val& v, VRange& d) {
    if (v.kind != Val::Record || v.elems.size() != 3) return false;
    const enum_typespec* dirType =
        any_cast<const enum_typespec*>(builtinType("range_direction"));
    int found = 0;
    for (size_t k = 0; k < 3; k++) {
      const Val& e = v.elems[k];
      if (e.kind != Val::Int) return false;
      if (v.names[k] == "left") {
        d.l = e.i;
        found |= 1;
      } else if (v.names[k] == "right") {
        d.r = e.i;
        found |= 2;
      } else if (v.names[k] == "direction" && e.et == dirType) {
        d.down = e.i != 0;
        found |= 4;
      }
    }
    return found == 7;
  }

  // The number of scalars a value holds.
  static uint64_t valSize(const Val& v) {
    if (v.kind != Val::Array && v.kind != Val::Record) return 1;
    uint64_t n = 1;
    for (const Val& e : v.elems) n += valSize(e);
    return n;
  }

  // Whether every array of `v` has its bounds: the value of an object.
  static bool valComplete(const Val& v) {
    if (v.kind == Val::Array && !v.bounded) return false;
    if (v.kind == Val::Array || v.kind == Val::Record)
      for (const Val& e : v.elems)
        if (!valComplete(e)) return false;
    return true;
  }

  // Gives the array prototype `a` the index range `left` to / downto, of
  // `n` elements, each the default of its type.
  bool valFill(Val& a, int64_t left, bool down, int64_t n) {
    if (a.kind != Val::Array || a.elem == nullptr || n < 0) return false;
    if (static_cast<uint64_t>(n) > kMaxValElems ||
        static_cast<uint64_t>(n) * valSize(*a.elem) > kMaxValElems ||
        !valStep(n))
      return false;
    a.elems.assign(static_cast<size_t>(n), *a.elem);
    a.left = left;
    a.down = down;
    a.bounded = true;
    a.norm = false;
    return true;
  }

  // The position of the character `c` in its type.
  static bool charPos(int64_t c, Val::Cls cls, const enum_typespec* et,
                      int64_t& pos) {
    switch (cls) {
      case Val::Bit:
        pos = c - '0';
        return c == '0' || c == '1';
      case Val::Logic: {
        static constexpr std::string_view kLits = "UX01ZWLH-";
        const size_t at = kLits.find(static_cast<char>(c));
        pos = static_cast<int64_t>(at);
        return c > 0 && at != std::string_view::npos;
      }
      case Val::Character:
        pos = c;
        return c >= 0 && c <= 255;
      case Val::Enum: {
        if (et == nullptr || et->Enum_consts() == nullptr) return false;
        const std::string lit = {'\'', static_cast<char>(c), '\''};
        pos = 0;
        for (const enum_const* ec : *et->Enum_consts()) {
          if (ec->VpiName() == lit) return true;
          pos++;
        }
        return false;
      }
      default:
        return false;
    }
  }

  // The value at position `pos` of the type `p` is the prototype of.
  static bool valAtPos(const Val& p, int64_t pos, Val& out) {
    if (p.kind == Val::Int) {
      if (pos < p.lo || pos > p.hi) return false;
      out = vInt(pos);
      out.et = p.et;
      return true;
    }
    if (p.kind != Val::Char || pos < 0) return false;
    switch (p.cls) {
      case Val::Bit:
        if (pos > 1) return false;
        out = vChar('0' + pos, Val::Bit);
        return true;
      case Val::Logic:
        if (pos > 8) return false;
        out = vChar("UX01ZWLH-"[pos], Val::Logic);
        return true;
      case Val::Character:
        if (pos > 255) return false;
        out = vChar(pos, Val::Character);
        return true;
      case Val::Enum: {
        if (p.et == nullptr || p.et->Enum_consts() == nullptr ||
            pos >= static_cast<int64_t>(p.et->Enum_consts()->size()))
          return false;
        const std::string_view lit =
            p.et->Enum_consts()->at(static_cast<size_t>(pos))->VpiName();
        if (lit.size() == 3 && lit[0] == '\'') {
          out = vChar(static_cast<unsigned char>(lit[1]), Val::Enum, p.et);
        } else {
          out = vInt(pos);
          out.et = p.et;
        }
        return true;
      }
      default:
        return false;
    }
  }

  // The position of a value of a discrete type.
  static bool valPos(const Val& x, const Val* type, int64_t& pos) {
    if (x.kind == Val::Int) {
      pos = x.i;
      return true;
    }
    if (x.kind != Val::Char) return false;
    if (x.cls != Val::Unknown) return charPos(x.i, x.cls, x.et, pos);
    return type && type->kind == Val::Char &&
           charPos(x.i, type->cls, type->et, pos);
  }

  // The element at index `k` of an array value.
  static const Val* valIndex(const Val& a, int64_t k) {
    if (a.kind != Val::Array || !a.bounded) return nullptr;
    const int64_t pos = a.down ? a.left - k : k - a.left;
    if (pos < 0 || pos >= static_cast<int64_t>(a.elems.size())) return nullptr;
    return &a.elems[static_cast<size_t>(pos)];
  }

  // The slice `d` of the array `*cur`, made in `hold`.
  bool valSlice(const Val*& cur, Val& hold, const VRange& d) {
    const Val& a = *cur;
    if (a.kind != Val::Array || !a.bounded) return false;
    const int64_t n = d.length();
    Val t;
    t.kind = Val::Array;
    t.num = a.num;
    t.elem = a.elem;
    t.left = d.l;
    t.down = d.down;
    t.bounded = true;
    if (n > 0) {
      // A slice runs in the direction of the array.
      if (a.elems.size() > 1 && d.down != a.down) return false;
      const Val* first = valIndex(a, d.l);
      const Val* last = valIndex(a, d.r);
      if (first == nullptr || last == nullptr || last < first || !valStep(n))
        return false;
      t.elems.assign(first, last + 1);
    }
    hold = std::move(t);
    cur = &hold;
    return true;
  }

  // Gives `dst` -- a variable, or the prototype of a subtype -- the value
  // `src`, which has to be one of its subtype: the range of an integer,
  // the literals of an enumeration, the length of an array.  An array
  // subtype without bounds takes those of the value.
  bool valAssign(Val& dst, const Val& src) {
    switch (dst.kind) {
      case Val::Int: {
        int64_t v = src.i;
        if (src.kind == Val::Char && dst.et != nullptr) {
          if (!charPos(src.i, Val::Enum, dst.et, v)) return false;
        } else if (src.kind != Val::Int) {
          return false;
        }
        if (v < dst.lo || v > dst.hi) return false;
        dst.i = v;
        return true;
      }
      case Val::Real:
        if (src.kind != Val::Real) return false;
        dst.r = src.r;
        return true;
      case Val::Char: {
        if (src.kind != Val::Char) return false;
        if (src.cls != Val::Unknown && dst.cls != Val::Unknown &&
            (src.cls != dst.cls || src.et != dst.et))
          return false;
        if (dst.cls == Val::Unknown) {
          dst.cls = src.cls;
          dst.et = src.et;
        }
        int64_t pos;
        if (dst.cls != Val::Unknown && !charPos(src.i, dst.cls, dst.et, pos))
          return false;
        dst.i = src.i;
        return true;
      }
      case Val::Array: {
        if (src.kind != Val::Array) return false;
        if (dst.num == 3 || src.num == 3) return false;
        const size_t n = src.elems.size();
        if (!dst.bounded) {
          if (dst.elem == nullptr || n > kMaxValElems ||
              n * valSize(*dst.elem) > kMaxValElems ||
              !valStep(static_cast<int64_t>(n)))
            return false;
          dst.elems.assign(n, *dst.elem);
          for (size_t k = 0; k < n; k++)
            if (!valAssign(dst.elems[k], src.elems[k])) return false;
          if (src.bounded) {
            dst.left = src.left;
            dst.down = src.down;
            dst.bounded = true;
          } else if (src.norm && dst.hasIdx) {
            dst.down = false;
            dst.bounded = true;
          } else {
            dst.norm = src.norm;
          }
          return true;
        }
        if (n != dst.elems.size() || !valStep(static_cast<int64_t>(n)))
          return false;
        for (size_t k = 0; k < n; k++)
          if (!valAssign(dst.elems[k], src.elems[k])) return false;
        return true;
      }
      case Val::Record: {
        if (src.kind != Val::Record || src.elems.size() != dst.elems.size())
          return false;
        for (size_t k = 0; k < dst.elems.size(); k++)
          if (!valAssign(dst.elems[k], src.elems[k])) return false;
        return true;
      }
    }
    return false;
  }

  // ----------------------------------------------------- type prototypes
  // The index ranges of a constrained typespec.  `natural`: its index is
  // not negative, so a negative bound is that of a null range, whose
  // direction two folded bounds do not tell.
  static bool tsDims(const typespec* ts, bool natural,
                     std::vector<VRange>& dims) {
    const VectorOfrange* rs = rangesOf(ts);
    if (rs == nullptr) return true;
    for (const range* rg : *rs) {
      VRange d;
      if (!constValue(rg->Left_expr(), d.l) ||
          !constValue(rg->Right_expr(), d.r))
        return false;
      if (natural && (d.l < 0 || d.r < 0)) return false;
      d.down = d.l > d.r;
      dims.push_back(d);
    }
    return true;
  }

  // An array of `ndims` dimensions of `elem`, with the ranges `dims` or
  // none.
  bool arrayProto(const Val& elem, int num, const std::vector<VRange>& dims,
                  size_t ndims, int64_t idxLeft, bool hasIdx, Val& p) {
    if (!dims.empty() && dims.size() != ndims) return false;
    Val cur = elem;
    for (size_t d = ndims; d-- > 0;) {
      Val a;
      a.kind = Val::Array;
      a.elem = std::make_shared<Val>(std::move(cur));
      if (d + 1 == ndims) a.num = num;
      if (!dims.empty()) {
        if (!valFill(a, dims[d].l, dims[d].down, dims[d].length()))
          return false;
      } else {
        a.left = idxLeft;
        a.hasIdx = hasIdx;
      }
      cur = std::move(a);
    }
    p = std::move(cur);
    return true;
  }

  // The prototype of a type: its default value (the leftmost of a scalar
  // type, LRM 6.4.2.4) and its constraints.
  bool protoFromTs(const typespec* ts, Val& p, int depth = 0) {
    if (ts == nullptr || depth > 16) return false;
    p = Val();
    const std::string name = lower(ts->VpiName());
    const std::string fam = tsFamily(ts);
    if (auto lt = any_cast<const logic_typespec*>(ts)) {
      if (isFixedOrFloat(name) || fam == "ufixed" || fam == "sfixed" ||
          fam == "float")
        return false;
      const Val e = vChar('U', Val::Logic);
      if (!lt->VpiVector()) {
        // (An unknown type is recovered as a logic one of its name.)
        if (fam != "std_ulogic") return false;
        p = e;
        return true;
      }
      std::vector<VRange> dims;
      if (!tsDims(ts, true, dims) || dims.size() > 1) return false;
      const int num = fam == "unsigned" ? 1 : (fam == "signed" ? 2 : 0);
      if (num == 0 && fam != "std_ulogic_vector") return false;
      return arrayProto(e, num, dims, 1, 0, true, p);
    }
    if (auto bt = any_cast<const bit_typespec*>(ts)) {
      const bool isBool = fam == "boolean" || fam == "boolean_vector";
      if (!isBool && fam != "bit" && fam != "bit_vector") return false;
      Val e = vChar('0', Val::Bit);
      if (isBool) {
        e = vInt(0);
        e.lo = 0;
        e.hi = 1;
        e.boolean = true;
      }
      if (!bt->VpiVector()) {
        p = e;
        return true;
      }
      std::vector<VRange> dims;
      if (!tsDims(ts, true, dims) || dims.size() > 1) return false;
      return arrayProto(e, 0, dims, 1, 0, true, p);
    }
    if (auto et = any_cast<const enum_typespec*>(ts)) {
      if (et->Enum_consts() == nullptr || et->Enum_consts()->empty())
        return false;
      const std::string_view first = et->Enum_consts()->front()->VpiName();
      if (first.size() == 3 && first[0] == '\'') {
        p = vChar(static_cast<unsigned char>(first[1]), Val::Enum, et);
      } else {
        p = vInt(0);
        p.lo = 0;
        p.hi = static_cast<int64_t>(et->Enum_consts()->size()) - 1;
        p.et = et;
      }
      return true;
    }
    if (any_cast<const byte_typespec*>(ts)) {
      p = vChar(0, Val::Character);
      return true;
    }
    if (any_cast<const string_typespec*>(ts))
      return arrayProto(vChar(0, Val::Character), 0, {}, 1, 1, true, p);
    if (any_cast<const int_typespec*>(ts) ||
        any_cast<const integer_typespec*>(ts)) {
      const VectorOfrange* rs = rangesOf(ts);
      int64_t l, r;
      p = vInt(INT32_MIN);
      p.lo = INT32_MIN;
      p.hi = INT32_MAX;
      if (rs && !rs->empty()) {
        if (!rangeBounds(ts, l, r)) return false;
        p.lo = std::min(l, r);
        p.hi = std::max(l, r);
        p.i = l;
      } else if (name == "natural" || name == "positive") {
        p.lo = p.i = name == "natural" ? 0 : 1;
      } else if (name != "integer" && fam != "integer") {
        return false;
      }
      return true;
    }
    if (any_cast<const real_typespec*>(ts)) {
      p = vReal(-1.7976931348623157e308);
      return true;
    }
    if (auto at = any_cast<const array_typespec*>(ts)) {
      Val e;
      if (at->Elem_typespec() == nullptr ||
          !protoFromTs(at->Elem_typespec()->Actual_typespec(), e, depth + 1))
        return false;
      bool natural = false;
      bool hasIdx = false;
      int64_t idxLeft = 0;
      if (const typespec* idx = indexTypeOf(ts)) {
        const std::string iname = lower(idx->VpiName());
        if (iname == "natural" || iname == "positive") {
          natural = hasIdx = true;
          idxLeft = iname == "natural" ? 0 : 1;
        } else if (iname == "integer" && rangesOf(idx) == nullptr) {
          hasIdx = true;
          idxLeft = INT32_MIN;
        }
      }
      std::vector<VRange> dims;
      if (!tsDims(ts, natural, dims)) return false;
      size_t nd = dims.size();
      if (nd == 0)
        nd = at->Index_typespecs() ? at->Index_typespecs()->size() : 1;
      if (nd == 0) return false;
      const int num = (fam == "unsigned" || fam == "signed") ? 3 : 0;
      return arrayProto(e, num, dims, nd, idxLeft, hasIdx, p);
    }
    if (auto st = any_cast<const struct_typespec*>(ts)) {
      if (st->Members() == nullptr) return false;
      p.kind = Val::Record;
      for (const typespec_member* m : *st->Members()) {
        Val e;
        if (m->Typespec() == nullptr ||
            !protoFromTs(m->Typespec()->Actual_typespec(), e, depth + 1))
          return false;
        p.names.push_back(lower(m->VpiName()));
        p.elems.push_back(std::move(e));
      }
      return true;
    }
    return false;
  }

  // The prototype of the type a declaration `sy` names (null: a predefined
  // type).
  bool protoOfType(const Sym* sy, const typespec* ts, Val& p) {
    if (!protoFromTs(ts, p)) return false;
    if (sy && sy->subRange) {
      // A subtype of an enumeration type: its range.
      int64_t l, r;
      if (p.kind != Val::Int || !constValue(sy->subRange->Left_expr(), l) ||
          !constValue(sy->subRange->Right_expr(), r))
        return false;
      p.lo = std::min(l, r);
      p.hi = std::max(l, r);
      p.i = l;
    }
    return true;
  }

  // Constrains the unconstrained dimensions of `a`, outermost first.
  bool valConstrain(Val& a, const std::vector<VRange>& dims, size_t k) {
    if (k == dims.size()) return true;
    if (a.kind != Val::Array || a.bounded || a.elem == nullptr) return false;
    Val e = *a.elem;
    if (!valConstrain(e, dims, k + 1)) return false;
    a.elem = std::make_shared<Val>(std::move(e));
    return valFill(a, dims[k].l, dims[k].down, dims[k].length());
  }

  // The type a name denotes, and the parts of the name after it.
  bool typeOfName(const std::vector<VP::NameContext*>& chain, VScope& sc,
                  size_t& i, const Sym*& ty, typespec*& ts) {
    if (chain[0]->name_literal() == nullptr ||
        chain[0]->name_literal()->identifier() == nullptr)
      return false;
    std::string id;
    const std::vector<Sym>* syms = nullptr;
    i = resolveBase(chain, sc, id, syms);
    ty = nullptr;
    if (syms)
      for (const Sym& sy : *syms)
        if (sy.kind == Sym::Type) {
          ty = &sy;
          break;
        }
    if (syms && !syms->empty() && ty == nullptr) return false;
    ts = ty ? ty->ts : (i == 1 ? builtinType(id) : nullptr);
    return ts != nullptr;
  }

  // The prototype of the subtype `mark [constraint]` denotes, read in `sc`:
  // T, T(7 downto 0), T(0 to 3, 0 to 1), integer range 0 to 7.
  bool protoOfName(VP::NameContext* mark, VP::ConstraintContext* cons,
                   VScope& sc, Val& p) {
    if (mark == nullptr) return false;
    std::vector<VP::NameContext*> chain;
    nameChain(mark, chain);
    size_t i = 0;
    const Sym* ty = nullptr;
    typespec* ts = nullptr;
    if (!typeOfName(chain, sc, i, ty, ts) || !protoOfType(ty, ts, p))
      return false;
    std::vector<VRange> dims;
    for (; i < chain.size(); i++) {
      if (VP::Name_slice_partContext* sl = chain[i]->name_slice_part()) {
        VRange d;
        if (!valExplicitRange(sl->explicit_range(), sc, d)) return false;
        dims.push_back(d);
      } else if (VP::Association_listContext* al =
                     chain[i]->association_list()) {
        for (VP::Association_elementContext* ae : al->association_element()) {
          VRange d;
          if (ae->formal_part() || !valActualRange(ae->actual_part(), sc, d))
            return false;
          dims.push_back(d);
        }
      } else {
        return false;
      }
    }
    if (cons && cons->range_constraint()) {
      VRange d;
      if (!dims.empty() || p.kind != Val::Int ||
          !valRangeCtx(cons->range_constraint()->range(), sc, d) ||
          d.length() == 0)
        return false;
      if (std::min(d.l, d.r) < p.lo || std::max(d.l, d.r) > p.hi) return false;
      p.lo = std::min(d.l, d.r);
      p.hi = std::max(d.l, d.r);
      p.i = d.l;
      return true;
    }
    if (cons) {
      VP::Element_constraintContext* ec = cons->element_constraint();
      VP::Array_constraintContext* ac = ec ? ec->array_constraint() : nullptr;
      if (ac == nullptr) return false;
      while (ac != nullptr) {
        if (ac->index_constraint() == nullptr) return false;
        for (VP::Discrete_rangeContext* dr :
             ac->index_constraint()->discrete_range()) {
          VRange d;
          if (!valDiscreteRange(dr, sc, d)) return false;
          dims.push_back(d);
        }
        VP::Array_element_constraintContext* aec =
            ac->array_element_constraint();
        if (aec == nullptr) break;
        ac = aec->element_constraint()
                 ? aec->element_constraint()->array_constraint()
                 : nullptr;
        if (ac == nullptr) return false;
      }
    }
    return valConstrain(p, dims, 0);
  }

  bool protoOf(VP::Subtype_indicationContext* si, VScope& sc, Val& p) {
    if (si == nullptr || si->resolution_indication()) return false;
    return protoOfName(si->type_mark()->name(), si->constraint(), sc, p);
  }

  // ------------------------------------------------------------- ranges
  bool valExplicitRange(VP::Explicit_rangeContext* er, VScope& sc, VRange& d) {
    Val a, b;
    if (er == nullptr || !valSimple(er->simple_expression(0), sc, nullptr, a) ||
        !valSimple(er->simple_expression(1), sc, nullptr, b) ||
        a.kind != Val::Int || b.kind != Val::Int)
      return false;
    d.l = a.i;
    d.r = b.i;
    d.down = er->direction()->KW_DOWNTO() != nullptr;
    return true;
  }

  bool valRangeCtx(VP::RangeContext* r, VScope& sc, VRange& d) {
    if (r == nullptr) return false;
    if (r->explicit_range())
      return valExplicitRange(r->explicit_range(), sc, d);
    if (VP::Attribute_nameContext* an = r->attribute_name()) {
      int64_t dim = 1;
      if (r->expression() && !evalExpr(r->expression(), sc, dim)) return false;
      return valRangeAttr(
          an->name(), idOf(an->name_attribute_part()->attribute_designator()),
          dim, sc, d);
    }
    return false;
  }

  // prefix'range(dim), prefix'reverse_range(dim).
  bool valRangeAttr(VP::NameContext* prefix, const std::string& attr,
                    int64_t dim, VScope& sc, VRange& d) {
    if ((attr != "range" && attr != "reverse_range") ||
        !valPrefixRange(prefix, dim, sc, d))
      return false;
    if (attr == "reverse_range") {
      std::swap(d.l, d.r);
      d.down = !d.down;
    }
    return true;
  }

  static bool valDimRange(const Val& v, int64_t dim, VRange& d) {
    const Val* a = &v;
    for (int64_t k = 1;; k++) {
      if (a->kind != Val::Array || !a->bounded) return false;
      if (k == dim) break;
      if (a->elems.empty()) return false;
      a = &a->elems.front();
    }
    d.l = a->left;
    d.r = a->right();
    d.down = a->down;
    return true;
  }

  // The index range `dim` of what `prefix` names: an array value, or an
  // object or a type whose bounds are folded.
  bool valPrefixRange(VP::NameContext* prefix, int64_t dim, VScope& sc,
                      VRange& d) {
    if (prefix == nullptr || dim < 1) return false;
    Val v;
    if (valName(prefix, sc, nullptr, v)) return valDimRange(v, dim, d);
    std::vector<VP::NameContext*> chain;
    nameChain(prefix, chain);
    if (chain[0]->name_literal() == nullptr ||
        chain[0]->name_literal()->identifier() == nullptr)
      return false;
    std::string id;
    const std::vector<Sym>* syms = nullptr;
    if (resolveBase(chain, sc, id, syms) != chain.size() || syms == nullptr ||
        syms->empty())
      return false;
    const Sym& sy = syms->front();
    if ((sy.kind != Sym::Object && sy.kind != Sym::Type) || sy.val)
      return false;
    Val p;
    if (!protoOfType(sy.kind == Sym::Type ? &sy : nullptr, sy.ts, p))
      return false;
    if (p.kind == Val::Array) return valDimRange(p, dim, d);
    return sy.kind == Sym::Type && dim == 1 && valScalarRange(p, d);
  }

  // The range of a scalar subtype, from its prototype (whose value is the
  // left bound).
  static bool valScalarRange(const Val& p, VRange& d) {
    if (p.kind != Val::Int || p.lo == INT64_MIN || p.hi == INT64_MAX)
      return false;
    d.l = p.i;
    d.down = p.i != p.lo;
    d.r = d.down ? p.lo : p.hi;
    return true;
  }

  // A name that stands for a range: x'range, x'range(2), or a scalar type.
  bool valNameRange(VP::NameContext* n, VScope& sc, VRange& d) {
    VP::NameContext* prefix = nullptr;
    std::string attr;
    int64_t dim = 1;
    if (attributeOf(n, sc, prefix, attr, dim))
      return valRangeAttr(prefix, attr, dim, sc, d);
    if (isRangeRecordObject(n, sc)) {
      Val v;
      return valName(n, sc, nullptr, v) && valRecordRange(v, d);
    }
    Val p;
    return protoOfName(n, nullptr, sc, p) && valScalarRange(p, d);
  }

  // A name of an object of a range record type (VHDL-2019), which stands
  // for the range it holds where a range is expected (`bit_vector(r)`).
  bool isRangeRecordObject(VP::NameContext* n, VScope& sc) {
    std::vector<VP::NameContext*> chain;
    nameChain(n, chain);
    if (chain[0]->name_literal() == nullptr ||
        chain[0]->name_literal()->identifier() == nullptr)
      return false;
    std::string id;
    const std::vector<Sym>* syms = nullptr;
    if (resolveBase(chain, sc, id, syms) != chain.size() || syms == nullptr ||
        syms->empty() || syms->front().kind != Sym::Object)
      return false;
    const typespec* ts =
        chain.size() == 1 ? syms->front().ts : selectedType(n, sc);
    return std::any_of(m_rangeRecords.begin(), m_rangeRecords.end(),
                       [ts](const auto& sr) { return sr.second == ts; });
  }

  bool valSubtypeRange(VP::Subtype_indicationContext* si, VScope& sc,
                       VRange& d) {
    if (si == nullptr || si->resolution_indication()) return false;
    VP::NameContext* n = si->type_mark()->name();
    if (VP::ConstraintContext* k = si->constraint()) {
      // integer range 0 to 3
      Val p;
      return k->range_constraint() && protoOfName(n, nullptr, sc, p) &&
             p.kind == Val::Int &&
             valRangeCtx(k->range_constraint()->range(), sc, d);
    }
    return valNameRange(n, sc, d);
  }

  bool valDiscreteRange(VP::Discrete_rangeContext* dr, VScope& sc, VRange& d) {
    if (dr == nullptr) return false;
    if (dr->range()) return valRangeCtx(dr->range(), sc, d);
    return valSubtypeRange(dr->subtype_indication(), sc, d);
  }

  // An actual that is a range: v(x'range), t(sub_t).
  bool valActualRange(VP::Actual_partContext* ap, VScope& sc, VRange& d) {
    if (ap == nullptr || ap->name() != nullptr) return false;
    VP::Actual_designatorContext* ad = ap->actual_designator();
    if (ad == nullptr || ad->KW_OPEN() || ad->KW_INERTIAL()) return false;
    if (ad->subtype_indication())
      return valSubtypeRange(ad->subtype_indication(), sc, d);
    VP::NameContext* n =
        ad->expression() ? bareName(ad->expression()) : nullptr;
    return n != nullptr && valNameRange(n, sc, d);
  }

  // -------------------------------------------------------- expressions
  // The value of `e` read in `sc`.  `like`: a value of the type the
  // context expects, which gives an aggregate its shape and a literal its
  // type.
  bool valExpr(VP::ExpressionContext* e, VScope& sc, const Val* like,
               Val& out) {
    if (e == nullptr || m_valDepth > kMaxValDepth || stackSpent() ||
        e->COND_OP())
      return false;
    ValEnter enter(*this);
    if (e->expression().size() == 2) {
      std::string op;
      if (e->relational_operator())
        op = lower(e->relational_operator()->getText());
      else if (e->logical_operator())
        op = lower(e->logical_operator()->getText());
      else if (e->shift_operator())
        op = lower(e->shift_operator()->getText());
      else
        return false;
      const bool logical = e->logical_operator() != nullptr;
      Val a, b;
      if (!valExpr(e->expression(0), sc, logical ? like : nullptr, a))
        return false;
      if (logical && a.kind == Val::Int && a.et == nullptr) {
        // The logical operators of boolean are short-circuit ones.
        if ((op == "and" || op == "nand") && a.i == 0) {
          out = vBool(op == "nand");
          return true;
        }
        if ((op == "or" || op == "nor") && a.i != 0) {
          out = vBool(op == "or");
          return true;
        }
      }
      const Val* hint = (a.kind == Val::Int && !logical) ? nullptr : &a;
      if (e->shift_operator()) hint = nullptr;
      if (!valExpr(e->expression(1), sc, hint, b)) return false;
      return valBinary(op, a, b, sc, out);
    }
    return valSimple(e->simple_expression(), sc, like, out);
  }

  static Val vBool(bool b) {
    Val v = vInt(b ? 1 : 0);
    v.lo = 0;
    v.hi = 1;
    v.boolean = true;
    return v;
  }

  bool valSimple(VP::Simple_expressionContext* e, VScope& sc, const Val* like,
                 Val& out) {
    if (e == nullptr || m_valDepth > kMaxValDepth || stackSpent()) return false;
    ValEnter enter(*this);
    if (!e->primary().empty()) {
      if (e->primary().size() == 1)
        return valPrimary(e->primary(0), sc, like, out);
      Val a, b;
      return valPrimary(e->primary(0), sc, nullptr, a) &&
             valPrimary(e->primary(1), sc, nullptr, b) &&
             valBinary("**", a, b, sc, out);
    }
    if (e->simple_expression().size() == 2) {
      std::string op;
      if (e->multiplying_operator())
        op = lower(e->multiplying_operator()->getText());
      else if (e->adding_operator())
        op = lower(e->adding_operator()->getText());
      else
        return false;
      Val a, b;
      return valSimple(e->simple_expression(0), sc, nullptr, a) &&
             valSimple(e->simple_expression(1), sc, nullptr, b) &&
             valBinary(op, a, b, sc, out);
    }
    if (e->simple_expression().size() == 1) {
      std::string op;
      if (e->sign())
        op = e->sign()->getText();
      else if (e->KW_ABS())
        op = "abs";
      else if (e->KW_NOT())
        op = "not";
      else
        return false;  // a reduction operator
      Val a;
      return valSimple(e->simple_expression(0), sc,
                       op == "not" ? like : nullptr, a) &&
             valUnary(op, a, sc, out);
    }
    return false;
  }

  bool valPrimary(VP::PrimaryContext* p, VScope& sc, const Val* like,
                  Val& out) {
    if (VP::Numeric_literalContext* n = p->numeric_literal()) {
      if (n->DECIMAL_LITERAL()) {
        if (n->name()) return false;  // a physical literal
        int64_t v = 0;
        bool isReal = false;
        std::string text = n->DECIMAL_LITERAL()->getText();
        if (parseDecimal(text, v, isReal)) {
          out = vInt(v);
          return true;
        }
        if (!isReal) return false;
        text.erase(std::remove(text.begin(), text.end(), '_'), text.end());
        char* end = nullptr;
        const double d = std::strtod(text.c_str(), &end);
        if (end == nullptr || *end != 0 || !std::isfinite(d)) return false;
        out = vReal(d);
        return true;
      }
      if (n->BASED_LITERAL()) {
        int64_t v = 0;
        bool isReal = false;
        if (n->name() || !parseBased(n->BASED_LITERAL()->getText(), v, isReal))
          return false;
        out = vInt(v);
        return true;
      }
      return n->name() && valName(n->name(), sc, like, out);
    }
    if (p->BIT_STRING_LITERAL())
      return valBitString(p->BIT_STRING_LITERAL()->getText(), out);
    if (VP::AggregateContext* a = p->aggregate()) {
      if (a->element_association().size() == 1 &&
          !a->element_association(0)->choices())
        return valExpr(a->element_association(0)->expression(), sc, like, out);
      return valAggregate(a, sc, like, out);
    }
    if (VP::Qualified_expressionContext* q = p->qualified_expression()) {
      // T'(x): x, of the subtype T.
      Val proto, v;
      VP::AggregateContext* a = q->aggregate();
      if (a == nullptr ||
          !protoOfName(q->type_mark()->name(), nullptr, sc, proto))
        return false;
      const bool paren = a->element_association().size() == 1 &&
                         !a->element_association(0)->choices();
      if (!(paren ? valExpr(a->element_association(0)->expression(), sc, &proto,
                            v)
                  : valAggregate(a, sc, &proto, v)) ||
          !valAssign(proto, v))
        return false;
      out = std::move(proto);
      return true;
    }
    return false;
  }

  // B"0101", X"1F", O"17": one character an element.
  static bool valBitString(std::string text, Val& out) {
    text = lower(text);
    const size_t q = text.find('"');
    if (q != 1 || text.size() < 3 || text.back() != '"') return false;
    const int bits =
        text[0] == 'b' ? 1 : (text[0] == 'o' ? 3 : (text[0] == 'x' ? 4 : 0));
    if (bits == 0) return false;
    out = Val();
    out.kind = Val::Array;
    out.norm = true;
    out.elem = std::make_shared<Val>(vChar('0', Val::Unknown));
    for (size_t k = 2; k + 1 < text.size(); k++) {
      const char c = text[k];
      if (c == '_') continue;
      int v = 0;
      if (c >= '0' && c <= '9')
        v = c - '0';
      else if (c >= 'a' && c <= 'f')
        v = c - 'a' + 10;
      else
        return false;
      if (v >= (1 << bits)) return false;
      for (int b = bits; b-- > 0;)
        out.elems.push_back(vChar(((v >> b) & 1) ? '1' : '0', Val::Unknown));
    }
    return true;
  }

  // The value a choice names: an expression, or a name the grammar reads
  // as a discrete range.
  bool valChoice(VP::ChoiceContext* ch, VScope& sc, const Val* like, Val& v,
                 bool& isValue) {
    isValue = true;
    if (ch->simple_expression())
      return valSimple(ch->simple_expression(), sc, like, v);
    if (VP::NameContext* n = choiceName(ch, sc)) return valName(n, sc, like, v);
    if (ch->discrete_range() && ch->discrete_range()->subtype_indication() &&
        ch->discrete_range()->subtype_indication()->constraint() == nullptr) {
      // A character or string literal, read as a type mark.
      VP::NameContext* n =
          ch->discrete_range()->subtype_indication()->type_mark()->name();
      if (n->name() == nullptr && n->name_literal() &&
          n->name_literal()->identifier() == nullptr)
        return valName(n, sc, like, v);
    }
    isValue = false;
    return true;
  }

  bool valAggregate(VP::AggregateContext* ag, VScope& sc, const Val* like,
                    Val& out) {
    const std::vector<VP::Element_associationContext*> els =
        ag->element_association();
    if (like && like->kind == Val::Record) {
      Val r = *like;
      const size_t n = r.elems.size();
      std::vector<bool> set(n, false);
      size_t pos = 0;
      for (VP::Element_associationContext* el : els) {
        std::vector<size_t> targets;
        if (el->choices() == nullptr) {
          if (pos >= n) return false;
          targets.push_back(pos++);
        } else {
          for (VP::ChoiceContext* ch : el->choices()->choice()) {
            if (ch->KW_OTHERS()) {
              for (size_t k = 0; k < n; k++)
                if (!set[k]) targets.push_back(k);
              continue;
            }
            const std::string field = idOf(ch);
            const auto it = std::find(r.names.begin(), r.names.end(), field);
            if (it == r.names.end()) return false;
            targets.push_back(static_cast<size_t>(it - r.names.begin()));
          }
        }
        for (const size_t k : targets) {
          Val v;
          if (set[k] || !valExpr(el->expression(), sc, &r.elems[k], v) ||
              !valAssign(r.elems[k], v))
            return false;
          set[k] = true;
        }
      }
      if (std::find(set.begin(), set.end(), false) != set.end()) return false;
      out = std::move(r);
      return true;
    }
    if (like && like->kind != Val::Array) return false;
    const Val* ep = nullptr;
    if (like) ep = like->elem ? like->elem.get() : nullptr;
    if (like && like->bounded) {
      // The index range is the context's: every element gets one value.
      Val r = *like;
      const size_t n = r.elems.size();
      std::vector<bool> set(n, false);
      size_t pos = 0;
      for (VP::Element_associationContext* el : els) {
        std::vector<size_t> targets;
        if (el->choices() == nullptr) {
          if (pos >= n) return false;
          targets.push_back(pos++);
        } else {
          for (VP::ChoiceContext* ch : el->choices()->choice()) {
            if (ch->KW_OTHERS()) {
              for (size_t k = 0; k < n; k++)
                if (!set[k]) targets.push_back(k);
              continue;
            }
            Val c;
            bool isValue = false;
            if (!valChoice(ch, sc, nullptr, c, isValue)) return false;
            VRange d;
            if (isValue) {
              if (c.kind != Val::Int) return false;
              d.l = d.r = c.i;
            } else if (!valDiscreteRange(ch->discrete_range(), sc, d)) {
              return false;
            }
            for (int64_t x = std::min(d.l, d.r);
                 d.length() > 0 && x <= std::max(d.l, d.r); x++) {
              const Val* at = valIndex(r, x);
              if (at == nullptr) return false;
              targets.push_back(static_cast<size_t>(at - r.elems.data()));
            }
          }
        }
        if (targets.empty()) continue;
        Val v;
        if (!valExpr(el->expression(), sc, &r.elems[targets.front()], v))
          return false;
        for (const size_t k : targets) {
          if (set[k] || !valAssign(r.elems[k], v)) return false;
          set[k] = true;
        }
      }
      if (std::find(set.begin(), set.end(), false) != set.end()) return false;
      out = std::move(r);
      return true;
    }
    // No index range from the context: the elements in order, from the
    // left bound of the index subtype.
    Val r;
    r.kind = Val::Array;
    r.norm = true;
    if (like) {
      r.num = like->num;
      r.elem = like->elem;
    }
    for (VP::Element_associationContext* el : els) {
      if (el->choices() != nullptr) return false;
      Val v;
      if (!valExpr(el->expression(), sc, ep, v)) return false;
      if (ep) {
        Val e = *ep;
        if (!valAssign(e, v)) return false;
        v = std::move(e);
      }
      r.elems.push_back(std::move(v));
      if (r.elems.size() > kMaxValElems || !valStep()) return false;
    }
    if (r.elem == nullptr && !r.elems.empty())
      r.elem = std::make_shared<Val>(r.elems.front());
    out = std::move(r);
    return true;
  }

  // An actual: an expression, or `g(x)`, which the grammar reads as the
  // conversion g of the designator x.
  bool valActual(VP::Actual_partContext* ap, VScope& sc, const Val* like,
                 Val& out) {
    if (ap == nullptr) return false;
    VP::Actual_designatorContext* ad = ap->actual_designator();
    if (ad == nullptr || ad->KW_OPEN() || ad->KW_INERTIAL()) return false;
    const Val* hint = ap->name() ? nullptr : like;
    Val inner;
    if (ad->expression()) {
      if (!valExpr(ad->expression(), sc, hint, inner)) return false;
    } else if (VP::Subtype_indicationContext* si = ad->subtype_indication()) {
      if (si->constraint() || si->resolution_indication() ||
          !valName(si->type_mark()->name(), sc, hint, inner))
        return false;
    } else {
      return false;
    }
    if (ap->name() == nullptr) {
      out = std::move(inner);
      return true;
    }
    return valApply(ap->name(), sc, like, &inner, out);
  }

  // The actuals of a one-dimensional selection or call, positional.
  bool valPositional(VP::Association_listContext* al, VScope& sc,
                     std::vector<Val>& vals) {
    for (VP::Association_elementContext* ae : al->association_element()) {
      Val v;
      if (ae->formal_part() || !valActual(ae->actual_part(), sc, nullptr, v))
        return false;
      vals.push_back(std::move(v));
    }
    return true;
  }

  bool valName(VP::NameContext* n, VScope& sc, const Val* like, Val& out) {
    return valApply(n, sc, like, nullptr, out);
  }

  // The value of the name `n`; with `extra`, of `n(extra)`.
  bool valApply(VP::NameContext* n, VScope& sc, const Val* like,
                const Val* extra, Val& out) {
    if (n == nullptr || m_valDepth > kMaxValDepth || stackSpent()) return false;
    ValEnter enter(*this);
    if (n->name_attribute_part() && n->name() && extra == nullptr &&
        idOf(n->name_attribute_part()->attribute_designator()) == "value") {
      // X'range'value (VHDL-2019): the range record of that range.
      VP::NameContext* prefix = nullptr;
      std::string attr;
      int64_t dim = 1;
      VRange d;
      if (attributeOf(n->name(), sc, prefix, attr, dim) &&
          (attr == "range" || attr == "reverse_range")) {
        if (!valRangeAttr(prefix, attr, dim, sc, d)) return false;
        out = vRangeRecord(d);
        return true;
      }
    }
    std::vector<VP::NameContext*> chain;
    nameChain(n, chain);
    VP::Name_literalContext* head = chain[0]->name_literal();
    if (head == nullptr) return false;
    if (head->operator_symbol()) {
      if (extra) return false;
      if (chain.size() == 1) {
        const std::string text = head->operator_symbol()->getText();
        std::string str;
        for (size_t k = 1; k + 1 < text.size(); k++) {
          str.push_back(text[k]);
          if (text[k] == '"') k++;  // "" is one quotation mark
        }
        out = vString(str);
        // The characters of a string literal are those of the type the
        // context gives it.
        for (Val& c : out.elems) c.cls = Val::Unknown;
        return true;
      }
      // "+"(a, b): the operator, called as a function.
      if (chain.size() != 2 || chain[1]->association_list() == nullptr)
        return false;
      const std::string op = designatorKey(head->operator_symbol());
      std::vector<Val> a;
      if (!valPositional(chain[1]->association_list(), sc, a) ||
          (userOperator(op, sc) && !predefinedByResult(op, a, like, sc)))
        return false;
      if (a.size() == 2) return valBinary(op, a[0], a[1], sc, out);
      return a.size() == 1 && valUnary(op, a[0], sc, out);
    }
    if (head->CHARACTER_LITERAL()) {
      const std::string text = head->getText();
      if (chain.size() != 1 || extra || text.size() != 3) return false;
      out = vChar(static_cast<unsigned char>(text[1]), Val::Unknown);
      if (like && like->kind == Val::Char) {
        out.cls = like->cls;
        out.et = like->et;
      }
      return true;
    }
    if (head->identifier() == nullptr) return false;
    std::string id;
    const std::vector<Sym>* syms = nullptr;
    size_t i = resolveBase(chain, sc, id, syms);
    const bool simple = i == 1;
    const Sym* sy = (syms && !syms->empty()) ? &syms->front() : nullptr;
    const Val* cur = nullptr;
    Val hold;
    bool extraUsed = extra == nullptr;
    int64_t iv = 0;
    if (sy && sy->kind == Sym::Object) {
      if (sy->val) {
        cur = sy->val.get();
      } else {
        if (!extra && evalName(n, sc, iv)) {
          out = vInt(iv);
          return true;
        }
        if (sy->aliasOf && sy->aliasScope && sy->init == nullptr &&
            !sy->hasValue) {
          // An alias of a scalar: the value of the name it stands for.
          if (i != chain.size() || extra ||
              !valName(sy->aliasOf, *sy->aliasScope, like, hold) ||
              hold.kind == Val::Array || hold.kind == Val::Record)
            return false;
          out = std::move(hold);
          return true;
        }
        if (!symVal(*sy, sc, hold)) return false;
        cur = &hold;
      }
    } else if (sy && sy->kind == Sym::EnumLit) {
      if (i != chain.size() || extra) return false;
      out = vInt(sy->value);
      out.et = any_cast<const enum_typespec*>(sy->ts);
      return true;
    } else if (sy && sy->kind == Sym::Subprogram) {
      std::vector<VP::Association_elementContext*> els;
      const Val* arg = nullptr;
      if (i < chain.size() && chain[i]->association_list()) {
        els = chain[i]->association_list()->association_element();
        i++;
      } else if (i == chain.size() && extra) {
        arg = extra;
        extraUsed = true;
      }
      if (!valCall(id, syms, simple, els, arg, sc, hold)) return false;
      cur = &hold;
    } else if (sy && sy->kind == Sym::Type) {
      if (!extra && evalName(n, sc, iv)) {
        out = vInt(iv);
        return true;
      }
      if (!valTypeApply(sy, sy->ts, chain, i, sc, extra, extraUsed, hold))
        return false;
      cur = &hold;
    } else if (sy == nullptr && simple) {
      // Not declared: a predefined literal, type or function.
      if (!extra && evalName(n, sc, iv)) {
        out = vInt(iv);
        if (i == chain.size() && (id == "true" || id == "false"))
          out = vBool(iv != 0);
        return true;
      }
      if ((id == "maximum" || id == "minimum") && i < chain.size() &&
          chain[i]->association_list()) {
        std::vector<Val> a;
        if (!valPositional(chain[i]->association_list(), sc, a) ||
            a.size() != 2)
          return false;
        int c = 0;
        if ((a[0].kind != Val::Int && a[0].kind != Val::Real) ||
            !valCompare(a[0], a[1], c))
          return false;
        hold = (id == "maximum") == (c >= 0) ? a[0] : a[1];
        i++;
      } else {
        typespec* ts = builtinValueType(id);
        if (ts == nullptr ||
            !valTypeApply(nullptr, ts, chain, i, sc, extra, extraUsed, hold))
          return false;
      }
      cur = &hold;
    } else {
      return false;
    }
    for (; i < chain.size(); i++)
      if (!valSelect(chain, i, sc, cur, hold)) return false;
    if (!extraUsed) {
      // n(extra): the element at that index.
      if (extra->kind != Val::Int) return false;
      cur = valIndex(*cur, extra->i);
      if (cur == nullptr) return false;
    }
    if (cur == &hold) {
      out = std::move(hold);
    } else {
      if (!valStep(static_cast<int64_t>(cur->elems.size()))) return false;
      Val t = *cur;
      out = std::move(t);
    }
    return true;
  }

  // One part of a name applied to the value `*cur`: an index, a slice, an
  // element of a record, an attribute.
  bool valSelect(const std::vector<VP::NameContext*>& chain, size_t& i,
                 VScope& sc, const Val*& cur, Val& hold) {
    VP::NameContext* part = chain[i];
    if (VP::Association_listContext* al = part->association_list()) {
      const std::vector<VP::Association_elementContext*> els =
          al->association_element();
      for (VP::Association_elementContext* ae : els) {
        if (ae->formal_part() || cur->kind != Val::Array) return false;
        Val k;
        if (!valActual(ae->actual_part(), sc, nullptr, k)) {
          VRange d;
          return els.size() == 1 && valActualRange(ae->actual_part(), sc, d) &&
                 valSlice(cur, hold, d);
        }
        if (k.kind != Val::Int) return false;
        const Val* e = valIndex(*cur, k.i);
        if (e == nullptr) return false;
        cur = e;
      }
      return true;
    }
    if (VP::Name_slice_partContext* sl = part->name_slice_part()) {
      VRange d;
      return valExplicitRange(sl->explicit_range(), sc, d) &&
             valSlice(cur, hold, d);
    }
    if (part->suffix()) {
      if (cur->kind != Val::Record) return false;
      const std::string field = idOf(part->suffix());
      const auto it = std::find(cur->names.begin(), cur->names.end(), field);
      if (it == cur->names.end()) return false;
      cur = &cur->elems[static_cast<size_t>(it - cur->names.begin())];
      return true;
    }
    if (VP::Name_attribute_partContext* ap = part->name_attribute_part()) {
      if (ap->signature()) return false;
      const std::string attr = idOf(ap->attribute_designator());
      int64_t dim = 1;
      if (i + 1 < chain.size() && chain[i + 1]->association_list()) {
        std::vector<Val> a;
        if (!valPositional(chain[i + 1]->association_list(), sc, a) ||
            a.size() != 1 || a[0].kind != Val::Int)
          return false;
        dim = a[0].i;
        i++;
      }
      VRange d;
      int64_t v = 0;
      if (!valDimRange(*cur, dim, d)) {
        // The length of a value needs no bounds.
        if (attr != "length" || dim != 1 || cur->kind != Val::Array)
          return false;
        v = static_cast<int64_t>(cur->elems.size());
      } else if (d.length() == 0) {
        if (attr != "length") return false;
      } else if (!foldBounds(attr, d.l, d.r, v)) {
        return false;
      } else if (attr == "ascending") {
        v = !d.down;
      }
      hold = attr == "ascending" ? vBool(v != 0) : vInt(v);
      cur = &hold;
      return true;
    }
    return false;
  }

  // What follows the name of a type: an attribute (T'image(x), T'pos(x),
  // T'val(n), T'left, ...) or a conversion T(x).
  bool valTypeApply(const Sym* sy, const typespec* ts,
                    const std::vector<VP::NameContext*>& chain, size_t& i,
                    VScope& sc, const Val* extra, bool& extraUsed, Val& hold) {
    Val p;
    if (!protoOfType(sy, ts, p)) return false;
    const bool isAttr =
        i < chain.size() && chain[i]->name_attribute_part() != nullptr;
    std::string attr;
    if (isAttr) {
      if (chain[i]->name_attribute_part()->signature()) return false;
      attr = idOf(chain[i]->name_attribute_part()->attribute_designator());
      i++;
    }
    Val arg;
    const Val* argp = nullptr;
    if (i < chain.size() && chain[i]->association_list()) {
      const std::vector<VP::Association_elementContext*> els =
          chain[i]->association_list()->association_element();
      if (els.size() != 1 || els[0]->formal_part() ||
          !valActual(els[0]->actual_part(), sc, isAttr ? &p : nullptr, arg))
        return false;
      argp = &arg;
      i++;
    } else if (i == chain.size() && !extraUsed) {
      argp = extra;
      extraUsed = true;
    }
    if (!isAttr) return argp != nullptr && valConvert(p, *argp, hold);
    if (argp == nullptr) {
      VRange d;
      int64_t v = 0;
      if (p.kind == Val::Array ? !valDimRange(p, 1, d) : !valScalarRange(p, d))
        return false;
      if (p.kind != Val::Array && attr == "length") return false;
      if (d.length() == 0 || !foldBounds(attr, d.l, d.r, v)) return false;
      if (attr == "ascending") v = !d.down;
      hold = vInt(v);
      return true;
    }
    if (attr == "image") {
      Val x = p;
      if (!valAssign(x, *argp)) return false;
      if (x.kind == Val::Char) {
        hold = vString(std::string{'\'', static_cast<char>(x.i), '\''});
        return true;
      }
      if (x.kind != Val::Int) return false;
      if (x.boolean) {
        hold = vString(x.i ? "true" : "false");
      } else if (x.et) {
        if (x.et->Enum_consts() == nullptr ||
            x.i >= static_cast<int64_t>(x.et->Enum_consts()->size()))
          return false;
        const std::string lit(
            x.et->Enum_consts()->at(static_cast<size_t>(x.i))->VpiName());
        hold = vString(!lit.empty() && lit[0] == '\\' ? lit : lower(lit));
      } else {
        hold = vString(std::to_string(x.i));
      }
      return true;
    }
    if (attr == "pos") {
      int64_t pos = 0;
      Val x = p;
      if (!valAssign(x, *argp) || !valPos(x, &p, pos)) return false;
      hold = vInt(pos);
      return true;
    }
    if (attr == "val")
      return argp->kind == Val::Int && valAtPos(p, argp->i, hold);
    if (attr == "succ" || attr == "pred") {
      // The value at the next or the previous position, when there is one.
      int64_t pos = 0;
      Val x = p;
      if (!valAssign(x, *argp) || !valPos(x, &p, pos)) return false;
      return valAtPos(p, pos + (attr == "succ" ? 1 : -1), hold);
    }
    return false;
  }

  // T(x): x converted to the type `p` is the prototype of (LRM 9.3.6).
  bool valConvert(const Val& p, const Val& x, Val& out) {
    switch (p.kind) {
      case Val::Int: {
        if (x.kind == Val::Real && p.et == nullptr && !p.boolean) {
          if (std::fabs(x.r) > 2147483648.0) return false;
          const int64_t v = static_cast<int64_t>(std::round(x.r));
          if (v < p.lo || v > p.hi) return false;
          out = vInt(v);
          return true;
        }
        Val t = p;
        if (!valAssign(t, x)) return false;
        out = std::move(t);
        return true;
      }
      case Val::Real:
        if (x.kind == Val::Int && x.et == nullptr && !x.boolean) {
          out = vReal(static_cast<double>(x.i));
          return true;
        }
        if (x.kind != Val::Real) return false;
        out = x;
        return true;
      default: {
        Val t = p;
        // The numbers of numeric_std and the vectors of std_logic_1164 are
        // closely related: the elements stay, the type changes.
        if (!valAssign(t, x)) return false;
        out = std::move(t);
        return true;
      }
    }
  }

  // The value of a constant or a generic: folded, or computed from its
  // initial value in the region that one is written in.
  bool symVal(const Sym& sy, VScope& sc, Val& out) {
    if (sy.elab) {
      if (!m_elabCall || !sy.elab->live) return false;
      out = sy.elab->v;
      return true;
    }
    if (sy.val) {
      out = *sy.val;
      return true;
    }
    if (sy.kind != Sym::Object) return false;
    Val proto;
    if (sy.hasValue) {
      // The folded value of a discrete type.
      if (!protoFromTs(sy.ts, proto)) proto = vInt(0);
      if (proto.kind == Val::Int) {
        proto.i = sy.value;
        out = std::move(proto);
        return true;
      }
      return valAtPos(proto, sy.value, out);
    }
    if (sy.init == nullptr || !initAlive(sy, sc)) {
      // A string whose characters are known.
      if (!sy.hasStr || !protoFromTs(sy.ts, proto) ||
          !valAssign(proto, vString(sy.str)) || !valComplete(proto))
        return false;
      out = std::move(proto);
      return true;
    }
    if (sy.cell == nullptr) sy.cell = std::make_shared<ValCell>();
    const std::shared_ptr<ValCell> cell = sy.cell;
    if (cell->epoch == m_valEpoch) {
      if (cell->ok) out = cell->v;
      return cell->ok;
    }
    if (cell->busy) return false;
    cell->busy = true;
    Val v;
    const bool ok = protoFromTs(sy.ts, proto) &&
                    valExpr(sy.init, *sy.initScope, &proto, v) &&
                    valAssign(proto, v) && valComplete(proto);
    cell->busy = false;
    cell->epoch = m_valEpoch;
    cell->ok = ok;
    if (ok) {
      cell->v = proto;
      out = std::move(proto);
    }
    return ok;
  }

  // ---------------------------------------------------------- operators
  // Whether a declaration of the operator `op` other than those of the
  // ieee packages is visible in `sc`: an overload, which may be the one an
  // expression means.
  static bool userOperator(const std::string& op, const VScope& sc) {
    for (const VScope* p = &sc; p; p = p->parent) {
      if (p->own(op)) return true;
      for (const PackageInfo* u : p->used) {
        auto it = u->scope.syms.find(op);
        if (it != u->scope.syms.end() && !it->second.empty() &&
            u->library != "ieee")
          return true;
      }
    }
    return false;
  }

  // `op` called by its name in a context of type BOOLEAN (a condition),
  // on integers: of the declarations of `op` visible, only one that returns
  // BOOLEAN can be the one meant, the context deciding the overload by its
  // result (LRM 12.5).  True when no declaration of the design that takes
  // these operands does: the call is the predefined operator, as
  // `">"(n, 1)` with a `">"(integer, integer) return bit` in sight.
  bool predefinedByResult(const std::string& op, const std::vector<Val>& a,
                          const Val* like, VScope& sc) const {
    if (like == nullptr || like->kind != Val::Int || !like->boolean ||
        a.empty())
      return false;
    for (const Val& x : a)
      if (x.kind != Val::Int || x.boolean || x.et != nullptr) return false;
    for (const std::vector<Sym>* set : sc.findVisible(op))
      for (const Sym& sy : *set) {
        if (sy.kind != Sym::Subprogram || sy.formalTypes.size() != a.size())
          continue;
        bool fits = true;
        for (const std::string& t : sy.formalTypes)
          fits = fits && typeFits(family(t), "integer");
        if (fits &&
            (sy.returnType.empty() || family(sy.returnType) == "boolean"))
          return false;
      }
    return true;
  }

  // Whether the operator `op` on reals is the one ieee.math_real declares.
  static bool mathRealOperator(const std::string& op, const VScope& sc) {
    for (const VScope* p = &sc; p; p = p->parent) {
      if (p->own(op)) return false;
      for (const PackageInfo* u : p->used) {
        auto it = u->scope.syms.find(op);
        if (it != u->scope.syms.end() && !it->second.empty())
          return u->library == "ieee" && u->name == "math_real";
      }
    }
    return false;
  }

  static bool valEqual(const Val& a, const Val& b, bool& eq) {
    if (a.kind != b.kind) {
      // A literal that is a character and one that is an identifier, of
      // one enumeration type.
      int64_t pa = 0, pb = 0;
      const Val* type = a.kind == Val::Char ? &a : &b;
      if ((a.kind != Val::Int && a.kind != Val::Char) ||
          (b.kind != Val::Int && b.kind != Val::Char) || type->et == nullptr ||
          !valPos(a, type, pa) || !valPos(b, type, pb))
        return false;
      eq = pa == pb;
      return true;
    }
    switch (a.kind) {
      case Val::Int:
        eq = a.i == b.i;
        return true;
      case Val::Real:
        eq = a.r == b.r;
        return true;
      case Val::Char:
        if (a.cls != Val::Unknown && b.cls != Val::Unknown &&
            (a.cls != b.cls || a.et != b.et))
          return false;
        eq = a.i == b.i;
        return true;
      case Val::Array:
      case Val::Record:
        if (a.kind == Val::Record && a.elems.size() != b.elems.size())
          return false;
        eq = a.elems.size() == b.elems.size();
        for (size_t k = 0; eq && k < a.elems.size(); k++)
          if (!valEqual(a.elems[k], b.elems[k], eq)) return false;
        return true;
    }
    return false;
  }

  // The order of two values of a scalar type, or of two arrays of a
  // discrete type (LRM 9.2.3): -1, 0 or 1.
  static bool valCompare(const Val& a, const Val& b, int& c) {
    if (a.kind == Val::Real && b.kind == Val::Real) {
      c = a.r < b.r ? -1 : (a.r > b.r ? 1 : 0);
      return true;
    }
    if (a.kind == Val::Array && b.kind == Val::Array) {
      const size_t n = std::min(a.elems.size(), b.elems.size());
      for (size_t k = 0; k < n; k++) {
        if (a.elems[k].kind == Val::Array || a.elems[k].kind == Val::Record ||
            !valCompare(a.elems[k], b.elems[k], c))
          return false;
        if (c != 0) return true;
      }
      c = a.elems.size() < b.elems.size()
              ? -1
              : (a.elems.size() > b.elems.size() ? 1 : 0);
      return true;
    }
    int64_t pa = 0, pb = 0;
    if ((a.kind != Val::Int && a.kind != Val::Char) ||
        (b.kind != Val::Int && b.kind != Val::Char))
      return false;
    const Val* type = (a.kind == Val::Char && a.cls != Val::Unknown) ? &a : &b;
    if (!valPos(a, type, pa) || !valPos(b, type, pb)) return false;
    c = pa < pb ? -1 : (pa > pb ? 1 : 0);
    return true;
  }

  // The number an array of '0' and '1' is, the leftmost element first.
  static bool bitsToInt(const Val& a, bool isSigned, Wide& v) {
    const size_t n = a.elems.size();
    if (a.kind != Val::Array || n == 0 || n > 64) return false;
    uint64_t u = 0;
    for (const Val& e : a.elems) {
      if (e.kind != Val::Char || (e.i != '0' && e.i != '1')) return false;
      u = (u << 1) | (e.i == '1' ? 1U : 0U);
    }
    v = Wide::fromUnsigned(u);
    if (isSigned && a.elems.front().i == '1')
      v = v - (Wide(1) << static_cast<int64_t>(n));
    return true;
  }

  // The `n` low bits of `v` in two's complement, as (n - 1 downto 0).
  bool intToBits(Wide v, int64_t n, int num, Val::Cls cls, Val& out) {
    if (n < 0 || static_cast<uint64_t>(n) > kMaxValElems || !valStep(n))
      return false;
    out = Val();
    out.kind = Val::Array;
    out.num = num;
    out.elem = std::make_shared<Val>(vChar(cls == Val::Bit ? '0' : 'U', cls));
    for (int64_t k = n; k-- > 0;) {
      const bool bit = k < 126 ? ((v >> k) & 1) != 0 : v < 0;
      out.elems.push_back(vChar(bit ? '1' : '0', cls));
    }
    out.left = n - 1;
    out.down = true;
    out.bounded = true;
    return true;
  }

  static bool isNumeric(const Val& v) {
    return v.kind == Val::Array && (v.num == 1 || v.num == 2);
  }
  static Val::Cls elemCls(const Val& a) {
    if (!a.elems.empty() && a.elems.front().kind == Val::Char &&
        a.elems.front().cls != Val::Unknown)
      return a.elems.front().cls;
    return (a.elem && a.elem->kind == Val::Char) ? a.elem->cls : Val::Unknown;
  }

  // An operand of an arithmetic operator of numeric_std: an UNSIGNED or a
  // SIGNED, or an integer with one.
  static bool numOperand(const Val& v, int num, Wide& x, int64_t& width) {
    if (v.kind == Val::Int) {
      if (v.boolean || v.et || (num == 1 && v.i < 0)) return false;
      x = v.i;
      width = -1;
      return true;
    }
    if (!isNumeric(v) || v.num != num) return false;
    width = static_cast<int64_t>(v.elems.size());
    return bitsToInt(v, num == 2, x);
  }

  // a op b on two characters or two arrays of bit, std_ulogic or boolean,
  // element by element; only '0' and '1' have a result here.
  static bool logicalScalar(int type, const Val& a, const Val& b, Val& out) {
    if (a.kind == Val::Int && b.kind == Val::Int) {
      int64_t v = 0;
      if (!a.boolean || !b.boolean || !applyBinary(type, a.i, b.i, v))
        return false;
      out = vBool(v != 0);
      return true;
    }
    if (a.kind != Val::Char || b.kind != Val::Char ||
        (a.i != '0' && a.i != '1') || (b.i != '0' && b.i != '1'))
      return false;
    const Val::Cls cls = a.cls != Val::Unknown ? a.cls : b.cls;
    if ((cls != Val::Bit && cls != Val::Logic) ||
        (b.cls != Val::Unknown && b.cls != cls))
      return false;
    int64_t v = 0;
    if (!applyBinary(type, a.i == '1', b.i == '1', v)) return false;
    out = vChar(v ? '1' : '0', cls);
    return true;
  }

  // The index range of the result of a logical operator or of `not` on an
  // array: that of the left operand for the predefined ones.
  static void logicalBounds(const Val& a, Val& r) {
    r.num = a.num;
    r.elem = a.elem;
    r.norm = false;
    if (elemCls(a) == Val::Logic) {
      // 1 to n in the packages of the standard, n - 1 downto 0 or the
      // range of the operand in others: not known here.
      r.bounded = false;
    } else {
      r.left = a.left;
      r.down = a.down;
      r.bounded = a.bounded;
    }
  }

  bool valBinary(const std::string& op, const Val& a, const Val& b, VScope& sc,
                 Val& out) {
    if (op == "&") return valConcat(a, b, sc, out);
    const int type = binaryOpType(op);
    if (type == 0) return false;
    const bool relational = relationalOp(op) != 0;
    const bool arith = type == vpiAddOp || type == vpiSubOp ||
                       type == vpiMultOp || type == vpiPowerOp;
    if (a.kind == Val::Int && b.kind == Val::Int) {
      if (logicalOp(op) != 0 && (a.et || b.et)) return false;
      if (arith) {
        // Past the 64 bits no VHDL integer has.
        Wide r = 0;
        const Wide x = a.i, y = b.i;
        if (type == vpiAddOp) {
          r = x + y;
        } else if (type == vpiSubOp) {
          r = x - y;
        } else if (type == vpiMultOp) {
          r = x * y;
        } else {
          if (y < 0 || (y > 64 && (x > 1 || x < -1))) return false;
          r = 1;
          for (int64_t k = 0; k < b.i && k <= 64; k++) {
            r *= x;
            if (r > INT64_MAX || r < INT64_MIN) return false;
          }
        }
        if (r > INT64_MAX || r < INT64_MIN) return false;
        out = vInt(static_cast<int64_t>(r));
        return true;
      }
      int64_t v = 0;
      if (!applyBinary(type, a.i, b.i, v)) return false;
      out = (relational || logicalOp(op) != 0) ? vBool(v != 0) : vInt(v);
      return true;
    }
    if (a.kind == Val::Real || b.kind == Val::Real) {
      if (type == vpiPowerOp && b.kind == Val::Int && a.kind == Val::Real) {
        out = vReal(std::pow(a.r, static_cast<double>(b.i)));
        return std::isfinite(out.r);
      }
      if (a.kind != Val::Real || b.kind != Val::Real) return false;
      if (relational) {
        int c = 0;
        if (!valCompare(a, b, c)) return false;
        return relationResult(type, c, out);
      }
      double r = 0;
      if (type == vpiAddOp)
        r = a.r + b.r;
      else if (type == vpiSubOp)
        r = a.r - b.r;
      else if (type == vpiMultOp)
        r = a.r * b.r;
      else if (type == vpiDivOp && b.r != 0)
        r = a.r / b.r;
      else if (type == vpiVhdlModOp && b.r != 0 && mathRealOperator(op, sc))
        r = a.r - b.r * std::floor(a.r / b.r);  // ieee.math_real "mod"
      else
        return false;
      out = vReal(r);
      return std::isfinite(r);
    }
    // Characters, arrays and records: an overload of the design may be the
    // operator meant.
    if (userOperator(op, sc)) return false;
    if ((a.kind == Val::Array && a.num == 3) ||
        (b.kind == Val::Array && b.num == 3))
      return false;
    if (shiftOp(op) != 0)
      return a.kind == Val::Array && b.kind == Val::Int &&
             valShift(op, a, b.i, true, out);
    const bool numeric = isNumeric(a) || isNumeric(b);
    if (numeric) {
      const int num = isNumeric(a) ? a.num : b.num;
      Wide x = 0, y = 0;
      int64_t wa = 0, wb = 0;
      if (!numOperand(a, num, x, wa) || !numOperand(b, num, y, wb))
        return false;
      if (relational) return relationResult(type, x < y ? -1 : (x > y), out);
      int64_t w = std::max(wa, wb);
      Wide r = 0;
      if (type == vpiAddOp) {
        r = x + y;
      } else if (type == vpiSubOp) {
        r = x - y;
      } else if (type == vpiMultOp) {
        // An integer operand has the length of the other one.
        w = (wa < 0 ? wb : wa) + (wb < 0 ? wa : wb);
        if (w > 120) return false;
        r = x * y;
      } else if (logicalOp(op) != 0 && wa == wb && wa > 0) {
        Val res;
        res.kind = Val::Array;
        for (size_t k = 0; k < a.elems.size(); k++) {
          Val e;
          if (!logicalScalar(type, a.elems[k], b.elems[k], e)) return false;
          res.elems.push_back(std::move(e));
        }
        logicalBounds(a, res);
        out = std::move(res);
        return valStep(wa);
      } else {
        return false;
      }
      const Val& arr = isNumeric(a) ? a : b;
      return intToBits(r, w, num, elemCls(arr), out);
    }
    if (relational) {
      if (type != vpiEqOp && type != vpiNeqOp && type != vpiLtOp &&
          type != vpiLeOp && type != vpiGtOp && type != vpiGeOp)
        return false;
      if (a.kind == Val::Array && b.kind == Val::Array &&
          (elemCls(a) == Val::Logic || elemCls(b) == Val::Logic)) {
        // std_logic_unsigned and its like make these comparisons numeric:
        // the same answer only for an equality of vectors of one length.
        if ((type != vpiEqOp && type != vpiNeqOp) ||
            a.elems.size() != b.elems.size())
          return false;
      }
      if (!valStep(static_cast<int64_t>(a.elems.size()))) return false;
      if (type == vpiEqOp || type == vpiNeqOp) {
        bool eq = false;
        if (!valEqual(a, b, eq)) return false;
        out = vBool(eq == (type == vpiEqOp));
        return true;
      }
      int c = 0;
      return valCompare(a, b, c) && relationResult(type, c, out);
    }
    if (logicalOp(op) != 0) {
      if (a.kind == Val::Char) return logicalScalar(type, a, b, out);
      if (a.kind != Val::Array || b.kind != Val::Array ||
          a.elems.size() != b.elems.size() ||
          !valStep(static_cast<int64_t>(a.elems.size())))
        return false;
      Val res;
      res.kind = Val::Array;
      for (size_t k = 0; k < a.elems.size(); k++) {
        Val e;
        if (!logicalScalar(type, a.elems[k], b.elems[k], e)) return false;
        res.elems.push_back(std::move(e));
      }
      logicalBounds(a, res);
      out = std::move(res);
      return true;
    }
    return false;
  }

  static bool relationResult(int type, int c, Val& out) {
    bool v = false;
    switch (type) {
      case vpiEqOp:
        v = c == 0;
        break;
      case vpiNeqOp:
        v = c != 0;
        break;
      case vpiLtOp:
        v = c < 0;
        break;
      case vpiLeOp:
        v = c <= 0;
        break;
      case vpiGtOp:
        v = c > 0;
        break;
      case vpiGeOp:
        v = c >= 0;
        break;
      default:
        return false;
    }
    out = vBool(v);
    return true;
  }

  // a sll n, a srl n, a rol n, a ror n on an array of bit or std_ulogic:
  // the result has the index range of a (LRM 9.2.4).
  // For the numbers of numeric_std it is (n - 1 downto 0), but for the
  // operators rol and ror, where implementations differ.
  bool valShift(const std::string& op, const Val& a, int64_t count,
                bool isOperator, Val& out) {
    const Val::Cls cls = elemCls(a);
    const int64_t n = static_cast<int64_t>(a.elems.size());
    if ((cls != Val::Bit && cls != Val::Logic) || !valStep(n)) return false;
    bool left = op == "sll" || op == "rol";
    const bool rotate = op == "rol" || op == "ror";
    if (!rotate && op != "sll" && op != "srl") return false;
    if (count < 0) {
      left = !left;
      count = -count;
    }
    Val r = a;
    for (int64_t k = 0; k < n; k++) {
      // The element that lands at position k.
      int64_t from = left ? k + count : k - count;
      if (rotate) {
        from = ((from % n) + n) % n;
        r.elems[static_cast<size_t>(k)] = a.elems[static_cast<size_t>(from)];
      } else if (from >= 0 && from < n) {
        r.elems[static_cast<size_t>(k)] = a.elems[static_cast<size_t>(from)];
      } else {
        r.elems[static_cast<size_t>(k)] = vChar('0', cls);
      }
    }
    if (isNumeric(a) && !(rotate && isOperator)) {
      r.left = n - 1;
      r.down = true;
      r.bounded = true;
    } else if (cls == Val::Logic) {
      r.bounded = false;  // as for the logical operators
    }
    out = std::move(r);
    return true;
  }

  // a & b: two arrays, an array and an element, or two elements.
  bool valConcat(const Val& a, const Val& b, VScope& sc, Val& out) {
    if (userOperator("&", sc)) return false;
    auto nested = [](const Val& v) {
      return v.kind == Val::Array && v.elem && v.elem->kind == Val::Array;
    };
    // Arrays of arrays: an operand may be an element or an array of them.
    if (nested(a) || nested(b) || a.kind == Val::Record ||
        b.kind == Val::Record)
      return false;
    if ((a.kind == Val::Array && a.num == 3) ||
        (b.kind == Val::Array && b.num == 3))
      return false;
    Val r;
    r.kind = Val::Array;
    r.norm = true;
    if (a.kind == Val::Array && b.kind == Val::Array) {
      if (a.num != b.num) return false;
      r.num = a.num;
      r.elem = a.elem ? a.elem : b.elem;
      r.elems = a.elems;
      r.elems.insert(r.elems.end(), b.elems.begin(), b.elems.end());
    } else if (a.kind == Val::Array) {
      r.num = a.num;
      r.elem = a.elem;
      r.elems = a.elems;
      r.elems.push_back(b);
    } else if (b.kind == Val::Array) {
      r.num = b.num;
      r.elem = b.elem;
      r.elems.push_back(a);
      r.elems.insert(r.elems.end(), b.elems.begin(), b.elems.end());
    } else {
      if (a.kind != b.kind) return false;
      r.elem = std::make_shared<Val>(a);
      r.elems = {a, b};
    }
    // The elements are of one type.
    for (const Val& e : r.elems)
      if (e.kind != r.elems.front().kind) return false;
    if (r.elems.size() > kMaxValElems ||
        !valStep(static_cast<int64_t>(r.elems.size())))
      return false;
    out = std::move(r);
    return true;
  }

  bool valUnary(const std::string& op, const Val& a, VScope& sc, Val& out) {
    if (op == "+") {
      if (a.kind != Val::Int && a.kind != Val::Real) return false;
      out = a;
      return true;
    }
    if (a.kind == Val::Int) {
      if (op == "not") {
        if (a.et) return false;
        out = vBool(a.i == 0);
      } else if (a.boolean || a.et || a.i == INT64_MIN) {
        return false;
      } else if (op == "-") {
        out = vInt(-a.i);
      } else if (op == "abs") {
        out = vInt(a.i < 0 ? -a.i : a.i);
      } else {
        return false;
      }
      return true;
    }
    if (a.kind == Val::Real) {
      if (op == "-")
        out = vReal(-a.r);
      else if (op == "abs")
        out = vReal(std::fabs(a.r));
      else
        return false;
      return true;
    }
    if (userOperator(op, sc) || (a.kind == Val::Array && a.num == 3))
      return false;
    if (op == "not") {
      auto flip = [](const Val& c, Val& r) {
        if (c.kind == Val::Int && c.boolean) {
          r = vBool(c.i == 0);
          return true;
        }
        if (c.kind != Val::Char || (c.i != '0' && c.i != '1') ||
            (c.cls != Val::Bit && c.cls != Val::Logic))
          return false;
        r = vChar(c.i == '0' ? '1' : '0', c.cls);
        return true;
      };
      if (a.kind == Val::Char) return flip(a, out);
      if (a.kind != Val::Array ||
          !valStep(static_cast<int64_t>(a.elems.size())))
        return false;
      Val res;
      res.kind = Val::Array;
      for (const Val& c : a.elems) {
        Val e;
        if (!flip(c, e)) return false;
        res.elems.push_back(std::move(e));
      }
      logicalBounds(a, res);
      out = std::move(res);
      return true;
    }
    if ((op == "-" || op == "abs") && a.kind == Val::Array && a.num == 2) {
      Wide x = 0;
      if (!bitsToInt(a, true, x)) return false;
      if (op == "-" || x < 0) x = -x;
      return intToBits(x, static_cast<int64_t>(a.elems.size()), 2, elemCls(a),
                       out);
    }
    return false;
  }

  // --------------------------------------------------- package functions
  // The packages of library ieee whose declaration of `name` a call here
  // means: none when the design declares one that is visible.
  bool ieeeDeclares(const std::string& name, const std::vector<Sym>* syms,
                    bool simpleName, const VScope& sc,
                    std::set<std::string>& pkgs) const {
    if (!simpleName) {
      for (const auto& [key, pk] : m_packages) {
        auto it = pk.scope.syms.find(name);
        if (it == pk.scope.syms.end() || &it->second != syms) continue;
        if (pk.library != "ieee") return false;
        pkgs.insert(pk.name);
        return true;
      }
      return false;
    }
    for (const VScope* p = &sc; p; p = p->parent) {
      if (p->own(name)) return false;
      for (const PackageInfo* u : p->used) {
        auto it = u->scope.syms.find(name);
        if (it == u->scope.syms.end() || it->second.empty()) continue;
        if (u->library != "ieee") return false;
        pkgs.insert(u->name);
      }
    }
    return !pkgs.empty();
  }

  // The functions of ieee.numeric_std, ieee.std_logic_1164 and
  // ieee.math_real that size a design, computed as the packages define
  // them.  `known`: the function is one of them, whatever the result.
  bool valNative(const std::string& id, const std::set<std::string>& pkgs,
                 const std::vector<Val>& a, VScope& sc, Val& out, bool& known) {
    known = true;
    const size_t n = a.size();
    if ((id == "maximum" || id == "minimum") && n == 2 &&
        (a[0].kind == Val::Int || a[0].kind == Val::Real)) {
      // The predefined ones of a scalar type (LRM 5.2.6).
      int c = 0;
      if (a[0].kind != a[1].kind || !valCompare(a[0], a[1], c)) return false;
      out = (id == "maximum") == (c >= 0) ? a[0] : a[1];
      return true;
    }
    auto width = [&](const Val& w, int64_t& v) {
      if (w.kind == Val::Int && !w.boolean && !w.et)
        v = w.i;
      else if (w.kind == Val::Array)
        v = static_cast<int64_t>(w.elems.size());
      else
        return false;
      return v >= 0;
    };
    if (pkgs.count("numeric_std") != 0) {
      if (id == "to_integer" && n == 1) {
        Wide v = 0;
        if (!isNumeric(a[0]) || !bitsToInt(a[0], a[0].num == 2, v) ||
            v > INT32_MAX || v < INT32_MIN)
          return false;
        out = vInt(static_cast<int64_t>(v));
        return true;
      }
      if ((id == "to_unsigned" || id == "to_signed") && n == 2) {
        const bool isSigned = id == "to_signed";
        int64_t w = 0;
        if (a[0].kind != Val::Int || a[0].boolean || a[0].et ||
            (!isSigned && a[0].i < 0) || !width(a[1], w))
          return false;
        // A value the vector does not hold is truncated with a warning.
        if (w < 64 && (isSigned ? (a[0].i >= (int64_t{1} << (w ? w - 1 : 0)) ||
                                   a[0].i < -(int64_t{1} << (w ? w - 1 : 0)))
                                : (w < 63 && a[0].i >= (int64_t{1} << w))))
          return false;
        return intToBits(a[0].i, w, isSigned ? 2 : 1, Val::Logic, out);
      }
      if (id == "resize" && n == 2) {
        int64_t w = 0;
        Wide v = 0;
        if (!isNumeric(a[0]) || !width(a[1], w)) return false;
        const int64_t la = static_cast<int64_t>(a[0].elems.size());
        if (la == 0) return intToBits(0, w, a[0].num, Val::Logic, out);
        if (!bitsToInt(a[0], a[0].num == 2, v)) return false;
        if (a[0].num == 2 && w < la && w > 0) {
          // The sign bit and the w - 1 rightmost ones.
          const Wide low = v & ((Wide(1) << (w - 1)) - 1);
          v = v < 0 ? low - (Wide(1) << (w - 1)) : low;
        }
        return intToBits(v, w, a[0].num, elemCls(a[0]), out);
      }
      if ((id == "shift_left" || id == "shift_right" || id == "rotate_left" ||
           id == "rotate_right") &&
          n == 2) {
        if (!isNumeric(a[0]) || a[1].kind != Val::Int || a[1].i < 0)
          return false;
        if (id == "shift_right" && a[0].num == 2) {
          // The sign bit fills the vacated positions.
          Wide v = 0;
          const int64_t la = static_cast<int64_t>(a[0].elems.size());
          if (!bitsToInt(a[0], true, v)) return false;
          v = v >> a[1].i;
          return intToBits(v, la, 2, elemCls(a[0]), out);
        }
        const char* op =
            id == "shift_left"
                ? "sll"
                : (id == "shift_right" ? "srl"
                                       : (id == "rotate_left" ? "rol" : "ror"));
        return valShift(op, a[0], a[1].i, false, out);
      }
    }
    if (pkgs.count("std_logic_1164") != 0) {
      const bool toBits =
          id == "to_bitvector" || id == "to_bit_vector" || id == "to_bv";
      const bool toLogic = id == "to_stdlogicvector" ||
                           id == "to_std_logic_vector" || id == "to_slv" ||
                           id == "to_stdulogicvector" ||
                           id == "to_std_ulogic_vector" || id == "to_sulv";
      if ((toBits || toLogic) && n == 1) {
        // The result is (n - 1 downto 0), an element for an element.
        const Val::Cls from = toBits ? Val::Logic : Val::Bit;
        if (a[0].kind != Val::Array || a[0].num != 0 || elemCls(a[0]) != from)
          return false;
        Wide v = 0;
        const int64_t la = static_cast<int64_t>(a[0].elems.size());
        if (la > 0 && !bitsToInt(a[0], false, v)) return false;
        if (!intToBits(v, la, 0, toBits ? Val::Bit : Val::Logic, out))
          return false;
        out.bounded = false;  // the implementation's: not relied on
        return true;
      }
      if ((id == "to_bit" || id == "to_stdulogic") && n == 1) {
        const Val::Cls from = id == "to_bit" ? Val::Logic : Val::Bit;
        if (a[0].kind != Val::Char || a[0].cls != from ||
            (a[0].i != '0' && a[0].i != '1'))
          return false;
        out = vChar(a[0].i, id == "to_bit" ? Val::Bit : Val::Logic);
        return true;
      }
      if (id == "is_x" && n == 1) {
        auto meta = [](const Val& c, bool& x) {
          if (c.kind != Val::Char || c.cls != Val::Logic) return false;
          x = x || std::string_view("UXZW-").find(static_cast<char>(c.i)) !=
                       std::string_view::npos;
          return true;
        };
        bool x = false;
        if (a[0].kind == Val::Array) {
          for (const Val& c : a[0].elems)
            if (!meta(c, x)) return false;
        } else if (!meta(a[0], x)) {
          return false;
        }
        out = vBool(x);
        return true;
      }
    }
    if (pkgs.count("math_real") != 0 && n == 1 && a[0].kind == Val::Real) {
      double v = 0;
      const double x = a[0].r;
      if (id == "sign")
        v = x > 0 ? 1.0 : (x < 0 ? -1.0 : 0.0);
      else if (id == "sin")
        v = std::sin(x);
      else if (id == "cos")
        v = std::cos(x);
      else if (id == "arctan")
        v = std::atan(x);
      else if (!applyReal(id, x, sc, v))
        return false;
      out = vReal(v);
      return std::isfinite(v);
    }
    known = false;
    return false;
  }

  // A formal of an interpreted function: a constant of mode in.
  struct EvalFormal {
    std::string name;
    VP::Subtype_indicationContext* si = nullptr;
    VP::Conditional_expressionContext* def = nullptr;
  };

  static bool evalFormals(VP::Interface_listContext* il,
                          std::vector<EvalFormal>& out) {
    if (il == nullptr) return true;
    for (VP::Interface_elementContext* ie : il->interface_element()) {
      VP::Interface_object_declarationContext* o =
          ie->interface_declaration()->interface_object_declaration();
      if (o == nullptr) return false;
      VP::Interface_type_indicationContext* ti = nullptr;
      VP::Conditional_expressionContext* def = nullptr;
      if (auto cd = o->interface_constant_declaration()) {
        ti = cd->interface_type_indication();
        def = cd->conditional_expression();
      } else if (auto sd = o->interface_signal_declaration()) {
        // Nothing the body may assign, and no signal.
        if (sd->KW_SIGNAL() || sd->mode_view_indication() || sd->KW_BUS() ||
            (sd->signal_mode() && modeDirection(sd->signal_mode()) != vpiInput))
          return false;
        ti = sd->interface_type_indication();
        def = sd->conditional_expression();
      } else {
        return false;
      }
      if (ti == nullptr || ti->subtype_indication() == nullptr) return false;
      for (VP::IdentifierContext* id : interfaceIds(ie))
        out.push_back({idOf(id), ti->subtype_indication(), def});
    }
    return true;
  }

  // Declares `name` with the value `v` in the region `fs` of a call.
  static void addLocal(VScope& fs, const std::string& name, Val v) {
    Sym sy;
    sy.kind = Sym::Object;
    sy.hasValue = v.kind == Val::Int;
    sy.value = v.i;
    sy.val = std::make_shared<Val>(std::move(v));
    fs.syms.erase(name);
    fs.add(name, sy);
  }

  // name(args) -- or name(extra) -- of a function: one of an ieee package,
  // computed as the package defines it, or a pure function of the design,
  // whose body is interpreted.
  bool valCall(const std::string& name, const std::vector<Sym>* syms,
               bool simpleName,
               const std::vector<VP::Association_elementContext*>& args,
               const Val* extra, VScope& sc, Val& out) {
    if (syms == nullptr || m_valDepth > kMaxValDepth || stackSpent())
      return false;
    ValEnter enter(*this);
    const size_t nargs = extra ? 1 : args.size();
    {
      std::set<std::string> pkgs;
      if (ieeeDeclares(name, syms, simpleName, sc, pkgs)) {
        std::vector<Val> vals;
        if (extra) vals.push_back(*extra);
        for (VP::Association_elementContext* ae : args) {
          Val v;
          if (extra || ae->formal_part() ||
              !valActual(ae->actual_part(), sc, nullptr, v))
            return false;
          vals.push_back(std::move(v));
        }
        bool known = false;
        if (valNative(name, pkgs, vals, sc, out, known)) return true;
        if (known) return false;
      }
    }
    // The one function of that name the actuals fit, visible here.
    std::vector<const std::vector<Sym>*> sets{syms};
    if (simpleName)
      for (const std::vector<Sym>* set : sc.findVisible(name))
        if (set != syms) sets.push_back(set);
    const Sym* callee = nullptr;
    for (const std::vector<Sym>* set : sets)
      for (const Sym& cand : *set) {
        if (cand.kind != Sym::Subprogram || !cand.isFunction ||
            cand.formalNames.size() < nargs)
          continue;
        if (cand.formalNames.size() > nargs) {
          // The formals left without an actual need a default.
          std::vector<EvalFormal> fl;
          if (!evalFormals(cand.formals, fl) ||
              fl.size() != cand.formalNames.size())
            continue;
          size_t defaults = 0;
          for (const EvalFormal& f : fl) defaults += f.def != nullptr;
          if (defaults < fl.size() - nargs) continue;
        }
        if (callee != nullptr && callee->obj != cand.obj) return false;
        callee = &cand;
      }
    if (callee == nullptr || callee->obj == nullptr) return false;
    // An impure function is interpreted too (`constant limit : integer :=
    // get_limit;`): what makes it impure -- reading a signal or a shared
    // variable, writing one, a file -- has no value here and fails the
    // interpretation (a signal or variable declared outside the call is no
    // object with a value, and only the call's own variables are written),
    // so what it computes from constants alone is its value.
    const function* fn = any_cast<const function*>(callee->obj);
    if (fn == nullptr) return false;
    // While a declaration is elaborated, the one impure call it makes may
    // change the shared variables of its part; another one in that call
    // is one more change, done in an order this does not follow.
    const bool impure = !fn->VhpiIsPureP();
    if (m_elabCall && impure && m_elabInImpure) return false;
    auto bit = m_funcBodies.find(callee->obj);
    if (bit == m_funcBodies.end()) return false;
    const FuncBody fb = bit->second;
    if (!scopeAlive(fb.decl, sc)) return false;
    bool declares = false;
    if (const std::vector<Sym>* own = fb.decl->own(name))
      for (const Sym& d : *own) declares = declares || d.obj == callee->obj;
    if (!declares || m_evalDepth >= kMaxEvalDepth || stackSpent()) return false;
    std::vector<EvalFormal> formals;
    if (!evalFormals(fb.formals, formals) || formals.size() < nargs)
      return false;
    // The actuals, by position then by name, each a value of the subtype of
    // its formal; a formal left without one has its default.
    std::vector<VP::Association_elementContext*> bound(formals.size(), nullptr);
    {
      size_t pos = 0;
      bool named = false;
      for (VP::Association_elementContext* ae : args) {
        if (VP::Formal_partContext* fp = ae->formal_part()) {
          named = true;
          if (fp->name().size() != 1) return false;
          const std::string fname = idOf(fp->name(0));
          size_t k = 0;
          while (k < formals.size() && formals[k].name != fname) k++;
          if (k == formals.size() || bound[k] != nullptr) return false;
          bound[k] = ae;
        } else {
          if (named || pos >= formals.size()) return false;
          bound[pos++] = ae;
        }
      }
    }
    VScope fs;
    fs.parent = fb.decl;
    fs.fullName = fb.decl->fullName + "." + name;
    for (size_t k = 0; k < formals.size(); k++) {
      Val proto, v;
      if (!protoOf(formals[k].si, *fb.decl, proto)) return false;
      if (extra && k == 0) {
        v = *extra;
      } else if (bound[k] != nullptr) {
        if (!valActual(bound[k]->actual_part(), sc, &proto, v)) return false;
      } else if (formals[k].def && formals[k].def->expression().size() == 1) {
        if (!valExpr(formals[k].def->expression(0), *fb.decl, &proto, v))
          return false;
      } else {
        return false;
      }
      if (!valAssign(proto, v) || !valComplete(proto)) return false;
      addLocal(fs, formals[k].name, std::move(proto));
    }
    m_evalDepth++;
    const bool savedInImpure = m_elabInImpure;
    m_elabInImpure = m_elabCall && impure;
    bool ok = true;
    std::set<std::string> vars;
    for (VP::Process_declarative_itemContext* it :
         fb.body->process_declarative_item()) {
      VP::Process_or_package_declarative_itemContext* pi =
          it->process_or_package_declarative_item();
      VP::Variable_declarationContext* vd =
          pi ? pi->variable_declaration() : nullptr;
      VP::Constant_declarationContext* cd =
          pi ? pi->constant_declaration() : nullptr;
      // Only variables and constants: no file, no type, no subprogram.
      ok = vd != nullptr || cd != nullptr;
      if (!ok) break;
      VP::Conditional_expressionContext* init =
          vd ? vd->conditional_expression() : cd->conditional_expression();
      Val proto, v;
      ok = !(vd && vd->KW_SHARED()) &&
           !(init && init->expression().size() != 1) && !(cd && !init) &&
           protoOf(vd ? vd->subtype_indication() : cd->subtype_indication(), fs,
                   proto) &&
           (!init || (valExpr(init->expression(0), fs, &proto, v) &&
                      valAssign(proto, v))) &&
           valComplete(proto);
      if (!ok) break;
      for (VP::IdentifierContext* id :
           (vd ? vd->identifier_list() : cd->identifier_list())->identifier()) {
        addLocal(fs, idOf(id), proto);
        if (vd)
          vars.insert(idOf(id));
        else
          vars.erase(idOf(id));
      }
    }
    Val retProto, result;
    VP::Function_specificationContext* spec =
        fb.body->subprogram_specification()->function_specification();
    ok = ok && spec != nullptr &&
         protoOfName(spec->type_mark()->name(), nullptr, *fb.decl, retProto) &&
         evalStmts(fb.body->sequential_statement(), fs, fs, vars, retProto,
                   result) == EvalFlow::Return &&
         valAssign(retProto, result);
    m_elabInImpure = savedInImpure;
    m_evalDepth--;
    if (ok) out = std::move(retProto);
    return ok;
  }

  enum class EvalFlow { Next, Return, Exit, Continue, Fail };

  // A condition: a boolean value.
  bool valCond(VP::ExpressionContext* e, VScope& sc, bool& c) {
    Val v;
    if (!valExpr(e, sc, nullptr, v) || v.kind != Val::Int || v.et) return false;
    c = v.i != 0;
    return true;
  }

  // target := value in the function whose region is `fs` and whose
  // variables are `vars`: the whole variable, an element, a slice, an
  // element of a record.
  bool valAssignStmt(VP::Simple_variable_assignmentContext* sa, VScope& sc,
                     VScope& fs, const std::set<std::string>& vars) {
    VP::NameContext* tn = (sa && sa->target()) ? sa->target()->name() : nullptr;
    if (tn == nullptr) return false;
    std::vector<VP::NameContext*> chain;
    nameChain(tn, chain);
    if (chain[0]->name_literal() == nullptr ||
        chain[0]->name_literal()->identifier() == nullptr)
      return false;
    const std::string id = idOf(chain[0]->name_literal()->identifier());
    // The function's own variable, not a loop parameter of that name.
    for (const VScope* p = &sc; p != &fs; p = p->parent)
      if (p->own(id)) return false;
    std::vector<Sym>* own = fs.own(id);
    Val* dst = nullptr;
    Sym* var = nullptr;
    if (vars.count(id) != 0 && own != nullptr && own->front().val) {
      var = &own->front();
      dst = var->val.get();
    } else if (own == nullptr && m_elabInImpure && fs.parent) {
      // A shared variable of the declarative part being elaborated, by
      // the impure function it calls.
      const Sym* g = fs.parent->find(id);
      if (g && g->elab && g->elab->live) dst = &g->elab->v;
    }
    if (dst == nullptr) return false;
    VRange slice;
    bool sliced = false;
    for (size_t i = 1; i < chain.size(); i++) {
      VP::NameContext* part = chain[i];
      if (sliced) return false;
      if (VP::Association_listContext* al = part->association_list()) {
        const std::vector<VP::Association_elementContext*> els =
            al->association_element();
        for (VP::Association_elementContext* ae : els) {
          Val k;
          if (ae->formal_part() || dst->kind != Val::Array) return false;
          if (!valActual(ae->actual_part(), sc, nullptr, k)) {
            if (els.size() != 1 ||
                !valActualRange(ae->actual_part(), sc, slice))
              return false;
            sliced = true;
            break;
          }
          if (k.kind != Val::Int) return false;
          const Val* e = valIndex(*dst, k.i);
          if (e == nullptr) return false;
          dst = const_cast<Val*>(e);
        }
      } else if (VP::Name_slice_partContext* sl = part->name_slice_part()) {
        if (!valExplicitRange(sl->explicit_range(), sc, slice)) return false;
        sliced = true;
      } else if (part->suffix()) {
        if (dst->kind != Val::Record) return false;
        const auto it = std::find(dst->names.begin(), dst->names.end(),
                                  idOf(part->suffix()));
        if (it == dst->names.end()) return false;
        dst = &dst->elems[static_cast<size_t>(it - dst->names.begin())];
      } else {
        return false;
      }
    }
    Val rhs;
    if (sliced) {
      const Val* cur = dst;
      Val like;
      if (!valSlice(cur, like, slice) ||
          !valExpr(sa->expression(), sc, &like, rhs) ||
          rhs.kind != Val::Array || rhs.elems.size() != like.elems.size())
        return false;
      if (like.elems.empty()) return true;
      Val* first = const_cast<Val*>(valIndex(*dst, slice.l));
      for (size_t k = 0; k < rhs.elems.size(); k++)
        if (!valAssign(first[k], rhs.elems[k])) return false;
      return true;
    }
    // The value is computed before any of the target changes.
    if (!valExpr(sa->expression(), sc, dst, rhs) || !valAssign(*dst, rhs))
      return false;
    if (var && dst == var->val.get() && dst->kind == Val::Int) {
      var->hasValue = true;
      var->value = dst->i;
    }
    return true;
  }

  // Interprets `stmts` in `sc`, a region nested in the function's own
  // `fs`, whose variables are `vars` and whose result is of the subtype of
  // `retProto`.
  EvalFlow evalStmts(const std::vector<VP::Sequential_statementContext*>& stmts,
                     VScope& sc, VScope& fs, const std::set<std::string>& vars,
                     const Val& retProto, Val& result) {
    for (VP::Sequential_statementContext* st : stmts) {
      if (!valStep()) return EvalFlow::Fail;
      if (st->null_statement()) continue;
      if (auto rs = st->return_statement()) {
        VP::Conditional_or_unaffected_expressionContext* ce =
            rs->conditional_or_unaffected_expression();
        if (ce == nullptr || ce->expression_or_unaffected().size() != 1 ||
            !ce->condition().empty() ||
            ce->expression_or_unaffected(0)->expression() == nullptr ||
            !valExpr(ce->expression_or_unaffected(0)->expression(), sc,
                     &retProto, result))
          return EvalFlow::Fail;
        return EvalFlow::Return;
      }
      if (auto va = st->variable_assignment_statement()) {
        if (!valAssignStmt(va->simple_variable_assignment(), sc, fs, vars))
          return EvalFlow::Fail;
        continue;
      }
      if (auto is = st->if_statement()) {
        const size_t nc = is->condition().size();
        const size_t nseq = is->sequence_of_statements().size();
        size_t taken = nseq;
        for (size_t k = 0; k < nc && taken == nseq; k++) {
          bool c = false;
          if (!valCond(is->condition(k)->expression(), sc, c))
            return EvalFlow::Fail;
          if (c) taken = k;
        }
        if (taken == nseq && nseq > nc) taken = nc;  // else
        if (taken < nseq) {
          const EvalFlow f = evalStmts(
              is->sequence_of_statements(taken)->sequential_statement(), sc, fs,
              vars, retProto, result);
          if (f != EvalFlow::Next) return f;
        }
        continue;
      }
      if (auto cs = st->case_statement()) {
        // The alternative whose choices hold the value of the selector.
        Val sel;
        if (!cs->QUESTIONMARK().empty() ||
            !valExpr(cs->expression(), sc, nullptr, sel))
          return EvalFlow::Fail;
        VP::Case_statement_alternativeContext* taken = nullptr;
        for (VP::Case_statement_alternativeContext* alt :
             cs->case_statement_alternative()) {
          for (VP::ChoiceContext* ch : alt->choices()->choice()) {
            if (ch->KW_OTHERS()) {
              taken = alt;
              break;
            }
            Val c;
            bool isValue = false;
            if (!valChoice(ch, sc, &sel, c, isValue)) return EvalFlow::Fail;
            if (isValue) {
              bool eq = false;
              if (!valEqual(sel, c, eq)) return EvalFlow::Fail;
              if (eq) taken = alt;
            } else {
              VRange d;
              int64_t pos = 0;
              if (!valDiscreteRange(ch->discrete_range(), sc, d) ||
                  !valPos(sel, nullptr, pos) || sel.kind != Val::Int)
                return EvalFlow::Fail;
              if (d.length() > 0 && pos >= std::min(d.l, d.r) &&
                  pos <= std::max(d.l, d.r))
                taken = alt;
            }
            if (taken) break;
          }
          if (taken) break;
        }
        if (taken == nullptr) return EvalFlow::Fail;
        const EvalFlow f =
            evalStmts(taken->sequence_of_statements()->sequential_statement(),
                      sc, fs, vars, retProto, result);
        if (f != EvalFlow::Next) return f;
        continue;
      }
      if (auto ls = st->loop_statement()) {
        VP::Iteration_schemeContext* scheme = ls->iteration_scheme();
        const std::vector<VP::Sequential_statementContext*> body =
            ls->sequence_of_statements()->sequential_statement();
        if (scheme && scheme->parameter_specification()) {
          VP::Parameter_specificationContext* ps =
              scheme->parameter_specification();
          VRange d;
          if (!valDiscreteRange(ps->discrete_range(), sc, d))
            return EvalFlow::Fail;
          for (int64_t i = d.l; d.down ? i >= d.r : i <= d.r;
               d.down ? i-- : i++) {
            if (!valStep()) return EvalFlow::Fail;
            VScope lsc;
            lsc.parent = &sc;
            lsc.fullName = sc.fullName;
            addLocal(lsc, idOf(ps->identifier()), vInt(i));
            const EvalFlow f = evalStmts(body, lsc, fs, vars, retProto, result);
            if (f == EvalFlow::Exit) break;
            if (f == EvalFlow::Return || f == EvalFlow::Fail) return f;
          }
          continue;
        }
        for (;;) {
          if (!valStep()) return EvalFlow::Fail;
          if (scheme) {
            bool c = false;
            if (!valCond(scheme->condition()->expression(), sc, c))
              return EvalFlow::Fail;
            if (!c) break;
          }
          const EvalFlow f = evalStmts(body, sc, fs, vars, retProto, result);
          if (f == EvalFlow::Exit) break;
          if (f == EvalFlow::Return || f == EvalFlow::Fail) return f;
        }
        continue;
      }
      if (st->exit_statement() || st->next_statement()) {
        VP::ConditionContext* when = st->exit_statement()
                                         ? st->exit_statement()->condition()
                                         : st->next_statement()->condition();
        // A label may name an outer loop: not followed here.
        if (st->exit_statement() ? st->exit_statement()->label() != nullptr
                                 : st->next_statement()->label() != nullptr)
          return EvalFlow::Fail;
        bool c = true;
        if (when && !valCond(when->expression(), sc, c)) return EvalFlow::Fail;
        if (c)
          return st->exit_statement() ? EvalFlow::Exit : EvalFlow::Continue;
        continue;
      }
      if (auto as = st->assertion_statement()) {
        // An assertion that holds does nothing; one that fails may stop
        // the elaboration, which is not a value.
        bool c = false;
        if (!valCond(as->assertion()->condition()->expression(), sc, c) || !c)
          return EvalFlow::Fail;
        continue;
      }
      if (auto rp = st->report_statement()) {
        // A report computes nothing; one of severity error or failure may
        // stop the elaboration.
        if (rp->expression().size() > 1) {
          Val sev;
          if (!valExpr(rp->expression(1), sc, nullptr, sev) ||
              sev.kind != Val::Int || sev.i > 1)
            return EvalFlow::Fail;
        }
        continue;
      }
      return EvalFlow::Fail;
    }
    return EvalFlow::Next;
  }

  // ------------------------------------------------------------ building
  ref_obj* refTo(const std::string& name, const Sym* sy, Ctx* c, VScope& sc) {
    ref_obj* r = loc(s.MakeRef_obj(), c);
    r->VpiName(name);
    r->VpiFullName(sc.fullName + "." + name);
    if (sy) r->Actual_group(sy->obj);
    return r;
  }

  expr* enumRef(const std::string& name, const Sym& sy, Ctx* c, VScope& sc) {
    ref_obj* r = refTo(name, &sy, c, sc);
    if (sy.ts) r->Typespec(refTs(sy.ts, r));
    return r;
  }

  // The result type the context of an expression requires (LRM 12.5): an
  // assignment's target, a return statement's function, a qualified
  // expression's type mark.  It tells apart the overloads of a call that
  // differ only in their result type, and is read by the call that is the
  // whole expression -- the same tokens -- and by nothing inside it.
  struct WantedResult {
    const antlr4::Token* start = nullptr;
    const antlr4::Token* stop = nullptr;
    std::string family;
  };
  WantedResult m_wanted;

  // `x` built where a value of type family `family` is required.
  expr* buildExprAs(VP::ExpressionContext* x, const std::string& family,
                    VScope& sc) {
    if (x == nullptr || family.empty() || family.front() == '#')
      return buildExpr(x, sc);
    const WantedResult saved = m_wanted;
    m_wanted = {x->getStart(), x->getStop(), family};
    expr* r = buildExpr(x, sc);
    m_wanted = saved;
    return asContextType(r, family);
  }

  // The result type family required of the call written `c`, else "".
  std::string wantedResultOf(const Ctx* c) const {
    if (c && m_wanted.start == c->getStart() && m_wanted.stop == c->getStop())
      return m_wanted.family;
    return "";
  }

  expr* buildExpr(VP::ExpressionContext* e, VScope& sc) {
    if (e == nullptr) return nullptr;
    if (e->COND_OP()) {
      return applyOperator("??", vpiConditionOperatorOp,
                           buildPrimary(e->primary(), sc), nullptr, e, sc);
    }
    if (e->expression().size() == 2) {
      expr* a = buildExpr(e->expression(0), sc);
      expr* b = buildExpr(e->expression(1), sc);
      int type = 0;
      std::string symbol;
      if (e->relational_operator()) {
        symbol = lower(e->relational_operator()->getText());
        type = relationalOp(symbol);
      } else if (e->logical_operator()) {
        symbol = lower(e->logical_operator()->getText());
        type = logicalOp(symbol);
      } else if (e->shift_operator()) {
        symbol = lower(e->shift_operator()->getText());
        type = shiftOp(symbol);
      }
      return applyOperator(symbol, type, a, b, e, sc);
    }
    return buildSimple(e->simple_expression(), sc);
  }

  // `a & b`.
  static bool concatenation(VP::Simple_expressionContext* e) {
    return e->adding_operator() != nullptr &&
           e->multiplying_operator() == nullptr &&
           e->adding_operator()->getText() == "&" && e->primary().empty() &&
           e->simple_expression().size() == 2;
  }

  // `t0 & t1 & ... & tn`, which the grammar nests to the left: what
  // buildSimple() makes of it one level at a time -- the same objects, made
  // in the same order -- with the operands gathered once.  Each level makes
  // a concatenation of all the operands so far (see binOp()), and copying
  // them from one level to the next is quadratic in time and in memory
  // (16384 terms: 3 GB).  Only the last one is part of the design, so the
  // others are left without operands: this is for a database written with
  // the collection that drops them, or for a probe, which drops everything.
  expr* buildConcatChain(VP::Simple_expressionContext* e, VScope& sc) {
    std::vector<VP::Simple_expressionContext*> levels;  // outermost first
    for (; concatenation(e); e = e->simple_expression(0)) levels.push_back(e);
    expr* left = buildSimple(e, sc);
    // The operands of `into`, the concatenation `left` is, not given to it
    // yet.
    std::vector<any*> operands;
    operation* into = nullptr;
    const auto close = [&]() {
      if (into == nullptr) return;
      for (any* o : operands) o->VpiParent(into);
      into->Operands()->swap(operands);
      operands.clear();
      into = nullptr;
    };
    for (auto it = levels.rbegin(); it != levels.rend(); ++it) {
      expr* b = buildSimple((*it)->simple_expression(1), sc);
      if (m_operatorAliases.count("&") != 0) {
        // An alias may bear the symbol: one level at a time.
        close();
        left = applyOperator("&", vpiConcatOp, left, b, *it, sc);
        continue;
      }
      operation* op = makeOp(vpiConcatOp, *it);
      // As binOp(): the operands of a concatenation, not the concatenation.
      const auto add = [&](expr* x) {
        operation* sub = any_cast<operation*>(x);
        if (sub && sub->VpiOpType() == vpiConcatOp) {
          for (any* o : *sub->Operands())
            if (o != nullptr) {
              o->VpiParent(op);
              operands.push_back(o);
            }
        } else if (x != nullptr) {
          x->VpiParent(op);
          operands.push_back(x);
        }
      };
      if (into == nullptr) add(left);
      add(b);
      into = op;
      left = op;
    }
    close();
    return left;
  }

  expr* buildSimple(VP::Simple_expressionContext* e, VScope& sc) {
    if (e == nullptr) return nullptr;
    if (!e->primary().empty()) {
      expr* a = buildPrimary(e->primary(0), sc);
      if (e->primary().size() == 2)
        return applyOperator("**", vpiPowerOp, a,
                             buildPrimary(e->primary(1), sc), e, sc);
      return a;
    }
    if (e->simple_expression().size() == 2) {
      if (concatenation(e) && (m_garbageCollected || m_probe))
        return buildConcatChain(e, sc);
      expr* a = buildSimple(e->simple_expression(0), sc);
      expr* b = buildSimple(e->simple_expression(1), sc);
      int type = 0;
      std::string symbol;
      if (e->multiplying_operator()) {
        symbol = lower(e->multiplying_operator()->getText());
        type = multiplyingOp(symbol);
      } else if (e->adding_operator()) {
        symbol = lower(e->adding_operator()->getText());
        type = addingOp(symbol);
      }
      return applyOperator(symbol, type, a, b, e, sc);
    }
    expr* a = buildSimple(e->simple_expression(0), sc);
    if (e->sign())
      return applyOperator(e->sign()->getText(),
                           e->sign()->getText() == "-" ? vpiMinusOp : vpiPlusOp,
                           a, nullptr, e, sc);
    if (e->KW_ABS()) return applyOperator("abs", vpiAbsOp, a, nullptr, e, sc);
    if (e->KW_NOT())
      return applyOperator("not", vpiBitNegOp, a, nullptr, e, sc);
    if (e->logical_operator()) {
      const std::string symbol = lower(e->logical_operator()->getText());
      return applyOperator(symbol, unaryLogicalOp(symbol), a, nullptr, e, sc);
    }
    return a;
  }

  expr* buildNumeric(VP::Numeric_literalContext* n, VScope& sc) {
    antlr4::tree::TerminalNode* tok =
        n->DECIMAL_LITERAL() ? n->DECIMAL_LITERAL() : n->BASED_LITERAL();
    if (tok == nullptr) return buildName(n->name(), sc);
    const std::string text = tok->getText();
    int64_t v = 0;
    bool isReal = false;
    bool ok = n->DECIMAL_LITERAL() ? parseDecimal(text, v, isReal)
                                   : parseBased(text, v, isReal);
    if (n->name()) {
      // A physical literal (10 ns): kept with its unit.
      constant* k = makeConst((isReal ? "REAL:" : "UINT:") + text, 64,
                              vpiTimeConst, n->getText(), n);
      return k;
    }
    // An integer literal beyond 64 bits.
    if (!ok && !isReal) return unsupportedExpr(n);
    if (!ok) {
      std::string t = text;
      t.erase(std::remove(t.begin(), t.end(), '_'), t.end());
      return makeConst("REAL:" + t, 64, vpiRealConst, text, n);
    }
    constant* k = intConst(v, n);
    k->VpiDecompile(text);
    return k;
  }

  expr* buildPrimary(VP::PrimaryContext* p, VScope& sc) {
    if (p == nullptr) return nullptr;
    if (p->numeric_literal()) return buildNumeric(p->numeric_literal(), sc);
    if (p->BIT_STRING_LITERAL())
      return bitStringLiteral(p->BIT_STRING_LITERAL()->getText(), p);
    if (p->aggregate()) return buildAggregate(p->aggregate(), sc);
    if (VP::Qualified_expressionContext* q = p->qualified_expression())
      return buildQualified(q, sc);
    if (p->KW_NULL()) return makeConst("UINT:0", 0, vpiNullConst, "null", p);
    if (VP::AllocatorContext* al = p->allocator()) {
      // new t, new t(1 to n), new t'(value)
      operation* op = makeOp(vpiVhdlNewOp, al);
      typespec* ts = nullptr;
      if (VP::Qualified_expressionContext* q = al->qualified_expression()) {
        ts = resolveType(q->type_mark()->name(), sc);
        addOperand(op, buildQualified(q, sc));
      } else {
        ts = buildSubtype(al->subtype_indication(), sc);
      }
      if (ts) op->Typespec(refTs(ts, op));
      return op;
    }
    return unsupportedExpr(p);
  }

  // T'(x): the type of an aggregate or expression, as a cast.
  expr* buildQualified(VP::Qualified_expressionContext* q, VScope& sc) {
    operation* op = makeOp(vpiCastOp, q);
    typespec* ts = resolveType(q->type_mark()->name(), sc);
    op->Typespec(refTs(ts, op));
    m_aggIndexType = indexTypeOf(ts);
    // t'(x): x is of type t.
    const WantedResult saved = m_wanted;
    if (const std::vector<VP::Element_associationContext*> els =
            q->aggregate()->element_association();
        els.size() == 1 && els[0]->choices() == nullptr)
      m_wanted = {els[0]->expression()->getStart(),
                  els[0]->expression()->getStop(),
                  family(typeMarkName(q->type_mark()->name()))};
    addOperand(op, buildAggregate(q->aggregate(), sc));
    m_wanted = saved;
    m_aggIndexType = nullptr;
    return op;
  }

  // The index type of the aggregate about to be built, when its type is
  // written (a qualified expression): what tells a character literal used
  // as a choice from an enumeration literal of the same spelling.
  const typespec* m_aggIndexType = nullptr;

  // The position of a value of type character written as a bound or a
  // choice: a graphic character literal, one of the names of the other
  // characters (LRM 16.3, package standard), or an expression that folds.
  bool characterPos(antlr4::ParserRuleContext* c, VScope& sc, int64_t& v) {
    const std::string text = c->getText();
    if (text.size() == 3 && text.front() == '\'' && text.back() == '\'') {
      v = static_cast<unsigned char>(text[1]);
      return true;
    }
    static const char* const kNames[] = {
        "nul", "soh", "stx", "etx", "eot", "enq", "ack", "bel",
        "bs",  "ht",  "lf",  "vt",  "ff",  "cr",  "so",  "si",
        "dle", "dc1", "dc2", "dc3", "dc4", "nak", "syn", "etb",
        "can", "em",  "sub", "esc", "fsp", "gsp", "rsp", "usp"};
    const std::string name = lower(text);
    for (int64_t k = 0; k < 32; k++)
      if (name == kNames[k]) {
        v = k;
        return true;
      }
    if (name == "del") {
      v = 127;
      return true;
    }
    if (name.size() == 4 && name[0] == 'c' && parseUnsigned(name.substr(1), v))
      return v >= 128 && v <= 159;
    if (name == "character'high" || name == "character'right") {
      v = 255;
      return true;
    }
    if (name == "character'low" || name == "character'left") {
      v = 0;
      return true;
    }
    return false;
  }

  // A choice of an aggregate indexed by character: the positions it names.
  bool characterChoice(VP::ChoiceContext* ch, VScope& sc, int64_t& from,
                       int64_t& to) {
    VP::Discrete_rangeContext* dr = ch->discrete_range();
    if (dr && dr->range() && dr->range()->explicit_range()) {
      VP::Explicit_rangeContext* er = dr->range()->explicit_range();
      return characterPos(er->simple_expression(0), sc, from) &&
             characterPos(er->simple_expression(1), sc, to);
    }
    if (!characterPos(ch, sc, from)) return false;
    to = from;
    return true;
  }

  // 'a' to 'e', a range whose bounds are literals of type character alone:
  // of no enumeration type that is visible -- nor of bit, nor of std_ulogic
  // where it is declared.
  bool characterRange(VP::Discrete_rangeContext* dr, VScope& sc, int64_t& from,
                      int64_t& to) {
    VP::Explicit_rangeContext* er =
        (dr && dr->range()) ? dr->range()->explicit_range() : nullptr;
    if (er == nullptr) return false;
    const bool logic = sc.find("std_ulogic") != nullptr;
    for (size_t k = 0; k < 2; k++) {
      const std::string text = er->simple_expression(k)->getText();
      if (text.size() != 3 || text.front() != '\'' || text.back() != '\'' ||
          text[1] == '0' || text[1] == '1' ||
          (logic && logicChar(text[1]) != 0))
        return false;
      if (const std::vector<Sym>* syms = sc.findAll(text))
        for (const Sym& sy : *syms)
          if (sy.kind == Sym::EnumLit) return false;
    }
    return characterPos(er->simple_expression(0), sc, from) &&
           characterPos(er->simple_expression(1), sc, to);
  }

  // An index or a named choice of an aggregate.
  // The most elements a range choice is expanded to.
  static constexpr int64_t kMaxRangeChoice = 1 << 16;

  // A discrete range that is the name of a scalar (sub)type: `natural`,
  // `subtype idx is integer range 0 to 3`, an enumeration type.
  bool scalarTypeMark(VP::Discrete_rangeContext* dr, VScope& sc) {
    VP::Subtype_indicationContext* si = dr->subtype_indication();
    if (si == nullptr || si->resolution_indication()) return false;
    if (si->constraint())
      return si->constraint()->range_constraint() != nullptr;
    VP::NameContext* n = si->type_mark()->name();
    if (n->name() != nullptr || n->name_literal() == nullptr ||
        n->name_literal()->identifier() == nullptr)
      return false;
    const Sym* sy = sc.find(idOf(n->name_literal()->identifier()));
    if (sy == nullptr || sy->kind != Sym::Type) return false;
    return sy->subRange != nullptr || any_cast<int_typespec*>(sy->ts) ||
           any_cast<integer_typespec*>(sy->ts) ||
           any_cast<enum_typespec*>(sy->ts);
  }

  // A choice read as a discrete range that is a bare identifier.
  static bool bareIdChoice(VP::ChoiceContext* ch) {
    VP::Discrete_rangeContext* dr = ch->discrete_range();
    VP::Subtype_indicationContext* si = dr ? dr->subtype_indication() : nullptr;
    if (si == nullptr || si->constraint() || si->resolution_indication())
      return false;
    VP::NameContext* n = si->type_mark()->name();
    return n->name() == nullptr && n->name_literal() != nullptr &&
           n->name_literal()->identifier() != nullptr;
  }

  // The constant bounds of a range choice, if it has them and is not too big.
  bool constantChoiceRange(VP::Discrete_rangeContext* dr, VScope& sc,
                           int64_t& left, int64_t& right) {
    // A range (`lo to hi`, `x'range`), or the name of a scalar subtype,
    // which stands for its range (LRM 9.3.3.3).  The name of any other type
    // is no index set: it is the element of a record that bears it.
    if (dr->range() == nullptr) {
      VP::NameContext* prefix = nullptr;
      std::string attr;
      Ctx* at = nullptr;
      int64_t dim = 1;
      if (!rangeAttribute(dr, sc, prefix, attr, at, dim) &&
          !scalarTypeMark(dr, sc))
        return false;
    }
    std::vector<range*> rs;
    if (!buildDiscreteRange(dr, sc, rs) || rs.size() != 1) return false;
    if (!constValue(rs[0]->Left_expr(), left) ||
        !constValue(rs[0]->Right_expr(), right))
      return false;
    const int64_t lo = std::min(left, right), hi = std::max(left, right);
    return hi - lo < kMaxRangeChoice;
  }

  tagged_pattern* indexedPattern(Ctx* c, int64_t index, expr* value) {
    tagged_pattern* tp = loc(s.MakeTagged_pattern(), c);
    value->VpiParent(tp);
    tp->Pattern(value);
    integer_typespec* it = loc(s.MakeInteger_typespec(), c);
    it->VpiParent(tp);
    tp->VpiName(std::to_string(index));
    tp->Typespec(refTs(it, tp));
    return tp;
  }

  tagged_pattern* taggedPattern(VP::ChoiceContext* ch, expr* value,
                                VScope& sc) {
    tagged_pattern* tp = loc(s.MakeTagged_pattern(), ch);
    value->VpiParent(tp);
    tp->Pattern(value);
    if (ch->KW_OTHERS()) {
      string_typespec* st = loc(s.MakeString_typespec(), ch);
      st->VpiParent(tp);
      st->VpiName("default");
      tp->Typespec(refTs(st, tp));
      return tp;
    }
    const std::string text = idOf(ch);
    int64_t idx;
    if (VP::NameContext* n = choiceName(ch, sc)) {
      if (evalName(n, sc, idx)) {
        // An enumeration literal or a constant index.
        integer_typespec* it = loc(s.MakeInteger_typespec(), ch);
        it->VpiParent(tp);
        tp->VpiName(std::to_string(idx));
        tp->Typespec(refTs(it, tp));
        return tp;
      }
    }
    if (ch->simple_expression() &&
        evalSimple(ch->simple_expression(), sc, idx)) {
      integer_typespec* it = loc(s.MakeInteger_typespec(), ch);
      it->VpiParent(tp);
      tp->VpiName(std::to_string(idx));
      tp->Typespec(refTs(it, tp));
      return tp;
    }
    // A record element name.
    string_typespec* st = loc(s.MakeString_typespec(), ch);
    st->VpiParent(tp);
    st->VpiName(text);
    tp->VpiName(text);
    tp->Typespec(refTs(st, tp));
    return tp;
  }

  // (hi downto lo => v) whose bounds do not fold, as in numeric_std's
  // `(L_LENGTH-1 downto R'length => '0')`: v replicated hi-lo+1 times.
  expr* replication(const std::vector<VP::Element_associationContext*>& els,
                    VScope& sc) {
    if (els.size() != 1 || els[0]->choices() == nullptr ||
        els[0]->choices()->choice().size() != 1)
      return nullptr;
    VP::ChoiceContext* ch = els[0]->choices()->choice(0);
    VP::Discrete_rangeContext* dr = ch->discrete_range();
    if (dr == nullptr || choiceName(ch, sc) != nullptr) return nullptr;
    // lo to hi, or the name of a subtype declared with such a range.
    VScope* rsc = &sc;
    VP::Explicit_rangeContext* er =
        dr->range() ? dr->range()->explicit_range()
        : (dr->subtype_indication() &&
           dr->subtype_indication()->constraint() == nullptr &&
           dr->subtype_indication()->resolution_indication() == nullptr)
            ? subtypeRangeCtx(dr->subtype_indication()->type_mark()->name(), sc,
                              rsc)
            : nullptr;
    if (er == nullptr) return nullptr;
    int64_t from = 0, to = 0;
    if (constantChoiceRange(dr, sc, from, to)) return nullptr;
    expr* l = foldedSimple(er->simple_expression(0), *rsc);
    expr* r = foldedSimple(er->simple_expression(1), *rsc);
    const bool downto = er->direction()->KW_DOWNTO() != nullptr;
    expr* hi = downto ? l : r;
    expr* lo = downto ? r : l;
    expr* count =
        binOp(vpiAddOp, binOp(vpiSubOp, hi, lo, ch), intConst(1, ch), ch);
    operation* cat = makeOp(vpiConcatOp, ch);
    addOperand(cat, buildExpr(els[0]->expression(), sc));
    operation* mc = makeOp(vpiMultiConcatOp, ch);
    addOperand(mc, count);
    addOperand(mc, cat);
    return mc;
  }

  expr* buildAggregate(VP::AggregateContext* a, VScope& sc) {
    const std::vector<VP::Element_associationContext*> els =
        a->element_association();
    const bool charIndexed =
        m_aggIndexType != nullptr && m_aggIndexType == builtinType("character");
    m_aggIndexType = nullptr;
    // (x): a parenthesized expression.
    if (els.size() == 1 && els[0]->choices() == nullptr)
      return buildExpr(els[0]->expression(), sc);
    if (expr* rep = replication(els, sc)) return rep;
    operation* op = makeOp(vpiAssignmentPatternOp, a);
    // A positional aggregate is in the order of its type already: of the
    // elements of an array as of those of a record.  Said so, the
    // elaborator does not order it again -- which it does by the fields of
    // the record an array's ELEMENTS are, and eight records then do not
    // fit a record of four fields.
    bool positional = true;
    for (VP::Element_associationContext* el : els) {
      if (el->choices() == nullptr) {
        addOperand(op, buildExpr(el->expression(), sc));
        continue;
      }
      positional = false;
      for (VP::ChoiceContext* ch : el->choices()->choice()) {
        if (int64_t from = 0, to = 0;
            charIndexed && characterChoice(ch, sc, from, to)) {
          // 'a' => v, 'c' to 'z' => v, NUL to '`' => v: one element per
          // character, at its position in type character.
          expr* value = buildExpr(el->expression(), sc);
          const int64_t lo = std::min(from, to), hi = std::max(from, to);
          for (int64_t i = lo; i <= hi; ++i)
            addOperand(op, indexedPattern(ch, i, i == lo ? value : dup(value)));
          continue;
        }
        if (ch->discrete_range() && choiceName(ch, sc) == nullptr) {
          // `lo to hi => v`: one indexed element per position.
          int64_t from = 0, to = 0;
          if (!constantChoiceRange(ch->discrete_range(), sc, from, to)) {
            // `cbv => v` where cbv is also the name of a type that is no
            // index set: the element cbv of a record.
            if (bareIdChoice(ch) && !scalarTypeMark(ch->discrete_range(), sc))
              addOperand(
                  op, taggedPattern(ch, buildExpr(el->expression(), sc), sc));
            else
              unsupported(ch, ErrorDefinition::UHDM_UNSUPPORTED_EXPR);
            continue;
          }
          // The value is built once; the other positions get copies.
          expr* value = buildExpr(el->expression(), sc);
          const int64_t lo = std::min(from, to), hi = std::max(from, to);
          for (int64_t i = lo; i <= hi; ++i)
            addOperand(op, indexedPattern(ch, i, i == lo ? value : dup(value)));
          continue;
        }
        addOperand(op, taggedPattern(ch, buildExpr(el->expression(), sc), sc));
      }
    }
    if (positional) op->VpiFlattened(true);
    return op;
  }

  // An actual parameter as written: the formal it names, if any.
  struct Actual {
    std::string formal;
    expr* x = nullptr;
  };

  std::vector<Actual> buildActuals(VP::Association_listContext* al, VScope& sc,
                                   any* parent) {
    std::vector<Actual> actuals;
    if (al == nullptr) return actuals;
    for (VP::Association_elementContext* ae : al->association_element()) {
      Actual a;
      a.x = buildActual(ae->actual_part(), sc);
      if (a.x) a.x->VpiParent(parent);
      if (ae->formal_part())
        a.formal = typeMarkName(ae->formal_part()->name(0));
      actuals.push_back(a);
    }
    return actuals;
  }

  // Actual parameters, in the order of the formals when they are named.
  VectorOfany* buildArgs(VP::Association_listContext* al, const Sym* callee,
                         VScope& sc, any* parent) {
    return orderArgs(buildActuals(al, sc, parent), callee);
  }

  VectorOfany* orderArgs(const std::vector<Actual>& actuals,
                         const Sym* callee) {
    VectorOfany* args = s.MakeAnyVec();
    const std::vector<std::string> formalNames =
        callee ? callee->formalNames : std::vector<std::string>{};
    std::vector<expr*> byPos(formalNames.size(), nullptr);
    std::vector<expr*> positional;
    for (const Actual& a : actuals) {
      if (!a.formal.empty() && !formalNames.empty()) {
        auto it = std::find(formalNames.begin(), formalNames.end(), a.formal);
        if (it != formalNames.end()) {
          byPos[it - formalNames.begin()] = a.x;
          continue;
        }
      }
      positional.push_back(a.x);
    }
    size_t p = 0;
    for (size_t k = 0; k < byPos.size() && p < positional.size(); k++)
      if (byPos[k] == nullptr) byPos[k] = positional[p++];
    for (; p < positional.size(); p++) byPos.push_back(positional[p]);
    // An actual is a value of its formal's type: a character literal bound
    // to a character formal is a character.
    if (callee && callee->formalTypes.size() == formalNames.size())
      for (size_t k = 0; k < formalNames.size() && k < byPos.size(); k++)
        asContextType(byPos[k], family(callee->formalTypes[k]));
    for (expr* x : byPos)
      if (x) args->push_back(x);
    return args;
  }

  expr* buildActual(VP::Actual_partContext* ap, VScope& sc) {
    if (ap == nullptr) return nullptr;
    if (ap->name()) {
      // n(x): a type conversion (#4408), a call -- or an index of an
      // object, which the grammar reads the same way: std_logic_vector(r(1)),
      // s(i) in resolution_table(result, s(i)).  Built as the name it is.
      return buildName(actualAsName(ap), sc);
    }
    return buildDesignator(ap->actual_designator(), sc);
  }

  // The actual part `n(x)` as the name `n(x)`: n with an index list of one
  // element, the designator x.  The grammar reads `n(x)` in an association
  // list as the conversion n of the designator x (LRM 6.5.7.1) whatever n
  // denotes, so it was bound as one more call when n was an object, or a
  // selected name (`rec.arr`, `pkg.f`) the conversion looked up by its last
  // identifier.  The parse tree is left as it is: the new nodes point into
  // it, it does not point to them.
  VP::NameContext* actualAsName(VP::Actual_partContext* ap) {
    auto [it, fresh] = m_actualNames.emplace(ap, nullptr);
    if (!fresh) return it->second;
    auto own = [&](auto* ctx) {
      m_syntheticCtx.emplace_back(ctx);
      return ctx;
    };
    VP::Actual_designatorContext* ad = ap->actual_designator();
    const size_t state = ap->invokingState;
    auto* nm = own(new VP::NameContext(nullptr, state));
    auto* al = own(new VP::Association_listContext(nm, state));
    auto* ae = own(new VP::Association_elementContext(al, state));
    auto* inner = own(new VP::Actual_partContext(ae, state));
    // Up from the new nodes is the actual part they stand for.
    nm->parent = ap;
    nm->start = ap->getStart();
    nm->stop = ap->getStop();
    nm->children = {ap->name(), al};
    al->start = ap->LPAREN()->getSymbol();
    al->stop = ap->RPAREN()->getSymbol();
    al->children = {ap->LPAREN(), ae, ap->RPAREN()};
    ae->start = inner->start = ad->getStart();
    ae->stop = inner->stop = ad->getStop();
    ae->children = {inner};
    inner->children = {ad};
    return it->second = nm;
  }

  // id(x), the conversion of an association element (LRM 6.5.7.1).
  expr* convert(const std::string& id, expr* x, Ctx* c, VScope& sc) {
    // v.f(x): a method of the protected type of v as the conversion
    // function (a shared variable's function; LRM 6.5.7.1 allows any
    // function of one parameter).  p.f, p no such object: the f p selects.
    if (const size_t dot = id.find('.'); dot != std::string::npos) {
      const std::string obj = id.substr(0, dot);
      const std::string method = id.substr(dot + 1);
      const std::vector<Sym>* osyms = sc.findAll(obj);
      Protected* pt = (osyms && !osyms->empty())
                          ? protectedOfObject(osyms->front().ts)
                          : nullptr;
      if (pt == nullptr) return convert(method, x, c, sc);
      const std::vector<Sym>* msyms = pt->scope.findAll(method);
      if (msyms == nullptr || msyms->empty() ||
          msyms->front().kind != Sym::Subprogram)
        return unsupportedExpr(c);
      method_func_call* fc = loc(s.MakeMethod_func_call(), c);
      fc->VpiName(method);
      ref_obj* prefix = refTo(obj, &osyms->front(), c, sc);
      prefix->VpiParent(fc);
      fc->Prefix(prefix);
      std::vector<Actual> actuals(1);
      actuals[0].x = x;
      if (x) x->VpiParent(fc);
      const Sym* sy = pickSubprogram(msyms, actuals, method, sc);
      if (sy) fc->Function(any_cast<function*>(sy->obj));
      fc->Tf_call_args(orderArgs(actuals, sy));
      return fc;
    }
    typespec* ts = nullptr;
    if (const std::vector<Sym>* syms = sc.findAll(id)) {
      for (const Sym& sy : *syms)
        if (sy.kind == Sym::Type) ts = sy.ts;
    } else {
      ts = builtinValueType(id);
    }
    if (ts != nullptr) {
      operation* op = makeOp(vpiCastOp, c);
      op->Typespec(refTs(ts, op));
      if (x) addOperand(op, x);
      return op;
    }
    // f(x): a conversion function applied to the actual -- or any call of
    // one argument inside another call's arguments, which parses the
    // same way: bound like any other call.
    func_call* fc = loc(s.MakeFunc_call(), c);
    fc->VpiName(id);
    std::vector<Actual> actuals(1);
    actuals[0].x = x;
    if (actuals[0].x) actuals[0].x->VpiParent(fc);
    const Sym* sy = pickSubprogram(sc.findAll(id), actuals, id, sc);
    bindFunction(fc, sy);
    fc->Tf_call_args(orderArgs(actuals, sy));
    return fc;
  }

  expr* buildDesignator(VP::Actual_designatorContext* ad, VScope& sc) {
    if (ad == nullptr || ad->KW_OPEN()) return nullptr;
    if (ad->expression()) return buildExpr(ad->expression(), sc);
    if (ad->subtype_indication()) {
      // A bare name parsed as a subtype indication.
      VP::Subtype_indicationContext* si = ad->subtype_indication();
      if (si->constraint() == nullptr && si->resolution_indication() == nullptr)
        return buildName(si->type_mark()->name(), sc);
    }
    return unsupportedExpr(ad);
  }

  // The overload a call designates (LRM 12.5): among the visible
  // subprograms of that name, the first whose formal types the actuals fit,
  // else the first of the right arity, else the first.  A subprogram
  // overloads one of another signature in an enclosing scope or a used
  // package instead of hiding it (LRM 4.5.2), so a simple name sees every
  // declaration of it visible from here: an architecture's `from_slv(x)`
  // calling the package's `from_slv(x, w)` was bound to itself, and its
  // evaluation recursed until the stack ran out (nvc's issue1171).  A
  // selected name (pkg.f) keeps the candidates of its own package.
  // `wanted`, when the context requires a result type (wantedResultOf):
  // of the overloads the actuals fit, the first that returns that type.  A
  // package's `pop(q : queue_t) return msg_t` calling `pop(q)` for an
  // integer is otherwise bound to itself (VUnit com_types_pkg), and the
  // evaluation of that recursion ran out of memory.
  // Binds a call to the subprogram `sy` designates.  A declaration whose
  // body comes later has no function yet: the call waits for the body.
  // Left unbound, the UHDM elaborator bound it by NAME alone, to whichever
  // overload it met (`sel(cond, 1, 0)` to the std_logic_vector `sel`).
  void bindFunction(func_call* fc, const Sym* sy) {
    if (sy == nullptr) return;
    if (sy->obj) {
      fc->Function(any_cast<function*>(sy->obj));
    } else if (sy->kind == Sym::Subprogram && sy->isFunction && sy->formals) {
      m_callsBeforeBody[sy->formals].push_back(fc);
    }
  }

  const Sym* pickSubprogram(const std::vector<Sym>* syms,
                            const std::vector<Actual>& actuals,
                            const std::string& name, const VScope& sc,
                            const std::string& wanted = "") {
    if (syms == nullptr) return nullptr;
    std::vector<const std::vector<Sym>*> sets{syms};
    if (syms == sc.findAll(name))
      for (const std::vector<Sym>* set : sc.findVisible(name))
        if (set != syms) sets.push_back(set);
    std::vector<std::string> actualTypes;
    actualTypes.reserve(actuals.size());
    for (const Actual& a : actuals) actualTypes.push_back(exprFamily(a.x));
    const Sym* first = nullptr;
    const Sym* byArity = nullptr;
    const Sym* fitting = nullptr;
    for (const std::vector<Sym>* set : sets) {
      for (const Sym& sy : *set) {
        if (sy.kind != Sym::Subprogram) continue;
        if (first == nullptr) first = &sy;
        if (sy.formalNames.size() != actuals.size()) continue;
        if (fits(sy, actuals, actualTypes)) {
          if (wanted.empty() ||
              (sy.isFunction && family(sy.returnType) == wanted))
            return &sy;
          if (fitting == nullptr) fitting = &sy;
          continue;
        }
        if (byArity == nullptr) byArity = &sy;
      }
    }
    if (fitting) return fitting;
    // maximum / minimum are predefined for every scalar type (LRM 5.2.6):
    // with no declared overload the actuals fit, the call is that one.
    // numeric_std's MAXIMUM(L, R : UNSIGNED) computes
    // MAXIMUM(L'length, R'length); bound to itself, its evaluation recursed
    // until the stack ran out.
    if (name == "maximum" || name == "minimum") return nullptr;
    return byArity ? byArity : first;
  }

  // Whether actuals of these types fit the formals of `sy`.
  bool fits(const Sym& sy, const std::vector<Actual>& actuals,
            const std::vector<std::string>& actualTypes) const {
    size_t pos = 0;
    for (size_t k = 0; k < actuals.size(); k++) {
      size_t f = pos;
      if (!actuals[k].formal.empty()) {
        auto it = std::find(sy.formalNames.begin(), sy.formalNames.end(),
                            actuals[k].formal);
        if (it == sy.formalNames.end()) return false;
        f = it - sy.formalNames.begin();
      } else {
        pos++;
      }
      if (f >= sy.formalTypes.size()) return false;
      if (!typeFits(family(sy.formalTypes[f]), actualTypes[k])) return false;
    }
    return true;
  }

  // An actual of type family `actual` fits a formal of family `formal`.
  // "" is a type not known here, "#int" an integer literal, "#char" a
  // character literal, "#str" a string literal or an aggregate.
  static bool typeFits(const std::string& formal, const std::string& actual) {
    if (actual.empty() || formal.empty()) return true;
    if (actual == "#int") return formal == "integer" || formal == "real";
    if (actual == "#char")
      return formal == "std_ulogic" || formal == "bit" || formal == "character";
    if (actual == "#str")
      return formal == "std_ulogic_vector" || formal == "unsigned" ||
             formal == "signed" || formal == "bit_vector" || formal == "string";
    return formal == actual;
  }

  // The family of a type mark: its base type, with the IEEE spellings of
  // one type made one (std_logic is a subtype of std_ulogic, natural of
  // integer), and a declared subtype its base's family.
  std::string family(std::string mark) const {
    for (int guard = 0; guard < 16; guard++) {
      auto it = m_subtypeFamily.find(mark);
      if (it == m_subtypeFamily.end() || it->second == mark) break;
      mark = it->second;
    }
    if (mark == "std_logic") return "std_ulogic";
    if (mark == "std_logic_vector") return "std_ulogic_vector";
    if (mark == "unresolved_unsigned" || mark == "u_unsigned")
      return "unsigned";
    if (mark == "unresolved_signed" || mark == "u_signed") return "signed";
    if (mark == "natural" || mark == "positive") return "integer";
    if (isFixedOrFloat(mark)) {
      if (mark.find("ufixed") != std::string::npos) return "ufixed";
      if (mark.find("sfixed") != std::string::npos) return "sfixed";
      return "float";
    }
    return mark;
  }

  // The family of a typespec: the base type it was constrained from, else
  // its own name.
  std::string tsFamily(const typespec* ts) const {
    if (ts == nullptr) return "";
    auto it = m_tsFamily.find(ts);
    if (it != m_tsFamily.end()) return it->second;
    return family(lower(ts->VpiName()));
  }

  static const typespec* typeOf(const ref_typespec* r) {
    return r ? r->Actual_typespec() : nullptr;
  }

  // The type family of an expression, as far as it is known here.
  std::string exprFamily(const any* x) const {
    if (x == nullptr) return "";
    switch (x->UhdmType()) {
      case uhdmconstant: {
        const constant* c = static_cast<const constant*>(x);
        std::string_view d = c->VpiDecompile();
        if (!d.empty() && d.front() == '\'') return "#char";
        if (!d.empty() && d.front() == '"') return "#str";
        if (c->VpiConstType() == vpiIntConst ||
            c->VpiConstType() == vpiUIntConst ||
            c->VpiConstType() == vpiDecConst)
          return "#int";
        return "";
      }
      case uhdmref_obj: {
        // The type the reference was built with (an enumeration literal's,
        // an object's), else that of what it denotes.
        const ref_obj* r = static_cast<const ref_obj*>(x);
        if (const typespec* t = typeOf(r->Typespec())) return tsFamily(t);
        const any* a = r->Actual_group();
        if (a == nullptr) return "";
        if (a->UhdmType() == uhdmenum_const)
          return a->VpiParent() && any_cast<const typespec*>(a->VpiParent())
                     ? tsFamily(any_cast<const typespec*>(a->VpiParent()))
                     : "";
        if (const io_decl* io = any_cast<const io_decl*>(a))
          return tsFamily(typeOf(io->Typespec()));
        if (const parameter* pm = any_cast<const parameter*>(a))
          return tsFamily(typeOf(pm->Typespec()));
        if (const expr* e = any_cast<const expr*>(a))
          return tsFamily(typeOf(e->Typespec()));
        if (const typespec_member* m = any_cast<const typespec_member*>(a))
          return tsFamily(typeOf(m->Typespec()));
        return "";
      }
      case uhdmhier_path: {
        // r.f: the type of its last element.
        const hier_path* hp = static_cast<const hier_path*>(x);
        if (const typespec* t = typeOf(hp->Typespec())) return tsFamily(t);
        if (hp->Path_elems() && !hp->Path_elems()->empty())
          return exprFamily(hp->Path_elems()->back());
        return "";
      }
      case uhdmfunc_call: {
        const function* f = static_cast<const func_call*>(x)->Function();
        if (f && f->Return()) return tsFamily(typeOf(f->Return()->Typespec()));
        return "";
      }
      case uhdmbit_select: {
        const any* a = static_cast<const bit_select*>(x)->Actual_group();
        const std::string base =
            a ? exprFamily(a) : std::string();  // never a select of a select
        if (base == "std_ulogic_vector" || base == "unsigned" ||
            base == "signed")
          return "std_ulogic";
        if (base == "bit_vector") return "bit";
        if (base == "string") return "character";
        return "";
      }
      case uhdmpart_select:
      case uhdmindexed_part_select: {
        const any* a = static_cast<const ref_obj*>(x)->Actual_group();
        return a ? exprFamily(a) : "";
      }
      case uhdmoperation: {
        const operation* op = static_cast<const operation*>(x);
        if (op->VpiOpType() == vpiCastOp)
          return tsFamily(typeOf(op->Typespec()));
        switch (op->VpiOpType()) {
          case vpiEqOp:
          case vpiNeqOp:
          case vpiLtOp:
          case vpiLeOp:
          case vpiGtOp:
          case vpiGeOp:
            return "boolean";
          case vpiConcatOp:
          case vpiAssignmentPatternOp:
            return "#str";
          default:
            break;
        }
        if (op->Operands())
          for (const any* o : *op->Operands()) {
            const std::string f = exprFamily(o);
            if (!f.empty() && f.front() != '#') return f;
          }
        return "";
      }
      case uhdmattribute_name: {
        // x'length and x'pos(v) are integers; so are the bounds of an
        // array object's index range, x'high / x'low / x'left / x'right.
        const attribute_name* at = static_cast<const attribute_name*>(x);
        const std::string a = lower(at->VpiName());
        if (a == "length" || a == "pos") return "integer";
        if (a == "high" || a == "low" || a == "left" || a == "right") {
          const std::string p = exprFamily(at->Prefix());
          if (p == "std_ulogic_vector" || p == "unsigned" || p == "signed" ||
              p == "bit_vector" || p == "string" || p == "ufixed" ||
              p == "sfixed" || p == "float")
            return "integer";
        }
        return "";
      }
      default:
        return "";
    }
  }

  // Whether every subprogram `name` may denote is a function without
  // parameters: f(i), written `al`, is then an index of what f returns.
  bool withoutParameters(const std::vector<Sym>* syms, const std::string& name,
                         const VScope& sc,
                         VP::Association_listContext* al) const {
    if (syms == nullptr || al == nullptr) return false;
    // f(x => 4) is no index: a call with an actual too many.
    for (VP::Association_elementContext* ae : al->association_element())
      if (ae->formal_part()) return false;
    std::vector<const std::vector<Sym>*> sets{syms};
    if (syms == sc.findAll(name))
      for (const std::vector<Sym>* set : sc.findVisible(name))
        if (set != syms) sets.push_back(set);
    for (const std::vector<Sym>* set : sets)
      for (const Sym& sy : *set)
        if (sy.kind == Sym::Subprogram &&
            (!sy.hasSignature || !sy.isFunction || !sy.formalNames.empty()))
          return false;
    return true;
  }

  // `exact`: only a subprogram whose formals the actuals fit -- the name is
  // an operator symbol, which denotes the predefined operator otherwise.
  expr* buildCall(const std::string& name, const std::vector<Sym>* syms,
                  VP::Association_listContext* al, Ctx* c, VScope& sc,
                  bool exact = false) {
    func_call* fc = loc(s.MakeFunc_call(), c);
    fc->VpiName(name);
    const std::string wanted = wantedResultOf(c);
    const std::vector<Actual> actuals = buildActuals(al, sc, fc);
    const Sym* sy = pickSubprogram(syms, actuals, name, sc, wanted);
    if (exact) {
      std::vector<std::string> types;
      types.reserve(actuals.size());
      for (const Actual& a : actuals) types.push_back(exprFamily(a.x));
      const bool known =
          std::find(types.begin(), types.end(), "") == types.end();
      if (sy && (sy->formalNames.size() != actuals.size() || !known ||
                 !fits(*sy, actuals, types)))
        sy = nullptr;
      // An operator of library ieee is the operation, as userOperator()
      // makes `a op b` (numeric_std's "+", std_logic_1164's "and", ...);
      // still bound when no operation can be built.
      const Sym* ieee = nullptr;
      if (sy && sy->obj && any_cast<const function*>(sy->obj) &&
          any_cast<const function*>(sy->obj)->VpiFullName().rfind("ieee@", 0) ==
              0)
        std::swap(sy, ieee);
      // No operator function of these operands is declared: the predefined
      // operator, which nothing declares -- what `a op b` builds.
      const bool positional =
          std::all_of(actuals.begin(), actuals.end(),
                      [](const Actual& a) { return a.formal.empty(); });
      if (sy == nullptr && known && positional &&
          (actuals.size() == 1 || actuals.size() == 2)) {
        const bool binary = actuals.size() == 2;
        if (const int t = binary ? binaryOpType(name) : unaryOpType(name))
          return applyOperator(name, t, actuals[0].x,
                               binary ? actuals[1].x : nullptr, c, sc);
      }
      if (sy == nullptr) sy = ieee;
    }
    bindFunction(fc, sy);
    // An alias of a predefined operation: a call of that operation.
    if (sy && sy->obj == nullptr && !sy->alias.empty()) fc->VpiName(sy->alias);
    fc->Tf_call_args(orderArgs(actuals, sy));
    return fc;
  }

  expr* buildAttribute(const std::string& attr, any* prefix, const typespec* ts,
                       VP::NameContext* part, VP::Association_listContext* args,
                       VScope& sc) {
    int64_t v;
    if (args == nullptr && foldAttribute(attr, ts, v)) return intConst(v, part);
    attribute_name* a = loc(s.MakeAttribute_name(), part);
    a->VpiName(attr);
    if (prefix) {
      prefix->VpiParent(a);
      a->Prefix(prefix);
    }
    if (args) {
      VectorOfexpr* xs = s.MakeExprVec();
      for (any* x : *buildArgs(args, nullptr, sc, a))
        xs->push_back(static_cast<expr*>(x));
      a->Arguments(xs);
    }
    return a;
  }

  // The index of the aliased object an index `a` of the alias stands for:
  // the same position, counted from each one's left bound.
  expr* aliasIndex(const Sym& sy, expr* a, Ctx* c) {
    const int sa = sy.aliasAr >= sy.aliasAl ? 1 : -1;
    const int st = sy.aliasTr >= sy.aliasTl ? 1 : -1;
    int64_t v;
    if (constValue(a, v))
      return intConst(sy.aliasTl + st * sa * (v - sy.aliasAl), c);
    if (sa == st && sy.aliasTl == sy.aliasAl) return a;
    operation* op = makeOp(sa == st ? vpiAddOp : vpiSubOp, c);
    if (sa == st) {  // a + (tl - al)
      addOperand(op, a);
      addOperand(op, intConst(sy.aliasTl - sy.aliasAl, c));
    } else {  // (tl + al) - a
      addOperand(op, intConst(sy.aliasTl + sy.aliasAl, c));
      addOperand(op, a);
    }
    return op;
  }

  // alias(i) and alias(hi downto lo), the alias being a static slice of a
  // plain object: the same selection of that object.  Null when it is
  // anything else.
  expr* aliasSelection(const Sym& sy,
                       const std::vector<VP::NameContext*>& chain, size_t i,
                       VScope& sc) {
    if (!sy.aliasSlice || i + 1 != chain.size()) return nullptr;
    VP::NameContext* part = chain[i];
    if (VP::Association_listContext* al = part->association_list()) {
      if (al->association_element().size() != 1) return nullptr;
      expr* idx = buildActual(al->association_element(0)->actual_part(), sc);
      if (idx == nullptr) return nullptr;
      bit_select* bs = loc(s.MakeBit_select(), part);
      bs->VpiName(sy.aliasBase);
      bs->VpiFullName(sy.aliasScope->fullName + "." + sy.aliasBase);
      bs->Actual_group(sy.aliasBaseObj);
      expr* x = aliasIndex(sy, idx, part);
      x->VpiParent(bs);
      bs->VpiIndex(x);
      int64_t dummy;
      bs->VpiConstantSelect(constValue(x, dummy));
      return bs;
    }
    if (VP::Name_slice_partContext* sl = part->name_slice_part()) {
      expr* l = foldedSimple(sl->explicit_range()->simple_expression(0), sc);
      expr* r = foldedSimple(sl->explicit_range()->simple_expression(1), sc);
      int64_t dl, dr;
      if (!constValue(l, dl) || !constValue(r, dr)) return nullptr;
      part_select* ps = loc(s.MakePart_select(), part);
      ps->VpiName(sy.aliasBase);
      ps->VpiFullName(sy.aliasScope->fullName + "." + sy.aliasBase);
      ps->Actual_group(sy.aliasBaseObj);
      l = aliasIndex(sy, l, part);
      r = aliasIndex(sy, r, part);
      l->VpiParent(ps);
      r->VpiParent(ps);
      ps->Left_range(l);
      ps->Right_range(r);
      ps->VpiConstantSelect(true);
      return ps;
    }
    return nullptr;
  }

  // A selection or an attribute of an alias that is not a static slice:
  // the name the alias stands for, followed by what is selected of it.
  //  - an alias that keeps the indices of its name is that name: a slice
  //    keeps the indices of what it is a slice of, so alias(i) is x(i);
  //  - 'left, 'length... of an alias with bounds of its own are those of
  //    the subtype it declares;
  //  - an index of an alias whose own bounds are not static is the element
  //    at the same position, counted from the left of each (LRM 6.6.2).
  // Null when it is anything else.
  expr* aliasedSelection(const Sym& sy,
                         const std::vector<VP::NameContext*>& chain,
                         const std::vector<VScope*>& scopes, size_t i,
                         VP::NameContext* n) {
    VP::NameContext* next = chain[i];
    VScope& nsc = *scopes[std::min(i, scopes.size() - 1)];
    if (next->name_attribute_part()) {
      const std::string attr =
          idOf(next->name_attribute_part()->attribute_designator());
      VP::Association_listContext* args =
          (i + 1 < chain.size()) ? chain[i + 1]->association_list() : nullptr;
      const bool last = i + (args ? 2 : 1) == chain.size();
      int64_t v;
      if (sy.aliasSlice && last && args == nullptr &&
          foldBounds(attr, sy.aliasAl, sy.aliasAr, v))
        return intConst(v, next);
      static const std::set<std::string> kBounds{
          "left",   "right",     "high",  "low",
          "length", "ascending", "range", "reverse_range"};
      if (!sy.aliasTransparent && kBounds.count(attr) != 0) {
        if (!last || rangesOf(sy.ts) == nullptr || rangesOf(sy.ts)->empty())
          return nullptr;
        return buildAttribute(attr, refTs(sy.ts, nullptr), sy.ts, next, args,
                              nsc);
      }
    }
    std::vector<VP::NameContext*> t;
    nameChain(sy.aliasOf, t);
    size_t mapAt = SIZE_MAX;
    IndexMap map;
    if (next->association_list() || next->name_slice_part()) {
      if (sy.aliasRange) {
        if (next->association_list() &&
            next->association_list()->association_element().size() != 1)
          return nullptr;
        mapAt = t.size();
        map = [this, &sy, next](expr* a) { return aliasPosition(sy, a, next); };
      } else if (!sy.aliasTransparent) {
        return nullptr;
      } else if (t.back()->name_slice_part()) {
        t.pop_back();
      }
    } else if (!next->name_attribute_part() && !sy.aliasTransparent) {
      return nullptr;
    }
    std::vector<VScope*> sv(t.size(), sy.aliasScope);
    t.insert(t.end(), chain.begin() + i, chain.end());
    sv.insert(sv.end(), scopes.begin() + i, scopes.end());
    return buildChain(t, sv, n, mapAt, map ? &map : nullptr);
  }

  // The index of the object an index `a` of its alias `sy` stands for, the
  // alias declaring a range that is not static: the object's left bound,
  // plus or minus the position of `a` in the alias's range -- minus when the
  // object's range is descending, which a formal of an unconstrained type
  // tells only through 'ascending.
  expr* aliasPosition(const Sym& sy, expr* a, VP::NameContext* c) {
    VScope& asc = *sy.aliasScope;
    expr* al = foldedSimple(sy.aliasRange->simple_expression(0), asc);
    const bool up = sy.aliasRange->direction()->KW_TO() != nullptr;
    int64_t av, lv;
    expr* pos = nullptr;
    if (constValue(a, av) && constValue(al, lv))
      pos = intConst(up ? av - lv : lv - av, c);
    else if (up && constValue(al, lv) && lv == 0)
      pos = a;
    else
      pos = up ? binOp(vpiSubOp, a, al, c) : binOp(vpiSubOp, al, a, c);
    int64_t tl, tr, pv;
    if (rangeBounds(sy.aliasTargetTs, tl, tr)) {
      if (constValue(pos, pv)) return intConst(tr >= tl ? tl + pv : tl - pv, c);
      return binOp(tr >= tl ? vpiAddOp : vpiSubOp, intConst(tl, c), pos, c);
    }
    auto attr = [&](const char* name) {
      return buildAttribute(name, buildName(sy.aliasOf, asc), sy.aliasTargetTs,
                            c, nullptr, asc);
    };
    operation* dir = makeOp(vpiConditionOp, c);
    addOperand(dir, attr("ascending"));
    addOperand(dir, intConst(1, c));
    addOperand(dir, intConst(-1, c));
    return binOp(vpiAddOp, attr("left"), binOp(vpiMultOp, pos, dir, c), c);
  }

  // << signal .tb.dut.s : bit >> (LRM 8.7): a hier_path marked
  // vpiExternalName, with the pathname as written for its name.  Its
  // elements are the labels in order; `^` (one region up) and `@lib` (a
  // package pathname) are elements of that name, and g(1) a bit_select.
  expr* buildExternalName(VP::External_nameContext* en, VScope& sc) {
    // << constant @lib.pkg.c : t >>: the object c of a package that is
    // known here, its body's declarations included, is that object.
    if (VP::Package_pathnameContext* pk =
            en->external_pathname()->package_pathname();
        pk && pk->identifier().size() == 3) {
      const std::string name = idOf(pk->identifier(2));
      PackageInfo* p =
          findPackage(idOf(pk->identifier(0)), idOf(pk->identifier(1)));
      if (p && !p->building) ensurePackage(*p);
      const std::vector<Sym>* v = p ? p->scope.own(name) : nullptr;
      if (v && !v->empty() && v->front().kind == Sym::Object &&
          v->front().obj != nullptr)
        return refTo(name, &v->front(), en, p->scope);
    }
    // A relative pathname starts at the innermost concurrent region that
    // encloses the external name (LRM 8.7).  A package that is a library
    // unit has none: the name is an error wherever the package is
    // elaborated (GHDL: "external name is not within a concurrent
    // region").  A package declared in a concurrent region has one, but
    // the model builds that package once for its unit, not once for each
    // instance of the region the path starts at: there is no one object
    // the name could denote.
    if (en->external_pathname()->relative_pathname()) {
      bool inPackage = false;
      const VScope* p = &sc;
      while (p && m_unitScopes.count(p) == 0) {
        inPackage = inPackage || isPackageScope(p);
        p = p->parent;
      }
      if (p == nullptr || inPackage) {
        const std::string path = lower(en->external_pathname()->getText());
        unsupported(en,
                    p == nullptr ? ErrorDefinition::UHDM_UNRESOLVED_HIER_PATH
                                 : ErrorDefinition::UHDM_UNSUPPORTED_EXPR,
                    p == nullptr
                        ? path +
                              ": a relative pathname outside any concurrent "
                              "region (LRM 8.7)"
                        : path +
                              ": a relative pathname in a package of a "
                              "concurrent region, modelled once for all its "
                              "instances");
        unsupported_expr* u = loc(s.MakeUnsupported_expr(), en);
        u->VpiDecompile(en->getText());
        return u;
      }
    }
    hier_path* hp = loc(s.MakeHier_path(), en);
    hp->VpiExternalName(true);
    hp->Path_elems(s.MakeAnyVec());
    VP::External_pathnameContext* pn = en->external_pathname();
    hp->VpiName(lower(pn->getText()));
    auto elem = [&](const std::string& name, Ctx* c) {
      ref_obj* r = loc(s.MakeRef_obj(), c);
      r->VpiName(name);
      r->VpiParent(hp);
      hp->Path_elems()->push_back(r);
    };
    VP::Partial_pathnameContext* pp = nullptr;
    if (VP::Package_pathnameContext* pk = pn->package_pathname()) {
      const std::vector<VP::IdentifierContext*> ids = pk->identifier();
      elem("@" + idOf(ids[0]), ids[0]);
      for (size_t k = 1; k < ids.size(); k++) elem(idOf(ids[k]), ids[k]);
    } else if (VP::Absolute_pathnameContext* ap = pn->absolute_pathname()) {
      pp = ap->partial_pathname();
    } else if (VP::Relative_pathnameContext* rp = pn->relative_pathname()) {
      for (antlr4::tree::TerminalNode* up : rp->UP()) elem("^", rp), (void)up;
      pp = rp->partial_pathname();
    }
    if (pp) {
      for (VP::Pathname_elementContext* pe : pp->pathname_element()) {
        const std::string name = lower(pe->label()->getText());
        if (pe->expression() == nullptr) {
          elem(name, pe);
          continue;
        }
        bit_select* bs = loc(s.MakeBit_select(), pe);
        bs->VpiName(name);
        if (expr* idx = buildExpr(pe->expression(), sc)) {
          idx->VpiParent(bs);
          bs->VpiIndex(idx);
        }
        bs->VpiParent(hp);
        hp->Path_elems()->push_back(bs);
      }
      elem(idOf(pp->identifier()), pp->identifier());
    }
    if (typespec* ts = buildSubtype(en->subtype_indication(), sc))
      hp->Typespec(refTs(ts, hp));
    return hp;
  }

  // The selections chain[from..] of an external name: an index or a slice
  // of its last element, a record element as one more element.  Null when
  // a part is anything else (an attribute, a call).
  expr* selectExternal(expr* base, const std::vector<VP::NameContext*>& chain,
                       size_t from, VScope& sc) {
    // A name already reported, whatever is selected of it.
    if (any_cast<unsupported_expr*>(base)) return base;
    hier_path* hp = any_cast<hier_path*>(base);
    // An object known here, which only as a whole is what was built.
    if (hp == nullptr) return from == chain.size() ? base : nullptr;
    for (size_t k = from; k < chain.size(); k++) {
      VP::NameContext* part = chain[k];
      if (part->name_attribute_part()) {
        // x'length, x'event: of the name selected so far; and
        // x'element'length, of what that attribute denotes.
        VP::Association_listContext* args =
            (k + 1 < chain.size()) ? chain[k + 1]->association_list() : nullptr;
        const typespec* ts =
            hp->Typespec() ? hp->Typespec()->Actual_typespec() : nullptr;
        const std::string attr =
            idOf(part->name_attribute_part()->attribute_designator());
        // The subtype of an element (LRM 16.2.3), whose bounds fold.
        const array_typespec* at = any_cast<const array_typespec*>(ts);
        if (attr == "element" && args == nullptr && at &&
            k + 2 == chain.size() && chain[k + 1]->name_attribute_part()) {
          const typespec* ets = typeOf(at->Elem_typespec());
          int64_t v;
          if (foldAttribute(idOf(chain[k + 1]
                                     ->name_attribute_part()
                                     ->attribute_designator()),
                            ets, v))
            return intConst(v, chain[k + 1]);
        }
        const std::vector<VScope*> scopes{&sc};
        return selectValue(buildAttribute(attr, hp, ts, part, args, sc), chain,
                           k + (args ? 2 : 1), scopes);
      }
      ref_obj* last = any_cast<ref_obj*>(hp->Path_elems()->back());
      if (part->suffix() && part->suffix()->name_literal()) {
        ref_obj* r = loc(s.MakeRef_obj(), part);
        r->VpiName(idOf(part->suffix()));
        r->VpiParent(hp);
        hp->Path_elems()->push_back(r);
      } else if (last && part->name_slice_part()) {
        range* rg =
            buildExplicitRange(part->name_slice_part()->explicit_range(), sc);
        if (rg == nullptr) return nullptr;
        part_select* ps = loc(s.MakePart_select(), part);
        ps->VpiName(last->VpiName());
        ps->Left_range(rg->Left_expr());
        ps->Right_range(rg->Right_expr());
        if (ps->Left_range()) ps->Left_range()->VpiParent(ps);
        if (ps->Right_range()) ps->Right_range()->VpiParent(ps);
        ps->VpiParent(hp);
        hp->Path_elems()->back() = ps;
      } else if (last && part->association_list() &&
                 part->association_list()->association_element().size() == 1) {
        expr* idx = buildActual(
            part->association_list()->association_element(0)->actual_part(),
            sc);
        if (idx == nullptr) return nullptr;
        bit_select* bs = loc(s.MakeBit_select(), part);
        bs->VpiName(last->VpiName());
        idx->VpiParent(bs);
        bs->VpiIndex(idx);
        bs->VpiParent(hp);
        hp->Path_elems()->back() = bs;
      } else if (last && part->association_list() &&
                 part->association_list()->association_element().size() > 1) {
        // m(i, j): an element of an array of several dimensions.
        var_select* vs = loc(s.MakeVar_select(), part);
        vs->VpiName(last->VpiName());
        vs->Exprs(s.MakeExprVec());
        for (VP::Association_elementContext* ae :
             part->association_list()->association_element()) {
          expr* idx =
              ae->formal_part() ? nullptr : buildActual(ae->actual_part(), sc);
          if (idx == nullptr) return nullptr;
          idx->VpiParent(vs);
          vs->Exprs()->push_back(idx);
        }
        vs->VpiParent(hp);
        hp->Path_elems()->back() = vs;
      } else {
        return nullptr;
      }
      hp->VpiName(StrCat(hp->VpiName(), lower(part->getText().substr(
                                            part->name()->getText().size()))));
      // The subtype indication was the whole object's.
      hp->Typespec(nullptr);
    }
    return hp;
  }

  // The range the name of a subtype declared with one stands for, and the
  // region `rsc` it is written in.  Null for any other name.
  VP::Explicit_rangeContext* subtypeRangeCtx(VP::NameContext* n, VScope& sc,
                                             VScope*& rsc) {
    if (n == nullptr || n->name() != nullptr || n->name_literal() == nullptr ||
        n->name_literal()->identifier() == nullptr)
      return nullptr;
    const std::vector<Sym>* syms =
        sc.findAll(idOf(n->name_literal()->identifier()));
    if (syms == nullptr || syms->empty() || syms->front().kind != Sym::Type ||
        syms->front().subRangeCtx == nullptr)
      return nullptr;
    rsc = syms->front().subScope;
    return syms->front().subRangeCtx;
  }

  // The range of a slice: x(l to r); x(t range l to r), whose discrete
  // range is a subtype indication (LRM 8.5) and parses as an actual; or
  // x(st), st being a subtype declared with a range.  `rsc`: the region
  // the range is written in, when it is not the slice's own.
  VP::Explicit_rangeContext* sliceRange(VP::NameContext* part, VScope& sc,
                                        VScope*& rsc) {
    if (VP::Name_slice_partContext* sl = part->name_slice_part())
      return sl->explicit_range();
    VP::Association_listContext* al = part->association_list();
    if (al == nullptr || al->association_element().size() != 1) return nullptr;
    VP::Association_elementContext* ae = al->association_element(0);
    VP::Actual_designatorContext* ad =
        (ae->formal_part() == nullptr && ae->actual_part() &&
         ae->actual_part()->name() == nullptr)
            ? ae->actual_part()->actual_designator()
            : nullptr;
    if (ad == nullptr) return nullptr;
    VP::Subtype_indicationContext* si = ad->subtype_indication();
    if (si == nullptr)
      return subtypeRangeCtx(bareName(ad->expression()), sc, rsc);
    if (si->resolution_indication()) return nullptr;
    if (si->constraint() == nullptr)
      return subtypeRangeCtx(si->type_mark()->name(), sc, rsc);
    if (si->constraint()->range_constraint() == nullptr) return nullptr;
    return si->constraint()->range_constraint()->range()->explicit_range();
  }

  expr* buildName(VP::NameContext* n, VScope& sc) {
    if (n == nullptr) return nullptr;
    std::vector<VP::NameContext*> chain;
    nameChain(n, chain);
    const std::vector<VScope*> scopes(chain.size(), &sc);
    return buildChain(chain, scopes, n);
  }

  // What an index of an alias becomes as an index of the object it names.
  using IndexMap = std::function<expr*(expr*)>;

  // The type of the value a call, a conversion or a qualified expression
  // gives, when it is known here.
  static const typespec* valueType(const expr* x) {
    if (const func_call* fc = any_cast<const func_call*>(x)) {
      const function* f = fc->Function();
      const variables* r = f ? f->Return() : nullptr;
      return r ? typeOf(r->Typespec()) : nullptr;
    }
    if (const method_func_call* mc = any_cast<const method_func_call*>(x)) {
      const function* f = any_cast<const function*>(mc->Function());
      const variables* r = f ? f->Return() : nullptr;
      return r ? typeOf(r->Typespec()) : nullptr;
    }
    if (const operation* op = any_cast<const operation*>(x))
      if (op->VpiOpType() == vpiCastOp) return typeOf(op->Typespec());
    return nullptr;
  }

  // ------------------------------------------- the subtype of a value
  // A value-headed path selects in the value's own index range.  The type
  // of a call or a conversion may leave that range to the value (an
  // unconstrained array type); the head then gets the subtype of its
  // value when it is known here, and none otherwise.

  // Where a value of the one-dimensional array type `ts` that has no
  // bounds of its own -- a literal, an aggregate, a concatenation -- starts
  // when it meets the type: the left bound of the index subtype, ascending
  // (LRM 9.2.5, 9.3.2).  False when that is not known here.
  bool indexLeftOf(const typespec* ts, int64_t& left) const {
    if (any_cast<const string_typespec*>(ts)) {
      left = 1;
      return true;
    }
    if (unconstrainedVector(ts)) {
      left = 0;
      return true;
    }
    const typespec* idx = indexTypeOf(ts);
    if (idx == nullptr) return false;
    const std::string name = lower(idx->VpiName());
    if (name != "natural" && name != "positive") return false;
    left = name == "natural" ? 0 : 1;
    return true;
  }

  // A one-dimensional array type whose values have bounds of their own.
  bool unboundedArray(const typespec* ts) const {
    if (ts == nullptr) return false;
    if (const VectorOfrange* rs = rangesOf(ts); rs && !rs->empty())
      return false;
    if (any_cast<const string_typespec*>(ts) || unconstrainedVector(ts))
      return true;
    const array_typespec* at = any_cast<const array_typespec*>(ts);
    return at && at->VhpiIsUnconstrainedP() && at->Index_typespecs() &&
           at->Index_typespecs()->size() == 1;
  }

  // The index range of an array value of the type `ts`: its own bounds,
  // or those it takes from the type.  A null array has none here.
  bool valBounds(const Val& v, const typespec* ts, VRange& d) const {
    if (v.kind != Val::Array || v.elems.empty()) return false;
    if (v.bounded) {
      d.l = v.left;
      d.r = v.right();
      d.down = v.down;
      return true;
    }
    int64_t left = 0;
    if (!v.norm || !indexLeftOf(ts, left)) return false;
    d.l = left;
    d.r = left + static_cast<int64_t>(v.elems.size()) - 1;
    d.down = false;
    return true;
  }

  // The folded index range of a one-dimensional typespec.
  static bool tsBounds(const typespec* ts, VRange& d) {
    const VectorOfrange* rs = rangesOf(ts);
    if (rs == nullptr || rs->size() != 1 || !rangeBounds(ts, d.l, d.r))
      return false;
    d.down = d.l > d.r;
    return true;
  }

  static bool intConstValue(const any* x, int64_t& v) {
    const constant* k = any_cast<const constant*>(x);
    return k &&
           (k->VpiConstType() == vpiIntConst ||
            k->VpiConstType() == vpiUIntConst ||
            k->VpiConstType() == vpiDecConst) &&
           constValue(k, v);
  }

  // The index range of the value of `x`, when its subtype gives it: an
  // object or a slice of one, a call (calleeBounds), a conversion to a
  // constrained array type, or to an unconstrained one, which keeps the
  // bounds of its operand (LRM 9.3.6).
  bool exprBounds(const any* x, VScope& sc, VRange& d, int depth = 0) {
    if (x == nullptr || depth > 16) return false;
    switch (x->UhdmType()) {
      case uhdmref_obj: {
        const any* a = static_cast<const ref_obj*>(x)->Actual_group();
        const typespec* ts = nullptr;
        if (const io_decl* io = any_cast<const io_decl*>(a))
          ts = typeOf(io->Typespec());
        else if (const parameter* pm = any_cast<const parameter*>(a))
          ts = typeOf(pm->Typespec());
        else if (const expr* e = any_cast<const expr*>(a))
          ts = typeOf(e->Typespec());
        return tsBounds(ts, d);
      }
      case uhdmpart_select: {
        // x(l to r): the slice has the bounds it selects (LRM 8.5).
        const part_select* ps = static_cast<const part_select*>(x);
        if (ps->VpiName().empty() || ps->Actual_group() == nullptr ||
            !constValue(ps->Left_range(), d.l) ||
            !constValue(ps->Right_range(), d.r))
          return false;
        VRange whole;
        d.down = d.l > d.r;
        if (d.l == d.r && exprBounds(ps->Actual_group(), sc, whole, depth + 1))
          d.down = whole.down;
        return true;
      }
      case uhdmoperation: {
        const operation* op = static_cast<const operation*>(x);
        if (op->VpiOpType() != vpiCastOp || op->Operands() == nullptr ||
            op->Operands()->size() != 1)
          return false;
        const typespec* ts = typeOf(op->Typespec());
        if (tsBounds(ts, d)) return true;
        int64_t left;
        return unboundedArray(ts) && indexLeftOf(ts, left) &&
               exprBounds(op->Operands()->front(), sc, d, depth + 1);
      }
      case uhdmfunc_call:
        return callBounds(static_cast<const func_call*>(x), sc, d, depth + 1);
      default:
        return false;
    }
  }

  // The index range of what the call `fc` returns, from its subtype alone:
  //  - a constrained return type;
  //  - the sized conversions of numeric_std, numeric_bit and
  //    numeric_std_unsigned (to_unsigned(n, 8) is (7 downto 0)), and the
  //    conversions of std_logic_1164 ((x'length - 1 downto 0)), as those
  //    packages define them;
  //  - a function of the design whose every return statement returns a
  //    value of the same bounds (returnBounds).
  bool callBounds(const func_call* fc, VScope& sc, VRange& d, int depth) {
    const function* f = fc ? fc->Function() : nullptr;
    if (f == nullptr || depth > 16) return false;
    const typespec* rts =
        f->Return() ? typeOf(f->Return()->Typespec()) : nullptr;
    if (tsBounds(rts, d)) return true;
    if (!unboundedArray(rts)) return false;
    const VectorOfany* args = fc->Tf_call_args();
    const std::string_view full = f->VpiFullName();
    const std::string name = lower(f->VpiName());
    auto inPackage = [&](std::string_view pkg) {
      return full == StrCat("ieee@", pkg, ".", name);
    };
    if (inPackage("numeric_std") || inPackage("numeric_bit") ||
        inPackage("numeric_std_unsigned")) {
      static const std::set<std::string> kSized{
          "to_unsigned",        "to_signed", "resize",
          "to_stdlogicvector",  "to_slv",    "to_std_logic_vector",
          "to_stdulogicvector", "to_sulv",   "to_std_ulogic_vector"};
      int64_t n;
      if (kSized.count(name) == 0 || args == nullptr || args->size() != 2 ||
          !intConstValue(args->at(1), n) || n < 1)
        return false;
      d.l = n - 1;
      d.r = 0;
      d.down = true;
      return true;
    }
    if (inPackage("std_logic_1164")) {
      static const std::set<std::string> kConversions{"to_bitvector",
                                                      "to_bv",
                                                      "to_stdulogicvector",
                                                      "to_sulv",
                                                      "to_std_ulogic_vector",
                                                      "to_stdlogicvector",
                                                      "to_slv",
                                                      "to_std_logic_vector"};
      VRange a;
      if (kConversions.count(name) == 0 || args == nullptr || args->empty() ||
          !exprBounds(args->front(), sc, a, depth + 1) || a.length() == 0)
        return false;
      d.l = a.length() - 1;
      d.r = 0;
      d.down = true;
      return true;
    }
    return returnBounds(fc, f, rts, sc, d, depth);
  }

  // The return statements of a body, wherever they are in it.
  static void collectReturns(antlr4::tree::ParseTree* t,
                             std::vector<VP::Return_statementContext*>& out) {
    if (t == nullptr) return;
    if (auto rs = dynamic_cast<VP::Return_statementContext*>(t)) {
      out.push_back(rs);
      return;
    }
    for (antlr4::tree::ParseTree* ch : t->children) collectReturns(ch, out);
  }

  // The bounds a function of the design returns, read from its body and not
  // from the values of the call: every return statement must return
  //  - a value the evaluator computes from the actuals that are constants
  //    (a literal, an aggregate, an expression of constants);
  //  - a formal of an unconstrained type, which has the bounds of its
  //    actual (LRM 6.5.7.1), or an object of a constrained subtype;
  //  - a concatenation of such operands, which starts at the left bound of
  //    the index subtype, ascending (LRM 9.2.5);
  // all of the same bounds.  An actual that is not a constant has no value
  // in the body, and any object of the body none either: what depends on
  // one is not known.
  bool returnBounds(const func_call* fc, const function* f, const typespec* rts,
                    VScope& sc, VRange& d, int depth) {
    auto bit = m_funcBodies.find(f);
    if (bit == m_funcBodies.end()) return false;
    const FuncBody fb = bit->second;
    if (fb.body == nullptr || !scopeAlive(fb.decl, sc)) return false;
    std::vector<EvalFormal> formals;
    const VectorOfany* args = fc->Tf_call_args();
    if (!evalFormals(fb.formals, formals) ||
        formals.size() != (args ? args->size() : 0))
      return false;
    if (m_valDepth > kMaxValDepth || stackSpent()) return false;
    ValEnter enter(*this);
    VScope fs;
    fs.parent = fb.decl;
    fs.fullName = fb.decl->fullName + "." + std::string(f->VpiName());
    // Every name the body declares hides the one outside: a formal or an
    // object of the body without a value has none.
    std::map<std::string, size_t> formalAt;
    for (size_t k = 0; k < formals.size(); k++) {
      formalAt[formals[k].name] = k;
      int64_t v = 0;
      Val proto;
      if (intConstValue(args->at(k), v) &&
          protoOf(formals[k].si, *fb.decl, proto) &&
          valAssign(proto, vInt(v))) {
        addLocal(fs, formals[k].name, std::move(proto));
      } else {
        Sym none;
        fs.add(formals[k].name, none);
      }
    }
    std::map<std::string, VP::Subtype_indicationContext*> objects;
    for (VP::Process_declarative_itemContext* it :
         fb.body->process_declarative_item()) {
      VP::Process_or_package_declarative_itemContext* pi =
          it->process_or_package_declarative_item();
      VP::Variable_declarationContext* vd =
          pi ? pi->variable_declaration() : nullptr;
      VP::Constant_declarationContext* cd =
          pi ? pi->constant_declaration() : nullptr;
      // A type, an alias or a subprogram of the body could hide a name the
      // bounds read: only objects are followed.
      if (vd == nullptr && cd == nullptr) return false;
      for (VP::IdentifierContext* id :
           (vd ? vd->identifier_list() : cd->identifier_list())->identifier()) {
        objects[idOf(id)] =
            vd ? vd->subtype_indication() : cd->subtype_indication();
        Sym none;
        fs.syms.erase(idOf(id));
        fs.add(idOf(id), none);
      }
    }
    Val retProto;
    const bool hasProto = protoFromTs(rts, retProto);
    int64_t idxLeft = 0;
    const bool knownLeft = indexLeftOf(rts, idxLeft);
    // The bounds of a name of the body: a formal or an object.  `scalar`:
    // a value of the element type instead.
    auto nameBounds = [&](VP::NameContext* n, VRange& b, bool& scalar) {
      scalar = false;
      if (n == nullptr || n->name() != nullptr ||
          n->name_literal() == nullptr ||
          n->name_literal()->identifier() == nullptr)
        return false;
      const std::string id = idOf(n->name_literal()->identifier());
      VP::Subtype_indicationContext* si = nullptr;
      size_t k = SIZE_MAX;
      if (auto oit = objects.find(id); oit != objects.end()) {
        si = oit->second;
      } else if (auto fit = formalAt.find(id); fit != formalAt.end()) {
        k = fit->second;
        si = formals[k].si;
      } else {
        return false;
      }
      Val p;
      if (!protoOf(si, k == SIZE_MAX ? fs : *fb.decl, p)) return false;
      if (p.kind != Val::Array) {
        scalar = p.kind != Val::Record;
        return scalar;
      }
      if (p.bounded) return valBounds(p, rts, b);
      return k != SIZE_MAX && exprBounds(args->at(k), sc, b, depth + 1);
    };
    // The length of a concatenation's operand, or of the whole of one.
    std::function<bool(VP::Simple_expressionContext*, int64_t&)> concatLength =
        [&](VP::Simple_expressionContext* se, int64_t& n) {
          if (se == nullptr) return false;
          if (se->adding_operator() && se->simple_expression().size() == 2) {
            int64_t a, b;
            if (se->adding_operator()->getText() != "&" ||
                !concatLength(se->simple_expression(0), a) ||
                !concatLength(se->simple_expression(1), b))
              return false;
            n = a + b;
            return true;
          }
          if (se->primary().size() != 1 || se->DOUBLESTAR()) return false;
          VP::Numeric_literalContext* nl = se->primary(0)->numeric_literal();
          VRange b;
          bool scalar = false;
          if (nl && nl->name() && nameBounds(nl->name(), b, scalar)) {
            n = scalar ? 1 : b.length();
            return true;
          }
          Val v;
          if (!valSimple(se, fs, nullptr, v) || v.kind == Val::Record)
            return false;
          n = v.kind == Val::Array ? static_cast<int64_t>(v.elems.size()) : 1;
          return true;
        };
    std::vector<VP::Return_statementContext*> returns;
    for (VP::Sequential_statementContext* st : fb.body->sequential_statement())
      collectReturns(st, returns);
    if (returns.empty()) return false;
    bool first = true;
    for (VP::Return_statementContext* rs : returns) {
      VP::Conditional_or_unaffected_expressionContext* ce =
          rs->conditional_or_unaffected_expression();
      if (ce == nullptr || ce->expression_or_unaffected().size() != 1 ||
          !ce->condition().empty() ||
          ce->expression_or_unaffected(0)->expression() == nullptr)
        return false;
      VP::ExpressionContext* e = ce->expression_or_unaffected(0)->expression();
      VRange b;
      Val v;
      bool scalar = false;
      int64_t n = 0;
      if (valExpr(e, fs, hasProto ? &retProto : nullptr, v)) {
        if (!valBounds(v, rts, b)) return false;
      } else if (VP::NameContext* rn = bareName(e)) {
        if (!nameBounds(rn, b, scalar) || scalar) return false;
      } else if (knownLeft && !userOperator("&", fs) &&
                 e->simple_expression() &&
                 e->simple_expression()->adding_operator() &&
                 concatLength(e->simple_expression(), n) && n > 0) {
        b.l = idxLeft;
        b.r = idxLeft + n - 1;
        b.down = false;
      } else {
        return false;
      }
      if (!first && (b.l != d.l || b.r != d.r || b.down != d.down))
        return false;
      d = b;
      first = false;
    }
    return true;
  }

  // The typespec of an array of the type `ts` with the index range `d`.
  typespec* boundedType(const typespec* ts, const VRange& d, Ctx* c) {
    range* rg = makeRange(intConst(d.l, c), intConst(d.r, c), c);
    if (!any_cast<const string_typespec*>(ts))
      return constrain(const_cast<typespec*>(ts), {rg}, c);
    // A string has no typespec of its own with a range: an array of
    // character, which string is (LRM 16.3).
    array_typespec* at = loc(s.MakeArray_typespec(), c);
    at->VpiName(ts->VpiName());
    at->VpiArrayType(vpiStaticArray);
    VectorOfrange* rs = s.MakeRangeVec();
    rg->VpiParent(at);
    rs->push_back(rg);
    at->Ranges(rs);
    at->Elem_typespec(refTs(builtinType("character"), at));
    m_arrayIndex[at] = builtinType("positive");
    if (scope* sc = dynamic_cast<scope*>(m_unitObj))
      addToScope(s, sc, at);
    else
      at->VpiParent(m_unitObj ? m_unitObj : m_design);
    return at;
  }

  // The head of a value-headed path: a call, a conversion or an attribute,
  // written `headName` in `sc` (null when the name as written does not
  // read there).  It gets the subtype of its value when its type leaves the
  // bounds to the value and they are known here: those of the value the
  // evaluator computes, else those its subtype gives (exprBounds).  A
  // constrained type is the head's subtype as it is.
  void typeValueHead(expr* head, VP::NameContext* headName, VScope& sc,
                     Ctx* c) {
    const typespec* ts = valueType(head);
    const attribute_name* an = any_cast<const attribute_name*>(head);
    if (an) {
      static const std::set<std::string> kStrings{"image", "instance_name",
                                                  "path_name", "simple_name"};
      if (kStrings.count(lower(an->VpiName())) == 0) return;
      ts = builtinType("string");
    } else if (ts == nullptr ||
               (any_cast<const func_call*>(head) == nullptr &&
                any_cast<const method_func_call*>(head) == nullptr &&
                any_cast<const operation*>(head) == nullptr)) {
      return;
    }
    if (const VectorOfrange* rs = rangesOf(ts); rs && !rs->empty()) {
      if (head->Typespec() == nullptr)
        head->Typespec(refTs(const_cast<typespec*>(ts), head));
      return;
    }
    if (!unboundedArray(ts)) return;
    VRange d;
    Val v;
    bool known =
        headName && valName(headName, sc, nullptr, v) && valBounds(v, ts, d);
    if (!known && !an) known = exprBounds(head, sc, d);
    if (!known) return;
    head->Typespec(refTs(boundedType(ts, d, c), head));
  }

  // The selections chain[i..] of a value that is not an object: the result
  // of a function call f(x)(2), f(x).field, f(x)(3 downto 0); of an
  // attribute t'image(x)(2); of a conversion.  UHDM selects only in named
  // objects, so the value is the first element of a hier_path and what is
  // selected of it follows, as in a path through an object: a record element
  // is a ref_obj, an index a bit_select and a slice a part_select -- named
  // after the element they select in, and without a name when they select
  // in the value itself.  Several indices in a row are one var_select, as
  // they are of an object.  An attribute applies to what is selected so far.
  expr* selectValue(expr* base, const std::vector<VP::NameContext*>& chain,
                    size_t i, const std::vector<VScope*>& scopes,
                    size_t mapAt = SIZE_MAX, const IndexMap* map = nullptr) {
    if (base == nullptr || i >= chain.size()) return base;
    expr* cur = base;
    hier_path* hp = nullptr;
    const typespec* selTs = valueType(base);
    std::string name = lower(chain[i - 1]->getText());
    auto path = [&]() {
      if (hp == nullptr) {
        // The head as written reads in its own scope, unless the parts of
        // the name are read in different ones or an index in it is mapped.
        bool asWritten = mapAt == SIZE_MAX || mapAt >= i;
        for (size_t k = 1; k < i && k < scopes.size(); k++)
          asWritten = asWritten && scopes[k] == scopes[0];
        typeValueHead(cur, asWritten ? chain[i - 1] : nullptr,
                      *scopes[std::min(i - 1, scopes.size() - 1)], chain[i]);
        hp = loc(s.MakeHier_path(), chain[i]);
        hp->Path_elems(s.MakeAnyVec());
        cur->VpiParent(hp);
        hp->Path_elems()->push_back(cur);
        cur = hp;
      }
      return hp;
    };
    // The indices selected so far in the path's last element, for one
    // more: those of an index or of a slice of that element.  A slice
    // selected last is replaced, having the indices of what it is a slice of.
    auto indices = [&](var_select* vs) {
      ref_obj* last = static_cast<ref_obj*>(hp->Path_elems()->back());
      VectorOfexpr* xs = s.MakeExprVec();
      vs->VpiName(last->VpiName());
      vs->Actual_group(last->Actual_group());
      if (last->UhdmType() == uhdmbit_select)
        xs->push_back(static_cast<bit_select*>(last)->VpiIndex());
      else if (last->UhdmType() == uhdmvar_select)
        for (expr* x : *static_cast<var_select*>(last)->Exprs())
          if (x->UhdmType() != uhdmpart_select) xs->push_back(x);
      vs->Exprs(xs);
      return xs;
    };
    for (; i < chain.size(); i++) {
      VP::NameContext* part = chain[i];
      VScope& psc = *scopes[std::min(i, scopes.size() - 1)];
      const bool derefAll = part->suffix() && part->suffix()->KW_ALL();
      const access_typespec* viaAccess =
          any_cast<const access_typespec*>(selTs);
      const typespec* const hadTs =
          (viaAccess && !derefAll) ? typeOf(viaAccess->Elem_typespec()) : selTs;
      selTs = nullptr;
      if (part->name_attribute_part()) {
        const std::string attr =
            idOf(part->name_attribute_part()->attribute_designator());
        VP::Association_listContext* args =
            (i + 1 < chain.size()) ? chain[i + 1]->association_list() : nullptr;
        cur = buildAttribute(attr, cur, hadTs, part, args, psc);
        if (args) i++;
        hp = nullptr;
        name = lower(chain[i]->getText());
        continue;
      }
      if (derefAll) {
        // f(x).all: the object the access value designates.
        operation* op = makeOp(vpiVhdlDerefOp, part);
        addOperand(op, cur);
        selTs = viaAccess ? typeOf(viaAccess->Elem_typespec()) : nullptr;
        cur = op;
        hp = nullptr;
        name = lower(part->getText());
        continue;
      }
      VScope* rsc = &psc;
      VP::Explicit_rangeContext* const er = sliceRange(part, psc, rsc);
      VP::Association_listContext* const al =
          er ? nullptr : part->association_list();
      if (er == nullptr && al == nullptr &&
          (part->suffix() == nullptr || part->generic_map_aspect())) {
        unsupported(part, ErrorDefinition::UHDM_UNSUPPORTED_EXPR);
        return cur;
      }
      path();
      // What was selected last, when it is not the value itself: a record
      // element, which an index or a slice selects in, or a select, which
      // one more index or a slice extends.
      ref_obj* const last =
          hp->Path_elems()->size() > 1
              ? static_cast<ref_obj*>(hp->Path_elems()->back())
              : nullptr;
      const bool indexed = last && (last->UhdmType() == uhdmbit_select ||
                                    last->UhdmType() == uhdmvar_select);
      auto place = [&](ref_obj* sel) {
        sel->VpiParent(hp);
        if (last && !indexed) {
          sel->VpiName(last->VpiName());
          sel->Actual_group(last->Actual_group());
        }
        if (last)
          hp->Path_elems()->back() = sel;
        else
          hp->Path_elems()->push_back(sel);
      };
      if (er) {
        part_select* ps = loc(s.MakePart_select(), part);
        expr* l = foldedSimple(er->simple_expression(0), *rsc);
        expr* r = foldedSimple(er->simple_expression(1), *rsc);
        if (i == mapAt && map) l = (*map)(l), r = (*map)(r);
        l->VpiParent(ps);
        r->VpiParent(ps);
        ps->Left_range(l);
        ps->Right_range(r);
        int64_t dl, dr;
        ps->VpiConstantSelect(constValue(l, dl) && constValue(r, dr));
        if (indexed) {
          // f(x)(i)(hi downto lo): the slice is the select's last expression.
          var_select* vs = loc(s.MakeVar_select(), part);
          VectorOfexpr* xs = indices(vs);
          ps->VpiName(vs->VpiName());
          xs->push_back(ps);
          for (expr* x : *xs) x->VpiParent(vs);
          place(vs);
        } else {
          place(ps);
        }
        // A slice has the type it is a slice of.
        selTs = hadTs;
        name += StrCat("(", er->simple_expression(0)->getText(), " ",
                       lower(er->direction()->getText()), " ",
                       er->simple_expression(1)->getText(), ")");
      } else if (al) {
        std::vector<expr*> idx;
        bool positional = true;
        for (VP::Association_elementContext* ae : al->association_element()) {
          if (ae->formal_part()) positional = false;
          idx.push_back(buildActual(ae->actual_part(), psc));
          if (idx.back() == nullptr) positional = false;
        }
        if (!positional || idx.empty()) {
          unsupported(part, ErrorDefinition::UHDM_UNSUPPORTED_EXPR);
          return cur;
        }
        if (i == mapAt && map && idx.size() == 1) idx[0] = (*map)(idx[0]);
        if (const array_typespec* at = any_cast<const array_typespec*>(hadTs))
          if (at->Elem_typespec() && at->Ranges() &&
              at->Ranges()->size() == idx.size())
            selTs = at->Elem_typespec()->Actual_typespec();
        if (idx.size() == 1 && !indexed) {
          bit_select* bs = loc(s.MakeBit_select(), part);
          idx[0]->VpiParent(bs);
          bs->VpiIndex(idx[0]);
          int64_t dummy;
          bs->VpiConstantSelect(constValue(idx[0], dummy));
          place(bs);
        } else {
          // f(x)(i)(j), f(x)(i, j): one select of all the indices.
          var_select* vs = loc(s.MakeVar_select(), part);
          VectorOfexpr* xs = nullptr;
          if (indexed)
            xs = indices(vs);
          else
            vs->Exprs(xs = s.MakeExprVec());
          for (expr* x : idx) xs->push_back(x);
          for (expr* x : *xs) x->VpiParent(vs);
          place(vs);
        }
        // Spelled like the SystemVerilog select it is, as r.f[i] is.
        const std::string text = al->getText();
        name += StrCat("[", text.substr(1, text.size() - 2), "]");
      } else {
        const std::string fname = idOf(part->suffix());
        ref_obj* f = loc(s.MakeRef_obj(), part->suffix());
        f->VpiName(fname);
        if (const struct_typespec* st = any_cast<const struct_typespec*>(hadTs))
          if (st->Members())
            for (typespec_member* m : *st->Members())
              if (lower(m->VpiName()) == fname) {
                f->Actual_group(m);
                selTs = typeOf(m->Typespec());
              }
        f->VpiParent(hp);
        hp->Path_elems()->push_back(f);
        name += "." + fname;
      }
      hp->VpiName(name);
      loc(hp, part);  // the whole name, up to what is selected last
    }
    return cur;
  }

  // The name `chain` spells, each part read in its own scope: the parts of
  // an alias's name are written where the alias is declared, the selections
  // of the alias where it is used.  `mapAt`: the part whose index or slice
  // bounds `map` translates.
  expr* buildChain(const std::vector<VP::NameContext*>& chain,
                   const std::vector<VScope*>& scopes, VP::NameContext* n,
                   size_t mapAt = SIZE_MAX, const IndexMap* map = nullptr) {
    VScope& sc = *scopes[0];
    auto scopeAt = [&](size_t k) -> VScope& {
      return *scopes[std::min(k, scopes.size() - 1)];
    };
    // What is selected, from chain[from] on, of a value that is no object.
    auto selected = [&](expr* value, size_t from) {
      return selectValue(value, chain, from, scopes, mapAt, map);
    };
    VP::Name_literalContext* lit = chain[0]->name_literal();
    if (lit == nullptr) {
      // An external name, and the selections of it.
      if (chain[0]->external_name())
        if (expr* x = selectExternal(
                buildExternalName(chain[0]->external_name(), sc), chain, 1, sc))
          return x;
      return unsupportedExpr(n);
    }
    if (lit->CHARACTER_LITERAL())
      return charLiteral(lit->CHARACTER_LITERAL()->getText(), lit, sc);
    if (lit->operator_symbol()) {
      const std::string text = lit->operator_symbol()->getText();
      if (chain.size() > 1 && chain[1]->association_list()) {
        // "+"(a, b): the operator function of that profile, when one is
        // declared for these operands; else the predefined operator.
        const std::string op = lower(text.substr(1, text.size() - 2));
        return selected(
            buildCall(op, sc.findAll(op), chain[1]->association_list(),
                      chain[1], scopeAt(1), true),
            2);
      }
      return stringLiteral(text, lit);
    }
    std::string id;
    const std::vector<Sym>* syms = nullptr;
    if (!m_pslFormals.empty() && chain.size() == 1 &&
        m_pslFormals.count(idOf(lit->identifier())) != 0)
      return refTo(idOf(lit->identifier()), nullptr, n, sc);
    size_t i = resolveBase(chain, sc, id, syms);
    const Sym* sy = (syms && !syms->empty()) ? &syms->front() : nullptr;
    VP::NameContext* next = i < chain.size() ? chain[i] : nullptr;
    if (sy == nullptr && next == nullptr) sy = builtinEnumLit(id);
    if (sy && sy->kind == Sym::Object && !sy->alias.empty()) id = sy->alias;
    if (sy && sy->aliasOf != nullptr) {
      if (next == nullptr) return buildName(sy->aliasOf, *sy->aliasScope);
      if (sy->aliasOf->external_name()) {
        // A selection of an alias of an external name.
        if (expr* x =
                selectExternal(buildExternalName(sy->aliasOf->external_name(),
                                                 *sy->aliasScope),
                               chain, i, sc))
          return x;
        return unsupportedExpr(n);
      }
      if (expr* x = aliasSelection(*sy, chain, i, scopeAt(i))) return x;
      if (expr* x = aliasedSelection(*sy, chain, scopes, i, n)) return x;
      return unsupportedExpr(n);
    }
    if (sy && sy->kind == Sym::Object && next)
      if (Protected* pt = protectedOfObject(sy->ts)) {
        size_t rest = chain.size();
        if (any* call = buildMethodCall(*pt, id, sy, chain, i, true, n,
                                        scopeAt(i), &rest))
          return selected(any_cast<expr*>(call), rest);
      }

    if (i >= 2 && next && next->association_list() && chain[i - 1]->suffix() &&
        chain[i - 1]->suffix()->name_literal() &&
        chain[i - 1]->suffix()->name_literal()->operator_symbol())
      // pkg."+"(a, b): as "+"(a, b), with the operator functions the
      // package declares.
      return selected(
          buildCall(id, syms, next->association_list(), next, scopeAt(i), true),
          i + 1);
    if (sy == nullptr) {
      if (next == nullptr && (id == "true" || id == "false"))
        return makeConst(id == "true" ? "BIN:1" : "BIN:0", 1, vpiBinaryConst,
                         id, n);
      if (typespec* ts = builtinValueType(id)) {
        if (next && next->association_list()) {
          // A type conversion: std_logic_vector(x), integer(x), ...
          operation* op = makeOp(vpiCastOp, n);
          op->Typespec(refTs(ts, op));
          VectorOfany* args =
              buildArgs(next->association_list(), nullptr, scopeAt(i), op);
          for (any* a : *args) addOperand(op, a);
          return selected(op, i + 1);
        }
        if (next && next->name_attribute_part()) {
          const std::string attr =
              idOf(next->name_attribute_part()->attribute_designator());
          VP::Association_listContext* args =
              (i + 1 < chain.size()) ? chain[i + 1]->association_list()
                                     : nullptr;
          return selected(buildAttribute(attr, refTs(ts, nullptr), ts, next,
                                         args, scopeAt(i)),
                          i + (args ? 2 : 1));
        }
      }
      if (m_inPsl && next && next->association_list() &&
          i + 1 == chain.size()) {
        if (const char* sys = pslBuiltin(id)) {
          sys_func_call* fc = loc(s.MakeSys_func_call(), n);
          fc->VpiName(sys);
          fc->Tf_call_args(
              buildArgs(next->association_list(), nullptr, sc, fc));
          return fc;
        }
      }
      if (next && next->association_list())
        return selected(
            buildCall(id, nullptr, next->association_list(), next, scopeAt(i)),
            i + 1);
      if (next == nullptr) {
        // An IEEE subprogram without arguments, or an undeclared name.
        // Declared in a library unit that was not analyzed (an IEEE
        // package): left unbound, like an unresolved SystemVerilog name.
        return refTo(id, nullptr, n, sc);
      }
    }

    if (sy && sy->kind == Sym::EnumLit && next == nullptr)
      return enumRef(id, *sy, n, sc);
    if (sy && sy->kind == Sym::Subprogram) {
      // f(2), f being a function without parameters, is an index of its
      // result; and what follows a call is selected of the result.
      VP::Association_listContext* al =
          next ? next->association_list() : nullptr;
      if (withoutParameters(syms, id, sc, al)) al = nullptr;
      return selected(
          buildCall(id, syms, al, next ? (Ctx*)next : (Ctx*)n, scopeAt(i)),
          al ? i + 1 : i);
    }
    if (sy && sy->kind == Sym::Type) {
      if (next && next->association_list()) {
        operation* op = makeOp(vpiCastOp, n);
        op->Typespec(refTs(sy->ts, op));
        for (any* a :
             *buildArgs(next->association_list(), nullptr, scopeAt(i), op))
          addOperand(op, a);
        return selected(op, i + 1);
      }
      if (next && next->name_attribute_part()) {
        const std::string attr =
            idOf(next->name_attribute_part()->attribute_designator());
        VP::Association_listContext* args =
            (i + 1 < chain.size()) ? chain[i + 1]->association_list() : nullptr;
        return selected(buildAttribute(attr, refTs(sy->ts, nullptr), sy->ts,
                                       next, args, scopeAt(i)),
                        i + (args ? 2 : 1));
      }
    }

    // An object, then its selections.
    expr* cur = refTo(id, sy, chain[i - 1], sc);
    const typespec* curTs = sy ? sy->ts : nullptr;
    // The type selected so far, kept only to bind a record field to its
    // member: readers find r.f(i) through the member the select names.
    const typespec* selTs = curTs;
    for (; i < chain.size(); i++) {
      VP::NameContext* part = chain[i];
      VScope& psc = scopeAt(i);
      const bool derefAll = part->suffix() && part->suffix()->KW_ALL();
      // p.f and p(i) select in the object p designates (LRM 8.3, 8.4).
      const access_typespec* viaAccess =
          any_cast<const access_typespec*>(selTs);
      const typespec* const hadTs =
          (viaAccess && !derefAll)
              ? (viaAccess->Elem_typespec()
                     ? viaAccess->Elem_typespec()->Actual_typespec()
                     : nullptr)
              : selTs;
      selTs = nullptr;
      if (derefAll && i + 1 < chain.size()) {
        // p.all.f is p.f: the selection that follows dereferences.
        selTs = hadTs;
        continue;
      }
      VScope* rsc = &psc;
      VP::Explicit_rangeContext* const er = sliceRange(part, psc, rsc);
      if (VP::Association_listContext* al =
              er ? nullptr : part->association_list()) {
        std::vector<expr*> idx;
        for (VP::Association_elementContext* ae : al->association_element())
          idx.push_back(buildActual(ae->actual_part(), psc));
        if (i == mapAt && map && idx.size() == 1 && idx[0])
          idx[0] = (*map)(idx[0]);
        if (const array_typespec* at = any_cast<const array_typespec*>(hadTs))
          if (at->Elem_typespec() && at->Ranges() &&
              at->Ranges()->size() == idx.size())
            selTs = at->Elem_typespec()->Actual_typespec();
        hier_path* fhp = any_cast<hier_path*>(cur);
        // What the path selects last: a record element, or an index or a
        // slice of one.
        ref_obj* ffield = (fhp && fhp->Path_elems()->size() > 1)
                              ? any_cast<ref_obj*>(fhp->Path_elems()->back())
                              : nullptr;
        // Only a field known as a member of the record: obj.method(x) of a
        // protected type and ptr.all(i) keep the shape they had.
        if (ffield && ffield->UhdmType() == uhdmref_obj &&
            any_cast<typespec_member*>(ffield->Actual_group()) == nullptr)
          ffield = nullptr;
        const bool fselected =
            ffield && (ffield->UhdmType() == uhdmbit_select ||
                       ffield->UhdmType() == uhdmvar_select);
        if (ffield && (fselected || idx.size() > 1)) {
          // r.f(i)(j), r.f(i, j): one select, of all the indices, of the
          // field.  A slice selected before has the indices of the field.
          var_select* vs = loc(s.MakeVar_select(), part);
          vs->VpiName(ffield->VpiName());
          vs->Actual_group(ffield->Actual_group());
          VectorOfexpr* xs = s.MakeExprVec();
          if (ffield->UhdmType() == uhdmbit_select)
            xs->push_back(static_cast<bit_select*>(ffield)->VpiIndex());
          else if (ffield->UhdmType() == uhdmvar_select)
            for (expr* x : *static_cast<var_select*>(ffield)->Exprs())
              if (x->UhdmType() != uhdmpart_select) xs->push_back(x);
          for (expr* x : idx) xs->push_back(x);
          for (expr* x : *xs)
            if (x) x->VpiParent(vs);
          vs->Exprs(xs);
          vs->VpiParent(fhp);
          fhp->Path_elems()->back() = vs;
          const std::string text = al->getText();
          fhp->VpiName(StrCat(fhp->VpiName(), "[",
                              text.substr(1, text.size() - 2), "]"));
          fhp->VpiFullName(StrCat(sc.fullName, ".", fhp->VpiName()));
        } else if (idx.size() == 1 && ffield) {
          // r.f(i): the path's last element becomes the indexed field.  As a
          // select of the record `r` it lost the field, and the bit with it.
          bit_select* bs = loc(s.MakeBit_select(), part);
          bs->VpiName(ffield->VpiName());
          if (idx[0]) idx[0]->VpiParent(bs);
          bs->VpiIndex(idx[0]);
          int64_t dummy;
          bs->VpiConstantSelect(constValue(idx[0], dummy));
          bs->Actual_group(ffield->Actual_group());
          bs->VpiParent(fhp);
          fhp->Path_elems()->back() = bs;
          // Spelled like the SystemVerilog select it is, r.f[i]: readers
          // take a path's name apart.
          const std::string text = al->getText();
          fhp->VpiName(StrCat(fhp->VpiName(), "[",
                              text.substr(1, text.size() - 2), "]"));
          fhp->VpiFullName(StrCat(sc.fullName, ".", fhp->VpiName()));
          bs->VpiFullName(StrCat(fhp->VpiFullName(), ".", ffield->VpiName()));
        } else if (idx.size() == 1 && (cur->UhdmType() == uhdmref_obj ||
                                       cur->UhdmType() == uhdmpart_select)) {
          // x(i); and x(hi downto lo)(i), a slice having the indices of x.
          bit_select* bs = loc(s.MakeBit_select(), part);
          bs->VpiName(id);
          bs->VpiFullName(sc.fullName + "." + id);
          if (sy) bs->Actual_group(sy->obj);
          if (idx[0]) idx[0]->VpiParent(bs);
          bs->VpiIndex(idx[0]);
          int64_t dummy;
          bs->VpiConstantSelect(constValue(idx[0], dummy));
          cur = bs;
        } else {
          var_select* vs = loc(s.MakeVar_select(), part);
          vs->VpiName(id);
          vs->VpiFullName(sc.fullName + "." + id);
          if (sy) vs->Actual_group(sy->obj);
          VectorOfexpr* xs = s.MakeExprVec();
          if (bit_select* prev = any_cast<bit_select*>(cur))
            xs->push_back(prev->VpiIndex());
          else if (var_select* prevv = any_cast<var_select*>(cur))
            for (expr* x : *prevv->Exprs())
              if (x->UhdmType() != uhdmpart_select) xs->push_back(x);
          for (expr* x : idx) xs->push_back(x);
          for (expr* x : *xs)
            if (x) x->VpiParent(vs);
          vs->Exprs(xs);
          cur = vs;
        }
        curTs = nullptr;
      } else if (er) {
        hier_path* hp = any_cast<hier_path*>(cur);
        // `.all` dereferences an access value: not a record field.
        ref_obj* field =
            hp ? any_cast<ref_obj*>(hp->Path_elems()->back()) : nullptr;
        if (field && field->VpiName() == "all") field = nullptr, hp = nullptr;
        // r.f(i)(hi downto lo): a slice of an element of the field.
        const bool findexed = field && hp->Path_elems()->size() > 1 &&
                              (field->UhdmType() == uhdmbit_select ||
                               field->UhdmType() == uhdmvar_select);
        const bool indexed = any_cast<bit_select*>(cur) != nullptr ||
                             any_cast<var_select*>(cur) != nullptr;
        if (!any_cast<ref_obj*>(cur) && field == nullptr && !indexed) {
          unsupported(part, ErrorDefinition::UHDM_UNSUPPORTED_EXPR);
          return cur;
        }
        part_select* ps = loc(s.MakePart_select(), part);
        const std::string psName = field ? std::string(field->VpiName()) : id;
        ps->VpiName(psName);
        ps->VpiFullName(sc.fullName + "." + psName);
        if (sy && field == nullptr) ps->Actual_group(sy->obj);
        expr* l = foldedSimple(er->simple_expression(0), *rsc);
        expr* r = foldedSimple(er->simple_expression(1), *rsc);
        if (i == mapAt && map) l = (*map)(l), r = (*map)(r);
        l->VpiParent(ps);
        r->VpiParent(ps);
        ps->Left_range(l);
        ps->Right_range(r);
        int64_t dl, dr;
        ps->VpiConstantSelect(constValue(l, dl) && constValue(r, dr));
        if (findexed) {
          var_select* vs = loc(s.MakeVar_select(), part);
          vs->VpiName(field->VpiName());
          vs->Actual_group(field->Actual_group());
          ps->Actual_group(nullptr);
          VectorOfexpr* xs = s.MakeExprVec();
          if (field->UhdmType() == uhdmbit_select)
            xs->push_back(static_cast<bit_select*>(field)->VpiIndex());
          else
            for (expr* x : *static_cast<var_select*>(field)->Exprs())
              if (x->UhdmType() != uhdmpart_select) xs->push_back(x);
          xs->push_back(ps);
          for (expr* x : *xs)
            if (x) x->VpiParent(vs);
          vs->Exprs(xs);
          vs->VpiParent(hp);
          hp->Path_elems()->back() = vs;
        }
        if (findexed || field) {
          // r.f(hi downto lo): the path's last element becomes the slice.
          if (!findexed) {
            ps->VpiParent(hp);
            hp->Path_elems()->back() = ps;
          }
          hp->VpiName(StrCat(hp->VpiName(), "(",
                             er->simple_expression(0)->getText(), " ",
                             er->direction()->getText(), " ",
                             er->simple_expression(1)->getText(), ")"));
        } else if (indexed) {
          // a(i)(hi downto lo): the slice is the select's last expression.
          var_select* vs = loc(s.MakeVar_select(), part);
          vs->VpiName(id);
          vs->VpiFullName(sc.fullName + "." + id);
          if (sy) vs->Actual_group(sy->obj);
          VectorOfexpr* xs = s.MakeExprVec();
          if (bit_select* prev = any_cast<bit_select*>(cur))
            xs->push_back(prev->VpiIndex());
          else
            for (expr* x : *any_cast<var_select*>(cur)->Exprs())
              if (x->UhdmType() != uhdmpart_select) xs->push_back(x);
          xs->push_back(ps);
          for (expr* x : *xs) x->VpiParent(vs);
          vs->Exprs(xs);
          cur = vs;
        } else {
          cur = ps;
        }
        curTs = nullptr;
      } else if (part->suffix() && part->suffix()->KW_ALL()) {
        // p.all: the object the access value designates.
        operation* op = makeOp(vpiVhdlDerefOp, part);
        addOperand(op, cur);
        const access_typespec* at = any_cast<const access_typespec*>(hadTs);
        if (at && at->Elem_typespec())
          selTs = at->Elem_typespec()->Actual_typespec();
        cur = op;
        curTs = nullptr;
      } else if (part->suffix()) {
        const std::string field = idOf(part->suffix());
        hier_path* hp = any_cast<hier_path*>(cur);
        if (hp == nullptr) {
          hp = loc(s.MakeHier_path(), part);
          hp->Path_elems(s.MakeAnyVec());
          cur->VpiParent(hp);
          hp->Path_elems()->push_back(cur);
        }
        ref_obj* f = loc(s.MakeRef_obj(), part->suffix());
        f->VpiName(field);
        if (const struct_typespec* st = any_cast<const struct_typespec*>(hadTs))
          if (st->Members())
            for (typespec_member* m : *st->Members())
              if (lower(m->VpiName()) == field) {
                f->Actual_group(m);
                selTs =
                    m->Typespec() ? m->Typespec()->Actual_typespec() : nullptr;
              }
        f->VpiParent(hp);
        hp->Path_elems()->push_back(f);
        std::string full;
        for (any* pe : *hp->Path_elems()) {
          if (!full.empty()) full += ".";
          full += std::string(pe->VpiName());
        }
        hp->VpiName(full);
        hp->VpiFullName(sc.fullName + "." + full);
        cur = hp;
        curTs = nullptr;
      } else if (part->name_attribute_part()) {
        const std::string attr =
            idOf(part->name_attribute_part()->attribute_designator());
        VP::Association_listContext* args =
            (i + 1 < chain.size()) ? chain[i + 1]->association_list() : nullptr;
        cur = buildAttribute(attr, cur, curTs, part, args, psc);
        if (args) i++;
        // x'image(2), s'delayed(t)(3): no longer the object, a value.
        return selected(cur, i + 1);
      } else {
        unsupported(part, ErrorDefinition::UHDM_UNSUPPORTED_EXPR);
      }
    }
    return cur;
  }
  // -------------------------------------------------------- declarations
  VectorOftask_func* m_unitTaskFuncs = nullptr;  // where subprograms go
  any* m_unitObj = nullptr;

  static void addToScope(Serializer& s, scope* c, variables* v) {
    if (c->Variables() == nullptr) c->Variables(s.MakeVariablesVec());
    v->VpiParent(c);
    c->Variables()->push_back(v);
  }
  static void addToScope(Serializer& s, scope* c, typespec* ts) {
    if (ts == nullptr) return;
    if (c->Typespecs() == nullptr) c->Typespecs(s.MakeTypespecVec());
    if (ts->VpiParent() == nullptr) ts->VpiParent(c);
    c->Typespecs()->push_back(ts);
  }
  static void addToScope(Serializer& s, scope* c, parameter* p,
                         param_assign* pa) {
    if (c->Parameters() == nullptr) c->Parameters(s.MakeAnyVec());
    if (c->Param_assigns() == nullptr)
      c->Param_assigns(s.MakeParam_assignVec());
    p->VpiParent(c);
    pa->VpiParent(c);
    c->Parameters()->push_back(p);
    c->Param_assigns()->push_back(pa);
  }

  // A generic or constant: parameter + param_assign, folded when possible.
  // constant c : t := (a, b, c);  A constant of an unconstrained array type
  // takes its index range from its initial value (LRM 6.4.2.2): a positional
  // aggregate or a string literal of n elements runs from the left bound of
  // the index subtype, ascending (LRM 9.3.3.3).  c'range, c'length and a
  // generate over them then fold.  Any other value, an index subtype other
  // than natural or positive, and the predefined vectors (whose constants
  // readers size from the value) leave the type as it is.
  // `predefined`: the predefined vectors too, from index 0 -- a generic,
  // whose instance has the bounds of its actual.
  typespec* constrainedByValue(typespec* ts, VP::ExpressionContext* e, Ctx* c,
                               bool predefined = false) {
    if (ts == nullptr) return ts;
    if (const VectorOfrange* rs = rangesOf(ts); rs && !rs->empty()) return ts;
    int64_t left = 0;
    if (const array_typespec* at = any_cast<const array_typespec*>(ts)) {
      if (!at->VhpiIsUnconstrainedP() || at->Index_typespecs() == nullptr ||
          at->Index_typespecs()->size() != 1)
        return ts;
      const typespec* idx = at->Index_typespecs()->front()->Actual_typespec();
      if (idx == nullptr) return ts;
      if (idx == builtinType("positive"))
        left = 1;
      else if (idx != builtinType("natural"))
        return ts;
    } else if (!predefined || !unconstrainedVector(ts)) {
      return ts;
    }
    VP::Simple_expressionContext* se = e ? e->simple_expression() : nullptr;
    if (se == nullptr || se->primary().size() != 1 || se->DOUBLESTAR())
      return ts;
    int64_t count = 0;
    if (VP::AggregateContext* ag = se->primary(0)->aggregate()) {
      const std::vector<VP::Element_associationContext*> els =
          ag->element_association();
      // (x) is a parenthesized expression, not an aggregate.
      if (els.size() < 2) return ts;
      for (VP::Element_associationContext* el : els)
        if (el->choices() != nullptr) return ts;
      count = static_cast<int64_t>(els.size());
    } else if (antlr4::tree::TerminalNode* bs =
                   se->primary(0)->BIT_STRING_LITERAL()) {
      // x"a5": one element per bit of the literal.
      Val bits;
      if (!valBitString(bs->getText(), bits) || bits.elems.empty()) return ts;
      count = static_cast<int64_t>(bits.elems.size());
    } else if (VP::NameContext* n = bareName(e)) {
      VP::Name_literalContext* lit = n->name_literal();
      if (lit == nullptr || lit->operator_symbol() == nullptr) return ts;
      std::string text = lit->operator_symbol()->getText();
      if (text.size() < 3) return ts;
      // "" inside the literal is one quotation mark.
      text = text.substr(1, text.size() - 2);
      for (size_t k = 0; k < text.size(); k++, count++)
        if (text[k] == '"' && k + 1 < text.size() && text[k + 1] == '"') k++;
    } else {
      return ts;
    }
    return constrain(
        ts, {makeRange(intConst(left, c), intConst(left + count - 1, c), c)},
        c);
  }

  // A constant of an unconstrained array type whose value is computed
  // (`constant table : table_t := fill(N);`) has the bounds of that value
  // (LRM 6.4.2.2): table'range and table'length then fold.  A literal or a
  // positional aggregate is left to constrainedByValue.
  typespec* constrainedByComputed(typespec* ts, VP::ExpressionContext* e,
                                  Ctx* c, VScope& sc,
                                  std::shared_ptr<ValCell>& cell) {
    if (ts == nullptr || e == nullptr) return ts;
    if (const VectorOfrange* rs = rangesOf(ts); rs && !rs->empty()) return ts;
    const array_typespec* at = any_cast<const array_typespec*>(ts);
    if (!unconstrainedVector(ts) &&
        (at == nullptr || !at->VhpiIsUnconstrainedP()))
      return ts;
    if (VP::Simple_expressionContext* se = e->simple_expression();
        se && se->primary().size() == 1 && !se->DOUBLESTAR()) {
      if (se->primary(0)->aggregate() || se->primary(0)->BIT_STRING_LITERAL())
        return ts;
      VP::NameContext* n = bareName(e);
      if (n && n->name() == nullptr && n->name_literal() &&
          n->name_literal()->identifier() == nullptr)
        return ts;
    }
    Val proto, v;
    if (!protoFromTs(ts, proto) || !valExpr(e, sc, &proto, v) ||
        !valAssign(proto, v) || !valComplete(proto))
      return ts;
    const size_t nd =
        (at && at->Index_typespecs()) ? at->Index_typespecs()->size() : 1;
    std::vector<range*> ranges;
    const Val* a = &proto;
    for (size_t k = 0; k < nd; k++) {
      // (Two folded bounds do not tell the direction of a null range.)
      if (a->kind != Val::Array || !a->bounded || a->elems.empty()) return ts;
      ranges.push_back(
          makeRange(intConst(a->left, c), intConst(a->right(), c), c));
      a = &a->elems.front();
    }
    typespec* constrained = constrain(ts, ranges, c);
    if (constrained != ts) {
      cell = std::make_shared<ValCell>();
      cell->epoch = m_valEpoch;
      cell->ok = true;
      cell->v = std::move(proto);
    }
    return constrained;
  }

  // signal s : unsigned := x"a5";  variable v : std_logic_vector := "1001";
  // VHDL-2019 lets a signal or a variable of an unconstrained array type
  // take its constraint from its initial value, as a constant does (LRM
  // 6.4.2.3, 6.4.2.4): a literal or a positional aggregate (constrainedByValue)
  // or a value folded at elaboration (constrainedByComputed).
  typespec* constrainedByInit(typespec* ts,
                              VP::Conditional_expressionContext* init, Ctx* c,
                              VScope& sc) {
    if (init == nullptr || init->expression().size() != 1) return ts;
    VP::ExpressionContext* e = init->expression(0);
    if (typespec* t = constrainedByValue(ts, e, c, true); t != ts) return t;
    std::shared_ptr<ValCell> unused;
    return constrainedByComputed(ts, e, c, sc, unused);
  }

  parameter* makeParameter(const std::string& name, typespec* ts,
                           VP::Conditional_expressionContext* init,
                           const GenericActual* actual, bool local, Ctx* c,
                           VScope& sc, scope* target, expr* value = nullptr) {
    std::shared_ptr<ValCell> computed;
    if (actual == nullptr && init && init->expression().size() == 1) {
      ts = constrainedByValue(ts, init->expression(0), c);
      ts = constrainedByComputed(ts, init->expression(0), c, sc, computed);
    } else if (actual && actual->init) {
      // A generic of an unconstrained type has the bounds of its actual
      // (LRM 6.5.6.2): those of an object of the type, or the ones a string
      // or a positional aggregate gives.
      typespec* ats = nullptr;
      if (VP::NameContext* an = bareName(actual->init);
          an && actual->initScope && an->name() == nullptr &&
          an->name_literal() && an->name_literal()->identifier()) {
        const Sym* asy = actual->initScope->find(idOf(an));
        if (asy && asy->kind == Sym::Object) ats = asy->ts;
      }
      if (typespec* t = constrainedByActual(ts, ats); t != ts)
        ts = t;
      else
        ts = constrainedByValue(ts, actual->init, c, true);
    }
    parameter* p = loc(s.MakeParameter(), c);
    p->VpiName(name);
    p->VpiFullName(sc.fullName + "." + name);
    p->VpiLocalParam(local);
    if (ts) p->Typespec(refTs(ts, p));
    param_assign* pa = loc(s.MakeParam_assign(), c);
    pa->Lhs(p);
    Sym sy;
    sy.kind = Sym::Object;
    sy.obj = p;
    sy.ts = ts;
    expr* rhs = nullptr;
    if (actual && !actual->pieces.empty()) {
      // Null, and reported, when the pieces do not make a value of the type.
      rhs = partialHighConn(ts, actual->pieces, *actual->piecesScope);
      pa->VpiOverriden(true);
    } else if (actual) {
      sy.hasValue = actual->hasValue;
      sy.value = actual->value;
      sy.hasStr = actual->hasStr;
      sy.str = actual->str;
      sy.init = actual->init;
      sy.initScope = actual->initScope;
      rhs = actual->hasValue ? intConst(actual->value, c) : actual->ex;
      pa->VpiOverriden(true);
    } else if (init) {
      int64_t v;
      auto folded = init->expression().size() == 1
                        ? m_elabFolded.find(init->expression(0))
                        : m_elabFolded.end();
      if (folded != m_elabFolded.end()) {
        // The value of its impure call where the declaration is elaborated.
        sy.hasValue = true;
        sy.value = folded->second;
        rhs = intConst(folded->second, init);
      } else if (init->expression().size() == 1 &&
                 evalStatic(init->expression(0), sc, v)) {
        sy.hasValue = true;
        sy.value = v;
        rhs = intConst(v, init);
      } else {
        if (init->expression().size() == 1) {
          sy.hasStr = evalString(init->expression(0), sc, sy.str);
          sy.init = init->expression(0);
          sy.initScope = &sc;
          sy.cell = computed;
        }
        rhs = asContextType(buildConditionalExpr(init, sc), tsFamily(ts));
      }
    } else {
      rhs = value;
    }
    if (rhs) {
      rhs->VpiParent(pa);
      pa->Rhs(rhs);
    }
    addToScope(s, target, p, pa);
    sc.add(name, sy);
    return p;
  }

  expr* buildConditionalExpr(VP::Conditional_expressionContext* ce,
                             VScope& sc) {
    if (ce == nullptr) return nullptr;
    std::vector<VP::ExpressionContext*> xs = ce->expression();
    std::vector<VP::ConditionContext*> cs = ce->condition();
    expr* result = buildExpr(xs.back(), sc);
    for (int k = (int)cs.size() - 1; k >= 0; k--) {
      operation* op = makeOp(vpiConditionOp, ce);
      addOperand(op, buildExpr(cs[k]->expression(), sc));
      addOperand(op, buildExpr(xs[k], sc));
      addOperand(op, result);
      result = op;
    }
    return result;
  }

  // The object of a VHDL signal / port: a net of the class of its type.
  // The type a SIGNAL or PORT of a range-constrained integer subtype is
  // given: the vector of the fewest bits covering its range, as VHDL
  // synthesis does (`natural range 0 to 3` is `logic [1:0]`; a range that
  // reaches below 0 is signed, in two's complement).  An SV module
  // instantiating the entity then sees the port width every VHDL
  // synthesis tool gives it (#4406).  Unconstrained integer, natural and
  // positive, and a range with a bound that does not fold, stay 32-bit.
  // Only the object is resized: its symbol keeps the integer subtype,
  // whose range the 'high / 'low / 'range attributes read.
  typespec* intRangeAsVector(typespec* ts, Ctx* c) {
    if (any_cast<int_typespec*>(ts) == nullptr) return ts;
    int64_t l = 0, r = 0;
    if (!rangeBounds(ts, l, r)) return ts;
    const int64_t lo = std::min(l, r), hi = std::max(l, r);
    int width = 1;
    if (lo >= 0) {
      while (width < 63 && (hi >> width) != 0) ++width;
    } else {
      // Two's complement: [-2^(w-1), 2^(w-1)-1] must cover [lo, hi].
      while (width < 64 && (lo < -(int64_t{1} << (width - 1)) ||
                            hi > (int64_t{1} << (width - 1)) - 1))
        ++width;
    }
    logic_typespec* t = loc(s.MakeLogic_typespec(), c);
    t->VpiName(ts->VpiName());
    t->VpiVector(true);
    t->VpiSigned(lo < 0);
    range* rg = makeRange(intConst(width - 1, c), intConst(0, c), c);
    rg->VpiParent(t);
    VectorOfrange* rs = s.MakeRangeVec();
    rs->push_back(rg);
    t->Ranges(rs);
    m_tsFamily[t] = "integer";
    return t;
  }

  any* makeNet(const std::string& name, typespec* ts, Ctx* c, VScope& sc) {
    auto fill = [&](auto* n) {
      loc(n, c);
      n->VpiName(name);
      n->VpiFullName(sc.fullName + "." + name);
      if (ts) n->Typespec(refTs(ts, n));
      return n;
    };
    if (auto at = any_cast<array_typespec*>(ts)) {
      array_net* an = fill(s.MakeArray_net());
      if (at->Ranges()) {
        VectorOfrange* rs = s.MakeRangeVec();
        for (range* r : *at->Ranges()) rs->push_back(r);
        an->Ranges(rs);
      }
      logic_net* elem = loc(s.MakeLogic_net(), c);
      elem->VpiName(name);
      elem->VpiFullName(sc.fullName + "." + name);
      elem->VpiParent(an);
      if (at->Elem_typespec())
        elem->Typespec(refTs(at->Elem_typespec()->Actual_typespec(), elem));
      VectorOfnet* nets = s.MakeNetVec();
      nets->push_back(elem);
      an->Nets(nets);
      return an;
    }
    if (any_cast<enum_typespec*>(ts)) return fill(s.MakeEnum_net());
    if (any_cast<struct_typespec*>(ts)) return fill(s.MakeStruct_net());
    if (any_cast<int_typespec*>(ts)) return fill(s.MakeInteger_net());
    logic_net* n = fill(s.MakeLogic_net());
    n->VpiNetType(vpiLogicNet);
    return n;
  }

  variables* makeVar(const std::string& name, typespec* ts, Ctx* c,
                     VScope& sc) {
    auto fill = [&](auto* v) {
      loc(v, c);
      v->VpiName(name);
      v->VpiFullName(sc.fullName + "." + name);
      if (ts) v->Typespec(refTs(ts, v));
      return v;
    };
    if (auto at = any_cast<array_typespec*>(ts)) {
      array_var* av = fill(s.MakeArray_var());
      if (at->Ranges()) {
        VectorOfrange* rs = s.MakeRangeVec();
        for (range* r : *at->Ranges()) rs->push_back(r);
        av->Ranges(rs);
      }
      return av;
    }
    if (any_cast<enum_typespec*>(ts)) return fill(s.MakeEnum_var());
    if (any_cast<class_typespec*>(ts)) return fill(s.MakeClass_var());
    if (any_cast<struct_typespec*>(ts)) return fill(s.MakeStruct_var());
    if (any_cast<int_typespec*>(ts)) return fill(s.MakeInt_var());
    if (any_cast<real_typespec*>(ts)) return fill(s.MakeReal_var());
    if (any_cast<bit_typespec*>(ts)) return fill(s.MakeBit_var());
    // An access value and a file are handles.
    if (any_cast<access_typespec*>(ts) || any_cast<file_typespec*>(ts))
      return fill(s.MakeChandle_var());
    return fill(s.MakeLogic_var());
  }

  // What a port declaration says, whichever class it declares: a signal,
  // or the variable of a protected type VHDL-2019 allows.
  struct PortDecl {
    VP::Identifier_listContext* identifier_list = nullptr;
    VP::Signal_modeContext* signal_mode = nullptr;
    VP::Interface_type_indicationContext* interface_type_indication = nullptr;
    VP::Conditional_expressionContext* conditional_expression = nullptr;
    VP::Mode_view_indicationContext* mode_view_indication = nullptr;
    bool variable = false;
    bool bus = false;
  };
  static bool portDeclOf(VP::Interface_object_declarationContext* o,
                         PortDecl& pd) {
    if (o == nullptr) return false;
    if (VP::Interface_signal_declarationContext* sd =
            o->interface_signal_declaration()) {
      pd.identifier_list = sd->identifier_list();
      pd.signal_mode = sd->signal_mode();
      pd.interface_type_indication = sd->interface_type_indication();
      pd.conditional_expression = sd->conditional_expression();
      pd.mode_view_indication = sd->mode_view_indication();
      pd.bus = sd->KW_BUS() != nullptr;
      return true;
    }
    if (VP::Interface_variable_declarationContext* vd =
            o->interface_variable_declaration()) {
      pd.identifier_list = vd->identifier_list();
      pd.signal_mode = vd->signal_mode();
      pd.interface_type_indication = vd->interface_type_indication();
      pd.conditional_expression = vd->conditional_expression();
      pd.variable = true;
      return true;
    }
    return false;
  }

  static std::vector<VP::IdentifierContext*> interfaceIds(
      VP::Interface_elementContext* ie) {
    VP::Interface_declarationContext* d = ie->interface_declaration();
    if (VP::Interface_object_declarationContext* o =
            d->interface_object_declaration()) {
      if (o->interface_constant_declaration())
        return o->interface_constant_declaration()
            ->identifier_list()
            ->identifier();
      if (o->interface_signal_declaration())
        return o->interface_signal_declaration()
            ->identifier_list()
            ->identifier();
      if (o->interface_variable_declaration())
        return o->interface_variable_declaration()
            ->identifier_list()
            ->identifier();
      if (o->interface_file_declaration())
        return o->interface_file_declaration()->identifier_list()->identifier();
    }
    if (VP::Interface_type_declarationContext* t =
            d->interface_type_declaration())
      return {t->interface_incomplete_type_declaration()->identifier()};
    return {};
  }

  // The key of a subprogram's designator in a scope: an operator symbol
  // without its quotes.
  static std::string designatorKey(antlr4::tree::ParseTree* des) {
    std::string name = idOf(des);
    if (name.size() > 2 && name.front() == '"' && name.back() == '"')
      name = name.substr(1, name.size() - 2);
    return name;
  }

  static VP::DesignatorContext* interfaceDesignator(
      VP::Interface_subprogram_declarationContext* sd) {
    VP::Interface_subprogram_specificationContext* spec =
        sd->interface_subprogram_specification();
    return spec->interface_function_specification()
               ? spec->interface_function_specification()->designator()
               : spec->interface_procedure_specification()->designator();
  }

  static VP::Interface_listContext* genericList(VP::Generic_clauseContext* g) {
    return g ? g->generic_list()->interface_list() : nullptr;
  }

  // True when a generic of the clause is a constant without a default, or a
  // type: nothing but a generic map gives it a value.
  static bool hasUnboundGeneric(VP::Generic_clauseContext* g) {
    VP::Interface_listContext* il = genericList(g);
    if (il == nullptr) return false;
    for (VP::Interface_elementContext* ie : il->interface_element()) {
      VP::Interface_declarationContext* d = ie->interface_declaration();
      if (d->interface_type_declaration()) return true;
      VP::Interface_object_declarationContext* o =
          d->interface_object_declaration();
      if (o == nullptr) continue;
      if (auto cd = o->interface_constant_declaration()) {
        if (cd->conditional_expression() == nullptr) return true;
      } else if (auto sd = o->interface_signal_declaration()) {
        if (sd->mode_view_indication() == nullptr &&
            sd->conditional_expression() == nullptr)
          return true;
      }
    }
    return false;
  }

  // The generics of a list that nothing but an actual gives a value (LRM
  // 6.5.6.2): a constant without a default, a type, a subprogram without a
  // default.  By the name an association gives each, with the name as
  // declared.  Not a package, whose formal with a generic map of its own
  // stands for that instance when it has no actual (GHDL elaborates it);
  // nor a constant of an anonymous type (`g : type is private`, VHDL-2019),
  // which no implementation checks this for.
  static std::vector<std::pair<std::string, std::string>>
  genericsWithoutDefault(VP::Interface_listContext* il) {
    std::vector<std::pair<std::string, std::string>> out;
    if (il == nullptr) return out;
    for (VP::Interface_elementContext* ie : il->interface_element()) {
      VP::Interface_declarationContext* d = ie->interface_declaration();
      bool needed = false;
      if (d->interface_type_declaration()) {
        needed = true;
      } else if (VP::Interface_subprogram_declarationContext* sd =
                     d->interface_subprogram_declaration()) {
        if (sd->interface_subprogram_default() == nullptr)
          out.emplace_back(idOf(interfaceDesignator(sd)),
                           interfaceDesignator(sd)->getText());
        continue;
      } else if (VP::Interface_object_declarationContext* o =
                     d->interface_object_declaration()) {
        if (auto cd = o->interface_constant_declaration())
          needed =
              cd->conditional_expression() == nullptr &&
              cd->interface_type_indication()->anonymous_type_indication() ==
                  nullptr;
        else if (auto sg = o->interface_signal_declaration())
          needed =
              sg->mode_view_indication() == nullptr &&
              sg->conditional_expression() == nullptr &&
              sg->interface_type_indication()->anonymous_type_indication() ==
                  nullptr;
      }
      if (!needed) continue;
      for (VP::IdentifierContext* id : interfaceIds(ie))
        out.emplace_back(idOf(id), id->getText());
    }
    return out;
  }

  // The generics of a generic list that are not constants, by the name an
  // association gives them (an operator symbol in its quotes).
  static std::map<std::string, GenericKind> genericKinds(
      VP::Interface_listContext* il) {
    std::map<std::string, GenericKind> out;
    if (il == nullptr) return out;
    for (VP::Interface_elementContext* ie : il->interface_element()) {
      VP::Interface_declarationContext* d = ie->interface_declaration();
      if (VP::Interface_type_declarationContext* t =
              d->interface_type_declaration())
        out[idOf(t->interface_incomplete_type_declaration()->identifier())] =
            GenericKind::Type;
      else if (VP::Interface_subprogram_declarationContext* sd =
                   d->interface_subprogram_declaration())
        out[idOf(interfaceDesignator(sd))] = GenericKind::Subprogram;
      else if (VP::Interface_package_declarationContext* pd =
                   d->interface_package_declaration())
        out[idOf(pd->identifier())] = GenericKind::Package;
    }
    return out;
  }

  // The name an actual is, when it is only a name: it parses as an
  // expression or as a subtype indication.
  static VP::NameContext* actualName(VP::Association_elementContext* ae) {
    VP::Actual_partContext* ap = ae->actual_part();
    VP::Actual_designatorContext* ad = ap ? ap->actual_designator() : nullptr;
    if (ad == nullptr || ap->name() || ad->KW_INERTIAL()) return nullptr;
    if (VP::Subtype_indicationContext* si = ad->subtype_indication())
      return (si->constraint() == nullptr &&
              si->resolution_indication() == nullptr)
                 ? si->type_mark()->name()
                 : nullptr;
    return ad->expression() ? bareName(ad->expression()) : nullptr;
  }

  // The subprograms named `key` visible from `sc`: every overload.
  static void visibleSubprograms(const std::string& key, const VScope& sc,
                                 std::vector<Sym>& out) {
    for (const std::vector<Sym>* set : sc.findVisible(key))
      for (const Sym& sy : *set)
        if (sy.kind == Sym::Subprogram) out.push_back(sy);
  }

  // The actual of a generic subprogram: a subprogram name or an operator
  // symbol.  None is found for a predefined operation, which nothing
  // declares.  Anything else is reported.
  void subprogramActual(VP::Association_elementContext* ae, VScope& sc,
                        std::vector<Sym>& out) {
    VP::NameContext* n = actualName(ae);
    std::vector<VP::NameContext*> chain;
    nameChain(n, chain);
    VP::Name_literalContext* lit =
        chain.empty() ? nullptr : chain[0]->name_literal();
    if (lit && lit->operator_symbol() && chain.size() == 1) {
      visibleSubprograms(designatorKey(lit), sc, out);
      return;
    }
    if (lit == nullptr || lit->identifier() == nullptr) {
      unsupported(ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
      return;
    }
    std::string id;
    const std::vector<Sym>* syms = nullptr;
    if (resolveBase(chain, sc, id, syms) != chain.size()) {
      unsupported(ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
      return;
    }
    if (chain.size() == 1) {
      visibleSubprograms(id, sc, out);
    } else if (syms) {
      for (const Sym& sy : *syms)
        if (sy.kind == Sym::Subprogram) out.push_back(sy);
    }
  }

  // The actual of a generic package: the name of a package instance.
  PackageInfo* packageActual(VP::Association_elementContext* ae, VScope& sc) {
    VP::NameContext* n = actualName(ae);
    std::vector<VP::NameContext*> chain;
    nameChain(n, chain);
    PackageInfo* p = nullptr;
    bool simple = !chain.empty();
    for (size_t k = 0; k < chain.size(); k++)
      if (k == 0 ? (chain[0]->name_literal() == nullptr ||
                    chain[0]->name_literal()->identifier() == nullptr)
                 : chain[k]->suffix() == nullptr)
        simple = false;
    if (simple && chain.size() == 1) {
      const std::string id = idOf(chain[0]);
      if (const Sym* sy = sc.find(id); sy && sy->kind == Sym::Package) {
        // The generic package of a definition: no instance to pass on.
        if (sy->pkg == nullptr) return nullptr;
        p = sy->pkg;
      } else if (sy == nullptr)
        p = findPackage("", id);
    } else if (simple && chain.size() == 2 &&
               isLibrary(libraryName(idOf(chain[0]), sc))) {
      p = findPackage(libraryName(idOf(chain[0]), sc),
                      idOf(chain[1]->suffix()));
    }
    if (p == nullptr) {
      unsupported(ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
      return nullptr;
    }
    ensurePackage(*p);
    return p;
  }

  // The actual a generic map gives the generic of kind `kind`, read in the
  // instantiating scope: a constant's is folded when it can be.
  GenericActual genericActual(GenericKind kind,
                              VP::Association_elementContext* ae, VScope& sc) {
    GenericActual ga;
    VP::Actual_designatorContext* ad = ae->actual_part()->actual_designator();
    switch (kind) {
      case GenericKind::Type:
        ga.type = actualType(ae, sc);
        break;
      case GenericKind::Subprogram:
        subprogramActual(ae, sc, ga.subprograms);
        break;
      case GenericKind::Package:
        ga.pkg = packageActual(ae, sc);
        break;
      case GenericKind::Constant:
        if (ad->expression() && ae->actual_part()->name() == nullptr &&
            evalStatic(ad->expression(), sc, ga.value))
          ga.hasValue = true;
        else {
          if (ad->expression() && ae->actual_part()->name() == nullptr)
            ga.hasStr = evalString(ad->expression(), sc, ga.str);
          ga.ex = buildActual(ae->actual_part(), sc);
        }
        break;
    }
    return ga;
  }

  // The actuals of a generic map, by formal.  A generic subprogram left
  // without one whose default is `<>` takes the subprograms of its own
  // name visible where the unit is instantiated (LRM 6.5.6.2).
  std::map<std::string, GenericActual> genericActuals(
      VP::Interface_listContext* il, VP::Generic_map_aspectContext* gm,
      VScope& sc) {
    std::map<std::string, GenericActual> actuals;
    if (il == nullptr) return actuals;
    if (gm) {
      std::vector<std::string> names;
      interfaceNames(il, names);
      const std::map<std::string, GenericKind> kinds = genericKinds(il);
      for (auto& [formal, ae] : associate(gm->association_list(), names)) {
        VP::Actual_designatorContext* ad =
            ae->actual_part() ? ae->actual_part()->actual_designator()
                              : nullptr;
        if (ad == nullptr || ad->KW_OPEN()) continue;
        auto k = kinds.find(formal);
        actuals[formal] = genericActual(
            k == kinds.end() ? GenericKind::Constant : k->second, ae, sc);
      }
    }
    defaultSubprogramActuals(il, sc, actuals);
    return actuals;
  }

  void defaultSubprogramActuals(VP::Interface_listContext* il, VScope& sc,
                                std::map<std::string, GenericActual>& actuals) {
    if (il == nullptr) return;
    for (VP::Interface_elementContext* ie : il->interface_element()) {
      VP::Interface_subprogram_declarationContext* sd =
          ie->interface_declaration()->interface_subprogram_declaration();
      if (sd == nullptr || sd->interface_subprogram_default() == nullptr ||
          sd->interface_subprogram_default()->BOX() == nullptr)
        continue;
      VP::DesignatorContext* des = interfaceDesignator(sd);
      if (actuals.count(idOf(des))) continue;
      GenericActual ga;
      visibleSubprograms(designatorKey(des), sc, ga.subprograms);
      if (!ga.subprograms.empty()) actuals[idOf(des)] = ga;
    }
  }

  // The actual of a generic type: a subtype indication, which parses as
  // one or as an expression that is a name (`bit_vector(7 downto 0)`).
  typespec* actualType(VP::Association_elementContext* ae, VScope& sc) {
    VP::Actual_designatorContext* ad =
        ae->actual_part() ? ae->actual_part()->actual_designator() : nullptr;
    if (ad == nullptr || ae->actual_part()->name()) return nullptr;
    if (ad->subtype_indication())
      return buildSubtype(ad->subtype_indication(), sc);
    VP::NameContext* n =
        ad->expression() ? bareName(ad->expression()) : nullptr;
    return n ? buildSubtypeTs(n, nullptr, ae, sc) : nullptr;
  }

  // The signature of a subprogram specification, read from its text.
  static void setSignature(Sym& sy, VP::Interface_listContext* formals,
                           VP::Type_markContext* result) {
    sy.hasSignature = true;
    sy.formalNames.clear();
    sy.formalTypes.clear();
    if (formals) {
      for (VP::Interface_elementContext* ie : formals->interface_element()) {
        std::string mark;
        if (VP::Interface_object_declarationContext* o =
                ie->interface_declaration()->interface_object_declaration()) {
          VP::Interface_type_indicationContext* ti = nullptr;
          if (auto cd = o->interface_constant_declaration())
            ti = cd->interface_type_indication();
          else if (auto sd = o->interface_signal_declaration())
            ti = sd->interface_type_indication();
          else if (auto vd = o->interface_variable_declaration())
            ti = vd->interface_type_indication();
          if (ti && ti->subtype_indication())
            mark = typeMarkName(ti->subtype_indication()->type_mark()->name());
          else if (auto sd = o->interface_signal_declaration();
                   sd && sd->mode_view_indication() &&
                   sd->mode_view_indication()->subtype_indication())
            mark = typeMarkName(sd->mode_view_indication()
                                    ->subtype_indication()
                                    ->type_mark()
                                    ->name());
          else if (auto fd = o->interface_file_declaration())
            mark = typeMarkName(fd->subtype_indication()->type_mark()->name());
        }
        for (VP::IdentifierContext* id : interfaceIds(ie)) {
          sy.formalNames.push_back(idOf(id));
          sy.formalTypes.push_back(mark);
        }
      }
    }
    sy.returnType = result ? typeMarkName(result->name()) : "";
  }

  // A subprogram: function or task (procedure), with its body when given.
  static VP::Subprogram_headerContext* headerOf(
      VP::Subprogram_specificationContext* spec) {
    return spec->function_specification()
               ? spec->function_specification()->subprogram_header()
               : spec->procedure_specification()->subprogram_header();
  }

  // A generic subprogram's declaration or body: kept for its
  // instantiations, and the body completes the instances made before it.
  void registerGenericSubprogram(VP::Subprogram_specificationContext* spec,
                                 VP::Subprogram_bodyContext* body, VScope& sc) {
    if (headerOf(spec)->generic_map_aspect()) {
      // generic (...) generic map (...): the instance, declared in place.
      unsupported(spec, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
      return;
    }
    const bool isFunction = spec->function_specification() != nullptr;
    VP::DesignatorContext* des =
        isFunction ? spec->function_specification()->designator()
                   : spec->procedure_specification()->designator();
    VP::Formal_parameter_listContext* fpl =
        isFunction ? spec->function_specification()->formal_parameter_list()
                   : spec->procedure_specification()->formal_parameter_list();
    const std::string name = designatorKey(des);
    Sym signature;
    setSignature(
        signature, fpl ? fpl->interface_list() : nullptr,
        isFunction ? spec->function_specification()->type_mark() : nullptr);
    GenericSubprogram* g = nullptr;
    for (auto* m : {&sc.syms, &sc.bodySyms}) {
      auto it = m->find(name);
      if (it == m->end() || g) continue;
      for (Sym& sy : it->second)
        if (sy.kind == Sym::GenericSub && sy.generic->body == nullptr &&
            sy.generic->isFunction == isFunction &&
            sy.formalTypes == signature.formalTypes &&
            sy.returnType == signature.returnType) {
          g = sy.generic;
          break;
        }
    }
    if (g == nullptr) {
      g = &m_genericSubprograms.emplace_back();
      g->isFunction = isFunction;
      g->spec = spec;
      g->scope = &sc;
      g->file = m_file;
      g->fileId = m_fileId;
      Sym sy = signature;
      sy.kind = Sym::GenericSub;
      sy.isFunction = isFunction;
      sy.generic = g;
      sc.add(name, sy);
    }
    if (body == nullptr) return;
    // The body's specification names the generics and the formals its
    // statements use.
    g->spec = spec;
    g->body = body;
    g->bodyFile = m_file;
    g->bodyFileId = m_fileId;
    for (const GenericSubprogram::Pending& p : g->pending)
      buildSubprogramBody(p.tf, body, *p.scope);
    g->pending.clear();
  }

  // function f is new g [signature] [generic map (...)];  the subprogram
  // g's specification and body declare with these actuals, under the name
  // f (LRM 4.4).
  void buildSubprogramInstance(
      VP::Subprogram_instantiation_declarationContext* si, VScope& sc) {
    const bool isFunction = si->subprogram_kind()->KW_FUNCTION() != nullptr;
    std::vector<VP::NameContext*> chain;
    nameChain(si->name(), chain);
    std::string id;
    const std::vector<Sym>* syms = nullptr;
    std::vector<const Sym*> candidates;
    VP::Name_literalContext* lit = chain[0]->name_literal();
    if (lit && lit->operator_symbol() && chain.size() == 1) {
      id = designatorKey(lit);
      syms = sc.findAll(id);
    } else if (lit == nullptr || lit->identifier() == nullptr ||
               resolveBase(chain, sc, id, syms) != chain.size()) {
      syms = nullptr;
    }
    std::vector<const std::vector<Sym>*> sets;
    if (syms) sets.push_back(syms);
    if (syms && chain.size() == 1)
      for (const std::vector<Sym>* set : sc.findVisible(id))
        if (set != syms) sets.push_back(set);
    for (const std::vector<Sym>* set : sets)
      for (const Sym& sy : *set)
        if (sy.kind == Sym::GenericSub && sy.generic->isFunction == isFunction)
          candidates.push_back(&sy);
    // A signature tells overloaded generic subprograms apart.
    const Sym* pick = candidates.empty() ? nullptr : candidates.front();
    if (VP::SignatureContext* sg = si->signature(); sg && pick) {
      std::vector<VP::Type_markContext*> marks = sg->type_mark();
      std::string result;
      if (sg->KW_RETURN() && !marks.empty()) {
        result = typeMarkName(marks.back()->name());
        marks.pop_back();
      }
      pick = nullptr;
      for (const Sym* cand : candidates) {
        bool same = cand->formalTypes.size() == marks.size() &&
                    family(cand->returnType) == family(result);
        for (size_t k = 0; same && k < marks.size(); k++)
          same = family(cand->formalTypes[k]) ==
                 family(typeMarkName(marks[k]->name()));
        if (same && pick == nullptr) pick = cand;
      }
    }
    if (pick == nullptr) {
      unsupported(si, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
      return;
    }
    GenericSubprogram* g = pick->generic;
    SubprogramInstance inst;
    inst.generic = g;
    inst.name = designatorKey(si->designator());
    inst.into = &sc;
    inst.actuals =
        genericActuals(headerOf(g->spec)->generic_list()->interface_list(),
                       si->generic_map_aspect(), sc);
    const std::string savedFile = m_file;
    const PathId savedFileId = m_fileId;
    m_file = g->body ? g->bodyFile : g->file;
    m_fileId = g->body ? g->bodyFileId : g->fileId;
    buildSubprogram(g->spec, g->body, *g->scope, &inst);
    m_file = savedFile;
    m_fileId = savedFileId;
  }

  // The declarations and statements of a subprogram's body, read in the
  // scope of its formals.
  void buildSubprogramBody(task_func* tf, VP::Subprogram_bodyContext* body,
                           VScope& fs) {
    for (VP::Process_declarative_itemContext* it :
         body->process_declarative_item())
      buildProcessDeclItem(it, fs, tf);
    begin* b = loc(s.MakeBegin(), body);
    b->VpiFullName(fs.fullName);
    // What its return statements require of their values.
    const std::string savedReturn = m_returnFamily;
    m_returnFamily.clear();
    if (const function* f = any_cast<const function*>(tf); f && f->Return())
      m_returnFamily = tsFamily(typeOf(f->Return()->Typespec()));
    b->Stmts(buildStmtList(body->sequential_statement(), fs, b));
    m_returnFamily = savedReturn;
    b->VpiParent(tf);
    tf->Stmt(b);
  }
  // The result type family of the function whose body is being built.
  std::string m_returnFamily;

  // `inst`: the instantiation of a generic subprogram this builds, from
  // the generic's specification and body in the scope that declares it.
  task_func* buildSubprogram(VP::Subprogram_specificationContext* spec,
                             VP::Subprogram_bodyContext* body, VScope& declSc,
                             SubprogramInstance* inst = nullptr) {
    if (inst == nullptr && headerOf(spec)) {
      registerGenericSubprogram(spec, body, declSc);
      return nullptr;
    }
    const bool isFunction = spec->function_specification() != nullptr;
    VP::DesignatorContext* des =
        isFunction ? spec->function_specification()->designator()
                   : spec->procedure_specification()->designator();
    VP::Formal_parameter_listContext* fpl =
        isFunction ? spec->function_specification()->formal_parameter_list()
                   : spec->procedure_specification()->formal_parameter_list();
    const std::string name = inst ? inst->name : designatorKey(des);
    VP::Interface_listContext* formals = fpl ? fpl->interface_list() : nullptr;
    // An instance is declared where it is written; its generics, in a
    // scope of their own inside the region that declares the generic
    // subprogram, are what its formals and body see.
    VScope& into = inst ? *inst->into : declSc;
    VScope& sc = inst ? m_instanceScopes.emplace_back() : declSc;
    if (inst) {
      sc.parent = &declSc;
      sc.fullName = into.fullName + "." + name;
    }
    size_t nformals = 0;
    if (formals)
      for (VP::Interface_elementContext* ie : formals->interface_element())
        nformals += interfaceIds(ie).size();

    // A body completes the declaration of the same signature (LRM 4.10:
    // the same type marks, formal for formal, and result); a declaration
    // only of the same arity when none has the signature.
    Sym signature;
    setSignature(
        signature, formals,
        isFunction ? spec->function_specification()->type_mark() : nullptr);
    Sym* existing = nullptr;
    Sym* sameArity = nullptr;
    // Whether each is a declaration of the package body's own.
    bool existingInBody = false;
    bool sameArityInBody = false;
    // In a package body, the declaration it completes is public or the
    // body's own.
    for (auto* m : {&sc.syms, &sc.bodySyms}) {
      auto it = m->find(name);
      if (it == m->end() || existing || inst) continue;
      for (Sym& sy : it->second) {
        if (sy.kind != Sym::Subprogram || sy.isFunction != isFunction) continue;
        if (sy.formalTypes == signature.formalTypes &&
            sy.returnType == signature.returnType) {
          existing = &sy;
          existingInBody = m == &sc.bodySyms;
          break;
        }
        // Only a declaration still without its body: a subprogram that
        // has one is another overload of the same arity.
        const task_func* had = any_cast<const task_func*>(sy.obj);
        if (sy.formalNames.size() == nformals &&
            (had == nullptr || had->Stmt() == nullptr)) {
          sameArity = &sy;
          sameArityInBody = m == &sc.bodySyms;
        }
      }
    }
    if (existing == nullptr) {
      existing = sameArity;
      existingInBody = sameArityInBody;
    }
    if (existing && existing->obj && body == nullptr)
      return any_cast<task_func*>(existing->obj);

    task_func* tf = nullptr;
    if (isFunction) {
      function* f = loc(s.MakeFunction(), body ? (Ctx*)body : (Ctx*)spec);
      f->VhpiIsPureP(spec->function_specification()->KW_IMPURE() == nullptr);
      tf = f;
    } else {
      tf = loc(s.MakeTask(), body ? (Ctx*)body : (Ctx*)spec);
    }
    tf->VpiName(name);
    tf->VpiFullName(into.fullName + "." + name);
    tf->VpiParent(m_unitObj);
    // A subprogram of a package body that the package does not declare is
    // the body's own (LRM 4.8).  The database says so, for the scope of a
    // package restored from it (scopeFromUhdm): a subprogram is located at
    // its body, which does not tell.
    if (!inst && (existing ? existingInBody : sc.inBody))
      tf->VpiVisibility(vpiLocalVis);
    if (inst) {
      buildGenericList(headerOf(spec)->generic_list()->interface_list(),
                       &inst->actuals, sc, tf);
      // A formal of a generic type has the type of its actual.
      for (std::string& mark : signature.formalTypes)
        mark = genericMarkFamily(mark, sc);
      signature.returnType = genericMarkFamily(signature.returnType, sc);
      Sym sy = signature;
      sy.kind = Sym::Subprogram;
      sy.obj = tf;
      sy.isFunction = isFunction;
      sy.formals = formals;
      into.add(name, sy);
      // Inside the generic subprogram its name is the instance.
      sc.add(designatorKey(des), sy);
    } else if (existing) {
      if (auto w = m_callsBeforeBody.find(existing->formals);
          w != m_callsBeforeBody.end()) {
        if (function* f = any_cast<function*>(tf))
          for (func_call* fc : w->second) fc->Function(f);
        m_callsBeforeBody.erase(w);
      }
      existing->obj = tf;
      existing->formals = formals;
      setSignature(
          *existing, formals,
          isFunction ? spec->function_specification()->type_mark() : nullptr);
    } else {
      Sym sy = signature;
      sy.kind = Sym::Subprogram;
      sy.obj = tf;
      sy.isFunction = isFunction;
      sy.formals = formals;
      sc.add(name, sy);
    }
    if (m_unitTaskFuncs) m_unitTaskFuncs->push_back(tf);

    VScope ownFs;
    VScope& fs = inst ? m_instanceScopes.emplace_back() : ownFs;
    fs.parent = &sc;
    fs.fullName = into.fullName + "." + name;
    // Formals.
    VectorOfio_decl* ios = s.MakeIo_declVec();
    if (formals) {
      for (VP::Interface_elementContext* ie : formals->interface_element()) {
        VP::Interface_object_declarationContext* o =
            ie->interface_declaration()->interface_object_declaration();
        if (o == nullptr) {
          unsupported(ie, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
          continue;
        }
        typespec* ts = nullptr;
        int dir = vpiInput;
        int cls = vpiConstantClass;
        mode_view* view = nullptr;
        if (auto cd = o->interface_constant_declaration()) {
          ts = buildInterfaceType(cd->interface_type_indication(), sc);
        } else if (o->interface_signal_declaration() &&
                   o->interface_signal_declaration()->mode_view_indication()) {
          // signal p : view v: a signal of the record, each element in its
          // own mode.
          view = buildViewIndication(
              o->interface_signal_declaration()->mode_view_indication(), sc,
              ts);
          if (view == nullptr) {
            unsupported(ie, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
            continue;
          }
          dir = viewDirection(view);
          cls = vpiSignalClass;
        } else if (auto sd = o->interface_signal_declaration()) {
          ts = buildInterfaceType(sd->interface_type_indication(), sc);
          if (sd->signal_mode()) dir = modeDirection(sd->signal_mode());
          // A formal without a class is a signal only when declared so.
          cls = sd->KW_SIGNAL() ? vpiSignalClass : vpiConstantClass;
          if (dir != vpiInput && cls == vpiConstantClass)
            cls = vpiVariableClass;
        } else if (auto vd = o->interface_variable_declaration()) {
          ts = buildInterfaceType(vd->interface_type_indication(), sc);
          if (vd->signal_mode()) dir = modeDirection(vd->signal_mode());
          cls = vpiVariableClass;
        } else if (auto fd = o->interface_file_declaration()) {
          // file f : text: the file is read and written through the formal.
          ts = buildSubtype(fd->subtype_indication(), sc);
          dir = vpiInout;
          cls = vpiFileClass;
        }
        for (VP::IdentifierContext* id : interfaceIds(ie)) {
          io_decl* io = loc(s.MakeIo_decl(), id);
          io->VpiName(idOf(id));
          io->VpiDirection(dir);
          io->VpiObjectClass(cls);
          if (view) io->Mode_view(view);
          if (ts) io->Typespec(refTs(ts, io));
          io->VpiParent(tf);
          ios->push_back(io);
          Sym sy;
          sy.kind = Sym::Object;
          sy.obj = io;
          sy.ts = ts;
          fs.add(idOf(id), sy);
        }
      }
    }
    tf->Io_decls(ios);
    if (isFunction) {
      typespec* rts =
          resolveType(spec->function_specification()->type_mark()->name(), sc);
      variables* ret = makeVar(name, rts, spec, fs);
      ret->VpiParent(tf);
      tf->Return(ret);
      if (VP::IdentifierContext* rid =
              spec->function_specification()->identifier()) {
        // return rv_t of bit_vector (VHDL-2019, LRM 4.2.1): rv_t names the
        // subtype of the result inside the function.
        // Its bounds are those of the result: rv_t'range is the range of
        // the result variable.
        Sym sy;
        sy.kind = Sym::Type;
        sy.obj = ret;
        sy.ts = rts;
        fs.add(idOf(rid), sy);
      }
    }
    if (body && inst == nullptr && isFunction) {
      m_funcBodies[tf] = {body, formals, &sc};
      m_valEpoch++;
    }
    if (body)
      buildSubprogramBody(tf, body, fs);
    else if (inst)
      inst->generic->pending.push_back({tf, &fs});
    return tf;
  }

  static int modeDirection(VP::Signal_modeContext* m) {
    const std::string t = lower(m->getText());
    if (t == "out" || t == "buffer") return vpiOutput;
    if (t == "inout") return vpiInout;
    return vpiInput;
  }

  // The units of the IEEE and std libraries (IEEE 1076, 1076.4 VITAL, 1801
  // UPF, and the Synopsys packages tools put in ieee), whether or not
  // their packages are precompiled: a use clause of one is never reported.
  static bool standardLibraryUnit(const std::string& library,
                                  const std::string& unit) {
    static const std::set<std::string> kStd = {"standard", "textio", "env",
                                               "reflection"};
    static const std::set<std::string> kIeee = {"std_logic_1164",
                                                "std_logic_textio",
                                                "numeric_std",
                                                "numeric_std_unsigned",
                                                "numeric_bit",
                                                "numeric_bit_unsigned",
                                                "math_real",
                                                "math_complex",
                                                "fixed_float_types",
                                                "fixed_generic_pkg",
                                                "fixed_pkg",
                                                "float_generic_pkg",
                                                "float_pkg",
                                                "ieee_bit_context",
                                                "ieee_std_context",
                                                "vital_timing",
                                                "vital_primitives",
                                                "vital_memory",
                                                "std_logic_arith",
                                                "std_logic_unsigned",
                                                "std_logic_signed",
                                                "std_logic_misc",
                                                "upf"};
    if (library == "std") return kStd.count(unit) != 0;
    if (library == "ieee") return kIeee.count(unit) != 0;
    return false;
  }

  // A use clause whose prefix denotes no library unit (LRM 12.4): `use
  // lib.p.all` or `use lib.p.x` with no package p anywhere, or `use lib.u`
  // with no unit u of the design.  `use lib.all`, and a prefix that is a
  // name of the scope (a generic package, an alias), are not checked.  An
  // error, but a warning in a library no source provides a unit of: its
  // sources are not on the command line.
  void reportUnknownUse(VP::Selected_nameContext* sn,
                        const std::vector<std::string>& parts,
                        const VScope& sc) {
    if (m_probe || parts.size() < 2 || sc.find(parts[0]) != nullptr) return;
    const std::string& library = parts[0];
    const std::string& unit = parts[1];
    if (standardLibraryUnit(library, unit)) return;
    const std::string lib = library == "work" ? currentLibrary() : library;
    if (parts.size() == 2) {
      if (unit == "all" || !isLibrary(library)) return;
      if (findEntity(unit, lib) || m_configs.count(unit) ||
          m_contexts.count(packageKey(lib, unit)) || svUnitExists(unit))
        return;
    }
    bool provided = library == "work" || loadPrecompiled(lib);
    const std::string prefix = lib + ".";
    for (const auto& [key, p] : m_packages)
      provided = provided || key.compare(0, prefix.size(), prefix) == 0;
    for (const auto& [key, e] : m_entities)
      provided = provided || e.library == lib;
    report(sn,
           provided ? ErrorDefinition::ELAB_UNDEFINED_PACKAGE
                    : ErrorDefinition::ELAB_UNDEFINED_LIBRARY_PACKAGE,
           library + "." + unit, unit);
  }

  void applyUse(VP::Use_clauseContext* u, VScope& sc) {
    for (VP::Selected_nameContext* sn : u->selected_name()) {
      // lib.pkg.all, lib.pkg.item or pkg.all
      std::vector<std::string> parts{idOf(sn->identifier())};
      for (VP::SuffixContext* sx : sn->suffix()) parts.push_back(idOf(sx));
      if (sc.find(parts[0]) == nullptr) parts[0] = libraryName(parts[0], sc);
      // lib.pkg names the package of that library; otherwise the first
      // part that is a package (work's first).
      PackageInfo* pkg = nullptr;
      if (const Sym* sy = sc.find(parts[0]);
          sy && sy->kind == Sym::Package && sy->pkg)
        pkg = sy->pkg;
      else if (parts.size() > 1 && isLibrary(parts[0]))
        pkg = findPackage(parts[0], parts[1]);
      for (size_t k = 0; pkg == nullptr && k < parts.size(); k++)
        pkg = findPackage("", parts[k]);
      if (pkg == nullptr) {
        reportUnknownUse(sn, parts, sc);
        continue;
      }
      ensurePackage(*pkg);
      if (std::find(sc.used.begin(), sc.used.end(), pkg) == sc.used.end())
        sc.used.push_back(pkg);
    }
  }

  // file f : text [[open kind] is "name"];  a handle, opened by $fopen.
  void buildFileDecl(VP::File_declarationContext* fd, VScope& sc,
                     scope* target) {
    typespec* ts = buildSubtype(fd->subtype_indication(), sc);
    VP::File_open_informationContext* fo = fd->file_open_information();
    for (VP::IdentifierContext* id : fd->identifier_list()->identifier()) {
      const std::string name = idOf(id);
      variables* v = makeVar(name, ts, id, sc);
      if (fo) {
        sys_func_call* open = loc(s.MakeSys_func_call(), fo);
        open->VpiName("$fopen");
        VectorOfany* args = s.MakeAnyVec();
        open->Tf_call_args(args);
        auto arg = [&](expr* x) {
          if (x == nullptr) return;
          x->VpiParent(open);
          args->push_back(x);
        };
        arg(buildExpr(fo->file_logical_name()->expression(), sc));
        if (fo->expression()) arg(buildExpr(fo->expression(), sc));
        open->VpiParent(v);
        v->Expr(open);
      }
      addToScope(s, target, v);
      Sym sy;
      sy.obj = v;
      sy.ts = ts;
      sc.add(name, sy);
    }
  }

  // The full declaration, in a package body, of a constant the package
  // declares without a value (a deferred constant, LRM 6.4.2.2): it gives
  // the package's constant its value instead of declaring another.
  bool completeDeferred(const std::string& name,
                        VP::Conditional_expressionContext* init, VScope& sc,
                        scope* target) {
    if (!sc.inBody || init == nullptr || target->Param_assigns() == nullptr)
      return false;
    auto it = sc.syms.find(name);
    if (it == sc.syms.end()) return false;
    for (Sym& sy : it->second) {
      parameter* p =
          sy.kind == Sym::Object ? any_cast<parameter*>(sy.obj) : nullptr;
      if (p == nullptr) continue;
      for (param_assign* pa : *target->Param_assigns()) {
        if (pa->Lhs() != p || pa->Rhs() != nullptr) continue;
        expr* rhs = nullptr;
        int64_t v;
        m_valEpoch++;
        if (init->expression().size() == 1 &&
            evalStatic(init->expression(0), sc, v)) {
          sy.hasValue = true;
          sy.value = v;
          rhs = intConst(v, init);
        } else {
          if (init->expression().size() == 1) {
            sy.init = init->expression(0);
            sy.initScope = &sc;
          }
          rhs = asContextType(buildConditionalExpr(init, sc),
                              tsFamily(typeOf(p->Typespec())));
        }
        if (rhs) {
          rhs->VpiParent(pa);
          pa->Rhs(rhs);
        }
        p->VhpiIsDeferredP(true);
        return true;
      }
    }
    return false;
  }

  void buildObjectDecls(VP::Identifier_listContext* ids,
                        VP::Subtype_indicationContext* si,
                        VP::Conditional_expressionContext* init, bool constant,
                        bool variable, Ctx* c, VScope& sc, scope* target) {
    typespec* ts = buildSubtype(si, sc);
    for (VP::IdentifierContext* id : ids->identifier()) {
      const std::string name = idOf(id);
      if (constant) {
        if (!completeDeferred(name, init, sc, target))
          makeParameter(name, ts, init, nullptr, true, id, sc, target);
      } else if (variable) {
        typespec* vts = constrainedByInit(ts, init, c, sc);
        variables* v = makeVar(name, vts, id, sc);
        if (init) {
          expr* x = asContextType(buildConditionalExpr(init, sc), tsFamily(ts));
          x->VpiParent(v);
          v->Expr(x);
        }
        addToScope(s, target, v);
        Sym sy;
        sy.obj = v;
        sy.ts = vts;
        sc.add(name, sy);
      }
    }
  }

  void buildPackageItem(VP::Process_or_package_declarative_itemContext* it,
                        VScope& sc, scope* target) {
    if (auto td = it->type_declaration()) {
      if (td->full_type_declaration())
        addToScope(s, target, buildTypeDecl(td->full_type_declaration(), sc));
      else if (td->incomplete_type_declaration())
        m_incompleteTypes.insert(
            idOf(td->incomplete_type_declaration()->identifier()));
    } else if (auto fd = it->file_declaration()) {
      buildFileDecl(fd, sc, target);
    } else if (auto sd = it->subtype_declaration()) {
      addToScope(s, target, buildSubtypeDecl(sd, sc));
    } else if (auto cd = it->constant_declaration()) {
      buildObjectDecls(cd->identifier_list(), cd->subtype_indication(),
                       cd->conditional_expression(), true, false, cd, sc,
                       target);
    } else if (auto vd = it->variable_declaration()) {
      buildObjectDecls(vd->identifier_list(), vd->subtype_indication(),
                       vd->conditional_expression(), false, true, vd, sc,
                       target);
    } else if (auto sp = it->subprogram_declaration()) {
      if (headerOf(sp->subprogram_specification()))
        registerGenericSubprogram(sp->subprogram_specification(), nullptr, sc);
      else
        registerSubprogramDecl(sp, sc);
    } else if (auto si = it->subprogram_instantiation_declaration()) {
      buildSubprogramInstance(si, sc);
    } else if (auto uc = it->use_clause()) {
      applyUse(uc, sc);
    } else if (auto ad = it->alias_declaration()) {
      buildAlias(ad, sc, target);
    } else if (auto atd = it->attribute_declaration()) {
      // attribute a : t;  The type of every x'a.
      VScope::AttrDecl& d = sc.attrDecls[idOf(atd->identifier())];
      m_userAttrDeclared = true;
      d.mark = atd->type_mark();
      d.file = m_file;
      d.fileId = m_fileId;
    } else if (auto as = it->attribute_specification()) {
      registerAttributeSpec(as, sc, target);
    } else if (it->group_template_declaration() || it->group_declaration()) {
      // Groups carry no structure the model represents.
    } else if (auto pd = it->package_declaration()) {
      // A package declared in this region (LRM 4.7): a package of its own,
      // named after the region, that sees the region's declarations.
      std::string region = sc.fullName;
      if (const size_t at = region.find('@'); at != std::string::npos)
        region.erase(0, at + 1);
      const std::string name = idOf(pd->identifier(0));
      PackageInfo*& known = m_localByName[region + "." + name];
      if (known == nullptr) {
        PackageInfo& p = m_localPackages.emplace_back();
        p.name = name;
        p.library = m_unitLibrary.empty() ? "work" : m_unitLibrary;
        p.decl = pd;
        p.file = m_file;
        p.fileId = m_fileId;
        p.qualName = region + "." + name;
        known = &p;
      }
      // The region is built again for each view of the unit.
      known->declScope = &sc;
      known->scope.parent = &sc;
      ensurePackage(*known);
      Sym sy;
      sy.kind = Sym::Package;
      sy.pkg = known;
      sc.add(name, sy);
    } else if (auto pi = it->package_instantiation_declaration()) {
      // A package instance local to this region: a package of its own,
      // named after the region.
      // A top unit is built twice under one name, as a definition and as
      // an instance: one package serves both.
      std::string region = sc.fullName;
      if (const size_t at = region.find('@'); at != std::string::npos)
        region.erase(0, at + 1);
      const std::string name = idOf(pi->identifier());
      PackageInfo*& known = m_localByName[region + "." + name];
      if (known == nullptr) {
        PackageInfo& p = m_localPackages.emplace_back();
        p.name = name;
        p.library = m_unitLibrary.empty() ? "work" : m_unitLibrary;
        p.inst = pi;
        p.instScope = &sc;
        p.instFile = m_file;
        p.instFileId = m_fileId;
        p.qualName = region + "." + name;
        known = &p;
        ensurePackage(p);
      }
      Sym sy;
      sy.kind = Sym::Package;
      sy.pkg = known;
      sc.add(name, sy);
    } else {
      unsupported(it, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
    }
  }

  // A subprogram declaration: registered now, completed by its body.
  void registerSubprogramDecl(VP::Subprogram_declarationContext* sp,
                              VScope& sc) {
    const bool isFunction =
        sp->subprogram_specification()->function_specification() != nullptr;
    VP::Subprogram_specificationContext* spec = sp->subprogram_specification();
    VP::DesignatorContext* des =
        isFunction ? spec->function_specification()->designator()
                   : spec->procedure_specification()->designator();
    VP::Formal_parameter_listContext* fpl =
        isFunction ? spec->function_specification()->formal_parameter_list()
                   : spec->procedure_specification()->formal_parameter_list();
    std::string name = idOf(des);
    if (des->operator_symbol()) name = lower(name.substr(1, name.size() - 2));
    Sym sy;
    sy.kind = Sym::Subprogram;
    sy.isFunction = isFunction;
    sy.formals = fpl ? fpl->interface_list() : nullptr;
    setSignature(
        sy, sy.formals,
        isFunction ? spec->function_specification()->type_mark() : nullptr);
    sc.add(name, sy);
  }

  static bool sameRange(const typespec* a, const typespec* b) {
    int64_t al, ar, bl, br;
    return a && b && rangeBounds(a, al, ar) && rangeBounds(b, bl, br) &&
           al == bl && ar == br;
  }

  // --------------------------------------------------------- mode views
  // The one direction of a port of this view: the mode its elements share,
  // inout when they differ.
  static int viewDirection(const mode_view* mv) {
    int dir = 0;
    if (mv->Io_decls())
      for (const io_decl* io : *mv->Io_decls()) {
        const int d = io->Mode_view() ? viewDirection(io->Mode_view())
                                      : io->VpiDirection();
        if (dir == 0)
          dir = d;
        else if (dir != d)
          return vpiInout;
      }
    return dir ? dir : vpiInput;
  }

  static void addToScope(Serializer& s, any* c, mode_view* mv) {
    mv->VpiParent(c);
    if (scope* sp = any_cast<scope*>(c)) {
      if (sp->Mode_views() == nullptr) sp->Mode_views(s.MakeMode_viewVec());
      sp->Mode_views()->push_back(mv);
    }
  }

  // v'converse (LRM 6.5.2): the view of the other side, in for out and
  // out for in, and the converse of each nested view.
  mode_view* converseOf(mode_view* mv) {
    auto it = m_converse.find(mv);
    if (it != m_converse.end()) return it->second;
    mode_view* cv = s.MakeMode_view();
    cv->VpiFile(mv->VpiFile());
    cv->VpiLineNo(mv->VpiLineNo());
    cv->VpiColumnNo(mv->VpiColumnNo());
    cv->VpiEndLineNo(mv->VpiEndLineNo());
    cv->VpiEndColumnNo(mv->VpiEndColumnNo());
    cv->VpiName(std::string(mv->VpiName()) + "'converse");
    cv->VpiFullName(std::string(mv->VpiFullName()) + "'converse");
    if (mv->Typespec())
      cv->Typespec(refTs(mv->Typespec()->Actual_typespec(), cv));
    m_converse[mv] = cv;
    m_converse[cv] = mv;
    VectorOfio_decl* ios = s.MakeIo_declVec();
    if (mv->Io_decls())
      for (io_decl* io : *mv->Io_decls()) {
        io_decl* c = s.MakeIo_decl();
        c->VpiFile(io->VpiFile());
        c->VpiLineNo(io->VpiLineNo());
        c->VpiColumnNo(io->VpiColumnNo());
        c->VpiEndLineNo(io->VpiEndLineNo());
        c->VpiEndColumnNo(io->VpiEndColumnNo());
        c->VpiName(io->VpiName());
        c->VpiObjectClass(io->VpiObjectClass());
        if (io->Typespec())
          c->Typespec(refTs(io->Typespec()->Actual_typespec(), c));
        int dir = io->VpiDirection();
        if (io->Mode_view()) {
          c->Mode_view(converseOf(io->Mode_view()));
          dir = viewDirection(c->Mode_view());
        } else if (dir == vpiInput) {
          dir = vpiOutput;
        } else if (dir == vpiOutput) {
          dir = vpiInput;
        }
        c->VpiDirection(dir);
        c->VpiParent(cv);
        ios->push_back(c);
      }
    cv->Io_decls(ios);
    addToScope(s, const_cast<any*>(mv->VpiParent()), cv);
    return cv;
  }

  // The view a name denotes: v, pkg.v, and the converse of either.
  mode_view* resolveView(VP::NameContext* n, VScope& sc) {
    if (n == nullptr) return nullptr;
    bool converse = false;
    if (VP::Name_attribute_partContext* ap = n->name_attribute_part()) {
      if (n->name() == nullptr || ap->signature() ||
          idOf(ap->attribute_designator()) != "converse")
        return nullptr;
      converse = true;
      n = n->name();
    }
    std::vector<VP::NameContext*> chain;
    nameChain(n, chain);
    if (chain[0]->name_literal() == nullptr ||
        chain[0]->name_literal()->identifier() == nullptr)
      return nullptr;
    std::string id;
    const std::vector<Sym>* syms = nullptr;
    if (resolveBase(chain, sc, id, syms) != chain.size() || syms == nullptr)
      return nullptr;
    for (const Sym& sy : *syms)
      if (sy.kind == Sym::View)
        if (mode_view* mv = any_cast<mode_view*>(sy.obj))
          return converse ? converseOf(mv) : mv;
    return nullptr;
  }

  // view v of rec is a, b : in; c : out; d : view w; end view;
  void buildModeView(VP::Mode_view_declarationContext* vd, VScope& sc,
                     any* target) {
    typespec* ts = buildSubtype(vd->subtype_indication(), sc);
    const struct_typespec* rec = any_cast<struct_typespec*>(ts);
    if (rec == nullptr || rec->Members() == nullptr) {
      unsupported(vd, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
      return;
    }
    const std::string name = idOf(vd->identifier(0));
    mode_view* mv = loc(s.MakeMode_view(), vd);
    mv->VpiName(name);
    mv->VpiFullName(sc.fullName + "." + name);
    mv->Typespec(refTs(ts, mv));
    VectorOfio_decl* ios = s.MakeIo_declVec();
    for (VP::Mode_view_element_definitionContext* el :
         vd->mode_view_element_definition()) {
      VP::Element_mode_indicationContext* em = el->element_mode_indication();
      int dir = vpiInput;
      mode_view* nested = nullptr;
      if (em->signal_mode()) {
        dir = modeDirection(em->signal_mode());
      } else {
        // An element that is a record, or an array of records, seen
        // through a view of its own.
        nested = resolveView(em->name(), sc);
        if (nested == nullptr) {
          unsupported(el, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
          return;
        }
        dir = viewDirection(nested);
      }
      for (VP::IdentifierContext* id : el->identifier_list()->identifier()) {
        const std::string ename = idOf(id);
        const typespec_member* member = nullptr;
        for (const typespec_member* m : *rec->Members())
          if (m->VpiName() == ename) member = m;
        if (member == nullptr) {
          unsupported(el, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
          return;
        }
        io_decl* io = loc(s.MakeIo_decl(), id);
        io->VpiName(ename);
        io->VpiDirection(dir);
        io->VpiObjectClass(vpiSignalClass);
        if (member->Typespec())
          io->Typespec(refTs(
              const_cast<typespec*>(member->Typespec()->Actual_typespec()),
              io));
        if (nested) io->Mode_view(nested);
        io->VpiParent(mv);
        ios->push_back(io);
      }
    }
    mv->Io_decls(ios);
    addToScope(s, target, mv);
    Sym sy;
    sy.kind = Sym::View;
    sy.obj = mv;
    sy.ts = ts;
    sc.add(name, sy);
  }

  // p : view v [of t], p : view (v) of array_t: the view, and the type of
  // the port, which is the view's record unless one is written.
  mode_view* buildViewIndication(VP::Mode_view_indicationContext* mvi,
                                 VScope& sc, typespec*& ts) {
    VP::NameContext* vn = mvi->name();
    if (vn && vn->name() && vn->association_list() &&
        mvi->subtype_indication() == nullptr) {
      // view v(field(7 downto 0)): the view's record, its elements
      // constrained as written.
      mode_view* cv = resolveView(vn->name(), sc);
      struct_typespec* rec =
          (cv && cv->Typespec())
              ? any_cast<struct_typespec*>(cv->Typespec()->Actual_typespec())
              : nullptr;
      if (rec == nullptr) return nullptr;
      ts = recordConstraint(rec, vn->association_list(), sc);
      return ts ? cv : nullptr;
    }
    mode_view* mv = resolveView(vn, sc);
    if (mv == nullptr) return nullptr;
    ts = mvi->subtype_indication()
             ? buildSubtype(mvi->subtype_indication(), sc)
             : (mv->Typespec() ? mv->Typespec()->Actual_typespec() : nullptr);
    return ts ? mv : nullptr;
  }

  // t(l to r), t(l downto r): the one range a subtype indication declares.
  static VP::Explicit_rangeContext* soleExplicitRange(
      VP::Subtype_indicationContext* si) {
    if (si == nullptr || si->constraint()) return nullptr;
    VP::NameContext* mark = si->type_mark()->name();
    if (mark->name_slice_part() == nullptr) return nullptr;
    for (VP::NameContext* p = mark->name(); p; p = p->name())
      if (p->name_literal() == nullptr && p->suffix() == nullptr)
        return nullptr;
    return mark->name_slice_part()->explicit_range();
  }

  // t(x'range), x being the name `of`: the subtype declares x's own range.
  static bool declaresRangeOf(VP::Subtype_indicationContext* si,
                              VP::NameContext* of) {
    if (si == nullptr || si->constraint()) return false;
    VP::NameContext* mark = si->type_mark()->name();
    VP::Association_listContext* al = mark->association_list();
    if (al == nullptr || al->association_element().size() != 1 ||
        mark->name() == nullptr || mark->name()->association_list() ||
        mark->name()->name_slice_part())
      return false;
    return lower(al->association_element(0)->getText()) ==
           lower(of->getText()) + "'range";
  }

  // Declares `name` as the subprograms of `sets` that have the profile
  // `sg`.  When they declare no subprogram at all and `predefined` allows
  // it, `id` is a predefined operation: `name` is then that operation, and
  // a call of it a call of `id` by name.  False when nothing fits.
  bool aliasSubprograms(const std::string& name, const std::string& id,
                        const std::vector<const std::vector<Sym>*>& sets,
                        VP::SignatureContext* sg, bool predefined, VScope& sc) {
    std::vector<VP::Type_markContext*> marks = sg->type_mark();
    std::string result;
    if (sg->KW_RETURN() && !marks.empty()) {
      result = typeMarkName(marks.back()->name());
      marks.pop_back();
    }
    std::vector<Sym> matches;
    bool other = false;  // the name denotes something else than subprograms
    for (const std::vector<Sym>* set : sets)
      for (const Sym& cand : *set) {
        if (cand.kind != Sym::Subprogram) {
          other = true;
          continue;
        }
        bool same = cand.hasSignature &&
                    cand.formalTypes.size() == marks.size() &&
                    cand.isFunction == !result.empty() &&
                    family(cand.returnType) == family(result);
        for (size_t k = 0; same && k < marks.size(); k++)
          same = family(cand.formalTypes[k]) ==
                 family(typeMarkName(marks[k]->name()));
        if (same) matches.push_back(cand);
      }
    if (!matches.empty()) {
      for (const Sym& m : matches) sc.add(name, m);
      return true;
    }
    if (other || !predefined) return false;
    Sym sy;
    sy.kind = Sym::Subprogram;
    sy.alias = id;
    sy.isFunction = !result.empty();
    sy.hasSignature = true;
    for (VP::Type_markContext* m : marks) {
      sy.formalNames.emplace_back();
      sy.formalTypes.push_back(typeMarkName(m->name()));
    }
    sy.returnType = result;
    sc.add(name, sy);
    return true;
  }

  // alias a [: subtype] is name [signature];
  void buildAlias(VP::Alias_declarationContext* ad, VScope& sc, scope* target) {
    VP::Alias_designatorContext* des = ad->alias_designator();
    std::vector<VP::NameContext*> chain;
    nameChain(ad->name(), chain);
    if (des->identifier() && chain[0]->external_name()) {
      // An alias of an external name, or of a selection of one (`alias f is
      // << signal .tb.u.r : rec_t >>.f`): every reference is that name.
      Sym sy;
      sy.kind = Sym::Object;
      if (ad->subtype_indication() || chain.size() == 1)
        sy.ts =
            buildSubtype(ad->subtype_indication()
                             ? ad->subtype_indication()
                             : chain[0]->external_name()->subtype_indication(),
                         sc);
      sy.aliasOf = ad->name();
      sy.aliasScope = &sc;
      sy.aliasTransparent = true;
      sc.add(idOf(des->identifier()), sy);
      return;
    }
    // alias "*" is ... [signature]: an operator symbol designates what an
    // operator symbol may -- a subprogram, which a signature tells.
    const bool opDes = des->operator_symbol() != nullptr;
    if ((des->identifier() == nullptr && !opDes) ||
        (opDes && (ad->signature() == nullptr || ad->subtype_indication()))) {
      unsupported(ad, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
      return;
    }
    const std::string name =
        opDes ? designatorKey(des) : idOf(des->identifier());
    if (VP::Name_literalContext* tail =
            chain.back()->suffix()
                ? chain.back()->suffix()->name_literal()
                : (chain.size() == 1 ? chain[0]->name_literal() : nullptr);
        tail && tail->operator_symbol() && ad->signature() &&
        ad->subtype_indication() == nullptr) {
      // alias to_hash is "mod" [integer, integer return integer];
      // alias "+" is work.pkg."+" [t, t return t];
      // alias "*" is std.standard."and" [bit, bit return bit];
      // The operator of that profile: one a package declares, else the
      // predefined one.
      const std::string op = designatorKey(tail);
      std::vector<const std::vector<Sym>*> sets;
      bool known = chain.size() == 1;
      if (chain.size() == 1) {
        sets = sc.findVisible(op);
      } else if (chain.size() <= 3 && chain[0]->name_literal() &&
                 chain[0]->name_literal()->identifier() &&
                 (chain.size() == 2 || chain[1]->suffix())) {
        const std::string first = idOf(chain[0]->name_literal()->identifier());
        const std::string library = chain.size() == 3 ? first : "";
        const std::string pkg =
            chain.size() == 3 ? idOf(chain[1]->suffix()) : first;
        if (pkg == "standard" && (library.empty() || library == "std")) {
          known = true;
        } else if (library.empty() || isLibrary(library)) {
          if (PackageInfo* p = findPackage(library, pkg)) {
            ensurePackage(*p);
            auto it = p->scope.syms.find(op);
            if (it != p->scope.syms.end()) sets.push_back(&it->second);
            known = true;
          }
        }
      }
      const bool isOperator = binaryOpType(op) != 0 || unaryOpType(op) != 0;
      if (known &&
          aliasSubprograms(name, op, sets, ad->signature(), isOperator, sc)) {
        if (opDes) m_operatorAliases.insert(name);
        return;
      }
      unsupported(ad, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
      return;
    }
    if (chain[0]->name_literal() == nullptr ||
        chain[0]->name_literal()->identifier() == nullptr) {
      unsupported(ad, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
      return;
    }
    // alias fee is ieee;  a library, by another name (in a use clause or a
    // selected name).  A library is no declaration of the region: a name
    // that one denotes is not one.
    if (chain.size() == 1 && ad->signature() == nullptr &&
        ad->subtype_indication() == nullptr && !opDes) {
      const std::string id = idOf(chain[0]->name_literal()->identifier());
      if (sc.find(id) == nullptr && isLibrary(libraryName(id, sc))) {
        sc.libraryAliases[name] = libraryName(id, sc);
        return;
      }
    }
    if (ad->name()->name_attribute_part() && ad->signature() == nullptr &&
        ad->subtype_indication() == nullptr) {
      // alias w is v'converse;  the view of the other side.
      if (mode_view* mv = resolveView(ad->name(), sc)) {
        Sym sy;
        sy.kind = Sym::View;
        sy.obj = mv;
        sy.ts = mv->Typespec() ? mv->Typespec()->Actual_typespec() : nullptr;
        sc.add(name, sy);
        return;
      }
    }
    if (ad->name()->name_attribute_part() && ad->signature() == nullptr &&
        ad->subtype_indication() == nullptr) {
      // alias elem_t is ram_t'element;  the subtype the attribute denotes.
      if (typespec* ats = attributeType(ad->name(), sc)) {
        Sym sy;
        sy.kind = Sym::Type;
        sy.ts = ats;
        sc.add(name, sy);
        return;
      }
    }
    std::string id;
    const std::vector<Sym>* syms = nullptr;
    const size_t i = resolveBase(chain, sc, id, syms);
    if (syms == nullptr && chain.size() == 1 && ad->signature() == nullptr) {
      // A predefined type under another name.
      if (typespec* bts = builtinType(id)) {
        m_subtypeFamily[name] = family(id);
        Sym sy;
        sy.kind = Sym::Type;
        sy.ts = bts;
        sc.add(name, sy);
        return;
      }
    }
    if (syms == nullptr && ad->signature() == nullptr &&
        ad->subtype_indication() == nullptr && i == chain.size() &&
        chain.size() <= 2) {
      // alias p is pkg;  alias p is work.pkg;  the package under another
      // name (LRM 6.6.3: a non-object alias of a design unit).
      const std::string library =
          chain.size() == 2 ? idOf(chain[0]->name_literal()->identifier()) : "";
      if (library.empty() || isLibrary(library)) {
        if (PackageInfo* p = findPackage(library, id)) {
          ensurePackage(*p);
          Sym sy;
          sy.kind = Sym::Package;
          sy.pkg = p;
          sc.add(name, sy);
          return;
        }
      }
    }
    if (VP::SignatureContext* sg = ad->signature();
        sg && i == chain.size() && ad->subtype_indication() == nullptr) {
      // alias s is to_string [integer return string];  the subprogram of
      // that name with that profile (LRM 6.6.3).  One nothing declares is
      // a predefined operation: a call of the alias is a call of it by
      // name, as a call written with the name itself is.
      std::vector<const std::vector<Sym>*> sets;
      if (syms) sets.push_back(syms);
      if (syms && chain.size() == 1)
        for (const std::vector<Sym>* set : sc.findVisible(id))
          if (set != syms) sets.push_back(set);
      if (aliasSubprograms(name, id, sets, sg, true, sc)) {
        if (opDes) m_operatorAliases.insert(name);
        return;
      }
    }
    if (syms && !syms->empty() && i != chain.size() &&
        syms->front().kind == Sym::Object) {
      // An alias of a selection of an object: an index, a slice or a record
      // element.  A reference to the whole alias is that selection; its
      // own index range matters only to a selection of the alias, which is
      // reported where it is written.  The object may be an alias itself:
      // the selection is then read through it.
      const Sym& base = syms->front();
      bool selection = true;
      for (size_t k = i; k < chain.size(); k++)
        if (chain[k]->name_attribute_part()) selection = false;
      if (selection) {
        Sym sy;
        sy.kind = Sym::Object;
        sy.ts = ad->subtype_indication()
                    ? buildSubtype(ad->subtype_indication(), sc)
                    : nullptr;
        sy.aliasOf = ad->name();
        sy.aliasScope = &sc;
        sy.aliasTransparent =
            rangesOf(sy.ts) == nullptr || rangesOf(sy.ts)->empty() ||
            declaresRangeOf(ad->subtype_indication(), ad->name()) ||
            sameRange(sy.ts, selectedType(ad->name(), sc));
        if (i + 1 == chain.size() && chain[i]->name_slice_part() &&
            base.alias.empty() &&
            (base.aliasOf == nullptr || base.aliasSlice)) {
          const range* rg = buildExplicitRange(
              chain[i]->name_slice_part()->explicit_range(), sc);
          if (rg && constValue(rg->Left_expr(), sy.aliasTl) &&
              constValue(rg->Right_expr(), sy.aliasTr)) {
            sy.aliasAl = sy.aliasTl;
            sy.aliasAr = sy.aliasTr;
            // The alias's own bounds, when it declares the same number of
            // elements under other indices.
            int64_t l = 0, r = 0;
            const bool own = sy.ts && rangeBounds(sy.ts, l, r);
            if (!own || std::abs(l - r) == std::abs(sy.aliasTl - sy.aliasTr)) {
              if (own) sy.aliasAl = l, sy.aliasAr = r;
              sy.aliasSlice = true;
              sy.aliasBase = id;
              sy.aliasBaseObj = base.obj;
              if (base.aliasSlice) {
                // A slice of an alias of a slice: of the object that one
                // is a slice of, at the positions it stands for.
                const int sa = base.aliasAr >= base.aliasAl ? 1 : -1;
                const int st = base.aliasTr >= base.aliasTl ? 1 : -1;
                sy.aliasTl =
                    base.aliasTl + st * sa * (sy.aliasTl - base.aliasAl);
                sy.aliasTr =
                    base.aliasTl + st * sa * (sy.aliasTr - base.aliasAl);
                sy.aliasBase = base.aliasBase;
                sy.aliasBaseObj = base.aliasBaseObj;
              }
            }
          }
        }
        sc.add(name, sy);
        return;
      }
    }
    if (i < chain.size() && ad->signature() == nullptr) {
      const Sym* base = (syms && !syms->empty()) ? &syms->front() : nullptr;
      typespec* bts = base ? (base->kind == Sym::Type ? base->ts : nullptr)
                           : builtinType(id);
      VP::NameContext* last =
          chain.back()->association_list() && chain.size() > i + 1
              ? chain[chain.size() - 2]
              : chain.back();
      const std::string attr =
          last->name_attribute_part()
              ? idOf(last->name_attribute_part()->attribute_designator())
              : "";
      if (attr == "base" && bts && i + 1 == chain.size() &&
          ad->subtype_indication() == nullptr) {
        // alias b is t'base;  the base type of t (LRM 16.2.2), which a
        // typespec does not tell from t.
        Sym sy;
        sy.kind = Sym::Type;
        sy.ts = bts;
        sc.add(name, sy);
        return;
      }
      static const std::set<std::string> kValue{
          "stable",      "delayed",     "quiet",         "transaction",
          "event",       "active",      "last_value",    "last_event",
          "last_active", "driving",     "driving_value", "image",
          "value",       "pos",         "val",           "succ",
          "pred",        "leftof",      "rightof",       "left",
          "right",       "high",        "low",           "length",
          "ascending",   "simple_name", "instance_name", "path_name"};
      if (kValue.count(attr) != 0 &&
          (bts || (base && base->kind == Sym::Object))) {
        // alias d : bit is s'delayed(100 ns);  alias st is s'stable;  the
        // value or the implicit signal the attribute denotes: every
        // reference to the alias is that attribute name.
        Sym sy;
        sy.kind = Sym::Object;
        sy.ts = ad->subtype_indication()
                    ? buildSubtype(ad->subtype_indication(), sc)
                    : nullptr;
        sy.aliasOf = ad->name();
        sy.aliasScope = &sc;
        // Without bounds of its own, it has the indices of the value:
        // alias b : string is t'image(x);  b(2) is t'image(x)(2).
        sy.aliasTransparent =
            rangesOf(sy.ts) == nullptr || rangesOf(sy.ts)->empty();
        sc.add(name, sy);
        return;
      }
    }
    if (syms == nullptr || syms->empty() || i != chain.size()) {
      // An alias of an attribute, or of a name not analyzed.
      unsupported(ad, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
      return;
    }
    const Sym& t = syms->front();
    if (t.kind != Sym::Object) {
      // A type, subprograms or a literal under another name.
      if (t.kind == Sym::Type) m_subtypeFamily[name] = family(id);
      const std::vector<Sym> copy = *syms;
      for (const Sym& sy : copy) sc.add(name, sy);
      return;
    }
    typespec* ts = ad->subtype_indication()
                       ? buildSubtype(ad->subtype_indication(), sc)
                       : nullptr;
    if (ts == nullptr || rangesOf(ts) == nullptr || sameRange(ts, t.ts) ||
        declaresRangeOf(ad->subtype_indication(), ad->name())) {
      // The object itself: every reference names it.
      Sym sy = t;
      if (sy.alias.empty()) sy.alias = id;
      sc.add(name, sy);
      return;
    }
    // The object under other bounds (LRM 6.6.2): an element of the alias
    // is the element at the same position, counted from the left.
    if (int64_t tl, tr, al, ar;
        t.alias.empty() && t.aliasOf == nullptr && chain.size() == 1 &&
        rangesOf(ts)->size() == 1 && rangesOf(t.ts) &&
        rangesOf(t.ts)->size() == 1 && rangeBounds(ts, al, ar) &&
        rangeBounds(t.ts, tl, tr) && std::abs(al - ar) == std::abs(tl - tr)) {
      Sym sy;
      sy.kind = Sym::Object;
      sy.ts = ts;
      sy.aliasOf = ad->name();
      sy.aliasScope = &sc;
      sy.aliasSlice = true;
      sy.aliasBase = id;
      sy.aliasBaseObj = t.obj;
      sy.aliasTl = tl;
      sy.aliasTr = tr;
      sy.aliasAl = al;
      sy.aliasAr = ar;
      sc.add(name, sy);
      return;
    }
    // A constant seen with another range is a constant of that range.
    const io_decl* io = any_cast<const io_decl*>(t.obj);
    if ((io && io->VpiObjectClass() == vpiConstantClass &&
         io->VpiDirection() == vpiInput) ||
        any_cast<const parameter*>(t.obj)) {
      makeParameter(name, ts, nullptr, nullptr, true, ad, sc, target,
                    buildName(ad->name(), sc));
      auto& own = sc.inBody ? sc.bodySyms : sc.syms;
      if (auto it = own.find(name); it != own.end() && !it->second.empty()) {
        it->second.back().constAliasRange =
            soleExplicitRange(ad->subtype_indication());
        it->second.back().aliasScope = &sc;
      }
      return;
    }
    // The same under bounds that are not static: `alias n : t(1 to
    // a'length) is a`, the normalised view of a formal of an unconstrained
    // type.  An index is translated where it is written.
    VP::Explicit_rangeContext* er = soleExplicitRange(ad->subtype_indication());
    if (er == nullptr && ad->subtype_indication()->constraint() == nullptr) {
      // t(n'range), n being such an alias declared here: the same range.
      VP::NameContext* mark = ad->subtype_indication()->type_mark()->name();
      VP::Association_listContext* al = mark->association_list();
      const std::string text =
          (al && al->association_element().size() == 1)
              ? lower(al->association_element(0)->getText())
              : "";
      if (text.size() > 6 && text.compare(text.size() - 6, 6, "'range") == 0) {
        const Sym* of = sc.find(text.substr(0, text.size() - 6));
        if (of && of->aliasRange && of->aliasScope == &sc) er = of->aliasRange;
        // ...or an alias of a constant, which is a constant of that range.
        if (of && of->constAliasRange && of->aliasScope == &sc)
          er = of->constAliasRange;
      }
    }
    if (er && t.aliasOf == nullptr && rangesOf(ts)->size() == 1 &&
        (rangesOf(t.ts) == nullptr || rangesOf(t.ts)->size() <= 1)) {
      int64_t al, ar, tl, tr;
      if (!(rangeBounds(ts, al, ar) && rangeBounds(t.ts, tl, tr))) {
        Sym sy;
        sy.kind = Sym::Object;
        sy.ts = ts;
        sy.aliasOf = ad->name();
        sy.aliasScope = &sc;
        sy.aliasRange = er;
        sy.aliasTargetTs = t.ts;
        sc.add(name, sy);
        return;
      }
    }
    unsupported(ad, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
  }

  void buildProcessDeclItem(VP::Process_declarative_itemContext* it, VScope& sc,
                            scope* target) {
    if (it->process_or_package_declarative_item())
      buildPackageItem(it->process_or_package_declarative_item(), sc, target);
    else if (it->subprogram_body())
      buildSubprogram(it->subprogram_body()->subprogram_specification(),
                      it->subprogram_body(), sc);
    else if (it->package_body() &&
             buildLocalPackageBody(it->package_body(), sc))
      return;
    else
      unsupported(it, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
  }

  // The body of a package declared in the same region: it completes the
  // package, or, for a generic one, the instances made after it.
  bool buildLocalPackageBody(VP::Package_bodyContext* pb, VScope& sc) {
    const std::vector<Sym>* syms = sc.own(idOf(pb->identifier(0)));
    PackageInfo* p =
        (syms && !syms->empty() && syms->front().kind == Sym::Package)
            ? syms->front().pkg
            : nullptr;
    if (p == nullptr || p->declScope == nullptr || p->inst) return false;
    if (p->body != nullptr) return true;  // the other view of the unit
    p->body = pb;
    p->bodyFile = m_file;
    p->bodyFileId = m_fileId;
    if (p->uhdm == nullptr) return true;  // generic: nothing built yet
    VectorOftask_func* savedTf = m_unitTaskFuncs;
    any* savedObj = m_unitObj;
    const std::string savedPackage = m_unitPackage;
    m_unitObj = p->uhdm;
    m_unitPackage = p->qualName;
    m_unitTaskFuncs =
        p->uhdm->Task_funcs() ? p->uhdm->Task_funcs() : s.MakeTask_funcVec();
    p->scope.inBody = true;
    for (VP::Process_declarative_itemContext* it :
         pb->process_declarative_item())
      buildProcessDeclItem(it, p->scope, p->uhdm);
    p->scope.inBody = false;
    if (!m_unitTaskFuncs->empty()) p->uhdm->Task_funcs(m_unitTaskFuncs);
    m_unitTaskFuncs = savedTf;
    m_unitObj = savedObj;
    m_unitPackage = savedPackage;
    return true;
  }

  // ---------------------------------------------------------- statements
  VectorOfany* buildStmtList(
      const std::vector<VP::Sequential_statementContext*>& stmts, VScope& sc,
      any* parent) {
    VectorOfany* v = s.MakeAnyVec();
    for (VP::Sequential_statementContext* st : stmts) {
      if (any* o = buildStmt(st, sc)) {
        o->VpiParent(parent);
        v->push_back(o);
      }
    }
    return v;
  }

  any* buildSeq(VP::Sequence_of_statementsContext* seq, VScope& sc) {
    begin* b = loc(s.MakeBegin(), seq);
    b->VpiFullName(sc.fullName);
    b->Stmts(
        buildStmtList(seq ? seq->sequential_statement()
                          : std::vector<VP::Sequential_statementContext*>{},
                      sc, b));
    return b;
  }

  assignment* assign(expr* lhs, expr* rhs, bool blocking, Ctx* c) {
    if (lhs && rhs) asContextType(rhs, exprFamily(lhs));
    assignment* a = loc(s.MakeAssignment(), c);
    a->VpiOpType(vpiAssignmentOp);
    a->VpiBlocking(blocking);
    if (lhs) lhs->VpiParent(a);
    if (rhs) rhs->VpiParent(a);
    a->Lhs(lhs);
    a->Rhs(rhs);
    return a;
  }

  expr* buildTarget(VP::TargetContext* t, VScope& sc) {
    if (t == m_driverOf && m_driverRef) return m_driverRef();
    if (!m_processDrivers.empty() && t->name() &&
        t->name()->name() == nullptr && t->name()->name_literal() &&
        t->name()->name_literal()->identifier()) {
      // A bus the process drives: its driver's net stands for it.
      const std::string id = idOf(t->name()->name_literal()->identifier());
      const Sym* sy = sc.find(id);
      auto it = sy ? m_processDrivers.find(sy->obj) : m_processDrivers.end();
      if (it != m_processDrivers.end())
        return refTo(it->second.first, &it->second.second, t, sc);
    }
    if (t->name()) return buildName(t->name(), sc);
    // (a, b) <= x: the concatenation of the elements.
    operation* op = makeOp(vpiConcatOp, t);
    for (VP::Element_associationContext* el :
         t->aggregate()->element_association())
      addOperand(op, buildExpr(el->expression(), sc));
    return op;
  }

  // The value of a waveform: its first element; nullptr for unaffected.
  expr* waveformValue(VP::WaveformContext* w, VScope& sc) {
    if (w == nullptr || w->KW_UNAFFECTED() || w->waveform_element().empty())
      return nullptr;
    VP::Waveform_elementContext* el = w->waveform_element(0);
    if (el->KW_NULL() || el->expression().empty()) return nullptr;
    if (w->waveform_element().size() > 1 || el->expression().size() > 1) {
      // Delays and multi-element waveforms only matter to simulation.
    }
    return buildExpr(el->expression(0), sc);
  }

  // The delay of a waveform's first element (`x after d`), else nullptr.
  expr* waveformDelay(VP::WaveformContext* w, VScope& sc) {
    if (w == nullptr || w->KW_UNAFFECTED() || w->waveform_element().empty())
      return nullptr;
    VP::Waveform_elementContext* el = w->waveform_element(0);
    if (el->KW_NULL() || el->expression().size() < 2) return nullptr;
    return buildExpr(el->expression(1), sc);
  }

  // A concurrent assignment keeps the delay of its first waveform element:
  // synthesis ignores it, but -synth tells an oscillator (clk <= not clk
  // after 5 ns) from logic with it.
  void setDelay(cont_assign* a, expr* d) {
    if (d == nullptr) return;
    d->VpiParent(a);
    a->Delay(d);
  }

  any* waveformAssign(VP::TargetContext* t, VP::WaveformContext* w,
                      VP::Delay_mechanismContext* dm, Ctx* c, VScope& sc) {
    expr* rhs = waveformValue(w, sc);
    if (rhs == nullptr) return loc(s.MakeNull_stmt(), c);
    assignment* a = assign(buildTarget(t, sc), rhs, false, c);
    if (dm && lower(dm->getStart()->getText()) == "transport")
      a->VhpiIsTransportP(true);
    return a;
  }

  // if c0 then s0 elsif c1 then s1 ... else sN
  any* ifChain(const std::vector<expr*>& conds, const std::vector<any*>& bodies,
               any* elseBody, Ctx* c) {
    any* result = elseBody;
    for (int k = (int)conds.size() - 1; k >= 0; k--) {
      if (result) {
        if_else* ie = loc(s.MakeIf_else(), c);
        ie->VpiCondition(conds[k]);
        conds[k]->VpiParent(ie);
        ie->VpiStmt(bodies[k]);
        bodies[k]->VpiParent(ie);
        ie->VpiElseStmt(result);
        result->VpiParent(ie);
        result = ie;
      } else {
        if_stmt* is = loc(s.MakeIf_stmt(), c);
        is->VpiCondition(conds[k]);
        conds[k]->VpiParent(is);
        is->VpiStmt(bodies[k]);
        bodies[k]->VpiParent(is);
        result = is;
      }
    }
    return result;
  }

  // A choice the grammar read as a discrete range but that is a bare name
  // of a value (an enumeration literal or a constant), not of a type.
  VP::NameContext* choiceName(VP::ChoiceContext* ch, VScope& sc) {
    VP::Discrete_rangeContext* dr = ch->discrete_range();
    if (dr == nullptr || dr->subtype_indication() == nullptr) return nullptr;
    VP::Subtype_indicationContext* si = dr->subtype_indication();
    if (si->constraint() || si->resolution_indication()) return nullptr;
    VP::NameContext* n = si->type_mark()->name();
    // t'low, t'high, ...: a value of the type, not the type's range.
    std::vector<VP::NameContext*> chain;
    nameChain(n, chain);
    if (chain.size() > 1 && chain.back()->name_attribute_part()) {
      const std::string attr =
          idOf(chain.back()->name_attribute_part()->attribute_designator());
      if (attr != "range" && attr != "reverse_range") return n;
    }
    // t'pos(x), t'val(n), t'succ(x): a value too.
    if (chain.size() > 2 && chain.back()->association_list() &&
        chain[chain.size() - 2]->name_attribute_part()) {
      const std::string attr = idOf(chain[chain.size() - 2]
                                        ->name_attribute_part()
                                        ->attribute_designator());
      if (attr != "range" && attr != "reverse_range") return n;
    }
    // t(x): a conversion, a call or an element.  A discrete subtype, which
    // is what a choice that is a range names, has no index constraint.
    // (x'range(2) is a range.)
    if (chain.back()->association_list() &&
        (chain.size() < 2 ||
         chain[chain.size() - 2]->name_attribute_part() == nullptr))
      return n;
    const std::string id = typeMarkName(n);
    if (const std::vector<Sym>* syms = sc.findAll(id))
      for (const Sym& sy : *syms)
        // (The subtype of a function's result has the result's range.)
        if (sy.kind == Sym::Type && any_cast<variables*>(sy.obj) == nullptr)
          return nullptr;
    if (builtinValueType(id)) return nullptr;
    return n;
  }

  // The choices of a case alternative.  With a range among them they form
  // one `inside` operation, as SystemVerilog's `case inside` items do: a
  // range is the list {low, high}, a value the list {value}.
  VectorOfany* buildChoices(VP::ChoicesContext* chs, VScope& sc) {
    VectorOfany* v = s.MakeAnyVec();
    std::vector<std::pair<expr*, expr*>> items;  // second: high of a range
    bool hasRange = false;
    for (VP::ChoiceContext* ch : chs->choice()) {
      if (ch->KW_OTHERS()) continue;
      if (ch->simple_expression()) {
        items.emplace_back(buildSimple(ch->simple_expression(), sc), nullptr);
      } else if (ch->expression()) {
        items.emplace_back(buildExpr(ch->expression(), sc), nullptr);
      } else if (VP::NameContext* n = choiceName(ch, sc)) {
        items.emplace_back(buildName(n, sc), nullptr);
      } else if (ch->discrete_range()) {
        std::vector<range*> rs;
        if (!buildDiscreteRange(ch->discrete_range(), sc, rs) || rs.size() != 1)
          continue;
        expr* lo = rs[0]->Left_expr();
        expr* hi = rs[0]->Right_expr();
        int64_t l = 0, h = 0;
        if (constValue(lo, l) && constValue(hi, h) ? l > h : isDownto(ch))
          std::swap(lo, hi);
        items.emplace_back(lo, hi);
        hasRange = true;
      }
    }
    if (!hasRange) {
      for (auto& item : items) v->push_back(item.first);
      return v;
    }
    operation* inside = makeOp(vpiInsideOp, chs);
    for (auto& [lo, hi] : items) {
      operation* list = makeOp(vpiListOp, chs);
      addOperand(list, lo);
      if (hi) addOperand(list, hi);
      addOperand(inside, list);
    }
    v->push_back(inside);
    return v;
  }

  static bool isDownto(VP::ChoiceContext* ch) {
    VP::RangeContext* r = ch->discrete_range()->range();
    return r && r->explicit_range() &&
           r->explicit_range()->direction()->KW_DOWNTO() != nullptr;
  }

  case_stmt* buildCase(
      expr* sel, const std::vector<std::pair<VP::ChoicesContext*, any*>>& items,
      bool matching, Ctx* c, VScope& sc) {
    case_stmt* cs = loc(s.MakeCase_stmt(), c);
    cs->VpiCaseType(matching ? vpiCaseMatching : vpiCaseExact);
    sel->VpiParent(cs);
    cs->VpiCondition(sel);
    VectorOfcase_item* cis = s.MakeCase_itemVec();
    // The choices are values of the selector's type: on a character, a
    // character literal is a character (through the bounds of a range).
    const std::string selFamily = exprFamily(sel);
    std::function<void(any*)> choiceType = [&](any* x) {
      operation* op = any_cast<operation*>(x);
      if (op &&
          (op->VpiOpType() == vpiInsideOp || op->VpiOpType() == vpiListOp) &&
          op->Operands()) {
        for (any* o : *op->Operands()) choiceType(o);
        return;
      }
      asContextType(any_cast<expr*>(x), selFamily);
    };
    for (const auto& [chs, body] : items) {
      case_item* ci = loc(s.MakeCase_item(), chs);
      VectorOfany* xs = buildChoices(chs, sc);
      for (any* x : *xs) {
        x->VpiParent(ci);
        choiceType(x);
      }
      if (!xs->empty()) ci->VpiExprs(xs);
      body->VpiParent(ci);
      ci->Stmt(body);
      ci->VpiParent(cs);
      cis->push_back(ci);
    }
    cs->Case_items(cis);
    return cs;
  }

  // t <= force x;  (LRM 10.5.2.1)
  any* forceAssign(VP::TargetContext* t, VP::ExpressionContext* e, Ctx* c,
                   VScope& sc) {
    force* f = loc(s.MakeForce(), c);
    expr* lhs = buildTarget(t, sc);
    expr* rhs = buildExpr(e, sc);
    if (lhs) lhs->VpiParent(f);
    if (rhs) rhs->VpiParent(f);
    f->Lhs(lhs);
    f->Rhs(rhs);
    return f;
  }

  // Whether a force or release of `t` with the mode `fm` is what one
  // without a mode is (LRM 10.5.2.1): `in`, the effective value, for an
  // input port; `out`, the driving value, for a port the unit drives.  A
  // signal that is no port has one value for both.
  bool defaultForceMode(VP::TargetContext* t, VP::Force_modeContext* fm,
                        VScope& sc) {
    if (fm == nullptr) return true;
    if (t->name() == nullptr) return false;
    std::vector<VP::NameContext*> chain;
    nameChain(t->name(), chain);
    if (chain[0]->name_literal() == nullptr ||
        chain[0]->name_literal()->identifier() == nullptr)
      return false;
    const Sym* sy = sc.find(idOf(chain[0]->name_literal()->identifier()));
    if (sy == nullptr || sy->kind != Sym::Object || sy->obj == nullptr)
      return false;
    int dir = 0;
    if (const io_decl* io = any_cast<const io_decl*>(sy->obj)) {
      if (io->VpiObjectClass() != vpiSignalClass) return false;
      dir = io->VpiDirection();
    } else if (dynamic_cast<const nets*>(sy->obj) == nullptr) {
      return false;  // no signal
    } else {
      dir = sy->portDir;
    }
    if (dir == 0) return true;
    return fm->KW_OUT() ? dir != vpiInput : dir == vpiInput;
  }

  any* buildSignalAssign(VP::Signal_assignment_statementContext* sa,
                         VScope& sc) {
    // A force or release with an explicit mode (`force out`, `release in`)
    // names the driving or the effective value.  The model has one value
    // for a signal: the mode is read when it is the one the target has
    // without it, and reported otherwise.
    if (auto ss = sa->simple_signal_assignment()) {
      if (auto w = ss->simple_waveform_assignment())
        return waveformAssign(w->target(), w->waveform(), w->delay_mechanism(),
                              w, sc);
      if (auto f = ss->simple_force_assignment()) {
        if (defaultForceMode(f->target(), f->force_mode(), sc))
          return forceAssign(f->target(), f->expression(), f, sc);
      } else if (auto r = ss->simple_release_assignment()) {
        if (defaultForceMode(r->target(), r->force_mode(), sc)) {
          release* rl = loc(s.MakeRelease(), r);
          expr* lhs = buildTarget(r->target(), sc);
          if (lhs) lhs->VpiParent(rl);
          rl->Lhs(lhs);
          return rl;
        }
      }
    } else if (auto cf = sa->conditional_signal_assignment()
                             ? sa->conditional_signal_assignment()
                                   ->conditional_force_assignment()
                             : nullptr;
               cf && defaultForceMode(cf->target(), cf->force_mode(), sc)) {
      VP::Conditional_expressionsContext* ce = cf->conditional_expressions();
      std::vector<expr*> conds;
      std::vector<any*> bodies;
      // A force of one value; unaffected forces nothing.
      auto arm = [&](VP::Expression_or_unaffectedContext* v) -> any* {
        if (v->expression() == nullptr) return loc(s.MakeNull_stmt(), v);
        return forceAssign(cf->target(), v->expression(), v->expression(), sc);
      };
      const std::vector<VP::Expression_or_unaffectedContext*> values =
          ce->expression_or_unaffected();
      for (size_t k = 0; k < ce->condition().size(); k++) {
        conds.push_back(buildExpr(ce->condition(k)->expression(), sc));
        bodies.push_back(arm(values[k]));
      }
      any* els = nullptr;
      if (values.size() > ce->condition().size() && values.back()->expression())
        els = arm(values.back());
      return ifChain(conds, bodies, els, cf);
    } else if (auto sf = sa->selected_signal_assignment()
                             ? sa->selected_signal_assignment()
                                   ->selected_force_assignment()
                             : nullptr;
               sf && defaultForceMode(sf->target(), sf->force_mode(), sc)) {
      VP::Selected_expressionsContext* se = sf->selected_expressions();
      std::vector<std::pair<VP::ChoicesContext*, any*>> items;
      for (size_t k = 0; k < se->expression().size(); k++)
        items.emplace_back(se->choices(k),
                           forceAssign(sf->target(), se->expression(k),
                                       se->expression(k), sc));
      return buildCase(buildExpr(sf->expression(), sc), items,
                       sf->QUESTIONMARK() != nullptr, sf, sc);
    } else if (auto cs = sa->conditional_signal_assignment()) {
      if (auto w = cs->conditional_waveform_assignment()) {
        VP::Conditional_waveformsContext* cw = w->conditional_waveforms();
        std::vector<expr*> conds;
        std::vector<any*> bodies;
        for (size_t k = 0; k < cw->condition().size(); k++) {
          conds.push_back(buildExpr(cw->condition(k)->expression(), sc));
          bodies.push_back(waveformAssign(w->target(), cw->waveform(k),
                                          w->delay_mechanism(), cw->waveform(k),
                                          sc));
        }
        any* els = nullptr;
        if (cw->waveform().size() > cw->condition().size())
          els = waveformAssign(w->target(), cw->waveform().back(),
                               w->delay_mechanism(), cw->waveform().back(), sc);
        return ifChain(conds, bodies, els, w);
      }
    } else if (auto ss = sa->selected_signal_assignment()) {
      if (auto w = ss->selected_waveform_assignment()) {
        VP::Selected_waveformsContext* sw = w->selected_waveforms();
        std::vector<std::pair<VP::ChoicesContext*, any*>> items;
        for (size_t k = 0; k < sw->waveform().size(); k++)
          items.emplace_back(
              sw->choices(k),
              waveformAssign(w->target(), sw->waveform(k), w->delay_mechanism(),
                             sw->waveform(k), sc));
        return buildCase(buildExpr(w->expression(), sc), items,
                         w->QUESTIONMARK() != nullptr, w, sc);
      }
    }
    unsupported(sa, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
    return nullptr;
  }

  any* buildVariableAssign(VP::Variable_assignment_statementContext* va,
                           VScope& sc) {
    if (auto sv = va->simple_variable_assignment()) {
      expr* lhs = buildTarget(sv->target(), sc);
      return assign(lhs, buildExprAs(sv->expression(), exprFamily(lhs), sc),
                    true, sv);
    }
    if (auto cv = va->conditional_variable_assignment()) {
      VP::Conditional_expressionsContext* ce = cv->conditional_expressions();
      std::vector<expr*> conds;
      std::vector<any*> bodies;
      // The assignment of one value; a null statement for unaffected,
      // which leaves the variable as it is.
      auto arm = [&](VP::Expression_or_unaffectedContext* v) -> any* {
        if (v->expression() == nullptr) return loc(s.MakeNull_stmt(), v);
        return assign(buildTarget(cv->target(), sc),
                      buildExpr(v->expression(), sc), true, v->expression());
      };
      const std::vector<VP::Expression_or_unaffectedContext*> values =
          ce->expression_or_unaffected();
      for (size_t k = 0; k < ce->condition().size(); k++) {
        conds.push_back(buildExpr(ce->condition(k)->expression(), sc));
        bodies.push_back(arm(values[k]));
      }
      any* els = nullptr;
      if (values.size() > ce->condition().size() && values.back()->expression())
        els = arm(values.back());
      return ifChain(conds, bodies, els, cv);
    }
    if (auto sv = va->selected_variable_assignment()) {
      VP::Selected_expressionsContext* se = sv->selected_expressions();
      std::vector<std::pair<VP::ChoicesContext*, any*>> items;
      for (size_t k = 0; k < se->expression().size(); k++)
        items.emplace_back(
            se->choices(k),
            assign(buildTarget(sv->target(), sc),
                   buildExpr(se->expression(k), sc), true, se->expression(k)));
      return buildCase(buildExpr(sv->expression(), sc), items,
                       sv->QUESTIONMARK() != nullptr, sv, sc);
    }
    unsupported(va, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
    return nullptr;
  }

  // for i in x'range loop, x of a size known only per call (an unconstrained
  // formal): the loop is written in terms of x's attributes, in x's own
  // direction.
  any* buildAttributeRangeLoop(VP::Parameter_specificationContext* ps,
                               VP::Loop_statementContext* lp, VScope& sc) {
    VP::NameContext* prefixName = nullptr;
    std::string attr;
    Ctx* an = nullptr;
    int64_t dim = 1;
    if (!rangeAttribute(ps->discrete_range(), sc, prefixName, attr, an, dim))
      return nullptr;
    std::vector<range*> folded;
    if (rangesFromPrefix(prefixName, attr == "reverse_range", sc, folded, an,
                         false, dim))
      return nullptr;  // a known range: the ordinary path folds it
    const bool reverse = attr == "reverse_range";
    auto prefixAttr = [&](const char* a) -> expr* {
      return prefixAttribute(a, prefixName, dim, an, sc);
    };
    const std::string var = idOf(ps->identifier());
    VScope ls;
    ls.parent = &sc;
    ls.fullName = sc.fullName;
    for_stmt* f = loc(s.MakeFor_stmt(), lp);
    variables* lv = makeVar(var, builtinType("integer"), ps->identifier(), ls);
    lv->VpiParent(f);
    f->Loop_var(lv);
    expr* lr = prefixAttr(reverse ? "reverse_range" : "range");
    lr->VpiParent(f);
    f->Loop_range(lr);
    Sym sy;
    sy.obj = lv;
    sy.ts = builtinType("integer");
    ls.add(var, sy);
    auto ref = [&]() { return refTo(var, &sy, ps->identifier(), ls); };
    assignment* init =
        assign(ref(), prefixAttr(reverse ? "right" : "left"), true, ps);
    init->VpiParent(f);
    f->VpiForInitStmt(init);
    expr* cond =
        binOp(vpiLogAndOp, binOp(vpiGeOp, ref(), prefixAttr("low"), ps),
              binOp(vpiLeOp, ref(), prefixAttr("high"), ps), ps);
    cond->VpiParent(f);
    f->VpiCondition(cond);
    // Step +1 in the prefix's direction, -1 against it.
    operation* step = makeOp(vpiConditionOp, ps);
    addOperand(step, prefixAttr("ascending"));
    addOperand(step, intConst(reverse ? -1 : 1, ps));
    addOperand(step, intConst(reverse ? 1 : -1, ps));
    assignment* inc = assign(ref(), binOp(vpiAddOp, ref(), step, ps), true, ps);
    inc->VpiParent(f);
    f->VpiForIncStmt(inc);
    any* body = buildSeq(lp->sequence_of_statements(), ls);
    body->VpiParent(f);
    f->VpiStmt(body);
    return f;
  }

  any* buildLoop(VP::Loop_statementContext* lp, const std::string& label,
                 VScope& sc) {
    VP::Iteration_schemeContext* is = lp->iteration_scheme();
    if (is == nullptr) {
      forever_stmt* f = loc(s.MakeForever_stmt(), lp);
      any* body = buildSeq(lp->sequence_of_statements(), sc);
      body->VpiParent(f);
      f->VpiStmt(body);
      return f;
    }
    if (is->condition()) {
      while_stmt* w = loc(s.MakeWhile_stmt(), lp);
      expr* c = buildExpr(is->condition()->expression(), sc);
      c->VpiParent(w);
      w->VpiCondition(c);
      any* body = buildSeq(lp->sequence_of_statements(), sc);
      body->VpiParent(w);
      w->VpiStmt(body);
      return w;
    }
    VP::Parameter_specificationContext* ps = is->parameter_specification();
    const std::string var = idOf(ps->identifier());
    if (any* l = buildAttributeRangeLoop(ps, lp, sc)) return l;
    std::vector<range*> rs;
    if (!buildDiscreteRange(ps->discrete_range(), sc, rs) || rs.empty())
      return nullptr;
    range* rg = rs.front();
    bool ascending = true;
    if (VP::RangeContext* r = ps->discrete_range()->range();
        r && r->explicit_range()) {
      ascending = r->explicit_range()->direction()->KW_DOWNTO() == nullptr;
    } else {
      int64_t l, rr;
      VP::NameContext* prefix = nullptr;
      std::string attr;
      Ctx* at = nullptr;
      int64_t dim = 1;
      if (constValue(rg->Left_expr(), l) && constValue(rg->Right_expr(), rr)) {
        ascending = l <= rr;
      } else if (rangeAttribute(ps->discrete_range(), sc, prefix, attr, at,
                                dim) &&
                 prefix && prefix->name() == nullptr &&
                 prefix->name_literal() &&
                 prefix->name_literal()->identifier()) {
        // The range of an alias that declares one that is not static: the
        // direction is the one written there.
        const Sym* psy = sc.find(idOf(prefix->name_literal()->identifier()));
        if (psy && psy->aliasRange)
          ascending = (psy->aliasRange->direction()->KW_TO() != nullptr) !=
                      (attr == "reverse_range");
      }
    }
    VScope ls;
    ls.parent = &sc;
    ls.fullName = sc.fullName;
    for_stmt* f = loc(s.MakeFor_stmt(), lp);
    variables* lv = makeVar(var, builtinType("integer"), ps->identifier(), ls);
    lv->VpiParent(f);
    f->Loop_var(lv);
    rg->VpiParent(f);
    f->Loop_range(rg);
    Sym sy;
    sy.obj = lv;
    sy.ts = builtinType("integer");
    ls.add(var, sy);
    auto ref = [&]() { return refTo(var, &sy, ps->identifier(), ls); };
    assignment* init = assign(ref(), dup(rg->Left_expr()), true, ps);
    init->VpiParent(f);
    f->VpiForInitStmt(init);
    expr* cond =
        binOp(ascending ? vpiLeOp : vpiGeOp, ref(), dup(rg->Right_expr()), ps);
    cond->VpiParent(f);
    f->VpiCondition(cond);
    assignment* inc = assign(
        ref(),
        binOp(ascending ? vpiAddOp : vpiSubOp, ref(), intConst(1, ps), ps),
        true, ps);
    inc->VpiParent(f);
    f->VpiForIncStmt(inc);
    any* body = buildSeq(lp->sequence_of_statements(), ls);
    body->VpiParent(f);
    f->VpiStmt(body);
    (void)label;
    return f;
  }

  // The protected type an object's type is, if it is one.
  Protected* protectedOf(const typespec* ts) {
    auto it = m_protected.find(ts);
    return it == m_protected.end() ? nullptr : it->second.get();
  }

  // The protected type whose methods an object's name selects: its own
  // type, or the one its access type designates -- p.m is p.all.m (LRM 8.3).
  Protected* protectedOfObject(const typespec* ts) {
    if (const access_typespec* at = any_cast<const access_typespec*>(ts))
      if (at->Elem_typespec()) ts = at->Elem_typespec()->Actual_typespec();
    return protectedOf(ts);
  }

  // obj.method(args): a call of a method of the protected type of obj.
  // Null when chain[i..] is not exactly a method name and its arguments.
  any* buildMethodCall(Protected& pt, const std::string& obj, const Sym* osy,
                       const std::vector<VP::NameContext*>& chain, size_t i,
                       bool isFunction, Ctx* c, VScope& sc,
                       size_t* rest = nullptr) {
    VP::NameContext* part = chain[i];
    if (part->suffix() == nullptr || part->suffix()->name_literal() == nullptr)
      return nullptr;
    VP::Association_listContext* al =
        i + 1 < chain.size() ? chain[i + 1]->association_list() : nullptr;
    const std::string method = idOf(part->suffix());
    const std::vector<Sym>* syms = pt.scope.findAll(method);
    // `rest`: a function's result may be selected in, v.get(i) being an
    // index of what a function without parameters returns.
    if (rest && syms && !syms->empty() &&
        syms->front().kind == Sym::Subprogram) {
      if (withoutParameters(syms, method, pt.scope, al)) al = nullptr;
      *rest = i + (al ? 2 : 1);
    } else if (i + (al ? 2 : 1) != chain.size()) {
      return nullptr;
    }
    if (isFunction) {
      method_func_call* fc = loc(s.MakeMethod_func_call(), c);
      fc->VpiName(method);
      ref_obj* prefix = refTo(obj, osy, chain[0], sc);
      prefix->VpiParent(fc);
      fc->Prefix(prefix);
      const std::vector<Actual> actuals = buildActuals(al, sc, fc);
      const Sym* sy = pickSubprogram(syms, actuals, method, sc);
      if (sy) fc->Function(any_cast<function*>(sy->obj));
      fc->Tf_call_args(orderArgs(actuals, sy));
      return fc;
    }
    method_task_call* tc = loc(s.MakeMethod_task_call(), c);
    tc->VpiName(method);
    ref_obj* prefix = refTo(obj, osy, chain[0], sc);
    prefix->VpiParent(tc);
    tc->Prefix(prefix);
    const std::vector<Actual> actuals = buildActuals(al, sc, tc);
    const Sym* sy = pickSubprogram(syms, actuals, method, sc);
    if (sy) tc->Task(any_cast<task*>(sy->obj));
    tc->Tf_call_args(orderArgs(actuals, sy));
    return tc;
  }

  any* buildProcCall(VP::Procedure_call_statementContext* pc, VScope& sc) {
    return buildProcCall(pc->procedure_call()->name(), pc, sc);
  }

  // The call `n` -- of a procedure, or of a method of a shared variable --
  // located at `pc`.
  any* buildProcCall(VP::NameContext* n, Ctx* pc, VScope& sc) {
    std::vector<VP::NameContext*> chain;
    nameChain(n, chain);
    if (chain[0]->name_literal() == nullptr ||
        chain[0]->name_literal()->identifier() == nullptr) {
      unsupported(pc, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
      return nullptr;
    }
    std::string id;
    const std::vector<Sym>* syms = nullptr;
    size_t i = resolveBase(chain, sc, id, syms);
    if (syms && !syms->empty() && i < chain.size())
      if (Protected* pt = protectedOfObject(syms->front().ts))
        if (any* call = buildMethodCall(*pt, id, &syms->front(), chain, i,
                                        false, pc, sc))
          return call;
    VP::Association_listContext* al =
        i < chain.size() ? chain[i]->association_list() : nullptr;
    task_call* tc = loc(s.MakeTask_call(), pc);
    tc->VpiName(id);
    const std::vector<Actual> actuals = buildActuals(al, sc, tc);
    const Sym* sy = pickSubprogram(syms, actuals, id, sc);
    if (sy) tc->Task(any_cast<task*>(sy->obj));
    if (sy && sy->obj == nullptr && !sy->alias.empty()) tc->VpiName(sy->alias);
    tc->Tf_call_args(orderArgs(actuals, sy));
    return tc;
  }

  any* buildStmt(VP::Sequential_statementContext* st, VScope& sc) {
    const std::string label = st->label() ? idOf(st->label()) : "";
    if (auto sa = st->signal_assignment_statement())
      return buildSignalAssign(sa, sc);
    if (auto va = st->variable_assignment_statement())
      return buildVariableAssign(va, sc);
    if (auto is = st->if_statement()) {
      std::vector<expr*> conds;
      std::vector<any*> bodies;
      for (size_t k = 0; k < is->condition().size(); k++) {
        conds.push_back(buildExpr(is->condition(k)->expression(), sc));
        bodies.push_back(buildSeq(is->sequence_of_statements(k), sc));
      }
      any* els = nullptr;
      if (is->sequence_of_statements().size() > is->condition().size())
        els = buildSeq(is->sequence_of_statements().back(), sc);
      return ifChain(conds, bodies, els, is);
    }
    if (auto cs = st->case_statement()) {
      std::vector<std::pair<VP::ChoicesContext*, any*>> items;
      for (VP::Case_statement_alternativeContext* alt :
           cs->case_statement_alternative())
        items.emplace_back(alt->choices(),
                           buildSeq(alt->sequence_of_statements(), sc));
      return buildCase(buildExpr(cs->expression(), sc), items,
                       !cs->QUESTIONMARK().empty(), cs, sc);
    }
    if (auto lp = st->loop_statement()) return buildLoop(lp, label, sc);
    if (auto ns = st->next_statement()) {
      continue_stmt* c = loc(s.MakeContinue_stmt(), ns);
      if (ns->label()) c->VhpiLoopLabelNameP(idOf(ns->label()));
      if (ns->condition()) {
        expr* x = buildExpr(ns->condition()->expression(), sc);
        x->VpiParent(c);
        c->Condition(x);
      }
      return c;
    }
    if (auto es = st->exit_statement()) {
      break_stmt* b = loc(s.MakeBreak_stmt(), es);
      if (es->label()) b->VhpiLoopLabelNameP(idOf(es->label()));
      if (es->condition()) {
        expr* x = buildExpr(es->condition()->expression(), sc);
        x->VpiParent(b);
        b->Condition(x);
      }
      return b;
    }
    if (auto rs = st->return_statement()) {
      return_stmt* r = loc(s.MakeReturn_stmt(), rs);
      if (auto ce = rs->conditional_or_unaffected_expression()) {
        if (ce->condition().size() >= ce->expression_or_unaffected().size()) {
          // return a when c [else b when d];  (VHDL-2019) the function
          // returns the value of the first condition that holds, and goes on
          // when none does: if c then return a; elsif d then return b; end if.
          bool values = true;
          for (VP::Expression_or_unaffectedContext* eu :
               ce->expression_or_unaffected())
            values = values && eu->expression() != nullptr;
          if (!values) {
            unsupported(rs, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
            return r;
          }
          std::vector<expr*> conds;
          std::vector<any*> bodies;
          for (size_t k = 0; k < ce->condition().size(); k++) {
            conds.push_back(buildExpr(ce->condition(k)->expression(), sc));
            return_stmt* rk = k == 0 ? r : loc(s.MakeReturn_stmt(), rs);
            expr* value =
                buildExprAs(ce->expression_or_unaffected(k)->expression(),
                            m_returnFamily, sc);
            value->VpiParent(rk);
            rk->VpiCondition(value);
            bodies.push_back(rk);
          }
          return ifChain(conds, bodies, nullptr, rs);
        }
        expr* result =
            buildExprAs(ce->expression_or_unaffected().back()->expression(),
                        m_returnFamily, sc);
        for (int k = (int)ce->condition().size() - 1; k >= 0; k--) {
          operation* op = makeOp(vpiConditionOp, ce);
          addOperand(op, buildExpr(ce->condition(k)->expression(), sc));
          addOperand(op,
                     buildExprAs(ce->expression_or_unaffected(k)->expression(),
                                 m_returnFamily, sc));
          addOperand(op, result);
          result = op;
        }
        result->VpiParent(r);
        r->VpiCondition(result);
        return r;
      }
      if (rs->condition()) {
        // return when c;
        if_stmt* i = loc(s.MakeIf_stmt(), rs);
        expr* c = buildExpr(rs->condition()->expression(), sc);
        c->VpiParent(i);
        i->VpiCondition(c);
        r->VpiParent(i);
        i->VpiStmt(r);
        return i;
      }
      return r;
    }
    if (st->null_statement()) return loc(s.MakeNull_stmt(), st);
    if (auto ws = st->wait_statement()) {
      wait_stmt* w = loc(s.MakeWait_stmt(), ws);
      if (ws->sensitivity_clause()) {
        VectorOfexpr* xs = s.MakeExprVec();
        for (VP::NameContext* n :
             ws->sensitivity_clause()->sensitivity_list()->name()) {
          expr* x = buildName(n, sc);
          x->VpiParent(w);
          xs->push_back(x);
        }
        w->Sensitivities(xs);
      }
      if (ws->condition_clause()) {
        expr* c =
            buildExpr(ws->condition_clause()->condition()->expression(), sc);
        c->VpiParent(w);
        w->VpiCondition(c);
      }
      if (ws->timeout_clause()) {
        expr* t = buildExpr(ws->timeout_clause()->expression(), sc);
        t->VpiParent(w);
        w->Timeout(t);
      }
      return w;
    }
    if (auto as = st->assertion_statement())
      return buildAssertion(as->assertion(), sc);
    if (auto rp = st->report_statement()) {
      // report m [severity s];  (LRM 10.4) of severity note by default.
      return severityCall(
          rp->expression(0),
          rp->expression().size() > 1 ? rp->expression(1) : nullptr, 0, rp, sc);
    }
    if (auto pc = st->procedure_call_statement()) return buildProcCall(pc, sc);
    if (auto sb = st->sequential_block_statement()) {
      VScope bs;
      bs.parent = &sc;
      bs.fullName = label.empty() ? sc.fullName : sc.fullName + "." + label;
      begin* b = loc(s.MakeBegin(), sb);
      if (!label.empty()) b->VpiName(label);
      b->VpiFullName(bs.fullName);
      for (VP::Process_declarative_itemContext* it :
           sb->process_declarative_item())
        buildProcessDeclItem(it, bs, b);
      b->Stmts(buildStmtList(
          sb->sequence_of_statements()->sequential_statement(), bs, b));
      return b;
    }
    unsupported(st, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
    return nullptr;
  }
  // ------------------------------------------------------------- containers
  module_inst* m_curModule = nullptr;

  template <class C>
  void addNet(C* c, any* n) {
    n->VpiParent(c);
    if (auto an = any_cast<array_net*>(n)) {
      if (c->Array_nets() == nullptr) c->Array_nets(s.MakeArray_netVec());
      c->Array_nets()->push_back(an);
      return;
    }
    if (c->Nets() == nullptr) c->Nets(s.MakeNetVec());
    c->Nets()->push_back(static_cast<net*>(n));
  }
  template <class C>
  void addProcess(C* c, process_stmt* p) {
    if (p == nullptr) return;
    p->VpiParent(c);
    if (c->Process() == nullptr) c->Process(s.MakeProcess_stmtVec());
    c->Process()->push_back(p);
  }
  template <class C>
  void addContAssign(C* c, cont_assign* ca) {
    if (ca->Lhs() && ca->Rhs()) asContextType(ca->Rhs(), exprFamily(ca->Lhs()));
    ca->VpiParent(c);
    if (c->Cont_assigns() == nullptr) c->Cont_assigns(s.MakeCont_assignVec());
    c->Cont_assigns()->push_back(ca);
  }
  template <class C>
  void addModule(C* c, module_inst* m) {
    m->VpiParent(c);
    if (c->Modules() == nullptr) c->Modules(s.MakeModule_instVec());
    c->Modules()->push_back(m);
  }
  template <class C>
  void addGenScopeArray(C* c, gen_scope_array* g) {
    g->VpiParent(c);
    if (c->Gen_scope_arrays() == nullptr)
      c->Gen_scope_arrays(s.MakeGen_scope_arrayVec());
    c->Gen_scope_arrays()->push_back(g);
  }

  // The clause of a unit, or of a context declaration (LRM 13.3).  A
  // context reference stands for the items of the context it names.
  void applyContext(VP::Context_clauseContext* cc, VScope& sc, int depth = 0) {
    if (cc == nullptr || depth > 32) return;
    for (VP::Context_itemContext* ci : cc->context_item()) {
      if (ci->use_clause()) {
        applyUse(ci->use_clause(), sc);
        continue;
      }
      VP::Context_referenceContext* cr = ci->context_reference();
      if (cr == nullptr) continue;
      for (VP::Selected_nameContext* sn : cr->selected_name()) {
        if (sn->suffix().size() != 1) continue;
        std::string library = idOf(sn->identifier());
        const std::string name = idOf(sn->suffix(0));
        if (library == "work" && !m_unitLibrary.empty())
          library = m_unitLibrary;
        auto it = m_contexts.find(packageKey(library, name));
        // A library the design does not have: its units were analyzed
        // into another one, as a package of it is looked up (findPackage).
        if (it == m_contexts.end() && !isLibrary(library)) {
          it = m_contexts.find(packageKey("work", name));
          const std::string tail = "." + name;
          for (auto k = m_contexts.begin();
               it == m_contexts.end() && k != m_contexts.end(); ++k)
            if (k->first.size() > tail.size() &&
                k->first.compare(k->first.size() - tail.size(), tail.size(),
                                 tail) == 0)
              it = k;
        }
        if (it != m_contexts.end()) {
          applyContext(it->second, sc, depth + 1);
        } else if (library == "ieee" &&
                   (name == "ieee_std_context" || name == "ieee_bit_context")) {
          // The contexts of the standard (LRM 16.6, 16.8).
          const std::vector<std::string> pkgs =
              name == "ieee_std_context"
                  ? std::vector<std::string>{"std_logic_1164", "numeric_std"}
                  : std::vector<std::string>{"numeric_bit"};
          for (const std::string& pn : pkgs) {
            PackageInfo* pkg = findPackage("ieee", pn);
            if (pkg == nullptr) continue;
            ensurePackage(*pkg);
            if (std::find(sc.used.begin(), sc.used.end(), pkg) == sc.used.end())
              sc.used.push_back(pkg);
          }
        }
      }
    }
  }

  // ------------------------------------------------- reports, assertions
  immediate_assert* buildConcurrentAssertion(
      VP::Concurrent_assertion_statementContext* as, VScope& sc) {
    immediate_assert* a = loc(s.MakeImmediate_assert(), as);
    expr* c =
        buildExpr(as->psl_clocked_property()->psl_property()->expression(), sc);
    c->VpiParent(a);
    a->Expr(c);
    VP::ExpressionContext* msg = nullptr;
    VP::ExpressionContext* sev = nullptr;
    size_t k = 0;
    if (as->KW_REPORT()) msg = as->expression(k++);
    if (as->KW_SEVERITY()) sev = as->expression(k);
    sys_func_call* r = severityCall(msg, sev, 2, as, sc);
    r->VpiParent(a);
    a->Else_stmt(r);
    return a;
  }

  // assert c [report m] [severity s];  an immediate assertion whose else
  // action reports m (LRM 10.3: "Assertion violation." of severity error
  // by default).
  immediate_assert* buildAssertion(VP::AssertionContext* as, VScope& sc) {
    immediate_assert* a = loc(s.MakeImmediate_assert(), as);
    expr* c = buildExpr(as->condition()->expression(), sc);
    c->VpiParent(a);
    a->Expr(c);
    VP::ExpressionContext* msg = nullptr;
    VP::ExpressionContext* sev = nullptr;
    size_t k = 0;
    if (as->KW_REPORT()) msg = as->expression(k++);
    if (as->KW_SEVERITY()) sev = as->expression(k);
    sys_func_call* r = severityCall(msg, sev, 2, as, sc);
    r->VpiParent(a);
    a->Else_stmt(r);
    return a;
  }

  // A report of message m with severity s (or level dflt when absent) as
  // the SystemVerilog severity task: note $display, warning $warning, error
  // $error, failure $fatal(1, ...).  The message becomes a format and its
  // arguments: each string piece of a concatenation is text, to_string /
  // to_hstring / to_ostring / T'image of a value is that value under %b,
  // %h, %o, %0d, %f or %t after its type, and anything else is a %s.
  sys_func_call* severityCall(VP::ExpressionContext* msg,
                              VP::ExpressionContext* sev, int dflt, Ctx* at,
                              VScope& sc) {
    int level = dflt;
    if (sev) {
      Val v;
      level = valExpr(sev, sc, nullptr, v) && v.kind == Val::Int && v.i >= 0 &&
                      v.i <= 3
                  ? (int)v.i
                  : 2;
    }
    static const char* const kTask[] = {"$display", "$warning", "$error",
                                        "$fatal"};
    sys_func_call* call = loc(s.MakeSys_func_call(), at);
    call->VpiName(kTask[level]);
    VectorOfany* args = s.MakeAnyVec();
    if (level == 3) args->push_back(intConst(1, at));
    std::string fmt;
    std::vector<any*> vals;
    if (msg)
      reportPieces(buildExpr(msg, sc), fmt, vals);
    else
      fmt = "Assertion violation.";
    args->push_back(makeConst("STRING:" + fmt, (int32_t)fmt.size() * 8,
                              vpiStringConst, "\"" + fmt + "\"", at));
    for (any* v : vals) args->push_back(v);
    for (any* a : *args) a->VpiParent(call);
    call->Tf_call_args(args);
    return call;
  }

  // %b, %0d, ... for a value of type ts: "" when it has none.
  std::string valueFormat(const typespec* ts) const {
    if (ts == nullptr) return "";
    // A constrained integer is a vector type of the family integer.
    if (tsFamily(ts) == "integer") return "%0d";
    switch (ts->UhdmType()) {
      case uhdmint_typespec:
      case uhdminteger_typespec:
      case uhdmshort_int_typespec:
      case uhdmlong_int_typespec:
      case uhdmbyte_typespec:
        return "%0d";
      case uhdmreal_typespec:
      case uhdmshort_real_typespec:
        return "%f";
      case uhdmtime_typespec:
        return "%t";
      case uhdmlogic_typespec:
      case uhdmbit_typespec:
        return "%b";
      case uhdmarray_typespec: {
        const array_typespec* at = static_cast<const array_typespec*>(ts);
        if (const ref_typespec* e = at->Elem_typespec())
          return valueFormat(e->Actual_typespec()) == "%b" ? "%b" : "";
        return "";
      }
      default:
        return "";
    }
  }

  // The format of a value whose type is not at hand, after its family.
  std::string familyFormat(const any* x) const {
    const std::string fam = exprFamily(x);
    if (fam == "integer") return "%0d";
    if (fam == "real") return "%f";
    if (fam == "time") return "%t";
    return "";
  }

  static const typespec* exprType(const any* e) {
    if (const expr* x = dynamic_cast<const expr*>(e))
      if (x->Typespec()) return x->Typespec()->Actual_typespec();
    if (const ref_obj* r = any_cast<const ref_obj*>(e))
      if (const expr* a = dynamic_cast<const expr*>(r->Actual_group()))
        if (a->Typespec()) return a->Typespec()->Actual_typespec();
    return nullptr;
  }

  void reportPieces(any* e, std::string& fmt, std::vector<any*>& vals) {
    if (operation* op = any_cast<operation*>(e)) {
      if (op->VpiOpType() == vpiConcatOp && op->Operands()) {
        for (any* o : *op->Operands()) reportPieces(o, fmt, vals);
        return;
      }
    }
    if (constant* k = any_cast<constant*>(e)) {
      std::string_view v = k->VpiValue();
      std::string text;
      bool isText = false;
      if (v.rfind("STRING:", 0) == 0) {
        text = std::string(v.substr(7));
        isText = true;
      } else {
        // A string literal that reads as bits, or a character literal.
        std::string_view d = k->VpiDecompile();
        if (d.size() >= 2 && (d.front() == '"' || d.front() == '\'') &&
            d.back() == d.front()) {
          text = std::string(d.substr(1, d.size() - 2));
          isText = true;
        }
      }
      if (isText) {
        for (char ch : text) {
          if (ch == '%') fmt += '%';
          fmt += ch;
        }
        return;
      }
    }
    // to_string(x), to_hstring(x), to_ostring(x): x in its own radix.
    if (func_call* fc = any_cast<func_call*>(e)) {
      const std::string n = lower(fc->VpiName());
      if ((n == "to_string" || n == "to_hstring" || n == "to_ostring") &&
          fc->Tf_call_args() && fc->Tf_call_args()->size() == 1) {
        any* x = fc->Tf_call_args()->front();
        const typespec* ts = nullptr;
        if (const function* f = fc->Function())
          if (f->Io_decls() && !f->Io_decls()->empty())
            if (const ref_typespec* rt = f->Io_decls()->front()->Typespec())
              ts = rt->Actual_typespec();
        if (ts == nullptr) ts = exprType(x);
        std::string f = valueFormat(ts);
        if (f.empty()) f = familyFormat(x);
        if (f == "%b" && n == "to_hstring") f = "%h";
        if (f == "%b" && n == "to_ostring") f = "%o";
        if (!f.empty()) {
          fmt += f;
          vals.push_back(x);
          return;
        }
      }
    }
    // T'image(x)
    if (attribute_name* an = any_cast<attribute_name*>(e)) {
      if (lower(an->VpiName()) == "image" && an->Arguments() &&
          an->Arguments()->size() == 1) {
        expr* x = an->Arguments()->front();
        std::string f = valueFormat(exprType(x));
        if (f.empty()) f = familyFormat(x);
        if (f == "%0d" || f == "%f" || f == "%t") {
          fmt += f;
          vals.push_back(x);
          return;
        }
      }
    }
    fmt += "%s";
    vals.push_back(e);
  }

  // ----------------------------------------------------------- processes
  always* makeAlways(int type, Ctx* c) {
    always* a = loc(s.MakeAlways(), c);
    a->VpiAlwaysType(type);
    return a;
  }

  // Whether running `x` may reach a wait statement: one of its own, or one
  // of a procedure it calls (a VHDL procedure may wait).  A call of a
  // procedure that is not bound may.
  static bool mayWait(const any* x) {
    std::set<const task*> seen;
    return mayWait(x, seen);
  }
  // The statements below `x` only (a listener would also follow parents
  // and references).
  static bool mayWait(const any* x, std::set<const task*>& seen) {
    if (x == nullptr) return false;
    switch (x->UhdmType()) {
      case uhdmwait_stmt:
        return true;
      case uhdmtask_call: {
        const task* t = static_cast<const task_call*>(x)->Task();
        if (t == nullptr) return true;
        return seen.insert(t).second && mayWait(t->Stmt(), seen);
      }
      case uhdmbegin:
      case uhdmnamed_begin: {
        const VectorOfany* st =
            x->UhdmType() == uhdmbegin
                ? static_cast<const begin*>(x)->Stmts()
                : static_cast<const named_begin*>(x)->Stmts();
        if (st)
          for (const any* y : *st)
            if (mayWait(y, seen)) return true;
        return false;
      }
      case uhdmif_stmt:
        return mayWait(static_cast<const if_stmt*>(x)->VpiStmt(), seen);
      case uhdmif_else:
        return mayWait(static_cast<const if_else*>(x)->VpiStmt(), seen) ||
               mayWait(static_cast<const if_else*>(x)->VpiElseStmt(), seen);
      case uhdmcase_stmt:
        if (const VectorOfcase_item* items =
                static_cast<const case_stmt*>(x)->Case_items())
          for (const case_item* ci : *items)
            if (mayWait(ci->Stmt(), seen)) return true;
        return false;
      case uhdmfor_stmt:
        return mayWait(static_cast<const for_stmt*>(x)->VpiStmt(), seen);
      case uhdmwhile_stmt:
        return mayWait(static_cast<const while_stmt*>(x)->VpiStmt(), seen);
      case uhdmforever_stmt:
        return mayWait(static_cast<const forever_stmt*>(x)->VpiStmt(), seen);
      case uhdmrepeat:
        return mayWait(static_cast<const repeat*>(x)->VpiStmt(), seen);
      case uhdmdo_while:
        return mayWait(static_cast<const do_while*>(x)->VpiStmt(), seen);
      default:
        // Assignments, assertions, reports, next / exit / return, null:
        // no statement below them.
        return false;
    }
  }

  // process begin S; wait; end process -- no sensitivity list, and no wait
  // but the last statement, which waits for nothing: S runs once at time
  // 0 and the process then suspends for ever (LRM 11.3).  That is an
  // initial block, which every reader knows, where an always that ends in
  // a wait is read as a process running again and again.  Null when the
  // process is anything else; `b` is left as it was.
  initial* runOnceProcess(VP::Process_statementContext* p, begin* b) {
    if (!p->KW_POSTPONED().empty()) return nullptr;
    VectorOfany* st = b->Stmts();
    if (st == nullptr || st->empty()) return nullptr;
    const wait_stmt* last = any_cast<const wait_stmt*>(st->back());
    if (last == nullptr ||
        (last->Sensitivities() && !last->Sensitivities()->empty()) ||
        last->VpiCondition() || last->Timeout())
      return nullptr;
    for (size_t k = 0; k + 1 < st->size(); k++)
      if (mayWait((*st)[k])) return nullptr;
    st->pop_back();
    initial* in = loc(s.MakeInitial(), p);
    b->VpiParent(in);
    in->Stmt(b);
    return in;
  }

  process_stmt* buildProcess(VP::Process_statementContext* p, VScope& sc) {
    always* a = makeAlways(vpiAlways, p);
    if (!p->KW_POSTPONED().empty()) a->VhpiIsPostponedP(true);
    VScope ps;
    ps.parent = &sc;
    ps.fullName = sc.fullName;
    begin* b = loc(s.MakeBegin(), p);
    b->VpiFullName(sc.fullName);
    for (VP::Process_declarative_itemContext* it :
         p->process_declarative_item())
      buildProcessDeclItem(it, ps, b);
    b->Stmts(buildStmtList(p->sequential_statement(), ps, b));
    VP::Process_sensitivity_listContext* sl = p->process_sensitivity_list();
    if (sl == nullptr) {
      if (initial* in = runOnceProcess(p, b)) return in;
      // Suspended by its wait statements.
      b->VpiParent(a);
      a->Stmt(b);
      return a;
    }
    if (sl->KW_ALL()) {
      a->VpiAlwaysType(vpiAlwaysComb);
      b->VpiParent(a);
      a->Stmt(b);
      return a;
    }
    event_control* ec = loc(s.MakeEvent_control(), sl);
    std::vector<VP::NameContext*> names = sl->sensitivity_list()->name();
    if (names.size() == 1) {
      expr* x = buildName(names[0], sc);
      if (x) x->VpiParent(ec);
      ec->VpiCondition(x);
    } else {
      operation* op = makeOp(vpiEventOrOp, sl);
      for (VP::NameContext* n : names) addOperand(op, buildName(n, sc));
      op->VpiParent(ec);
      ec->VpiCondition(op);
    }
    b->VpiParent(ec);
    ec->Stmt(b);
    ec->VpiParent(a);
    a->Stmt(ec);
    return a;
  }

  process_stmt* combProcess(any* stmt, Ctx* c) {
    if (stmt == nullptr) return nullptr;
    always* a = makeAlways(vpiAlwaysComb, c);
    stmt->VpiParent(a);
    a->Stmt(stmt);
    return a;
  }

  // 'Z' for a std_logic, (others => 'Z') for a vector of it.
  expr* highImpedance(const typespec* ts, Ctx* c) {
    expr* z = makeConst("BIN:z", 1, vpiBinaryConst, "'Z'", c);
    const VectorOfrange* rs = rangesOf(ts);
    if (rs == nullptr || rs->empty()) return z;
    operation* op = makeOp(vpiAssignmentPatternOp, c);
    tagged_pattern* tp = loc(s.MakeTagged_pattern(), c);
    z->VpiParent(tp);
    tp->Pattern(z);
    string_typespec* st = loc(s.MakeString_typespec(), c);
    st->VpiParent(tp);
    st->VpiName("default");
    tp->Typespec(refTs(st, tp));
    addOperand(op, tp);
    return op;
  }

  // disconnect s1, s2 : t after d;  (LRM 7.4) the delay after which the
  // drivers of a guarded signal are disconnected once its guard is false.
  // Like the delays of a waveform it only matters to simulation: nothing
  // is built for it.  False when a name is not a guarded signal declared
  // here, which is then reported.
  bool disconnectionOfGuardedSignals(VP::Disconnection_specificationContext* ds,
                                     VScope& sc) {
    VP::Signal_listContext* sl =
        ds->guarded_signal_specification()->signal_list();
    for (VP::NameContext* n : sl->name()) {
      if (n->name() != nullptr || n->name_literal() == nullptr ||
          n->name_literal()->identifier() == nullptr)
        return false;
      const Sym* sy = sc.find(idOf(n->name_literal()->identifier()));
      const nets* nt = (sy && sy->kind == Sym::Object)
                           ? any_cast<const nets*>(sy->obj)
                           : nullptr;
      if (nt == nullptr ||
          (nt->VhpiSigKindP() != vhpiBus && nt->VhpiSigKindP() != vhpiRegister))
        return false;
    }
    return true;
  }

  // Whether a word of `t` is `name`.
  static bool mentions(antlr4::tree::ParseTree* t, const std::string& name) {
    if (t->children.empty()) return lower(t->getText()) == name;
    return std::any_of(
        t->children.begin(), t->children.end(),
        [&](antlr4::tree::ParseTree* c) { return mentions(c, name); });
  }

  static bool within(const antlr4::tree::ParseTree* t,
                     const antlr4::tree::ParseTree* root) {
    for (; t != nullptr; t = t->parent)
      if (t == root) return true;
    return false;
  }

  // Whether every place the architecture may drive the signal `name` from
  // is a guarded concurrent assignment to the whole signal.  Anything else
  // that could be a source of it -- another target, an actual of an
  // association (a port of mode out, a signal parameter), an alias, an
  // external name -- is one the model would miss: a name is not looked up
  // here, so another object of that name only makes this stricter.
  static bool onlyGuardedDrivers(antlr4::tree::ParseTree* t,
                                 const std::string& name) {
    if (t->children.empty()) {
      if (lower(t->getText()) != name) return true;
      for (antlr4::tree::ParseTree* p = t->parent; p != nullptr;
           p = p->parent) {
        if (dynamic_cast<VP::Signal_declarationContext*>(p) ||
            dynamic_cast<VP::Disconnection_specificationContext*>(p))
          return true;
        if (dynamic_cast<VP::Association_listContext*>(p) ||
            dynamic_cast<VP::Alias_declarationContext*>(p) ||
            dynamic_cast<VP::External_nameContext*>(p))
          return false;
        if (dynamic_cast<VP::TargetContext*>(p)) {
          if (lower(p->getText()) != name) return false;
          for (; p != nullptr; p = p->parent) {
            if (auto cs = dynamic_cast<
                    VP::Concurrent_signal_assignment_statementContext*>(p)) {
              auto sel = cs->concurrent_selected_signal_assignment();
              auto ca = cs->concurrent_signal_assignment_any();
              return (sel && sel->KW_GUARDED()) || (ca && ca->KW_GUARDED());
            }
            // A subprogram assigns the signal of whatever process calls it.
            if (dynamic_cast<VP::Subprogram_bodyContext*>(p)) return false;
            // A process: one driver, of its own (processBusDrivers) -- unless
            // it declares something of that name, which would then be what
            // it assigns.
            if (auto ps = dynamic_cast<VP::Process_statementContext*>(p)) {
              const std::vector<VP::Process_declarative_itemContext*> ds =
                  ps->process_declarative_item();
              return std::none_of(ds.begin(), ds.end(),
                                  [&](antlr4::tree::ParseTree* d) {
                                    return mentions(d, name);
                                  });
            }
          }
          return false;
        }
      }
      return true;
    }
    return std::all_of(t->children.begin(), t->children.end(),
                       [&](antlr4::tree::ParseTree* c) {
                         return onlyGuardedDrivers(c, name);
                       });
  }

  // Whether the drivers of the whole target `name` within `t` are those of
  // a process: the target of one of its signal assignments.
  static bool assignsWhole(antlr4::tree::ParseTree* t,
                           const std::string& name) {
    if (dynamic_cast<VP::TargetContext*>(t)) return lower(t->getText()) == name;
    return std::any_of(
        t->children.begin(), t->children.end(),
        [&](antlr4::tree::ParseTree* c) { return assignsWhole(c, name); });
  }

  // The buses the process `p` assigns: each gets a net the process drives
  // in its place, a driver of the bus that is never disconnected.
  template <class C>
  void processBusDrivers(VP::Process_statementContext* p, VScope& sc, C* cont) {
    if (m_archBuses == nullptr || !within(p, m_archBuses->arch)) return;
    for (const any* obj : m_archBuses->order) {
      ResolvedBus& rb = m_archBuses->buses.at(obj);
      const Sym* ts = sc.find(rb.name);
      if (ts == nullptr || ts->obj != obj || !assignsWhole(p, rb.name) ||
          !busEligible(rb, sc))
        continue;
      BusDriver drv;
      drv.guarded = false;
      drv.name = rb.name + "__driver" + std::to_string(rb.drivers.size());
      drv.full = sc.fullName + "." + drv.name;
      drv.net.obj = makeNet(drv.name, rb.nts, p, sc);
      drv.net.ts = rb.sym.ts;
      addNet(cont, drv.net.obj);
      m_processDrivers[obj] = {drv.name, drv.net};
      rb.drivers.push_back(drv);
      rb.stmts.push_back(p);
    }
  }

  // The resolved bus the guarded assignment `cs` is a driver of, when the
  // signal's drivers can all be told (see ResolvedBus); null otherwise.
  ResolvedBus* resolvedBusDriver(const std::vector<VP::NameContext*>& chain,
                                 Ctx* cs, VScope& sc) {
    if (m_archBuses == nullptr || chain.size() != 1 ||
        !within(cs, m_archBuses->arch))
      return nullptr;
    const Sym* ts = sc.find(idOf(chain[0]->name_literal()->identifier()));
    auto it = ts ? m_archBuses->buses.find(ts->obj) : m_archBuses->buses.end();
    if (it == m_archBuses->buses.end()) return nullptr;
    return busEligible(it->second, sc) ? &it->second : nullptr;
  }

  // Whether every driver of the bus can be told (see ResolvedBus), and its
  // resolution function is one of the design's.
  bool busEligible(ResolvedBus& rb, VScope& sc) {
    if (rb.eligible < 0) {
      rb.eligible = 0;
      // The function, as a call with one argument binds it here.
      std::vector<Actual> actuals(1);
      const Sym* fn = pickSubprogram(sc.findAll(rb.fn), actuals, rb.fn, sc);
      rb.func = (fn && fn->kind == Sym::Subprogram && fn->isFunction)
                    ? any_cast<function*>(fn->obj)
                    : nullptr;
      if (rb.func && onlyGuardedDrivers(m_archBuses->arch, rb.name))
        rb.eligible = 1;
    }
    return rb.eligible == 1;
  }

  // The most drivers a resolved bus is written out for: every set of
  // connected drivers is one call of the resolution function.
  static constexpr size_t kMaxBusDrivers = 4;

  // The value of each resolved bus of the architecture: the resolution
  // function applied to the array of the connected drivers' values, in the
  // order of their assignments -- the empty array when none is connected,
  // which is what gives a bus its value then (LRM 4.6).
  //   if g1 and g0 then s <= f((d0, d1)); elsif g1 then s <= f((d1));
  //   elsif g0 then s <= f((d0)); else s <= f(()); end if;
  void finishResolvedBuses(ArchBuses& ab, VScope& sc) {
    for (const any* obj : ab.order) {
      ResolvedBus& rb = ab.buses.at(obj);
      const size_t n = rb.drivers.size();
      if (n == 0) continue;
      if (n > kMaxBusDrivers) {
        for (Ctx* st : rb.stmts)
          unsupported(st, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
        continue;
      }
      Ctx* c = rb.decl;
      auto ref = [&](const std::string& name, const std::string& full,
                     const Sym& sy) {
        ref_obj* r = refTo(name, &sy, c, sc);
        r->VpiFullName(full);
        return r;
      };
      auto resolved = [&](size_t mask) -> any* {
        operation* drivers = makeOp(vpiAssignmentPatternOp, c);
        for (size_t k = 0; k < n; k++)
          if (mask & (size_t{1} << k))
            addOperand(drivers, ref(rb.drivers[k].name, rb.drivers[k].full,
                                    rb.drivers[k].net));
        func_call* fc = loc(s.MakeFunc_call(), c);
        fc->VpiName(rb.fn);
        fc->Function(rb.func);
        drivers->VpiParent(fc);
        VectorOfany* args = s.MakeAnyVec();
        args->push_back(drivers);
        fc->Tf_call_args(args);
        return assign(ref(rb.name, rb.full, rb.sym), fc, false, c);
      };
      std::vector<expr*> conds;
      std::vector<any*> bodies;
      // The drivers a guard disconnects; the others are always connected.
      std::vector<size_t> guarded;
      size_t always = 0;
      for (size_t k = 0; k < n; k++) {
        if (rb.drivers[k].guarded) {
          guarded.push_back(k);
        } else {
          always |= size_t{1} << k;
        }
      }
      // From the largest set down: the first set whose guards all hold is
      // the set of the connected drivers.
      auto maskOf = [&](size_t sub) {
        size_t mask = always;
        for (size_t j = 0; j < guarded.size(); j++)
          if (sub & (size_t{1} << j)) mask |= size_t{1} << guarded[j];
        return mask;
      };
      for (size_t sub = (size_t{1} << guarded.size()) - 1; sub > 0; sub--) {
        const size_t mask = maskOf(sub);
        expr* cond = nullptr;
        for (size_t k = 0; k < n; k++) {
          if ((mask & (size_t{1} << k)) == 0 || !rb.drivers[k].guarded)
            continue;
          expr* g = ref("guard", rb.drivers[k].guardFull, rb.drivers[k].guard);
          if (cond == nullptr) {
            cond = g;
          } else {
            operation* both = makeOp(vpiLogAndOp, c);
            addOperand(both, cond);
            addOperand(both, g);
            cond = both;
          }
        }
        conds.push_back(cond);
        bodies.push_back(resolved(mask));
      }
      rb.addProc(combProcess(conds.empty()
                                 ? resolved(always)
                                 : ifChain(conds, bodies, resolved(always), c),
                             c));
    }
  }

  template <class C>
  void buildConcurrentSignalAssign(
      VP::Concurrent_signal_assignment_statementContext* cs, VScope& sc,
      C* cont) {
    VP::Concurrent_selected_signal_assignmentContext* gsel =
        cs->concurrent_selected_signal_assignment();
    VP::Concurrent_signal_assignment_anyContext* gany =
        cs->concurrent_signal_assignment_any();
    if ((gsel && gsel->KW_GUARDED()) || (gany && gany->KW_GUARDED())) {
      // t <= guarded w: the assignment happens while `guard` is true, and
      // the target keeps its value otherwise (LRM 11.7).  A target of kind
      // `bus` is disconnected instead: its driver takes no part in the
      // resolution.  For std_logic and the vectors of it that is driving
      // 'Z' -- resolved() leaves every other value as it is against 'Z',
      // and gives 'Z' when nothing drives.  Any other resolution function
      // has no counterpart here.
      VP::TargetContext* t = gsel ? gsel->target() : gany->target();
      const Sym* guard = sc.find("guard");
      bool bus = false;
      typespec* busLogic = nullptr;
      std::vector<VP::NameContext*> chain;
      if (t->name()) nameChain(t->name(), chain);
      if (!chain.empty() && chain[0]->name_literal() &&
          chain[0]->name_literal()->identifier()) {
        const Sym* ts = sc.find(idOf(chain[0]->name_literal()->identifier()));
        bus = ts && m_busSignals.count(ts->obj);
        if (bus && chain.size() == 1 && any_cast<logic_typespec*>(ts->ts)) {
          const std::string tn = lower(ts->ts->VpiName());
          if (tn == "std_logic" || tn == "std_logic_vector" || tn == "signed" ||
              tn == "unsigned")
            busLogic = ts->ts;
        }
      }
      const bool guarded = guard != nullptr && guard->kind == Sym::Object;
      // A bus of a resolved subtype of the design's own: this assignment
      // drives a net of its own, and the signal is the resolution of the
      // connected ones (finishResolvedBuses).
      ResolvedBus* rb = (guarded && bus && busLogic == nullptr)
                            ? resolvedBusDriver(chain, cs, sc)
                            : nullptr;
      if (!guarded || (bus && busLogic == nullptr && rb == nullptr)) {
        unsupported(cs, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
        return;
      }
      BusDriver drv;
      if (rb) {
        drv.guard = *guard;
        // The guard's own name: that of a guarded block, or a signal `guard`
        // declared further out (LRM 11.6).
        const nets* gn = any_cast<const nets*>(guard->obj);
        drv.guardFull = (gn && !gn->VpiFullName().empty())
                            ? std::string(gn->VpiFullName())
                            : sc.fullName + ".guard";
        drv.name = rb->name + "__driver" + std::to_string(rb->drivers.size());
        drv.full = sc.fullName + "." + drv.name;
        drv.net.obj = makeNet(drv.name, rb->nts, cs, sc);
        drv.net.ts = rb->sym.ts;
        addNet(cont, drv.net.obj);
        m_driverOf = t;
        m_driverRef = [&]() -> expr* {
          return refTo(drv.name, &drv.net, t, sc);
        };
      }
      any* body = nullptr;
      if (gsel) {
        VP::Selected_waveformsContext* sw = gsel->selected_waveforms();
        std::vector<std::pair<VP::ChoicesContext*, any*>> items;
        for (size_t k = 0; k < sw->waveform().size(); k++)
          items.emplace_back(
              sw->choices(k),
              waveformAssign(t, sw->waveform(k), gsel->delay_mechanism(),
                             sw->waveform(k), sc));
        body = buildCase(buildExpr(gsel->expression(), sc), items,
                         gsel->QUESTIONMARK() != nullptr, gsel, sc);
      } else if (VP::WaveformContext* w = gany->waveform()) {
        body = waveformAssign(t, w, gany->delay_mechanism(), w, sc);
      } else {
        VP::Conditional_waveformsContext* cw = gany->conditional_waveforms();
        const size_t nc = cw->condition().size();
        std::vector<expr*> conds;
        std::vector<any*> bodies;
        for (size_t k = 0; k < nc; k++) {
          conds.push_back(buildExpr(cw->condition(k)->expression(), sc));
          bodies.push_back(waveformAssign(t, cw->waveform(k),
                                          gany->delay_mechanism(),
                                          cw->waveform(k), sc));
        }
        any* els = nullptr;
        if (cw->waveform().size() > nc)
          els =
              waveformAssign(t, cw->waveform().back(), gany->delay_mechanism(),
                             cw->waveform().back(), sc);
        body = ifChain(conds, bodies, els, gany);
      }
      m_driverOf = nullptr;
      m_driverRef = nullptr;
      if (rb) {
        rb->drivers.push_back(drv);
        rb->stmts.push_back(cs);
      }
      any* off = busLogic ? assign(buildTarget(t, sc),
                                   highImpedance(busLogic, cs), false, cs)
                          : nullptr;
      addProcess(cont, combProcess(ifChain({refTo("guard", guard, cs, sc)},
                                           {body}, off, cs),
                                   cs));
      return;
    }
    if (VP::Concurrent_selected_signal_assignmentContext* sel =
            cs->concurrent_selected_signal_assignment()) {
      VP::Selected_waveformsContext* sw = sel->selected_waveforms();
      std::vector<std::pair<VP::ChoicesContext*, any*>> items;
      for (size_t k = 0; k < sw->waveform().size(); k++)
        items.emplace_back(
            sw->choices(k),
            waveformAssign(sel->target(), sw->waveform(k),
                           sel->delay_mechanism(), sw->waveform(k), sc));
      addProcess(cont,
                 combProcess(buildCase(buildExpr(sel->expression(), sc), items,
                                       sel->QUESTIONMARK() != nullptr, sel, sc),
                             sel));
      return;
    }
    VP::Concurrent_signal_assignment_anyContext* ca =
        cs->concurrent_signal_assignment_any();
    if (ca == nullptr) {
      unsupported(cs, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
      return;
    }
    if (VP::WaveformContext* w = ca->waveform()) {
      expr* rhs = waveformValue(w, sc);
      if (rhs == nullptr) return;
      cont_assign* a = loc(s.MakeCont_assign(), ca);
      expr* lhs = buildTarget(ca->target(), sc);
      lhs->VpiParent(a);
      rhs->VpiParent(a);
      a->Lhs(lhs);
      a->Rhs(rhs);
      setDelay(a, waveformDelay(w, sc));
      addContAssign(cont, a);
      return;
    }
    VP::Conditional_waveformsContext* cw = ca->conditional_waveforms();
    const size_t nc = cw->condition().size();
    bool hasElse = cw->waveform().size() > nc;
    std::vector<expr*> values;
    for (VP::WaveformContext* w : cw->waveform()) {
      VP::Waveform_elementContext* el =
          (w->KW_UNAFFECTED() || w->waveform_element().empty())
              ? nullptr
              : w->waveform_element(0);
      if (el == nullptr || el->KW_NULL() || el->expression().empty()) {
        hasElse = false;  // unaffected: the target keeps its value
        break;
      }
    }
    if (hasElse) {
      // a <= x when c0 else y when c1 else z: a conditional operator chain.
      for (VP::WaveformContext* w : cw->waveform())
        values.push_back(waveformValue(w, sc));
      expr* result = values.back();
      for (int k = (int)nc - 1; k >= 0; k--) {
        operation* op = makeOp(vpiConditionOp, cw);
        addOperand(op, buildExpr(cw->condition(k)->expression(), sc));
        addOperand(op, values[k]);
        addOperand(op, result);
        result = op;
      }
      cont_assign* a = loc(s.MakeCont_assign(), ca);
      expr* lhs = buildTarget(ca->target(), sc);
      lhs->VpiParent(a);
      result->VpiParent(a);
      a->Lhs(lhs);
      a->Rhs(result);
      setDelay(a, waveformDelay(cw->waveform(0), sc));
      addContAssign(cont, a);
      return;
    }
    // No final else, or an unaffected arm: a process that may hold a value.
    std::vector<expr*> conds;
    std::vector<any*> bodies;
    for (size_t k = 0; k < nc; k++) {
      conds.push_back(buildExpr(cw->condition(k)->expression(), sc));
      bodies.push_back(waveformAssign(ca->target(), cw->waveform(k),
                                      ca->delay_mechanism(), cw->waveform(k),
                                      sc));
    }
    any* els = nullptr;
    if (cw->waveform().size() > nc)
      els = waveformAssign(ca->target(), cw->waveform().back(),
                           ca->delay_mechanism(), cw->waveform().back(), sc);
    addProcess(cont, combProcess(ifChain(conds, bodies, els, ca), ca));
  }

  // --------------------------------------------------------- declarations
  // `signal s : t := v` / a port's `:= v`: the value the object has before
  // anything drives it (LRM 6.4.2.3, 14.7.3.4), on the net's (or a
  // variable-modelled object's) vpiExpr.  Not a driver.
  void setInitialValue(any* n, VP::Conditional_expressionContext* init,
                       VScope& sc, const typespec* ts) {
    if (init == nullptr || n == nullptr) return;
    const std::string fam = tsFamily(ts);
    if (nets* nt = any_cast<nets*>(n)) {
      if (nt->Expr() != nullptr) return;
      expr* x = buildConditionalExpr(init, sc);
      if (x == nullptr) return;
      x = asContextType(x, fam);
      x->VpiParent(nt);
      nt->Expr(x);
    } else if (variables* v = any_cast<variables*>(n)) {
      if (v->Expr() != nullptr) return;
      expr* x = buildConditionalExpr(init, sc);
      if (x == nullptr) return;
      x = asContextType(x, fam);
      x->VpiParent(v);
      v->Expr(x);
    }
  }

  // signal a, b : t;  -- in an entity, an architecture, a block or a package
  // (LRM 6.4.2.3; a package's signals are visible wherever it is used).
  template <class C>
  void buildSignalDecl(VP::Signal_declarationContext* sd, VScope& sc, C* cont) {
    typespec* ts = constrainedByInit(buildSubtype(sd->subtype_indication(), sc),
                                     sd->conditional_expression(), sd, sc);
    typespec* nts = intRangeAsVector(ts, sd->subtype_indication());
    for (VP::IdentifierContext* id : sd->identifier_list()->identifier()) {
      const std::string name = idOf(id);
      any* n = makeNet(name, nts, id, sc);
      if (VP::Signal_kindContext* sk = sd->signal_kind()) {
        if (nets* nt = any_cast<nets*>(n))
          nt->VhpiSigKindP(sk->KW_BUS() ? vhpiBus : vhpiRegister);
        if (sk->KW_BUS()) m_busSignals.insert(n);
      }
      setInitialValue(n, sd->conditional_expression(), sc, ts);
      addNet(cont, n);
      Sym sy;
      sy.obj = n;
      sy.ts = ts;
      sc.add(name, sy);
      ArchBuses* ab = nullptr;
      if (m_archBuses && within(sd, m_archBuses->arch)) {
        ab = m_archBuses;
      } else if (m_entityBuses && within(sd, m_entityBuses->arch)) {
        ab = m_entityBuses;
      }
      if (sd->signal_kind() && sd->signal_kind()->KW_BUS() && ab) {
        const std::string fn = resolutionOf(sd->subtype_indication(), sc);
        if (!fn.empty()) {
          ResolvedBus& rb = ab->add(n);
          rb.name = name;
          rb.full = sc.fullName + "." + name;
          rb.fn = fn;
          rb.sym = sy;
          rb.nts = nts;
          rb.decl = id;
          rb.addProc = [this, cont](process_stmt* p) {
            // (A package's signals are none of an architecture.)
            if constexpr (!std::is_same_v<C, package>) addProcess(cont, p);
          };
        }
      }
    }
  }

  template <class C>
  void buildEntityDeclItem(VP::Entity_declarative_itemContext* it, VScope& sc,
                           C* cont) {
    if (VP::Signal_declarationContext* sd = it->signal_declaration()) {
      buildSignalDecl(sd, sc, cont);
    } else if (it->process_declarative_item()) {
      buildProcessDeclItem(it->process_declarative_item(), sc, cont);
    } else if (it->mode_view_declaration()) {
      buildModeView(it->mode_view_declaration(), sc, cont);
    } else if (it->disconnection_specification() &&
               disconnectionOfGuardedSignals(it->disconnection_specification(),
                                             sc)) {
      // Timing only.
    } else if (it->psl_declaration()) {
      buildPslDecl(it->psl_declaration(), sc, cont);
    } else {
      unsupported(it, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
    }
  }

  void registerComponent(VP::Component_declarationContext* cd, VScope& sc) {
    Sym sy;
    sy.kind = Sym::Component;
    sy.comp = cd;
    sc.add(idOf(cd->identifier(0)), sy);
  }

  template <class C>
  void buildBlockDeclItem(VP::Block_declarative_itemContext* it, VScope& sc,
                          C* cont) {
    if (it->entity_declarative_item())
      buildEntityDeclItem(it->entity_declarative_item(), sc, cont);
    else if (it->component_declaration())
      registerComponent(it->component_declaration(), sc);
    else if (VP::Configuration_specificationContext* cf =
                 it->configuration_specification()) {
      // for labels : comp <binding>;  applied where the instance is built.
      VP::Component_specificationContext* spec = nullptr;
      VScope::Binding b;
      if (auto sc1 = cf->simple_configuration_specification()) {
        spec = sc1->component_specification();
        b.bi = sc1->binding_indication();
      } else if (auto sc2 = cf->compound_configuration_specification()) {
        spec = sc2->component_specification();
        b.bi = sc2->binding_indication();
      }
      if (spec == nullptr) return;
      b.comp = typeMarkName(spec->name());
      // Of the component an alias of it denotes.
      if (const std::vector<Sym>* syms = sc.findAll(b.comp))
        for (const Sym& sy : *syms)
          if (sy.kind == Sym::Component) b.comp = idOf(sy.comp->identifier(0));
      for (VP::LabelContext* l : spec->instantiation_list()->label())
        b.labels.push_back(lower(l->getText()));
      sc.bindings.push_back(b);
    }
  }

  // True when no token of the expression is one of `ids`.
  static bool namesNoneOf(antlr4::tree::ParseTree* t,
                          const std::vector<std::string>& ids) {
    if (t->children.empty())
      return std::find(ids.begin(), ids.end(), lower(t->getText())) ==
             ids.end();
    return std::all_of(
        t->children.begin(), t->children.end(),
        [&](antlr4::tree::ParseTree* c) { return namesNoneOf(c, ids); });
  }

  // The configuration specification that binds instance `label` of
  // component `comp`: one naming the label, else an `all` / `others` one,
  // in the nearest declarative region that has one.
  // `onlyConfig`: a configuration declaration's only.
  static const VScope::Binding* findBinding(const VScope& sc,
                                            const std::string& label,
                                            const std::string& comp,
                                            bool onlyConfig = false) {
    for (const VScope* p = &sc; p != nullptr; p = p->parent) {
      // The region's own specifications, then a configuration's.
      for (const bool fromConfig : {false, true}) {
        if (onlyConfig && !fromConfig) continue;
        const VScope::Binding* any = nullptr;
        for (const VScope::Binding& b : p->bindings) {
          if (b.comp != comp || b.fromConfig != fromConfig) continue;
          if (b.labels.empty()) {
            if (any == nullptr) any = &b;
          } else if (std::find(b.labels.begin(), b.labels.end(), label) !=
                     b.labels.end()) {
            return &b;
          }
        }
        if (any) return any;
      }
    }
    return nullptr;
  }

  // The block configuration a component configuration gives instance
  // `label` of component `comp`: of one naming the label, else of an `all`
  // / `others` one, in the nearest region a configuration gives some.
  static const VConfig* nestedConfig(const VScope& sc, const std::string& label,
                                     const std::string& comp) {
    for (const VScope* p = &sc; p != nullptr; p = p->parent) {
      const VConfig* any = nullptr;
      for (const VScope::Binding& b : p->bindings) {
        if (b.comp != comp || b.config == nullptr) continue;
        if (b.labels.empty()) {
          if (any == nullptr) any = b.config;
        } else if (std::find(b.labels.begin(), b.labels.end(), label) !=
                   b.labels.end()) {
          return b.config;
        }
      }
      if (any) return any;
    }
    return nullptr;
  }

  // --------------------------------------------------------------- generate
  template <class C>
  void buildRegion(const std::vector<VP::Block_declarative_itemContext*>& decls,
                   const std::vector<VP::Concurrent_statementContext*>& stmts,
                   VScope& sc, C* cont) {
    std::vector<std::pair<std::string, std::shared_ptr<ElabVar>>> shared;
    for (VP::Block_declarative_itemContext* d : decls) {
      if (!shared.empty()) elabDeclaration(d, sc, shared);
      buildBlockDeclItem(d, sc, cont);
      m_elabFolded.clear();
      trackSharedVariables(d, sc, shared);
    }
    for (auto& [name, ev] : shared) ev->live = false;
    for (VP::Concurrent_statementContext* st : stmts)
      buildConcurrent(st, sc, cont);
  }

  // ------------------------------------------- elaboration in order
  // A declarative part is elaborated in the order of its declarations
  // (LRM 14.4.2.1), and a constant initialized by an impure function
  // takes the value that function returns at that point: with
  //   shared variable counter : natural := 0;
  //   impure function get_id return natural is begin
  //     counter := counter + 1; return counter; end function;
  //   constant id : natural := get_id;
  // id is 1, in every instance of the unit, each of which has its own
  // counter (NvcRegress elab36).  The shared variables of the part being
  // built have a value (Sym::elab) while a constant declaration's one
  // impure call is interpreted, and only then.  A declaration that may
  // change one -- by a name that may call an impure function, use a local
  // package or a protected object -- and is not such a declaration leaves
  // their values unknown from there on.  A shared variable of a package is
  // not followed: its value depends on what was elaborated before, across
  // the design.

  static VP::Process_or_package_declarative_itemContext* processOrPackageItem(
      VP::Block_declarative_itemContext* d) {
    VP::Entity_declarative_itemContext* e = d->entity_declarative_item();
    VP::Process_declarative_itemContext* p =
        e ? e->process_declarative_item() : nullptr;
    return p ? p->process_or_package_declarative_item() : nullptr;
  }

  // Whether a name of `t` may run code that changes one of the shared
  // variables `vars` of the part `sc`: an impure function (or one whose
  // purity is not known), a generic subprogram, a package declared in a
  // region, an object or a type that is protected, or one of `vars`.
  bool mayChangeShared(antlr4::tree::ParseTree* t, VScope& sc,
                       const std::set<std::string>& vars) {
    if (t == nullptr) return false;
    if (!t->children.empty()) {
      for (antlr4::tree::ParseTree* c : t->children)
        if (mayChangeShared(c, sc, vars)) return true;
      return false;
    }
    const std::string tok = lower(t->getText());
    if (vars.count(tok) != 0) return true;
    for (const std::vector<Sym>* set : sc.findVisible(tok))
      for (const Sym& s : *set) {
        if (s.kind == Sym::Subprogram && s.isFunction) {
          const function* f = any_cast<const function*>(s.obj);
          if (f == nullptr || !f->VhpiIsPureP()) return true;
        } else if (s.kind == Sym::GenericSub) {
          return true;
        } else if (s.kind == Sym::Package) {
          if (s.pkg && s.pkg->declScope) return true;
        } else if (s.kind == Sym::Object || s.kind == Sym::Type) {
          if (protectedOfObject(s.ts)) return true;
        }
      }
    return false;
  }

  // Before declaration `d` of the part `sc` is built: what it does to the
  // shared variables of the part, `shared`.
  void elabDeclaration(
      VP::Block_declarative_itemContext* d, VScope& sc,
      std::vector<std::pair<std::string, std::shared_ptr<ElabVar>>>& shared) {
    std::set<std::string> vars;
    for (const auto& [name, ev] : shared)
      if (ev->live) vars.insert(name);
    if (vars.empty()) return;
    // What elaborating these runs no code: a subprogram is called later.
    VP::Process_or_package_declarative_itemContext* q = processOrPackageItem(d);
    VP::Entity_declarative_itemContext* e = d->entity_declarative_item();
    if (d->component_declaration() || d->configuration_specification() ||
        (e && (e->psl_declaration() ||
               (e->process_declarative_item() &&
                e->process_declarative_item()->subprogram_body()))) ||
        (q && (q->subprogram_declaration() || q->use_clause() ||
               q->attribute_declaration() || q->group_template_declaration() ||
               q->group_declaration())))
      return;
    if (q && q->type_declaration() &&
        q->type_declaration()->full_type_declaration() &&
        q->type_declaration()
            ->full_type_declaration()
            ->type_definition()
            ->protected_type_definition())
      return;
    if (!mayChangeShared(d, sc, vars)) return;
    auto unknown = [&]() {
      for (auto& [name, ev] : shared) ev->live = false;
    };
    // constant c : t := f;  constant c : t := f(args);  with f an impure
    // function and nothing else that may change them.
    VP::Constant_declarationContext* cd =
        q ? q->constant_declaration() : nullptr;
    VP::Conditional_expressionContext* init =
        cd ? cd->conditional_expression() : nullptr;
    if (init == nullptr || init->expression().size() != 1 ||
        cd->identifier_list()->identifier().size() != 1 ||
        mayChangeShared(cd->subtype_indication(), sc, vars)) {
      unknown();
      return;
    }
    VP::NameContext* n = bareName(init->expression(0));
    std::vector<VP::NameContext*> chain;
    if (n) nameChain(n, chain);
    if (chain.empty() || chain.size() > 2 ||
        chain[0]->name_literal() == nullptr ||
        chain[0]->name_literal()->identifier() == nullptr ||
        (chain.size() == 2 && chain[1]->association_list() == nullptr)) {
      unknown();
      return;
    }
    std::vector<VP::Association_elementContext*> args;
    if (chain.size() == 2)
      args = chain[1]->association_list()->association_element();
    for (VP::Association_elementContext* a : args)
      if (mayChangeShared(a, sc, vars)) {
        unknown();
        return;
      }
    const std::string id = idOf(chain[0]->name_literal()->identifier());
    Val out, proto;
    m_elabCall = true;
    bool ok = valCall(id, sc.findAll(id), true, args, nullptr, sc, out);
    m_elabCall = false;
    m_elabInImpure = false;
    ok = ok && protoOf(cd->subtype_indication(), sc, proto) &&
         valAssign(proto, out) && valComplete(proto) &&
         proto.kind == Val::Int && proto.et == nullptr && !proto.boolean;
    if (!ok) {
      unknown();
      return;
    }
    m_elabFolded[init->expression(0)] = proto.i;
  }

  // After declaration `d` of the part `sc` is built: the shared variables
  // it declares, with the value their initializer gives them.
  void trackSharedVariables(
      VP::Block_declarative_itemContext* d, VScope& sc,
      std::vector<std::pair<std::string, std::shared_ptr<ElabVar>>>& shared) {
    VP::Process_or_package_declarative_itemContext* q = processOrPackageItem(d);
    VP::Variable_declarationContext* vd =
        q ? q->variable_declaration() : nullptr;
    if (vd == nullptr || vd->KW_SHARED() == nullptr) return;
    VP::Conditional_expressionContext* init = vd->conditional_expression();
    Val proto, v;
    if (!protoOf(vd->subtype_indication(), sc, proto) ||
        (init && (init->expression().size() != 1 ||
                  !valExpr(init->expression(0), sc, &proto, v) ||
                  !valAssign(proto, v))) ||
        !valComplete(proto))
      return;
    for (VP::IdentifierContext* idc : vd->identifier_list()->identifier()) {
      const std::string name = idOf(idc);
      std::vector<Sym>* own = sc.own(name);
      Sym* var = nullptr;
      if (own)
        for (Sym& s : *own)
          if (s.kind == Sym::Object && any_cast<variables*>(s.obj)) var = &s;
      if (var == nullptr) continue;
      auto ev = std::make_shared<ElabVar>();
      ev->v = proto;
      var->elab = ev;
      shared.emplace_back(name, ev);
    }
  }

  // One gen_scope_array holding one gen_scope named `name`.
  template <class C>
  gen_scope* openGenScope(const std::string& name, Ctx* c, VScope& sc,
                          VScope& gsc, C* cont) {
    gen_scope_array* ga = loc(s.MakeGen_scope_array(), c);
    ga->VpiName(name);
    ga->VpiFullName(sc.fullName + "." + name);
    gen_scope* gs = loc(s.MakeGen_scope(), c);
    gs->VpiName(name);
    gs->VpiFullName(sc.fullName + "." + name);
    gs->VpiParent(ga);
    VectorOfgen_scope* v = s.MakeGen_scopeVec();
    v->push_back(gs);
    ga->Gen_scopes(v);
    addGenScopeArray(cont, ga);
    gsc.parent = &sc;
    gsc.fullName = sc.fullName + "." + name;
    return gs;
  }

  bool choiceMatches(VP::ChoicesContext* chs, int64_t v, VScope& sc,
                     bool& folded) {
    for (VP::ChoiceContext* ch : chs->choice()) {
      if (ch->KW_OTHERS()) return true;
      if (ch->simple_expression() || ch->expression()) {
        int64_t c;
        if (ch->simple_expression()
                ? !evalSimple(ch->simple_expression(), sc, c)
                : !evalExpr(ch->expression(), sc, c)) {
          folded = false;
          return false;
        }
        if (c == v) return true;
      } else if (VP::NameContext* n = choiceName(ch, sc)) {
        int64_t c;
        if (!evalName(n, sc, c)) {
          folded = false;
          return false;
        }
        if (c == v) return true;
      } else if (ch->discrete_range()) {
        std::vector<range*> rs;
        int64_t l, r;
        if (!buildDiscreteRange(ch->discrete_range(), sc, rs) || rs.empty() ||
            !constValue(rs[0]->Left_expr(), l) ||
            !constValue(rs[0]->Right_expr(), r)) {
          folded = false;
          return false;
        }
        if (v >= std::min(l, r) && v <= std::max(l, r)) return true;
      }
    }
    return false;
  }

  // The same for a string selector: each choice is a static string.
  bool choiceMatches(VP::ChoicesContext* chs, const std::string& v, VScope& sc,
                     bool& folded) {
    for (VP::ChoiceContext* ch : chs->choice()) {
      if (ch->KW_OTHERS()) return true;
      VP::NameContext* n = choiceName(ch, sc);
      if (n == nullptr && ch->simple_expression() &&
          ch->simple_expression()->primary().size() == 1 &&
          ch->simple_expression()->primary(0)->numeric_literal())
        n = ch->simple_expression()->primary(0)->numeric_literal()->name();
      std::string c;
      if (!evalString(n, sc, c)) {
        folded = false;
        return false;
      }
      if (c == v) return true;
    }
    return false;
  }

  // A generate the definition cannot decide: its condition, choice or range
  // reads a generic with no default (`generic (AW : natural)` ...
  // `if AW > 0 generate`).  The definition is built with the defaults only;
  // every instance is elaborated with its actuals, decides it there, and
  // reports it there if it still cannot be.  So it is not an error here.
  void undecidable(Ctx* ctx) {
    if (m_elab && m_quietUndecidable == 0)
      unsupported(ctx, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
  }

  template <class C>
  void buildGenerate(VP::Generate_statementContext* g, const std::string& label,
                     VScope& sc, C* cont) {
    if (VP::For_generate_statementContext* fg = g->for_generate_statement()) {
      VP::Parameter_specificationContext* ps = fg->parameter_specification();
      std::vector<range*> rs;
      int64_t l, r;
      // `for i in p'range generate` over an unconstrained port: the range
      // is the actual's, known where the unit is instantiated.
      if (rangeOfUnconstrained(ps->discrete_range(), sc)) {
        undecidable(fg);
        return;
      }
      // `for c in 'a' to 'e' generate`: over the positions of the
      // characters, the parameter being of type character.
      const bool overCharacters =
          characterRange(ps->discrete_range(), sc, l, r);
      if (!overCharacters &&
          (!buildDiscreteRange(ps->discrete_range(), sc, rs) || rs.empty() ||
           !constValue(rs[0]->Left_expr(), l) ||
           !constValue(rs[0]->Right_expr(), r))) {
        undecidable(fg);
        return;
      }
      // `for i in natural'range generate`: not a structure to unroll.
      if (std::abs(l - r) >= (int64_t{1} << 20)) {
        unsupported(fg, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
        return;
      }
      bool ascending = l <= r;
      if (VP::RangeContext* rg = ps->discrete_range()->range())
        if (rg->explicit_range())
          ascending = rg->explicit_range()->direction()->KW_DOWNTO() == nullptr;
      const std::string var = idOf(ps->identifier());
      VP::Generate_statement_bodyContext* body = fg->generate_statement_body();
      for (int64_t i = l; ascending ? i <= r : i >= r; ascending ? i++ : i--) {
        VScope gsc;
        gen_scope* gs = openGenScope(label + "[" + std::to_string(i) + "]", fg,
                                     sc, gsc, cont);
        GenericActual ga;
        ga.hasValue = true;
        ga.value = i;
        makeParameter(var,
                      builtinType(overCharacters ? "character" : "integer"),
                      nullptr, &ga, true, ps->identifier(), gsc, gs);
        buildRegion(body->block_declarative_item(),
                    body->concurrent_statement(), gsc, gs);
      }
      return;
    }
    if (VP::If_generate_statementContext* ig = g->if_generate_statement()) {
      std::vector<VP::Generate_statement_bodyContext*> bodies =
          ig->generate_statement_body();
      VP::Generate_statement_bodyContext* chosen = nullptr;
      for (size_t k = 0; k < ig->condition().size(); k++) {
        int64_t v;
        if (!evalCondition(ig->condition(k)->expression(), sc, v)) {
          undecidable(ig->condition(k));
          return;
        }
        if (v) {
          chosen = bodies[k];
          break;
        }
      }
      if (chosen == nullptr && bodies.size() > ig->condition().size())
        chosen = bodies.back();
      if (chosen == nullptr) return;
      VScope gsc;
      gen_scope* gs = openGenScope(label, ig, sc, gsc, cont);
      buildRegion(chosen->block_declarative_item(),
                  chosen->concurrent_statement(), gsc, gs);
      return;
    }
    if (VP::Case_generate_statementContext* cg = g->case_generate_statement()) {
      int64_t v = 0;
      std::string str;
      const bool isInt = evalStatic(cg->expression(), sc, v);
      if (!isInt && !evalStaticString(cg->expression(), sc, str)) {
        undecidable(cg);
        return;
      }
      for (VP::Case_generate_alternativeContext* alt :
           cg->case_generate_alternative()) {
        bool folded = true;
        const bool hit = isInt ? choiceMatches(alt->choices(), v, sc, folded)
                               : choiceMatches(alt->choices(), str, sc, folded);
        if (!folded) {
          undecidable(alt);
          return;
        }
        if (!hit) continue;
        VP::Generate_statement_bodyContext* body =
            alt->generate_statement_body();
        VScope gsc;
        gen_scope* gs = openGenScope(label, cg, sc, gsc, cont);
        buildRegion(body->block_declarative_item(),
                    body->concurrent_statement(), gsc, gs);
        return;
      }
    }
  }

  // -------------------------------------------------------------- instances
  struct Formals {
    std::vector<std::string> generics;
    std::vector<std::string> ports;
  };

  static void interfaceNames(VP::Interface_listContext* il,
                             std::vector<std::string>& out) {
    if (il == nullptr) return;
    for (VP::Interface_elementContext* ie : il->interface_element()) {
      for (VP::IdentifierContext* id : interfaceIds(ie))
        out.push_back(idOf(id));
      VP::Interface_declarationContext* d = ie->interface_declaration();
      if (VP::Interface_subprogram_declarationContext* sd =
              d->interface_subprogram_declaration())
        out.push_back(idOf(interfaceDesignator(sd)));
      else if (VP::Interface_package_declarationContext* pd =
                   d->interface_package_declaration())
        out.push_back(idOf(pd->identifier()));
    }
  }

  static Formals formalsOf(VP::Generic_clauseContext* g,
                           VP::Port_clauseContext* p) {
    Formals f;
    if (g) interfaceNames(g->generic_list()->interface_list(), f.generics);
    if (p) interfaceNames(p->port_list()->interface_list(), f.ports);
    return f;
  }

  // The name of the conversion function of a converted formal: `f`, or
  // `v.f` for a method of the protected type of the object v (resolved by
  // convert()); empty for any other name.
  static std::string conversionName(VP::NameContext* n) {
    if (n == nullptr) return "";
    if (n->name_literal()) return idOf(n);
    if (n->suffix() && n->suffix()->name_literal() && n->name() &&
        n->name()->name_literal() && n->name()->name_literal()->identifier())
      return StrCat(idOf(n->name()), ".", idOf(n->suffix()));
    return "";
  }

  // Formal name -> association element, named or positional.  With
  // `unknownFormals` (a unit whose interface is not known here), a
  // positional element keeps an empty formal instead of being reported.
  // `partial`: the elements that associate one index or slice of a formal
  // (`bus(0) => a`), by formal, for the caller to assemble; without it they
  // are reported.
  // `conv`: the elements whose formal is converted (`f(port) => sig`), as
  // formal -> (conversion, element); without it they are reported.
  using Partials =
      std::map<std::string, std::vector<VP::Association_elementContext*>>;
  using Conversions =
      std::map<std::string,
               std::pair<std::string, VP::Association_elementContext*>>;
  std::vector<std::pair<std::string, VP::Association_elementContext*>>
  associate(VP::Association_listContext* al,
            const std::vector<std::string>& formals,
            bool unknownFormals = false, Partials* partial = nullptr,
            Conversions* conv = nullptr) {
    std::vector<std::pair<std::string, VP::Association_elementContext*>> out;
    if (al == nullptr) return out;
    size_t pos = 0;
    for (VP::Association_elementContext* ae : al->association_element()) {
      if (ae->formal_part()) {
        VP::Formal_partContext* fp = ae->formal_part();
        if (fp->name().size() != 1 || fp->LPAREN()) {
          unsupported(ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
          continue;
        }
        VP::NameContext* n = fp->name(0);
        if (n->name() != nullptr) {
          // A converted formal: f(x) => a, with x the formal and f not one;
          // or v.f(x) => a, f a method of the protected type of v.
          const std::string fn = conversionName(n->name());
          if (conv && !fn.empty() && n->association_list() &&
              std::find(formals.begin(), formals.end(), fn) == formals.end()) {
            const std::vector<VP::Association_elementContext*> args =
                n->association_list()->association_element();
            VP::Actual_designatorContext* ad =
                (args.size() == 1 && args[0]->actual_part() &&
                 args[0]->formal_part() == nullptr &&
                 args[0]->actual_part()->name() == nullptr)
                    ? args[0]->actual_part()->actual_designator()
                    : nullptr;
            VP::NameContext* arg =
                (ad && ad->expression()) ? bareName(ad->expression()) : nullptr;
            if (arg && arg->name_literal() &&
                std::find(formals.begin(), formals.end(), idOf(arg)) !=
                    formals.end()) {
              (*conv)[idOf(arg)] = {fn, ae};
              continue;
            }
          }
          // A partial association: x(0) => a, and deeper in a formal
          // that is one, x.f(0) => a.
          std::vector<VP::NameContext*> chain;
          nameChain(n, chain);
          bool selects = partial && chain[0]->name_literal() &&
                         chain[0]->name_literal()->identifier();
          for (size_t k = 1; selects && k < chain.size(); k++)
            selects =
                chain[k]->name_slice_part() || chain[k]->association_list() ||
                (chain[k]->suffix() && chain[k]->suffix()->name_literal());
          if (selects && chain.size() > 2)
            selects = std::find(formals.begin(), formals.end(),
                                idOf(chain[0])) != formals.end();
          if (selects)
            (*partial)[idOf(chain[0])].push_back(ae);
          else if (!(unknownFormals && m_unitMissing))
            unsupported(ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
          continue;
        }
        out.emplace_back(idOf(n), ae);
      } else if (pos < formals.size()) {
        out.emplace_back(formals[pos++], ae);
      } else if (unknownFormals) {
        out.emplace_back(std::string(), ae);
      } else {
        unsupported(ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
      }
    }
    return out;
  }

  // The actual of a vector port associated piece by piece (LRM 6.5.7.1,
  // individual association): `bus(3) => a, bus(2 downto 0) => b` connects
  // the port to the concatenation of the actuals, from the port's left bound
  // to its right one -- {a, b}, as valid for an output as for an input.
  // The elements of a port that is an array of something else are the
  // items of an assignment pattern, in the same order.  A port of an
  // unconstrained type takes its bounds from the pieces: the lowest and the
  // highest index associated, ascending as the index subtype is.
  // Null, and reported, when a piece is not static, when the pieces do not
  // cover the port exactly, or when the port is no array of one dimension.
  expr* partialHighConn(const typespec* ts,
                        const std::vector<VP::Association_elementContext*>& els,
                        VScope& sc, const mode_view* mv = nullptr) {
    std::vector<PartialItem> items;
    for (VP::Association_elementContext* ae : els) {
      PartialItem it;
      it.ae = ae;
      nameChain(pieceFormal(ae), it.chain);
      if (auto cp = m_convertedPieces.find(ae); cp != m_convertedPieces.end())
        it.index = cp->second.index;
      items.push_back(std::move(it));
    }
    return partialConn(ts, items, 1, sc, mv);
  }

  // A piece of an individual association: its formal, as the chain of the
  // selections it makes in the port (`v`, `.adr`, `(3 downto 2)`).
  struct PartialItem {
    std::vector<VP::NameContext*> chain;
    VP::Association_elementContext* ae = nullptr;
    // An index past the chain (a converted piece `f(p(1))`): one more part.
    VP::ExpressionContext* index = nullptr;
  };
  // The number of parts a piece selects: its chain, and its index.
  static size_t pieceParts(const PartialItem& it) {
    return it.chain.size() + (it.index ? 1 : 0);
  }

  // The value the pieces `items` give the subelement of type `ts` their
  // formals select with the first `depth` parts of their chains.  A formal
  // may select deeper than one level (`v.adr(3 downto 2) => a`, `m(1)(0) =>
  // b`): the pieces of one element or index are assembled first, then the
  // elements.
  // `mv`: the mode view of the port, at this subelement.  An element the
  // view makes an output may be left out by the pieces: it is left open
  // (LRM 6.5.6.3), as an output port is.
  expr* partialConn(const typespec* ts, const std::vector<PartialItem>& items,
                    size_t depth, VScope& sc, const mode_view* mv = nullptr) {
    if (items.size() == 1 && pieceParts(items[0]) == depth) {
      // The subelement as a whole.
      if (m_convertedPieces.count(items[0].ae) != 0)
        return convertedPieceNet(ts, items[0].ae);
      expr* x = buildActual(items[0].ae->actual_part(), sc);
      if (x == nullptr && isOpen(items[0].ae) && m_openPiece && ts)
        x = m_openPiece(const_cast<typespec*>(ts), items[0].ae);
      if (x == nullptr)  // open
        unsupported(items[0].ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
      return x;
    }
    for (const PartialItem& it : items) {
      if (pieceParts(it) <= depth) {
        // A subelement associated as a whole and in pieces.
        unsupported(it.ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
        return nullptr;
      }
    }
    if (const struct_typespec* st = any_cast<const struct_typespec*>(ts)) {
      // rec.a => x, rec.b => y: the actuals in the order of the elements.
      // Every element is associated, each once or piece by piece.
      std::map<std::string, std::vector<PartialItem>> byField;
      for (const PartialItem& it : items) {
        VP::NameContext* n =
            depth < it.chain.size() ? it.chain[depth] : nullptr;
        if (n == nullptr || n->suffix() == nullptr) {
          unsupported(it.ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
          return nullptr;
        }
        byField[idOf(n->suffix())].push_back(it);
      }
      // The elements the pieces leave out: each an output of the view.
      size_t named = 0;
      bool complete = st->Members() != nullptr;
      if (complete)
        for (const typespec_member* m : *st->Members()) {
          const std::string field = lower(m->VpiName());
          if (byField.count(field) != 0) {
            named++;
            continue;
          }
          const io_decl* io = viewElement(mv, field);
          complete = complete && io && io->Mode_view() == nullptr &&
                     io->VpiDirection() == vpiOutput && m_openPiece &&
                     !m_openPieceIsValue && m->Typespec() &&
                     m->Typespec()->Actual_typespec();
        }
      if (!complete || named != byField.size()) {
        unsupported(items.front().ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
        return nullptr;
      }
      operation* cat = makeOp(vpiConcatOp, items.front().ae);
      for (const typespec_member* m : *st->Members()) {
        const std::string field = lower(m->VpiName());
        typespec* mts =
            m->Typespec()
                ? const_cast<typespec*>(m->Typespec()->Actual_typespec())
                : nullptr;
        auto it = byField.find(field);
        if (it == byField.end()) {
          addOperand(cat, m_openPiece(mts, items.front().ae));
          continue;
        }
        const io_decl* io = viewElement(mv, field);
        expr* x = partialConn(mts, it->second, depth + 1, sc,
                              io ? io->Mode_view() : nullptr);
        if (x == nullptr) return nullptr;
        addOperand(cat, x);
      }
      return cat;
    }
    int64_t left = 0, right = 0;
    const bool vector = ts && (any_cast<const logic_typespec*>(ts) ||
                               any_cast<const bit_typespec*>(ts));
    const array_typespec* at = any_cast<const array_typespec*>(ts);
    const bool array = at != nullptr;
    const VectorOfrange* rs = rangesOf(ts);
    const bool bounded = rs && !rs->empty();
    if (array && bounded && rs->size() > 1)
      return partialConnMatrix(at, items, depth, sc, mv);
    if ((!vector && !array) || (bounded && rs->size() != 1) ||
        (bounded && !rangeBounds(ts, left, right))) {
      unsupported(items.front().ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
      return nullptr;
    }
    struct Piece {
      int64_t l, r;
      std::vector<PartialItem> items;
      // A slice: of a vector, one operand; of an array of elements, the
      // elements of its actual.
      bool slice = false;
      std::vector<expr*> elems;
    };
    std::vector<Piece> pieces;
    for (const PartialItem& it : items) {
      VP::NameContext* n = depth < it.chain.size() ? it.chain[depth] : nullptr;
      const bool deeper = pieceParts(it) > depth + 1;
      int64_t l = 0, r = 0;
      bool ok = false;
      bool slice = false;
      if (n == nullptr) {
        // The index of a converted piece.
        ok = evalExpr(it.index, sc, l);
        r = l;
      } else if (n->suffix() == nullptr) {
        // Nothing selects in a slice; only an element of an array has
        // subelements of its own.
        ok = pieceRange(n, sc, l, r, slice) &&
             (slice ? !deeper : (!deeper || array));
      }
      std::vector<expr*> elems;
      if (ok && slice && array && m_convertedPieces.count(it.ae) != 0) {
        // A converted slice of an array of elements.
        ok = false;
      } else if (ok && slice && array && !isOpen(it.ae)) {
        // A slice of an array of elements is an array, not an element: the
        // elements of its actual, one by one.
        ok = actualElements(it.ae->actual_part(), sc, elems) &&
             static_cast<int64_t>(elems.size()) == std::abs(l - r) + 1;
      }
      if (!ok) {
        unsupported(it.ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
        return nullptr;
      }
      // The pieces of one element go together.
      Piece* same = nullptr;
      if (deeper)
        for (Piece& pc : pieces)
          if (pc.l == l && pc.r == r &&
              pieceParts(pc.items.front()) > depth + 1)
            same = &pc;
      if (same)
        same->items.push_back(it);
      else
        pieces.push_back({l, r, {it}, slice, std::move(elems)});
    }
    if (!bounded) {
      left = right = pieces.front().l;
      bool descending = false;
      for (const Piece& pc : pieces) {
        left = std::min({left, pc.l, pc.r});
        right = std::max({right, pc.l, pc.r});
        descending = descending || (pc.slice && pc.l > pc.r);
      }
      // The direction is the one the slices are written in.
      if (descending) std::swap(left, right);
    }
    const int64_t lo = std::min(left, right), hi = std::max(left, right);
    for (const Piece& pc : pieces) {
      if (std::min(pc.l, pc.r) < lo || std::max(pc.l, pc.r) > hi ||
          (pc.slice && pc.l != pc.r && (pc.l < pc.r) != (left < right))) {
        // Out of the port's range, or a slice against its direction.
        unsupported(pc.items.front().ae,
                    ErrorDefinition::UHDM_UNSUPPORTED_STMT);
        return nullptr;
      }
    }
    // By distance from the left bound.
    auto start = [&](const Piece& pc) {
      return std::min(std::abs(pc.l - left), std::abs(pc.r - left));
    };
    std::sort(
        pieces.begin(), pieces.end(),
        [&](const Piece& a, const Piece& b) { return start(a) < start(b); });
    // The elements of an input vector no piece associates have the value
    // the port's default gives them, as the pieces left open have.
    const bool fill = m_defaultBit && vector && bounded && depth == 1;
    int64_t next = 0;
    bool overlap = false;
    for (const Piece& pc : pieces) {
      if (fill ? start(pc) < next : start(pc) != next) {
        overlap = fill;
        break;
      }
      next = start(pc) + std::abs(pc.l - pc.r) + 1;
    }
    if (overlap || (next != hi - lo + 1 && !fill)) {
      // A gap, an overlap, or part of the port left open.
      unsupported(items.front().ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
      return nullptr;
    }
    const typespec* elem = (at && at->Elem_typespec())
                               ? at->Elem_typespec()->Actual_typespec()
                               : nullptr;
    operation* cat =
        makeOp(array ? vpiAssignmentPatternOp : vpiConcatOp, items.front().ae);
    int64_t pos = 0;
    auto defaults = [&](int64_t upto) {
      for (; fill && pos < upto; pos++)
        addOperand(cat, m_defaultBit(left + (left <= right ? pos : -pos),
                                     items.front().ae));
    };
    for (const Piece& pc : pieces) {
      defaults(start(pc));
      pos = start(pc) + std::abs(pc.l - pc.r) + 1;
      if (!pc.elems.empty()) {
        for (expr* x : pc.elems) addOperand(cat, x);
        continue;
      }
      const bool whole =
          pc.items.size() == 1 && pieceParts(pc.items.front()) == depth + 1;
      if (whole && vector &&
          m_convertedPieces.count(pc.items.front().ae) != 0) {
        // A converted piece of a vector: a net as wide as the piece.
        VP::Association_elementContext* ae = pc.items.front().ae;
        const typespec* pts =
            pc.slice
                ? constrain(
                      const_cast<typespec*>(ts),
                      {makeRange(intConst(pc.l, ae), intConst(pc.r, ae), ae)},
                      ae)
                : builtinType(any_cast<const logic_typespec*>(ts) ? "std_ulogic"
                                                                  : "bit");
        expr* x = convertedPieceNet(pts, ae);
        if (x == nullptr) return nullptr;
        addOperand(cat, x);
        continue;
      }
      if (whole && isOpen(pc.items.front().ae)) {
        // A piece left open: of an output, a net nothing reads, as wide as
        // the piece.  An input would take that piece of its default.
        VP::Association_elementContext* ae = pc.items.front().ae;
        expr* x = nullptr;
        if (m_openPiece && array && !pc.slice && elem) {
          x = m_openPiece(const_cast<typespec*>(elem), ae);
        } else if (m_openPiece && array && elem && !m_openPieceIsValue) {
          for (int64_t k = std::abs(pc.l - pc.r); k >= 0; k--) {
            x = m_openPiece(const_cast<typespec*>(elem), ae);
            if (k > 0) addOperand(cat, x);
          }
        } else if (m_openPiece && vector && m_openPieceIsValue) {
          x = m_openPiece(nullptr, ae);
        } else if (m_openPiece && vector) {
          x = m_openPiece(
              constrain(const_cast<typespec*>(ts),
                        {makeRange(intConst(pc.l, ae), intConst(pc.r, ae), ae)},
                        ae),
              ae);
        }
        if (x == nullptr) {
          unsupported(ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
          return nullptr;
        }
        addOperand(cat, x);
        continue;
      }
      expr* x = partialConn(elem, pc.items, depth + 1, sc, mv);
      if (x == nullptr) return nullptr;
      addOperand(cat, x);
    }
    defaults(hi - lo + 1);
    return cat;
  }

  // The pieces of an array of several dimensions, `m(0, 1) => a`: each
  // names one element by a static index for every dimension, and together
  // they name every element once.  The value is the nested pattern an
  // aggregate of such an array is, from each dimension's left bound to its
  // right one.
  expr* partialConnMatrix(const array_typespec* at,
                          const std::vector<PartialItem>& items, size_t depth,
                          VScope& sc, const mode_view* mv) {
    Ctx* c = items.front().ae;
    const VectorOfrange* rs = at->Ranges();
    std::vector<std::pair<int64_t, int64_t>> bounds;
    int64_t total = 1;
    for (const range* r : *rs) {
      int64_t l = 0, h = 0;
      if (!constValue(r->Left_expr(), l) || !constValue(r->Right_expr(), h) ||
          std::abs(l - h) >= 4096 ||
          (total *= std::abs(l - h) + 1) > (int64_t{1} << 16)) {
        unsupported(c, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
        return nullptr;
      }
      bounds.emplace_back(l, h);
    }
    std::map<std::vector<int64_t>, std::vector<PartialItem>> byIndex;
    for (const PartialItem& it : items) {
      VP::NameContext* n = depth < it.chain.size() ? it.chain[depth] : nullptr;
      std::vector<int64_t> index;
      bool ok = n && n->suffix() == nullptr && n->association_list() != nullptr;
      if (ok)
        for (VP::Association_elementContext* ie :
             n->association_list()->association_element()) {
          int64_t v = 0;
          const size_t d = index.size();
          ok = ok && d < bounds.size() && ie->formal_part() == nullptr &&
               evalActualPart(ie->actual_part(), sc, v) &&
               v >= std::min(bounds[d].first, bounds[d].second) &&
               v <= std::max(bounds[d].first, bounds[d].second);
          index.push_back(v);
        }
      if (!ok || index.size() != bounds.size()) {
        unsupported(it.ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
        return nullptr;
      }
      std::vector<PartialItem>& same = byIndex[index];
      // An element named twice, unless by pieces of it.
      if (!same.empty() && (pieceParts(same.front()) == depth + 1 ||
                            pieceParts(it) == depth + 1)) {
        unsupported(it.ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
        return nullptr;
      }
      same.push_back(it);
    }
    if (static_cast<int64_t>(byIndex.size()) != total) {  // a gap
      unsupported(c, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
      return nullptr;
    }
    const typespec* elem =
        at->Elem_typespec() ? at->Elem_typespec()->Actual_typespec() : nullptr;
    std::vector<int64_t> index;
    std::function<expr*()> level = [&]() -> expr* {
      const size_t d = index.size();
      if (d == bounds.size())
        return partialConn(elem, byIndex[index], depth + 1, sc, mv);
      operation* pat = makeOp(vpiAssignmentPatternOp, c);
      const int64_t step = bounds[d].first <= bounds[d].second ? 1 : -1;
      for (int64_t k = bounds[d].first;; k += step) {
        index.push_back(k);
        expr* x = level();
        index.pop_back();
        if (x == nullptr) return nullptr;
        addOperand(pat, x);
        if (k == bounds[d].second) break;
      }
      return pat;
    };
    return level();
  }

  // Makes the net an output's piece left open is connected to; unset where
  // an open piece has no such model (an input, a generic).
  std::function<expr*(typespec*, VP::Association_elementContext*)> m_openPiece;
  // A converted piece of an output, `f(p(1)) => a` (LRM 6.5.7.1): the
  // conversion function and the piece of the formal it converts.
  struct ConvertedPiece {
    std::string fn;
    VP::NameContext* piece = nullptr;
    // `f(p(1))` parses as the call `p (1)` inside f's: the index, past the
    // selections `piece` makes.
    VP::ExpressionContext* index = nullptr;
  };
  std::map<const VP::Association_elementContext*, ConvertedPiece>
      m_convertedPieces;
  // Makes the net a converted piece of an output is connected to, of the
  // piece's type, and drives the actual with its conversion; unset where
  // the port is not an output.
  std::function<expr*(typespec*, VP::Association_elementContext*,
                      const std::string&)>
      m_convertPiece;

  // The piece of the formal an association of an individual association
  // names: its formal, or what the conversion of a converted piece reads.
  VP::NameContext* pieceFormal(VP::Association_elementContext* ae) const {
    auto it = m_convertedPieces.find(ae);
    return it != m_convertedPieces.end() ? it->second.piece
                                         : ae->formal_part()->name(0);
  }

  // The net of the type `ts` a converted piece is connected to, or null --
  // and reported -- when there is no such net: the port is not an output.
  expr* convertedPieceNet(const typespec* ts,
                          VP::Association_elementContext* ae) {
    auto it = m_convertedPieces.find(ae);
    if (it == m_convertedPieces.end()) return nullptr;
    expr* x = (m_convertPiece && ts)
                  ? m_convertPiece(const_cast<typespec*>(ts), ae, it->second.fn)
                  : nullptr;
    if (x == nullptr) unsupported(ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
    return x;
  }

  // `f(p(1)) => a`, f not a formal: the piece `p(1)` of the formal p it
  // converts, else null.  `index`: the index that ends the piece, when it
  // parses apart from its name.
  static VP::NameContext* convertedPieceOf(
      VP::Association_elementContext* ae,
      const std::vector<std::string>& formals, std::string& fn,
      std::string& base, VP::ExpressionContext*& index) {
    index = nullptr;
    if (ae->formal_part() == nullptr || ae->formal_part()->name().size() != 1)
      return nullptr;
    std::vector<VP::NameContext*> chain;
    nameChain(ae->formal_part()->name(0), chain);
    if (chain.size() != 2 || chain[0]->name_literal() == nullptr ||
        chain[0]->name_literal()->identifier() == nullptr ||
        chain[1]->association_list() == nullptr)
      return nullptr;
    fn = idOf(chain[0]->name_literal()->identifier());
    if (std::find(formals.begin(), formals.end(), fn) != formals.end())
      return nullptr;
    const std::vector<VP::Association_elementContext*> args =
        chain[1]->association_list()->association_element();
    VP::Actual_partContext* ap =
        (args.size() == 1 && args[0]->formal_part() == nullptr)
            ? args[0]->actual_part()
            : nullptr;
    VP::Actual_designatorContext* ad = ap ? ap->actual_designator() : nullptr;
    if (ad == nullptr || ad->expression() == nullptr) return nullptr;
    VP::NameContext* arg = nullptr;
    if (ap->name()) {
      arg = ap->name();
      index = ad->expression();
    } else {
      arg = bareName(ad->expression());
    }
    std::vector<VP::NameContext*> piece;
    if (arg) nameChain(arg, piece);
    if (piece.size() + (index ? 1 : 0) < 2 ||
        piece[0]->name_literal() == nullptr ||
        piece[0]->name_literal()->identifier() == nullptr)
      return nullptr;
    base = idOf(piece[0]->name_literal()->identifier());
    if (std::find(formals.begin(), formals.end(), base) == formals.end())
      return nullptr;
    return arg;
  }
  // m_openPiece gives the value of the piece its element selects (of an
  // input's default) rather than a new net of the type it is given.
  bool m_openPieceIsValue = false;
  // The element at an index of the default of the input vector being
  // associated piece by piece; unset where there is no such default.
  std::function<expr*(int64_t, Ctx*)> m_defaultBit;

  static bool isOpen(VP::Association_elementContext* ae) {
    VP::Actual_partContext* ap = ae->actual_part();
    return ap && ap->name() == nullptr && ap->actual_designator() &&
           ap->actual_designator()->KW_OPEN();
  }

  // The index or the slice the part `n` of a formal selects, when it is
  // static: `(3)`, `(7 downto 4)`, `(sig'range)`.
  bool pieceRange(VP::NameContext* n, VScope& sc, int64_t& l, int64_t& r,
                  bool& slice) {
    slice = true;
    if (VP::Name_slice_partContext* sl = n->name_slice_part()) {
      const range* rg = buildExplicitRange(sl->explicit_range(), sc);
      return rg && constValue(rg->Left_expr(), l) &&
             constValue(rg->Right_expr(), r);
    }
    if (attributeRangeIndex(n, sc, l, r)) return true;
    slice = false;
    if (n->association_list() == nullptr) return false;
    const std::vector<VP::Association_elementContext*> idx =
        n->association_list()->association_element();
    VP::Actual_designatorContext* ad =
        (idx.size() == 1 && idx[0]->actual_part() &&
         idx[0]->formal_part() == nullptr &&
         idx[0]->actual_part()->name() == nullptr)
            ? idx[0]->actual_part()->actual_designator()
            : nullptr;
    if (ad == nullptr || ad->expression() == nullptr ||
        !evalExpr(ad->expression(), sc, l))
      return false;
    r = l;
    return true;
  }

  // The index range the pieces of an individual association give a port
  // of an unconstrained vector type: from the lowest to the highest index
  // associated, in the direction the slices are written in.
  bool piecesBounds(const std::vector<VP::Association_elementContext*>& els,
                    VScope& sc, int64_t& left, int64_t& right) {
    bool first = true, descending = false;
    for (VP::Association_elementContext* ae : els) {
      std::vector<VP::NameContext*> chain;
      nameChain(pieceFormal(ae), chain);
      int64_t l = 0, r = 0;
      bool slice = false;
      auto cp = m_convertedPieces.find(ae);
      if (cp != m_convertedPieces.end() && cp->second.index) {
        // f(p(1)): the index of a converted piece.
        if (chain.size() != 1 || !evalExpr(cp->second.index, sc, l))
          return false;
        r = l;
      } else if (chain.size() != 2 || chain[1]->suffix() ||
                 !pieceRange(chain[1], sc, l, r, slice)) {
        return false;
      }
      if (first) left = right = l;
      first = false;
      left = std::min({left, l, r});
      right = std::max({right, l, r});
      descending = descending || (slice && l > r);
    }
    if (descending) std::swap(left, right);
    return !first;
  }

  // The subtype of the object an actual is: an object, an element or a
  // record element of one; of a slice, the type of what it is a slice of,
  // which has the same elements (`slice`).  Null for any other actual.
  typespec* actualObjectType(VP::Actual_partContext* ap, VScope& sc,
                             bool& slice) {
    slice = false;
    if (ap == nullptr) return nullptr;
    VP::NameContext* n = nullptr;
    if (ap->name()) {
      n = actualAsName(ap);  // s(0): an index, which the grammar reads so
    } else if (VP::Actual_designatorContext* ad = ap->actual_designator();
               ad && ad->expression()) {
      n = bareName(ad->expression());
    }
    if (n && n->name_slice_part()) {
      slice = true;
      n = n->name();
    }
    if (n == nullptr) return nullptr;
    if (n->name() == nullptr) {
      if (n->name_literal() == nullptr ||
          n->name_literal()->identifier() == nullptr)
        return nullptr;
      const Sym* sy = sc.find(idOf(n));
      return (sy && sy->kind == Sym::Object) ? sy->ts : nullptr;
    }
    return selectedType(n, sc);
  }

  // Whether two subtypes have index ranges of the same static lengths at
  // every level: what an actual needs to match the element subtype of its
  // formal (LRM 6.5.6.3: an implicit subtype conversion, which keeps the
  // length and not the bounds or the direction).
  static bool sameLengths(const typespec* a, const typespec* b, int depth = 0) {
    if (a == b) return true;
    if (a == nullptr || b == nullptr || depth > 8 ||
        a->UhdmType() != b->UhdmType())
      return false;
    const VectorOfrange* ra = rangesOf(a);
    const VectorOfrange* rb = rangesOf(b);
    const size_t na = ra ? ra->size() : 0, nb = rb ? rb->size() : 0;
    if (na != nb) return false;
    for (size_t k = 0; k < na; k++) {
      int64_t la = 0, ha = 0, lb = 0, hb = 0;
      if (!constValue(ra->at(k)->Left_expr(), la) ||
          !constValue(ra->at(k)->Right_expr(), ha) ||
          !constValue(rb->at(k)->Left_expr(), lb) ||
          !constValue(rb->at(k)->Right_expr(), hb) ||
          std::abs(ha - la) != std::abs(hb - lb))
        return false;
    }
    if (const array_typespec* aa = any_cast<const array_typespec*>(a)) {
      const array_typespec* ab = any_cast<const array_typespec*>(b);
      return aa->Elem_typespec() && ab->Elem_typespec() &&
             sameLengths(aa->Elem_typespec()->Actual_typespec(),
                         ab->Elem_typespec()->Actual_typespec(), depth + 1);
    }
    if (const struct_typespec* sa = any_cast<const struct_typespec*>(a)) {
      const struct_typespec* sb = any_cast<const struct_typespec*>(b);
      const size_t ma = sa->Members() ? sa->Members()->size() : 0;
      const size_t mb = sb->Members() ? sb->Members()->size() : 0;
      if (ma != mb) return false;
      for (size_t k = 0; k < ma; k++) {
        const typespec_member* x = sa->Members()->at(k);
        const typespec_member* y = sb->Members()->at(k);
        if (!x->Typespec() || !y->Typespec() ||
            !sameLengths(x->Typespec()->Actual_typespec(),
                         y->Typespec()->Actual_typespec(), depth + 1))
          return false;
      }
    }
    return true;
  }

  // What the pieces of a port associated piece by piece give its subtype
  // (LRM 6.5.6.3, 6.5.7.1): the index range of the indices they associate,
  // the element subtype of their actuals, and the subtype of each record
  // element associated as a whole.
  struct PieceTypes {
    bool bounded = false;
    int64_t l = 0, r = 0;
    typespec* elem = nullptr;
    // The first piece whose actual has another length than the first
    // actual's: an error where the element subtype is taken from them.
    VP::Association_elementContext* mismatch = nullptr;
    std::map<std::string, typespec*> fields;
  };
  using PortPieceTypes = std::map<std::string, PieceTypes>;
  const PortPieceTypes* m_portPieceTypes = nullptr;

  PieceTypes piecesTypes(
      const std::vector<VP::Association_elementContext*>& els, VScope& sc) {
    PieceTypes pt;
    pt.bounded = piecesBounds(els, sc, pt.l, pt.r);
    for (VP::Association_elementContext* ae : els) {
      if (m_convertedPieces.count(ae) != 0) continue;
      std::vector<VP::NameContext*> chain;
      nameChain(pieceFormal(ae), chain);
      if (chain.size() != 2) continue;
      bool actualSlice = false;
      typespec* ats = actualObjectType(ae->actual_part(), sc, actualSlice);
      if (ats == nullptr) continue;
      if (VP::SuffixContext* sf = chain[1]->suffix()) {
        // r.f => x: f has the subtype of x.
        if (!actualSlice && sf->name_literal())
          pt.fields.emplace(idOf(sf->name_literal()), ats);
        continue;
      }
      int64_t l = 0, r = 0;
      bool formalSlice = false;
      if (!pieceRange(chain[1], sc, l, r, formalSlice)) continue;
      // p(i) => x: the element is x; p(a to b) => x: the elements are x's.
      typespec* e = nullptr;
      if (formalSlice) {
        array_typespec* at = any_cast<array_typespec*>(ats);
        e = (at && at->Elem_typespec()) ? at->Elem_typespec()->Actual_typespec()
                                        : nullptr;
      } else if (!actualSlice) {
        e = ats;
      }
      if (e == nullptr || pt.mismatch) continue;
      if (pt.elem == nullptr)
        pt.elem = e;
      else if (!sameLengths(pt.elem, e))
        pt.mismatch = ae;
    }
    return pt;
  }

  // The subtype a port declared of the type `decl` has from the pieces it
  // is associated with: an open index range takes theirs, an element or a
  // record element that leaves a range open takes its actual's.
  typespec* withPieces(typespec* decl, const PieceTypes& pt, Ctx* c) {
    if (decl == nullptr) return decl;
    if (struct_typespec* st = any_cast<struct_typespec*>(decl)) {
      std::map<std::string, typespec*> changed;
      if (st->Members())
        for (typespec_member* m : *st->Members()) {
          auto f = pt.fields.find(lower(m->VpiName()));
          if (f == pt.fields.end() || m->Typespec() == nullptr) continue;
          typespec* mts = m->Typespec()->Actual_typespec();
          typespec* t = constrainedByActual(mts, f->second);
          if (t != mts) changed[f->first] = t;
        }
      return recordWith(st, changed, c);
    }
    if (any_cast<array_typespec*>(decl) == nullptr &&
        !unconstrainedVector(decl))
      return decl;
    const VectorOfrange* rs = rangesOf(decl);
    const bool open = rs == nullptr || rs->empty();
    array_typespec* at = any_cast<array_typespec*>(decl);
    typespec* elem = nullptr;
    if (at && at->Elem_typespec() && pt.elem) {
      typespec* de = at->Elem_typespec()->Actual_typespec();
      elem = constrainedByActual(de, pt.elem);
      if (elem == de) {
        elem = nullptr;
      } else if (VP::Association_elementContext* ae = pt.mismatch) {
        // Each actual has the element subtype of the formal (LRM 6.5.6.3),
        // which the first one gave; GHDL's words.
        unsupported(ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT,
                    "length of actual " + ae->actual_part()->getText() +
                        " doesn't match length of formal " +
                        pieceFormal(ae)->getText());
        elem = nullptr;
      }
    }
    int64_t l = pt.l, r = pt.r;
    if (!open) {
      // Bounded already: only an element to constrain, in a copy.
      if (elem == nullptr || rs->size() != 1 || !rangeBounds(decl, l, r))
        return decl;
    } else if (!pt.bounded) {
      return decl;
    }
    typespec* ts =
        constrain(decl, {makeRange(intConst(l, c), intConst(r, c), c)}, c);
    if (elem)
      if (array_typespec* nat = any_cast<array_typespec*>(ts);
          nat && nat != decl && nat->Elem_typespec())
        nat->Elem_typespec()->Actual_typespec(elem);
    return ts;
  }

  // `(x'range)` or `(x'reverse_range)` as the index part `n` of a formal,
  // with static bounds.
  bool attributeRangeIndex(VP::NameContext* n, VScope& sc, int64_t& l,
                           int64_t& r) {
    if (n->association_list() == nullptr) return false;
    const std::vector<VP::Association_elementContext*> idx =
        n->association_list()->association_element();
    if (idx.size() != 1 || idx[0]->formal_part() || !idx[0]->actual_part() ||
        idx[0]->actual_part()->name() != nullptr)
      return false;
    VP::Actual_designatorContext* ad =
        idx[0]->actual_part()->actual_designator();
    VP::NameContext* an = nullptr;
    if (ad && ad->subtype_indication() &&
        ad->subtype_indication()->constraint() == nullptr &&
        ad->subtype_indication()->resolution_indication() == nullptr)
      an = ad->subtype_indication()->type_mark()->name();
    else if (ad && ad->expression())
      an = bareName(ad->expression());
    VP::NameContext* prefix = nullptr;
    std::string attr;
    int64_t dim = 1;
    if (!attributeOf(an, sc, prefix, attr, dim) ||
        (attr != "range" && attr != "reverse_range"))
      return false;
    std::vector<range*> rs;
    return rangesFromPrefix(prefix, attr == "reverse_range", sc, rs, n, false,
                            dim) &&
           rs.size() == 1 && constValue(rs[0]->Left_expr(), l) &&
           constValue(rs[0]->Right_expr(), r);
  }

  // The elements of an actual that is an array object, or a static slice
  // of one, from its left bound to its right one.
  bool actualElements(VP::Actual_partContext* ap, VScope& sc,
                      std::vector<expr*>& out) {
    int64_t l = 0, r = 0;
    if (!actualBounds(ap, sc, l, r)) return false;
    VP::NameContext* n = bareName(ap->actual_designator()->expression());
    VP::NameContext* base = n->name_slice_part() ? n->name() : n;
    if (base == nullptr || base->name() != nullptr) return false;
    const int64_t step = l <= r ? 1 : -1;
    for (int64_t k = l; k != r + step; k += step) {
      const ref_obj* ro = any_cast<const ref_obj*>(buildName(base, sc));
      if (ro == nullptr) return false;
      bit_select* bs = loc(s.MakeBit_select(), ap);
      bs->VpiName(ro->VpiName());
      bs->VpiFullName(ro->VpiFullName());
      bs->Actual_group(const_cast<any*>(ro->Actual_group()));
      expr* x = intConst(k, ap);
      x->VpiParent(bs);
      bs->VpiIndex(x);
      bs->VpiConstantSelect(true);
      out.push_back(bs);
    }
    return true;
  }

  // A string as a SystemVerilog string literal.
  static std::string svString(std::string_view body) {
    std::string out = "\"";
    for (char ch : body) {
      if (ch == '"' || ch == '\\') out.push_back('\\');
      out.push_back(ch);
    }
    out.push_back('"');
    return out;
  }

  // A real value as a SystemVerilog real literal (always with a point or
  // an exponent, so it is never read as an integer).
  static std::string svReal(double d) {
    // The shortest of 15..17 significant digits that reads back as `d`.
    char buf[64];
    for (int prec = 15; prec <= 17; prec++) {
      std::snprintf(buf, sizeof(buf), "%.*g", prec, d);
      if (std::strtod(buf, nullptr) == d) break;
    }
    std::string out(buf);
    if (out.find_first_of(".eEn") == std::string::npos) out += ".0";
    return out;
  }

  // A folded VHDL constant as a SystemVerilog literal.
  static bool svLiteral(const any* e, std::string& out) {
    const constant* k = any_cast<const constant*>(e);
    if (k == nullptr) return false;
    return svLiteralOf(k->VpiValue(), k->VpiSize(), out);
  }

  // The request a VHDL instance of a non-VHDL unit makes; false when one
  // of its generics cannot be expressed (an unfolded positional actual).
  // SystemVerilog names are case-sensitive: a generic keeps the spelling of
  // its declaration in the component, or of its formal in the map.
  // `bindGenerics`: the generic map of the binding indication that binds the
  // component instance to the module (`for u : c use entity work.m generic
  // map (W => 6);`, LRM 7.3.2.2).  It alone associates the module's
  // parameters; the instance's own map associates the component's generics,
  // whose values an actual of the binding naming one of them reads.
  bool svRequest(VP::Component_instantiation_statementContext* ci,
                 const std::string& unitName,
                 VP::Component_declarationContext* comp, VScope& sc,
                 SvRequest& r,
                 VP::Generic_map_aspectContext* bindGenerics = nullptr) {
    r.module = unitName;
    std::vector<std::string> generics;
    if (comp && comp->generic_clause())
      for (VP::Interface_elementContext* ie : comp->generic_clause()
                                                  ->generic_list()
                                                  ->interface_list()
                                                  ->interface_element())
        for (VP::IdentifierContext* id : interfaceIds(ie))
          generics.push_back(id->getText());
    // (formal, literal) of a generic map, positional formals in `names`, its
    // actuals read in `esc`.  `locals`: the literals of the component's
    // generics, by name, for an actual that is one of them.
    auto params = [&](VP::Generic_map_aspectContext* gm,
                      const std::vector<std::string>& names, VScope& esc,
                      const std::map<std::string, std::string>* locals,
                      std::vector<std::pair<std::string, std::string>>& out) {
      size_t pos = 0;
      for (VP::Association_elementContext* ae :
           gm->association_list()->association_element()) {
        std::string formal;
        if (VP::Formal_partContext* fp = ae->formal_part()) {
          if (fp->name().size() != 1 || fp->LPAREN() ||
              fp->name(0)->name() != nullptr)
            return false;
          formal = fp->name(0)->getText();
        } else if (pos < names.size()) {
          formal = names[pos++];
        }
        VP::Actual_designatorContext* ad =
            ae->actual_part() ? ae->actual_part()->actual_designator()
                              : nullptr;
        if (ad == nullptr || ad->KW_OPEN()) {
          if (formal.empty()) return false;
          continue;  // the SystemVerilog default
        }
        const bool value =
            ad->expression() && ae->actual_part()->name() == nullptr;
        VP::NameContext* nm = value ? bareName(ad->expression()) : nullptr;
        const bool simple = nm && nm->name_literal() && nm->name() == nullptr;
        std::string lit;
        int64_t v = 0;
        std::string str;
        if (simple && locals && locals->count(idOf(nm)) != 0) {
          lit = locals->at(idOf(nm));
        } else if (value && evalExpr(ad->expression(), esc, v)) {
          lit = std::to_string(v);
        } else if (double d = 0; value && evalReal(ad->expression(), esc, d)) {
          // A real generic or constant: its value, which the module's
          // `parameter real` would otherwise never see.
          lit = svReal(d);
        } else if (simple && nm->name_literal()->identifier() &&
                   evalString(nm, esc, str)) {
          // A string generic or constant: its value, which a reference to
          // it in the generated source could not name.
          lit = svString(str);
        } else if (!svLiteral(buildActual(ae->actual_part(), esc), lit)) {
          if (formal.empty()) return false;
          continue;
        }
        out.emplace_back(formal, lit);
      }
      return true;
    };
    if (bindGenerics == nullptr) {
      if (ci->generic_map_aspect() &&
          !params(ci->generic_map_aspect(), generics, sc, nullptr, r.params))
        return false;
      // A generic of the component the instance leaves unassociated, or
      // open, has the component's default, which the default binding gives
      // the module's parameter of that name (LRM 6.5.6.2, 7.3.3); one with
      // no default leaves the module's own.
      if (comp && comp->generic_clause())
        for (VP::Interface_elementContext* ie : comp->generic_clause()
                                                    ->generic_list()
                                                    ->interface_list()
                                                    ->interface_element()) {
          VP::Interface_object_declarationContext* o =
              ie->interface_declaration()->interface_object_declaration();
          // (A generic with no class is a constant, whatever rule parses
          // it.)
          VP::Conditional_expressionContext* init = nullptr;
          if (o && o->interface_constant_declaration())
            init =
                o->interface_constant_declaration()->conditional_expression();
          else if (o && o->interface_signal_declaration())
            init = o->interface_signal_declaration()->conditional_expression();
          if (init == nullptr || init->expression().size() != 1) continue;
          for (VP::IdentifierContext* id : interfaceIds(ie)) {
            const std::string name = id->getText();
            bool given = false;
            for (const auto& [formal, lit] : r.params)
              given = given || lower(formal) == lower(name);
            if (given) continue;
            std::string lit;
            int64_t v = 0;
            if (evalStatic(init->expression(0), sc, v))
              lit = std::to_string(v);
            else if (!svLiteral(buildExpr(init->expression(0), sc), lit))
              continue;
            r.params.emplace_back(name, lit);
          }
        }
      return true;
    }
    // The values of the component's generics: the instance's actuals, else
    // the component's static defaults.  The binding's actuals are read where
    // they are constants of those values.
    std::map<std::string, std::string> locals;
    if (ci->generic_map_aspect()) {
      std::vector<std::pair<std::string, std::string>> given;
      if (!params(ci->generic_map_aspect(), generics, sc, nullptr, given))
        return false;
      for (const auto& [formal, lit] : given) locals[lower(formal)] = lit;
    }
    if (comp && comp->generic_clause())
      for (VP::Interface_elementContext* ie : comp->generic_clause()
                                                  ->generic_list()
                                                  ->interface_list()
                                                  ->interface_element()) {
        VP::Interface_object_declarationContext* o =
            ie->interface_declaration()->interface_object_declaration();
        VP::Conditional_expressionContext* init = nullptr;
        if (o && o->interface_constant_declaration())
          init = o->interface_constant_declaration()->conditional_expression();
        else if (o && o->interface_signal_declaration())
          init = o->interface_signal_declaration()->conditional_expression();
        int64_t v = 0;
        if (init == nullptr || init->expression().size() != 1 ||
            !evalStatic(init->expression(0), sc, v))
          continue;
        for (VP::IdentifierContext* id : interfaceIds(ie))
          locals.emplace(idOf(id), std::to_string(v));
      }
    VScope csc;
    csc.parent = &sc;
    csc.fullName = sc.fullName;
    for (const auto& [name, lit] : locals) {
      Sym sy;
      char* end = nullptr;
      const long long v = std::strtoll(lit.c_str(), &end, 10);
      sy.hasValue = !lit.empty() && end && *end == '\0';
      sy.value = v;
      csc.add(name, sy);
    }
    // A positional actual of the binding stays positional: the module's
    // parameter order.
    return params(bindGenerics, {}, csc, &locals, r.params);
  }

  // Renames every full name under `from` (the instance in kSvBindModule) to
  // the same name under `to` (the VHDL instance).
  class FullNameRenamer final : public UhdmListener {
   public:
    FullNameRenamer(std::string from, std::string to)
        : m_from(std::move(from)), m_to(std::move(to)) {}
    void enterAny(const any* const object) final {
      renameAs<scope, nets, variables, ref_obj, parameter, type_parameter,
               gen_scope_array, named_event, primitive, instance_array,
               hier_path, ref_typespec, gen_var, concurrent_assertions>(
          const_cast<any*>(object));
    }

   private:
    // Renames `o` as the first of `Ts` it is, if any.
    template <class... Ts>
    void renameAs(any* o) const {
      (void)((renameIf<Ts>(o)) || ...);
    }
    template <class T>
    bool renameIf(any* o) const {
      T* x = dynamic_cast<T*>(o);
      if (x == nullptr) return false;
      if (std::string n; rename(x->VpiFullName(), n)) x->VpiFullName(n);
      return true;
    }

    bool rename(std::string_view name, std::string& out) const {
      if (name.rfind(m_from, 0) != 0) return false;
      std::string_view rest = name.substr(m_from.size());
      if (!rest.empty() && rest[0] != '.' && rest[0] != '[') return false;
      out = m_to + std::string(rest);
      return true;
    }
    const std::string m_from;
    const std::string m_to;
  };

  // A VHDL instance of a unit with no VHDL entity: in a probe, recorded;
  // in a build, replaced by the SystemVerilog instance elaborated for it.
  // False leaves the instance to the reference built for an unknown unit.
  template <class C>
  bool instantiateSv(VP::Component_instantiation_statementContext* ci,
                     const std::string& unitName,
                     VP::Component_declarationContext* comp, const Formals& f,
                     const std::string& label, VScope& sc, C* cont,
                     VP::Generic_map_aspectContext* bindGenerics = nullptr,
                     VP::Port_map_aspectContext* bindPorts = nullptr) {
    const bool viaComponent = comp != nullptr;
    SvRequest r;
    if (!svRequest(ci, unitName, comp, sc, r, bindGenerics)) return false;
    // A defparam onto a parameter of the instance overrides its actual.
    for (auto& [name, dp] : defparamsOf(sc.fullName + "." + label)) {
      std::string lit;
      if (!svLiteralOf(dp->d.value, dp->d.size, lit)) continue;
      dp->used = true;
      auto it = std::find_if(r.params.begin(), r.params.end(),
                             [&name = name](const auto& p) {
                               return lower(p.first) == lower(name);
                             });
      if (it != r.params.end())
        it->second = lit;
      else
        r.params.emplace_back(name, lit);
    }
    if (m_probe) {
      m_requests.push_back(std::move(r));
      return true;
    }
    const std::string key = r.key();
    m_requests.push_back(std::move(r));
    if (m_svInstances == nullptr || m_svBind == nullptr) return false;
    module_inst* sv = nullptr;
    udp* prim = nullptr;
    size_t pos = kNoSvObject;
    takeSvObject(key, sv, prim, pos);
    if (prim != nullptr)
      return instantiateUdp(ci, prim, pos, comp, f, label, sc, cont);
    // An undefined module is elaborated as work@<parent>::<name>.
    if (sv == nullptr || sv->VpiDefName().find("::") != std::string::npos)
      return false;
    // SystemVerilog found the module without case (the generated source
    // cannot spell an extended identifier apart from a basic one): an
    // extended identifier designates only the module of exactly its name.
    if (std::string_view def = sv->VpiDefName();
        !svNameIs(def.substr(def.find('@') + 1), unitName))
      return false;
    const std::string fullName = sc.fullName + "." + label;
    moveSvModule(sv, pos, label, fullName);
    sv->VhpiCompInstKindP(viaComponent ? vhpiComp : vhpiDirect);
    if (viaComponent) sv->VhpiCompNameP(unitName);

    // Ports: by the component's names, else by the module's port order.
    std::vector<std::string> formals = f.ports;
    if (!viaComponent && sv->Ports())
      for (const port* p : *sv->Ports()) formals.push_back(lower(p->VpiName()));
    auto portNamed = [&](const std::string& formal) -> port* {
      if (sv->Ports())
        for (port* q : *sv->Ports())
          if (svNameIs(q->VpiName(), formal)) return q;
      return nullptr;
    };
    // A binding's port map associates the module's ports with the
    // component's (LRM 7.3.2.2): each module port named there takes the
    // instance's actual of the component port it is given, or the value it
    // is given; a module port it leaves out, or open, is unconnected, and so
    // is a component port it does not name.
    std::multimap<std::string, port*> boundTo;
    if (bindPorts && viaComponent) {
      std::vector<std::string> svFormals;
      if (sv->Ports())
        for (const port* p : *sv->Ports())
          svFormals.push_back(lower(p->VpiName()));
      Partials pieces;
      for (auto& [formal, ae] : associate(bindPorts->association_list(),
                                          svFormals, false, &pieces)) {
        port* p = portNamed(formal);
        VP::Actual_designatorContext* ad =
            ae->actual_part() ? ae->actual_part()->actual_designator()
                              : nullptr;
        if (p == nullptr || ad == nullptr) {
          unsupported(ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
          continue;
        }
        if (ad->KW_OPEN()) continue;
        VP::NameContext* nm =
            (ad->expression() && ae->actual_part()->name() == nullptr)
                ? bareName(ad->expression())
                : nullptr;
        const std::string local =
            (nm && nm->name_literal() && nm->name_literal()->identifier())
                ? idOf(nm)
                : "";
        if (!local.empty() &&
            std::find(f.ports.begin(), f.ports.end(), local) != f.ports.end()) {
          boundTo.emplace(local, p);
        } else if (ad->expression() && ae->actual_part()->name() == nullptr &&
                   namesNoneOf(ad->expression(), f.ports)) {
          // A value of its own (a constant, a generic of the component).
          if (expr* x = buildActual(ae->actual_part(), sc)) {
            x->VpiParent(p);
            p->High_conn(x);
          }
        } else {
          unsupported(ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
        }
      }
      for (const auto& [formal, els] : pieces)
        unsupported(els.front(), ErrorDefinition::UHDM_UNSUPPORTED_STMT);
    }
    // The module ports an association of the instance's formal `formal`
    // connects: the port of that name, or the ones the binding gives it.
    auto targets = [&](const std::string& formal) {
      std::vector<port*> out;
      if (bindPorts && viaComponent) {
        auto [b, e] = boundTo.equal_range(formal);
        for (auto it = b; it != e; ++it) out.push_back(it->second);
      } else if (port* p = portNamed(formal)) {
        out.push_back(p);
      }
      return out;
    };
    if (ci->port_map_aspect()) {
      // Ports associated piece by piece (LRM 6.5.7.1): `d(15 downto 8) =>
      // hi, d(7 downto 0) => lo` connects d to {hi, lo}, in the order of
      // the port's own range, as for a VHDL entity.
      Partials partial;
      for (auto& [formal, ae] :
           associate(ci->port_map_aspect()->association_list(), formals, false,
                     &partial)) {
        const std::vector<port*> ps = targets(formal);
        if (ps.empty() && !(bindPorts && viaComponent)) {
          unsupported(ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
          continue;
        }
        for (port* p : ps) {
          expr* x = buildActual(ae->actual_part(), sc);
          if (x == nullptr) break;  // open
          x->VpiParent(p);
          p->High_conn(x);
        }
      }
      for (const auto& [formal, els] : partial) {
        std::vector<port*> ps = targets(formal);
        if (ps.empty() && !(bindPorts && viaComponent)) ps.push_back(nullptr);
        for (port* p : ps) {
          const typespec* ts =
              (p && p->Typespec()) ? p->Typespec()->Actual_typespec() : nullptr;
          if (p == nullptr || ts == nullptr || p->High_conn()) {
            unsupported(els.front(), ErrorDefinition::UHDM_UNSUPPORTED_STMT);
            continue;
          }
          // An interface port, member by member: connected to an instance
          // like the one SystemVerilog made for the port left unconnected.
          const ref_obj* lc = any_cast<const ref_obj*>(p->Low_conn());
          const interface_inst* proto =
              lc ? any_cast<const interface_inst*>(lc->Actual_group())
                 : nullptr;
          expr* x = any_cast<const interface_typespec*>(ts)
                        ? (proto ? interfaceMemberConn(sv, p, proto, label, els,
                                                       sc, cont)
                                 : nullptr)
                        : partialHighConn(ts, els, sc);
          if (x == nullptr && proto == nullptr &&
              any_cast<const interface_typespec*>(ts))
            unsupported(els.front(), ErrorDefinition::UHDM_UNSUPPORTED_STMT);
          if (x == nullptr) continue;  // reported
          x->VpiParent(p);
          p->High_conn(x);
        }
      }
    }
    loc(sv, ci);
    addModule(cont, sv);
    return true;
  }

  // The members of the interface port `port` that the assignments of a
  // SystemVerilog module write: `port.member`, selected or not.
  class InterfaceMemberWrites final : public UhdmListener {
   public:
    explicit InterfaceMemberWrites(const std::string& port) : m_port(port) {}
    std::set<std::string> written;
    void enterAny(const any* const object) final {
      if (const cont_assign* ca = any_cast<const cont_assign*>(object))
        target(ca->Lhs());
      else if (const assignment* a = any_cast<const assignment*>(object))
        target(a->Lhs());
    }

   private:
    void target(const any* x) {
      if (x == nullptr) return;
      if (const operation* op = any_cast<const operation*>(x)) {
        if (op->Operands())
          for (const any* y : *op->Operands()) target(y);
        return;
      }
      // `m.y`, `m.y[3]`: by the name as written.
      const std::string n = lower(x->VpiName());
      if (n.size() > m_port.size() + 1 &&
          n.compare(0, m_port.size(), m_port) == 0 && n[m_port.size()] == '.') {
        const std::string rest = n.substr(m_port.size() + 1);
        written.insert(rest.substr(0, rest.find_first_of(".[")));
        return;
      }
      // A reference bound to the member of the port's interface instance.
      if (const ref_obj* r = any_cast<const ref_obj*>(x))
        if (const any* a = r->Actual_group())
          if (const interface_inst* ii =
                  any_cast<const interface_inst*>(a->VpiParent()))
            if (lower(ii->VpiName()) == m_port)
              written.insert(lower(a->VpiName()));
    }
    const std::string m_port;
  };

  // The interface a SystemVerilog interface port is of: the definition of
  // the interface of its type, or of the interface its modport is of.
  const interface_inst* interfaceOfPort(const port* p) const {
    const interface_typespec* it = (p && p->Typespec())
                                       ? any_cast<const interface_typespec*>(
                                             p->Typespec()->Actual_typespec())
                                       : nullptr;
    if (it && it->VpiIsModPort())
      it = any_cast<const interface_typespec*>(it->VpiParent());
    if (it == nullptr || m_design == nullptr || !m_design->AllInterfaces())
      return nullptr;
    const std::string name = lower(it->VpiName());
    for (const interface_inst* ii : *m_design->AllInterfaces()) {
      std::string_view def = ii->VpiDefName();
      if (const size_t at = def.find('@'); at != std::string_view::npos)
        def.remove_prefix(at + 1);
      if (lower(def) == name) return ii;
    }
    return nullptr;
  }

  // The interface port `p` of the SystemVerilog module `mod` associated
  // member by member (`m.op => op, m.y => y`, LRM 6.5.7.1, the members of an
  // interface being the elements of a record).  The instantiating region
  // gets the interface instance the port is connected to, named
  // <label>__<port> (a VHDL identifier has no double underscore), and a
  // continuous assignment per member between the member and its actual: to
  // the actual for a member the module writes, from it otherwise.  `proto`:
  // in the elaborated view, the instance SystemVerilog made for the port,
  // copied for the region's; the definition view refers to the instance by
  // name only, as a SystemVerilog definition does.  The high connection of
  // the port, or null when it is reported.
  template <class C>
  expr* interfaceMemberConn(
      const module_inst* mod, const port* p, const interface_inst* proto,
      const std::string& label,
      const std::vector<VP::Association_elementContext*>& els, VScope& sc,
      C* cont) {
    const interface_inst* shape = proto ? proto : interfaceOfPort(p);
    if (shape == nullptr) {
      unsupported(els.front(), ErrorDefinition::UHDM_UNSUPPORTED_STMT);
      return nullptr;
    }
    // The members, by lower-case name.
    std::map<std::string, std::string> members;
    if (shape->Variables())
      for (const variables* v : *shape->Variables())
        members.emplace(lower(v->VpiName()), std::string(v->VpiName()));
    if (shape->Nets())
      for (const net* n : *shape->Nets())
        members.emplace(lower(n->VpiName()), std::string(n->VpiName()));
    std::vector<std::pair<std::string, VP::Association_elementContext*>>
        byMember;
    std::set<std::string> seen;
    for (VP::Association_elementContext* ae : els) {
      std::vector<VP::NameContext*> chain;
      nameChain(ae->formal_part()->name(0), chain);
      const std::string m = (chain.size() == 2 && chain[1]->suffix() &&
                             chain[1]->suffix()->name_literal())
                                ? idOf(chain[1]->suffix()->name_literal())
                                : std::string();
      if (m.empty() || members.count(m) == 0 || !seen.insert(m).second) {
        unsupported(ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
        return nullptr;
      }
      byMember.emplace_back(m, ae);
    }
    const std::string portName(p->VpiName());
    // (The module's own statements only: a listener on the module would
    // walk up to its parent and the whole design.)
    InterfaceMemberWrites writes(lower(portName));
    std::function<void(const VectorOfprocess_stmt*, const VectorOfcont_assign*,
                       const VectorOfgen_scope_array*)>
        scan = [&](const VectorOfprocess_stmt* ps,
                   const VectorOfcont_assign* cs,
                   const VectorOfgen_scope_array* gas) {
          if (ps)
            for (const process_stmt* p : *ps) writes.listenAny(p);
          if (cs)
            for (const cont_assign* c : *cs) writes.listenAny(c);
          if (gas)
            for (const gen_scope_array* ga : *gas)
              if (ga->Gen_scopes())
                for (const gen_scope* g : *ga->Gen_scopes())
                  scan(g->Process(), g->Cont_assigns(), g->Gen_scope_arrays());
        };
    // ... nor through the references the statements make: the units are
    // where a walk would leave them.
    {
      auto& stop = writes.getVisited();
      stop.insert(mod);
      if (m_design) {
        stop.insert(m_design);
        for (const VectorOfmodule_inst* v :
             {m_design->AllModules(), m_design->TopModules()})
          if (v)
            for (const module_inst* m : *v) stop.insert(m);
        if (m_design->AllInterfaces())
          for (const interface_inst* ii : *m_design->AllInterfaces())
            stop.insert(ii);
      }
      for (const any* up = mod->VpiParent(); up; up = up->VpiParent())
        stop.insert(up);
      if (mod->Instance()) stop.insert(mod->Instance());
      if (m_curModule) stop.insert(m_curModule);
    }
    scan(mod->Process(), mod->Cont_assigns(), mod->Gen_scope_arrays());
    const std::string name = label + "__" + lower(portName);
    const std::string fullName = sc.fullName + "." + name;
    interface_inst* inst = nullptr;
    if (proto) {
      // The members of the instance SystemVerilog made, of the same types.
      inst = loc(s.MakeInterface_inst(), els.front());
      inst->VpiName(name);
      inst->VpiFullName(fullName);
      inst->VpiDefName(proto->VpiDefName());
      inst->VpiParent(cont);
      VScope isc;
      isc.fullName = fullName;
      auto typeOf = [](const auto* o) -> typespec* {
        return o->Typespec()
                   ? const_cast<typespec*>(o->Typespec()->Actual_typespec())
                   : nullptr;
      };
      if (proto->Variables()) {
        inst->Variables(s.MakeVariablesVec());
        for (const variables* v : *proto->Variables()) {
          variables* c =
              makeVar(std::string(v->VpiName()), typeOf(v), els.front(), isc);
          c->VpiParent(inst);
          inst->Variables()->push_back(c);
        }
      }
      if (proto->Nets()) {
        inst->Nets(s.MakeNetVec());
        for (const net* n : *proto->Nets()) {
          any* c =
              makeNet(std::string(n->VpiName()), typeOf(n), els.front(), isc);
          if (net* cn = any_cast<net*>(c)) {
            cn->VpiParent(inst);
            inst->Nets()->push_back(cn);
          }
        }
      }
      if (cont->Interfaces() == nullptr)
        cont->Interfaces(s.MakeInterface_instVec());
      cont->Interfaces()->push_back(inst);
    }
    // `<name>.<member>`, bound to the member of the region's instance.
    auto memberRef = [&](const std::string& m, Ctx* c) -> expr* {
      const std::string& spelled = members.at(m);
      ref_obj* head = loc(s.MakeRef_obj(), c);
      head->VpiName(name);
      head->VpiFullName(fullName);
      head->Actual_group(inst);
      ref_obj* tail = loc(s.MakeRef_obj(), c);
      tail->VpiName(spelled);
      if (inst) {
        tail->VpiFullName(fullName + "." + spelled);
        if (inst->Variables())
          for (variables* v : *inst->Variables())
            if (lower(v->VpiName()) == m) tail->Actual_group(v);
        if (inst->Nets())
          for (net* n : *inst->Nets())
            if (lower(n->VpiName()) == m) tail->Actual_group(n);
      }
      hier_path* hp = loc(s.MakeHier_path(), c);
      hp->VpiName(name + "." + spelled);
      if (inst) hp->VpiFullName(fullName + "." + spelled);
      hp->Path_elems(s.MakeAnyVec());
      head->VpiParent(hp);
      tail->VpiParent(hp);
      hp->Path_elems()->push_back(head);
      hp->Path_elems()->push_back(tail);
      return hp;
    };
    for (const auto& [m, ae] : byMember) {
      expr* actual = buildActual(ae->actual_part(), sc);
      if (actual == nullptr) continue;  // open
      expr* member = memberRef(m, ae);
      cont_assign* a = loc(s.MakeCont_assign(), ae);
      const bool out = writes.written.count(m) != 0;
      expr* lhs = out ? actual : member;
      expr* rhs = out ? member : actual;
      lhs->VpiParent(a);
      rhs->VpiParent(a);
      a->Lhs(lhs);
      a->Rhs(rhs);
      addContAssign(cont, a);
    }
    ref_obj* hc = loc(s.MakeRef_obj(), els.front());
    hc->VpiName(name);
    if (inst) hc->VpiFullName(fullName);
    hc->Actual_group(inst);
    return hc;
  }

  // Takes the next instance of kSvBindModule standing for `key`: a module
  // or a UDP, at `pos` in its vector.
  void takeSvObject(const std::string& key, module_inst*& sv, udp*& prim,
                    size_t& pos) {
    auto [fit, fresh] = m_svFree.try_emplace(key);
    std::deque<const std::string*>& free = fit->second;
    if (fresh) {
      auto [lo, hi] = m_svInstances->equal_range(key);
      for (auto it = lo; it != hi; ++it) free.push_back(&it->second);
    }
    for (auto it = free.begin(); it != free.end(); ++it) {
      const std::string& name = **it;
      pos = svObjectNamed(m_svModuleIndex, m_svBind->Modules(), name,
                          [](const module_inst*) { return true; });
      if (pos != kNoSvObject) {
        sv = (*m_svBind->Modules())[pos];
      } else {
        pos = svObjectNamed(
            m_svUdpIndex, m_svBind->Primitives(), name,
            [](const primitive* q) { return q->UhdmType() == uhdmudp; });
        if (pos != kNoSvObject)
          prim = static_cast<udp*>((*m_svBind->Primitives())[pos]);
      }
      if (sv || prim) {
        free.erase(it);
        break;
      }
    }
  }

  // Moves the instance of kSvBindModule at `pos` under the unit being
  // built, as `label`.
  void moveSvModule(module_inst* sv, size_t pos, const std::string& label,
                    const std::string& fullName) {
    FullNameRenamer renamer(std::string(sv->VpiFullName()), fullName);
    renamer.listenAny(sv);
    m_svModuleIndex.rename(sv->VpiName(), label, pos);
    sv->VpiName(label);
    sv->VpiFullName(fullName);
    sv->VpiTop(false);
    sv->Instance(m_curModule);
  }

  // The SystemVerilog binds onto the entity `e`, added to its instance `m`
  // when the bind names no instance or names this one (by its label, or a
  // trailing part of its path): each bound module is requested as an
  // instance VHDL makes, and its actuals are read in the entity's scope.
  void buildSvBinds(const EntityInfo& e, VScope& sc, module_inst* m) {
    for (size_t bi = 0; bi < m_svBinds.size(); bi++) {
      const SvBind& b = m_svBinds[bi];
      if (lower(b.target) != e.name) continue;
      if (!b.instances.empty()) {
        const std::string full = lower(sc.fullName);
        auto names = [&](const std::string& inst) {
          const std::string want = lower(inst);
          return full == want || (full.size() > want.size() &&
                                  full.compare(full.size() - want.size(),
                                               want.size(), want) == 0 &&
                                  full[full.size() - want.size() - 1] == '.');
        };
        bool hit = false;
        for (const std::string& inst : b.instances)
          if (names(inst)) {
            m_svBindHits[bi].insert(lower(inst));
            hit = true;
          }
        if (!hit) continue;
      }
      SvRequest r;
      r.module = b.module;
      r.params = b.params;
      const std::string key = r.key();
      m_requests.push_back(std::move(r));
      if (m_probe || m_svInstances == nullptr || m_svBind == nullptr) continue;
      const PathId fileId =
          FileSystem::getInstance()->toPathId(b.file, m_symbols);
      auto reportBind = [&](ErrorDefinition::ErrorType type,
                            const std::string& text, uint32_t line = 0,
                            uint16_t column = 0) {
        Location l(fileId, line ? line : b.line, line ? column : b.column,
                   m_symbols->registerSymbol(text));
        Error err(type, l);
        m_errors->addError(err);
      };
      module_inst* sv = nullptr;
      udp* prim = nullptr;
      size_t pos = kNoSvObject;
      takeSvObject(key, sv, prim, pos);
      if (sv == nullptr || sv->VpiDefName().find("::") != std::string::npos)
        continue;  // SystemVerilog reported the undefined module
      if (b.unsupportedPort)
        reportBind(ErrorDefinition::UHDM_UNSUPPORTED_STMT,
                   StrCat("bind ", b.target, " ", b.module, " ", b.name));
      moveSvModule(sv, pos, b.name, sc.fullName + "." + b.name);
      sv->VpiFile(b.file);
      sv->VpiLineNo(b.line);
      sv->VpiColumnNo(b.column);
      sv->VpiEndLineNo(b.endLine);
      sv->VpiEndColumnNo(b.endColumn);
      auto plainName = [](const std::string& x) {
        if (x.empty() || !std::isalpha(static_cast<unsigned char>(x[0])))
          return false;
        for (char ch : x)
          if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '_')
            return false;
        return true;
      };
      auto connect = [&](port* p, const SvBindPort& bp) {
        expr* x = nullptr;
        if (plainName(bp.actual)) {
          const std::vector<Sym>* syms = sc.findAll(lower(bp.actual));
          if (syms == nullptr || syms->empty() ||
              syms->front().obj == nullptr) {
            reportBind(ErrorDefinition::UHDM_UNDECLARED_IDENTIFIER, bp.actual,
                       bp.line, bp.column);
            return;
          }
          ref_obj* r = refTo(lower(bp.actual), &syms->front(), nullptr, sc);
          if (syms->front().ts) r->Typespec(refTs(syms->front().ts, r));
          r->VpiFile(b.file);
          r->VpiLineNo(bp.line ? bp.line : b.line);
          r->VpiColumnNo(bp.line ? bp.column : b.column);
          x = r;
        } else {
          // A select, a field, a concatenation or a constant: VHDL text,
          // read as an expression of the entity where the bind writes it.
          VP::ExpressionContext* e =
              parseExpression(bp.actual, bp.line, bp.column);
          if (e == nullptr) {
            reportBind(ErrorDefinition::UHDM_UNSUPPORTED_EXPR, bp.actual,
                       bp.line, bp.column);
            return;
          }
          const std::string savedFile = m_file;
          m_file = b.file;
          x = buildExpr(e, sc);
          m_file = savedFile;
          if (x == nullptr) return;
        }
        x->VpiParent(p);
        p->High_conn(x);
      };
      if (sv->Ports()) {
        size_t index = 0;
        for (const SvBindPort& bp : b.ports) {
          if (bp.formal == "*") {
            // .*: each port not connected otherwise, to the object of its
            // name.
            for (port* p : *sv->Ports()) {
              if (p->High_conn()) continue;
              const std::vector<Sym>* syms = sc.findAll(lower(p->VpiName()));
              if (syms && !syms->empty() && syms->front().obj) {
                SvBindPort implicit;
                implicit.actual = std::string(p->VpiName());
                implicit.line = bp.line;
                implicit.column = bp.column;
                connect(p, implicit);
              }
            }
            continue;
          }
          port* p = nullptr;
          if (bp.formal.empty()) {
            if (index < sv->Ports()->size()) p = sv->Ports()->at(index);
            ++index;
          } else {
            for (port* q : *sv->Ports())
              if (q->VpiName() == bp.formal) p = q;
          }
          if (p == nullptr) {
            reportBind(ErrorDefinition::ELAB_UNKNOWN_PORT,
                       StrCat(b.module, ".", bp.formal), bp.line, bp.column);
            continue;
          }
          if (!bp.actual.empty()) connect(p, bp);
        }
      }
      addModule(m, sv);
    }
  }

  // A user-defined primitive: its terminals are its header's ports, in order,
  // the output first (LRM 29.3).
  template <class C>
  bool instantiateUdp(VP::Component_instantiation_statementContext* ci,
                      udp* prim, size_t pos,
                      VP::Component_declarationContext* comp, const Formals& f,
                      const std::string& label, VScope& sc, C* cont) {
    const udp_defn* def = prim->Udp_defn();
    if (def == nullptr || def->Io_decls() == nullptr) return false;
    std::vector<std::string> terms;
    for (const io_decl* io : *def->Io_decls())
      terms.push_back(lower(io->VpiName()));
    m_svUdpIndex.rename(prim->VpiName(), label, pos);
    prim->VpiName(label);
    prim->VpiFullName(sc.fullName + "." + label);
    VectorOfprim_term* pts = s.MakePrim_termVec();
    if (ci->port_map_aspect()) {
      const std::vector<std::string>& formals = comp ? f.ports : terms;
      for (auto& [formal, ae] :
           associate(ci->port_map_aspect()->association_list(), formals)) {
        auto it = std::find(terms.begin(), terms.end(), formal);
        if (it == terms.end()) {
          unsupported(ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
          continue;
        }
        expr* x = buildActual(ae->actual_part(), sc);
        if (x == nullptr) continue;  // open
        prim_term* pt = loc(s.MakePrim_term(), ae);
        const int32_t index = static_cast<int32_t>(it - terms.begin());
        pt->VpiTermIndex(index);
        pt->VpiDirection(index == 0 ? vpiOutput : vpiInput);
        pt->VpiParent(prim);
        x->VpiParent(pt);
        pt->Expr(x);
        pts->push_back(pt);
      }
    }
    std::sort(pts->begin(), pts->end(),
              [](const prim_term* a, const prim_term* b) {
                return a->VpiTermIndex() < b->VpiTermIndex();
              });
    prim->Prim_terms(pts);
    loc(prim, ci);
    prim->VpiParent(cont);
    if (cont->Primitives() == nullptr) cont->Primitives(s.MakePrimitiveVec());
    cont->Primitives()->push_back(prim);
    return true;
  }

  // The architecture `entity lib.e(a)` names, if it names one.  The parser
  // reads `(a)` as the last part of the name -- an association list of one
  // element -- and the grammar's own `( identifier )` never matches.
  static std::string architectureOf(VP::NameContext* n,
                                    VP::IdentifierContext* id) {
    if (id != nullptr) return idOf(id);
    if (n == nullptr || n->association_list() == nullptr) return "";
    const std::vector<VP::Association_elementContext*> ae =
        n->association_list()->association_element();
    if (ae.size() != 1 || ae[0]->formal_part() != nullptr) return "";
    const std::string text = ae[0]->getText();
    const bool simple =
        !text.empty() && std::isalpha(static_cast<unsigned char>(text[0])) &&
        std::all_of(text.begin(), text.end(), [](unsigned char ch) {
          return std::isalnum(ch) || ch == '_';
        });
    return simple ? lower(text) : "";
  }

  // The index ranges the actuals give the ports of the unit being
  // instantiated, by port.
  using PortBounds = std::map<std::string, std::pair<int64_t, int64_t>>;
  const PortBounds* m_portBounds = nullptr;

  // A one-dimensional array of bits or std_ulogic with no index range.
  static bool unconstrainedVector(const typespec* ts) {
    if (ts == nullptr) return false;
    if (any_cast<const logic_typespec*>(ts) == nullptr &&
        any_cast<const bit_typespec*>(ts) == nullptr)
      return false;
    const VectorOfrange* rs = rangesOf(ts);
    if (rs != nullptr && !rs->empty()) return false;
    const std::string name = lower(ts->VpiName());
    return isLogicVector(name) || name == "bit_vector";
  }

  // A composite type that leaves an index range to the object: an array
  // without one, or an array or a record with an element of such a type.
  static bool partlyUnconstrained(const typespec* ts, int depth = 0) {
    if (ts == nullptr || depth > 8) return false;
    if (unconstrainedVector(ts)) return true;
    if (const array_typespec* at = any_cast<const array_typespec*>(ts)) {
      if (at->Ranges() == nullptr || at->Ranges()->empty()) return true;
      return at->Elem_typespec() &&
             partlyUnconstrained(at->Elem_typespec()->Actual_typespec(),
                                 depth + 1);
    }
    if (const struct_typespec* st = any_cast<const struct_typespec*>(ts)) {
      if (st->Members())
        for (const typespec_member* m : *st->Members())
          if (m->Typespec() &&
              partlyUnconstrained(m->Typespec()->Actual_typespec(), depth + 1))
            return true;
    }
    return false;
  }

  // A type every index range of which is there and static: what an object
  // of it gives a port, in whatever region the port is read.
  static bool staticallyBounded(const typespec* ts, int depth = 0) {
    if (ts == nullptr || depth > 8 || partlyUnconstrained(ts)) return false;
    if (const VectorOfrange* rs = rangesOf(ts)) {
      for (const range* r : *rs) {
        int64_t v = 0;
        if (!constValue(r->Left_expr(), v) || !constValue(r->Right_expr(), v))
          return false;
      }
    }
    if (const array_typespec* at = any_cast<const array_typespec*>(ts)) {
      const typespec* et = at->Elem_typespec()
                               ? at->Elem_typespec()->Actual_typespec()
                               : nullptr;
      // An element that is no composite has no range to give.
      return et == nullptr || !composite(et) ||
             staticallyBounded(et, depth + 1);
    }
    if (const struct_typespec* st = any_cast<const struct_typespec*>(ts)) {
      if (st->Members())
        for (const typespec_member* m : *st->Members()) {
          const typespec* mt =
              m->Typespec() ? m->Typespec()->Actual_typespec() : nullptr;
          if (mt && composite(mt) && !staticallyBounded(mt, depth + 1))
            return false;
        }
    }
    return true;
  }

  // An array, a vector or a record.
  static bool composite(const typespec* ts) {
    if (any_cast<const array_typespec*>(ts) ||
        any_cast<const struct_typespec*>(ts))
      return true;
    const VectorOfrange* rs = rangesOf(ts);
    return (rs && !rs->empty()) || unconstrainedVector(ts);
  }

  // The type a port or generic declared of the type `decl` has when its
  // actual is an object of the subtype `actual` (LRM 6.5.6.3): the actual's,
  // where `decl` leaves an index range open and the actual is of a fully
  // constrained subtype of the same type.  `decl` otherwise.
  static typespec* constrainedByActual(typespec* decl, typespec* actual) {
    if (decl == nullptr || actual == nullptr || decl == actual) return decl;
    if (decl->UhdmType() != actual->UhdmType() || decl->VpiName().empty() ||
        lower(decl->VpiName()) != lower(actual->VpiName()))
      return decl;
    if (!partlyUnconstrained(decl) || !staticallyBounded(actual)) return decl;
    return actual;
  }

  // The subtypes of the actuals of a port map that are whole objects, by
  // formal: what a port of an unconstrained type is constrained by.
  using PortTypes = std::map<std::string, typespec*>;
  const PortTypes* m_portTypes = nullptr;
  // The ports the instance being elaborated associates, as a whole, piece
  // by piece or converted: any other input takes its default.
  const std::set<std::string>* m_associated = nullptr;
  // The defaults of the input ports named here, for the instance being
  // elaborated to take the pieces it leaves open from.
  std::map<std::string, expr*>* m_pieceDefaults = nullptr;
  PortTypes actualTypes(VP::Association_listContext* al,
                        const std::vector<std::string>& formals, VScope& sc) {
    PortTypes out;
    if (al == nullptr) return out;
    size_t pos = 0;
    for (VP::Association_elementContext* ae : al->association_element()) {
      std::string formal;
      if (VP::Formal_partContext* fp = ae->formal_part()) {
        if (fp->name().size() != 1 || fp->LPAREN() ||
            fp->name(0)->name() != nullptr ||
            fp->name(0)->name_literal() == nullptr)
          continue;
        formal = idOf(fp->name(0));
      } else if (pos < formals.size()) {
        formal = formals[pos++];
      } else {
        continue;
      }
      VP::Actual_partContext* ap = ae->actual_part();
      VP::Actual_designatorContext* ad =
          (ap && ap->name() == nullptr) ? ap->actual_designator() : nullptr;
      VP::NameContext* n =
          (ad && ad->expression()) ? bareName(ad->expression()) : nullptr;
      if (n == nullptr || n->name() != nullptr ||
          n->name_literal() == nullptr ||
          n->name_literal()->identifier() == nullptr)
        continue;
      const Sym* sy = sc.find(idOf(n));
      if (sy && sy->kind == Sym::Object && sy->ts) out[formal] = sy->ts;
    }
    return out;
  }

  // The static index range of an actual that is an object, an element of
  // one, or a slice with static bounds.
  bool actualBounds(VP::Actual_partContext* ap, VScope& sc, int64_t& l,
                    int64_t& r) {
    if (ap == nullptr || ap->name() != nullptr) return false;
    VP::Actual_designatorContext* ad = ap->actual_designator();
    VP::NameContext* n =
        (ad && ad->expression()) ? bareName(ad->expression()) : nullptr;
    if (n == nullptr) return false;
    std::vector<VP::NameContext*> chain;
    nameChain(n, chain);
    if (chain[0]->name_literal() == nullptr ||
        chain[0]->name_literal()->identifier() == nullptr)
      return false;
    if (VP::Name_slice_partContext* sl = chain.back()->name_slice_part()) {
      if (sl->explicit_range() == nullptr) return false;
      const range* rg = buildExplicitRange(sl->explicit_range(), sc);
      return rg && constValue(rg->Left_expr(), l) &&
             constValue(rg->Right_expr(), r);
    }
    const typespec* ts = nullptr;
    if (chain.size() == 1) {
      const Sym* sy = sc.find(idOf(chain[0]->name_literal()->identifier()));
      if (sy == nullptr || sy->kind != Sym::Object) return false;
      ts = sy->ts;
    } else {
      ts = selectedType(n, sc);
    }
    const VectorOfrange* rs = rangesOf(ts);
    return rs && rs->size() == 1 && rangeBounds(ts, l, r);
  }

  // `entity "e"` or `component "c"`, as declared.
  static std::string unitDescription(Ctx* decl) {
    if (auto* e = dynamic_cast<VP::Entity_declarationContext*>(decl))
      return StrCat("entity \"", e->identifier(0)->getText(), "\"");
    if (auto* c = dynamic_cast<VP::Component_declarationContext*>(decl))
      return StrCat("component \"", c->identifier(0)->getText(), "\"");
    return "";
  }

  // A report on a binding indication, located in the file it is written
  // in: a configuration declaration's may be another than the instance's.
  void reportOnBinding(const VScope::Binding* binding, Ctx* c,
                       ErrorDefinition::ErrorType type, const std::string& text,
                       const std::string& key) {
    const std::string savedFile = m_file;
    const PathId savedFileId = m_fileId;
    if (binding && binding->fromConfig && !binding->file.empty()) {
      m_file = binding->file;
      m_fileId = binding->fileId;
    }
    report(c, type, text, key);
    m_file = savedFile;
    m_fileId = savedFileId;
  }

  // A named association whose formal is none of the generics, or ports, of
  // the unit declared by `decl` (LRM 6.5.7.1): reported, and true.
  bool noFormal(VP::Association_elementContext* ae, const std::string& formal,
                const std::vector<std::string>& formals, bool generic,
                Ctx* decl, const VScope::Binding* binding) {
    if (ae->formal_part() == nullptr || formal.empty() || decl == nullptr ||
        std::find(formals.begin(), formals.end(), formal) != formals.end())
      return false;
    reportOnBinding(binding, ae, ErrorDefinition::ELAB_NO_FORMAL,
                    StrCat(generic ? "generic \"" : "port \"",
                           ae->formal_part()->name(0)->getText(), "\" in ",
                           unitDescription(decl)),
                    formal);
    return true;
  }

  // The generics without a default that an instance leaves without an
  // actual (LRM 6.5.6.2): those of the unit it instantiates, which its
  // generic map must associate; and, for a component, those of the entity
  // it is bound to that neither the binding's generic map nor a generic of
  // the component of the same name gives a value -- unless `rebindings`, a
  // configuration declaration binding the instance again.  Each reported
  // once, the entity's at the binding, where GHDL reports them.  True when
  // there is one.
  bool noGenericActual(
      VP::Component_instantiation_statementContext* ci,
      VP::Component_declarationContext* comp, const EntityInfo& ent,
      const std::set<std::string>& actualLocals,
      const std::map<std::string, GenericActual>& generics, bool rebound,
      const std::multimap<std::string, std::string>& genericOf,
      const std::vector<
          std::pair<std::string, VP::Association_elementContext*>>& boundExpr,
      const VScope::Binding* binding, bool rebindings) {
    bool missing = false;
    Ctx* const unitDecl = comp ? static_cast<Ctx*>(comp) : ent.ctx;
    VP::Interface_listContext* const own =
        genericList(comp ? comp->generic_clause() : ent.ctx->generic_clause());
    for (const auto& [key, text] : genericsWithoutDefault(own)) {
      if (actualLocals.count(key) != 0) continue;
      report(ci, ErrorDefinition::ELAB_NO_GENERIC_ACTUAL,
             StrCat("\"", text, "\" of ", unitDescription(unitDecl)), key);
      missing = true;
    }
    if (comp == nullptr || rebindings) return missing;
    std::vector<std::string> locals;
    interfaceNames(own, locals);
    for (const auto& [key, text] :
         genericsWithoutDefault(genericList(ent.ctx->generic_clause()))) {
      if (generics.count(key) != 0) continue;
      bool given = false;
      if (rebound) {
        for (const auto& [local, formal] : genericOf)
          given = given || formal == key;
        for (const auto& [formal, ae] : boundExpr)
          given = given || formal == key;
      } else {
        // The default binding: the component's generic of that name, which
        // has a value, or is reported above.
        given = std::find(locals.begin(), locals.end(), key) != locals.end();
      }
      if (given) continue;
      reportOnBinding(binding,
                      (binding && binding->bi) ? static_cast<Ctx*>(binding->bi)
                                               : static_cast<Ctx*>(ci),
                      ErrorDefinition::ELAB_NO_GENERIC_ACTUAL,
                      StrCat("\"", text, "\" of ", unitDescription(ent.ctx)),
                      key);
      missing = true;
    }
    return missing;
  }

  template <class C>
  void buildInstance(VP::Component_instantiation_statementContext* ci,
                     const std::string& label, VScope& sc, C* cont) {
    VP::Instantiated_unitContext* iu = ci->instantiated_unit();
    std::string unitName = typeMarkName(iu->name());
    // The library of `entity lib.e`; "" for a name without one.
    std::string unitLib =
        iu->KW_ENTITY() ? libraryPrefix(iu->name(), sc) : std::string();
    VP::Component_declarationContext* comp = nullptr;
    if (!iu->KW_ENTITY() && !iu->KW_CONFIGURATION()) {
      if (const std::vector<Sym>* syms = sc.findAll(unitName))
        for (const Sym& sy : *syms)
          if (sy.kind == Sym::Component) comp = sy.comp;
      // An alias of a component (`alias c_a is c;`) denotes the component:
      // its default binding is the entity of the component's own name (LRM
      // 7.3.3), and a specification of the component binds the instance.
      if (comp) unitName = idOf(comp->identifier(0));
    }
    const std::string unitNameAsWritten = unitName;
    // The unit's name as the source designates it, for a report.
    std::string unitText = iu->name()->getText();
    std::string archName =
        iu->KW_ENTITY() ? architectureOf(iu->name(), iu->identifier()) : "";
    // The configuration the instance is elaborated under, if any.
    const VConfig* config = nullptr;
    if (iu->KW_CONFIGURATION()) {
      // The entity and the architecture the configuration is of.
      auto cit = m_configs.find(unitName);
      if (cit == m_configs.end()) {
        unsupported(ci, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
        return;
      }
      unitName = cit->second.entity;
      unitLib = cit->second.library;
      unitText = unitName;
      archName = cit->second.arch;
      config = &cit->second;
    }
    VP::Generic_map_aspectContext* bindGenerics = nullptr;
    VP::Port_map_aspectContext* bindPorts = nullptr;
    // A report on the binding: where the binding is written, which for a
    // configuration declaration's is another file than the instance's.
    const VScope::Binding* binding = nullptr;
    auto unsupportedBinding = [&](Ctx* c) {
      const std::string savedFile = m_file;
      const PathId savedFileId = m_fileId;
      if (binding && binding->fromConfig && !binding->file.empty()) {
        m_file = binding->file;
        m_fileId = binding->fileId;
      }
      unsupported(c, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
      m_file = savedFile;
      m_fileId = savedFileId;
    };
    if (!iu->KW_ENTITY() && !iu->KW_CONFIGURATION()) {
      // A configuration specification binds the instance (LRM 7.3); without
      // one, the default binding: the entity of the component's name.
      if (const VScope::Binding* b = findBinding(sc, label, unitName)) {
        binding = b;
        VP::Entity_aspectContext* ea = b->bi ? b->bi->entity_aspect() : nullptr;
        if (ea && ea->KW_OPEN()) return;  // unbound: no instance
        // A binding to a configuration is not read: report, not the
        // default binding.
        // Without an entity aspect, the default binding and these maps.
        if (ea && ea->KW_CONFIGURATION()) {
          auto cit = m_configs.find(typeMarkName(ea->name()));
          if (cit == m_configs.end()) {
            unsupportedBinding(b->bi);
            return;
          }
          unitName = cit->second.entity;
          unitLib = cit->second.library;
          unitText = unitName;
          archName = cit->second.arch;
          config = &cit->second;
        } else if (ea) {
          unitName = typeMarkName(ea->name());
          unitLib = libraryPrefix(ea->name(), sc);
          unitText = ea->name()->getText();
          archName = architectureOf(ea->name(), ea->identifier());
        }
        if (b->bi) {
          bindGenerics = b->bi->generic_map_aspect();
          bindPorts = b->bi->port_map_aspect();
        }
      }
      // The block configuration a component configuration nests: of the
      // architecture bound, whichever specification binds it.
      if (config == nullptr)
        if (const VConfig* nested = nestedConfig(sc, label, unitNameAsWritten))
          if (nested->entity == unitName &&
              (archName.empty() || archName == nested->arch)) {
            config = nested;
            archName = nested->arch;
          }
    }
    EntityInfo* ent = findEntity(unitName, unitLib);
    // The binding's own maps associate the entity's formals with the
    // component's locals: the instance's maps, written over the locals,
    // are renamed through them.  An actual is one local -- a generic used
    // once, a port any number of times -- or a value that names none.
    std::multimap<std::string, std::string> genericOf, portOf;
    // Entity generics and ports the binding sets to a value of its own.
    std::map<std::string, GenericActual> boundValue;
    std::vector<std::pair<std::string, VP::Association_elementContext*>>
        boundPort;
    // Entity generics the binding sets to an expression over the
    // component's generics (`generic map (g => 2 * n)`, or one local given
    // to two formals): its value where the locals have the values this
    // instance gives them.
    std::vector<std::pair<std::string, VP::Association_elementContext*>>
        boundExpr;
    // A generic map, of the instance or of its binding, names a generic the
    // unit does not have: reported, and that is the error of the instance.
    bool badGenericMap = false;
    // The entity's interface is checked only when it is surely the one the
    // instance designates: not one of several of that name in as many
    // libraries.
    const bool entityKnown = ent != nullptr;
    // A binding to a SystemVerilog module: its generic map gives the
    // module's parameters (see svRequest).  (The probe has no SystemVerilog
    // design to look the module up in, and reports nothing.)
    const bool svBound = ent == nullptr && (bindGenerics || bindPorts) &&
                         (m_probe || svUnitExists(unitName));
    if ((bindGenerics || bindPorts) && !svBound) {
      bool ok = ent != nullptr && comp != nullptr;
      const Formals ef =
          ok ? formalsOf(ent->ctx->generic_clause(), ent->ctx->port_clause())
             : Formals();
      const Formals cf =
          ok ? formalsOf(comp->generic_clause(), comp->port_clause())
             : Formals();
      auto renames = [&](VP::Association_listContext* al,
                         const std::vector<std::string>& formals,
                         const std::vector<std::string>& locals,
                         std::multimap<std::string, std::string>& out) {
        for (auto& [formal, ae] : associate(al, formals)) {
          if (entityKnown && noFormal(ae, formal, formals, &out == &genericOf,
                                      ent->ctx, binding)) {
            badGenericMap = badGenericMap || &out == &genericOf;
            continue;
          }
          VP::Actual_designatorContext* ad =
              ae->actual_part() ? ae->actual_part()->actual_designator()
                                : nullptr;
          if (ad && ad->KW_OPEN()) continue;
          VP::NameContext* nm =
              (ad && ad->expression() && ae->actual_part()->name() == nullptr)
                  ? bareName(ad->expression())
                  : nullptr;
          const std::string local =
              (nm && nm->name_literal() && nm->name_literal()->identifier())
                  ? idOf(nm)
                  : "";
          const bool isGeneric = &out == &genericOf;
          if (!formal.empty() && !local.empty() &&
              (!isGeneric || !out.count(local)) &&
              std::find(locals.begin(), locals.end(), local) != locals.end()) {
            out.emplace(local, formal);
          } else if (!formal.empty() && ad && ad->expression() &&
                     ae->actual_part()->name() == nullptr &&
                     namesNoneOf(ad->expression(), locals)) {
            // A value that names no local: the entity's generic, or port, is
            // that.
            if (isGeneric)
              boundValue[formal] = genericActual(GenericKind::Constant, ae, sc);
            else
              boundPort.emplace_back(formal, ae);
          } else if (isGeneric && !formal.empty() && ad && ad->expression() &&
                     ae->actual_part()->name() == nullptr) {
            boundExpr.emplace_back(formal, ae);
          } else {
            ok = false;
          }
        }
      };
      if (ok && bindGenerics)
        renames(bindGenerics->association_list(), ef.generics, cf.generics,
                genericOf);
      if (ok && bindPorts)
        renames(bindPorts->association_list(), ef.ports, cf.ports, portOf);
      if (!ok) {
        unsupportedBinding(bindPorts ? static_cast<Ctx*>(bindPorts)
                                     : bindGenerics);
        return;
      }
    }
    const bool rebound = bindGenerics || bindPorts;
    // The instance of a component associates the component's own generics
    // and ports (LRM 11.7.1): a positional actual goes by their order, not
    // by the order of the entity the component is bound to, which the
    // default binding matches by name.
    Formals f = comp ? formalsOf(comp->generic_clause(), comp->port_clause())
                     : (ent ? formalsOf(ent->ctx->generic_clause(),
                                        ent->ctx->port_clause())
                            : Formals());
    if (m_elab && ent == nullptr &&
        instantiateSv(ci, unitName, comp, f, label, sc, cont,
                      svBound ? bindGenerics : nullptr,
                      svBound ? bindPorts : nullptr))
      return;
    // A unit that is neither a VHDL entity nor a SystemVerilog module or
    // primitive: reported once, as SystemVerilog reports an undefined
    // module, and kept as a reference to the unknown unit.
    class MissingGuard {
     public:
      explicit MissingGuard(bool& flag) : m_flag(flag) {}
      ~MissingGuard() { m_flag = false; }
      MissingGuard(const MissingGuard&) = delete;
      MissingGuard& operator=(const MissingGuard&) = delete;

     private:
      bool& m_flag;
    } missingGuard(m_unitMissing);
    m_unitMissing = ent == nullptr && !svUnitExists(unitName);
    if (m_unitMissing) reportMissingUnit(iu, unitText);

    // Generic actuals: folded in the instantiating scope.
    const bool unknownUnit = ent == nullptr && comp == nullptr;
    std::map<std::string, GenericActual> generics;
    VP::Interface_listContext* const genericIl =
        genericList(ent ? ent->ctx->generic_clause()
                        : (comp ? comp->generic_clause() : nullptr));
    const std::map<std::string, GenericKind> kinds = genericKinds(genericIl);
    // Generics associated piece by piece: assembled with the generic's type.
    Partials genericPieces;
    // The values the instance gives the component's generics, for the
    // expressions of the binding that name them.
    std::map<std::string, GenericActual> localValue;
    std::map<std::string, VP::Association_elementContext*> localActual;
    // The generics the instance associates, open or not; and with an
    // actual.
    std::set<std::string> associatedLocals;
    std::set<std::string> actualLocals;
    Ctx* const unitDecl =
        comp ? static_cast<Ctx*>(comp) : (entityKnown ? ent->ctx : nullptr);
    if (ci->generic_map_aspect()) {
      for (auto& [local, ae] :
           associate(ci->generic_map_aspect()->association_list(), f.generics,
                     unknownUnit, unknownUnit ? nullptr : &genericPieces)) {
        if (!unknownUnit &&
            noFormal(ae, local, f.generics, true, unitDecl, nullptr)) {
          badGenericMap = true;
          continue;
        }
        associatedLocals.insert(local);
        if (ae->actual_part() && ae->actual_part()->actual_designator() &&
            !ae->actual_part()->actual_designator()->KW_OPEN())
          actualLocals.insert(local);
        std::string formal = local;
        if (!boundExpr.empty() && !local.empty() && ae->actual_part() &&
            ae->actual_part()->actual_designator() &&
            !ae->actual_part()->actual_designator()->KW_OPEN()) {
          localValue[local] = genericActual(GenericKind::Constant, ae, sc);
          localActual[local] = ae;
        }
        if (bindGenerics) {
          auto r = genericOf.find(local);
          if (r == genericOf.end()) continue;  // a local the entity lacks
          formal = r->second;
        }
        VP::Actual_designatorContext* ad =
            ae->actual_part() ? ae->actual_part()->actual_designator()
                              : nullptr;
        if (ad == nullptr || ad->KW_OPEN()) continue;
        auto k = kinds.find(formal);
        GenericActual ga = genericActual(
            k == kinds.end() ? GenericKind::Constant : k->second, ae, sc);
        if ((k == kinds.end() || k->second == GenericKind::Constant) &&
            !ga.hasValue && ad->expression() &&
            ae->actual_part()->name() == nullptr) {
          ga.init = ad->expression();
          ga.initScope = &sc;
        }
        if (!formal.empty()) generics[formal] = ga;
      }
    }
    for (auto& [local, els] : genericPieces) {
      std::string formal = local;
      if (bindGenerics) {
        auto r = genericOf.find(local);
        if (r == genericOf.end()) continue;  // a local the entity lacks
        formal = r->second;
      }
      GenericActual ga;
      ga.pieces = els;
      ga.piecesScope = &sc;
      generics[formal] = ga;
    }
    for (const auto& [local, els] : genericPieces) {
      associatedLocals.insert(local);
      actualLocals.insert(local);
    }
    // A generic of the component the instance leaves unassociated has the
    // default the component declares for it, and the entity's generic it
    // is bound to takes that value (LRM 6.5.6.2, 7.3.3): `generic (n :
    // integer := 4)` in the component gives n = 4 to an entity that
    // declares no default.  Only a default that is static where the
    // component is declared is read; any other leaves the entity's own.
    std::vector<std::string> entityGenerics;
    if (ent && comp && genericIl) interfaceNames(genericIl, entityGenerics);
    if (!entityGenerics.empty())
      if (VP::Interface_listContext* gl = genericList(comp->generic_clause()))
        for (VP::Interface_elementContext* ie : gl->interface_element()) {
          VP::Interface_object_declarationContext* o =
              ie->interface_declaration()->interface_object_declaration();
          // (A generic with no class is a constant, whatever rule parses it.)
          VP::Conditional_expressionContext* init = nullptr;
          if (o && o->interface_constant_declaration()) {
            init =
                o->interface_constant_declaration()->conditional_expression();
          } else if (o && o->interface_signal_declaration()) {
            init = o->interface_signal_declaration()->conditional_expression();
          }
          if (init == nullptr || init->expression().size() != 1) continue;
          for (VP::IdentifierContext* id : interfaceIds(ie)) {
            const std::string local = idOf(id);
            std::string formal = local;
            if (bindGenerics) {
              auto r = genericOf.find(local);
              if (r == genericOf.end()) continue;
              formal = r->second;
            }
            // A constant generic of the entity (`kinds` names the others).
            if (associatedLocals.count(local) != 0 ||
                generics.count(formal) != 0 || kinds.count(formal) != 0 ||
                std::find(entityGenerics.begin(), entityGenerics.end(),
                          formal) == entityGenerics.end())
              continue;
            GenericActual ga;
            VP::ExpressionContext* x = init->expression(0);
            if (evalStatic(x, sc, ga.value)) {
              ga.hasValue = true;
            } else if (evalString(x, sc, ga.str)) {
              ga.hasStr = true;
              ga.ex = buildExpr(x, sc);
            } else {
              continue;
            }
            generics[formal] = ga;
          }
        }
    defaultSubprogramActuals(genericIl, sc, generics);
    for (const auto& [formal, ga] : boundValue) generics[formal] = ga;
    if (!boundExpr.empty()) {
      // The component's generics, as constants of the value the instance
      // gives each, or of its default.
      VScope csc;
      csc.parent = &sc;
      csc.fullName = sc.fullName + "." + label;
      if (VP::Interface_listContext* gl =
              comp ? genericList(comp->generic_clause()) : nullptr)
        for (VP::Interface_elementContext* ie : gl->interface_element()) {
          VP::Interface_object_declarationContext* o =
              ie->interface_declaration()->interface_object_declaration();
          VP::Conditional_expressionContext* init = nullptr;
          if (o && o->interface_constant_declaration())
            init =
                o->interface_constant_declaration()->conditional_expression();
          else if (o && o->interface_signal_declaration())
            init = o->interface_signal_declaration()->conditional_expression();
          else
            continue;
          for (VP::IdentifierContext* id : interfaceIds(ie)) {
            Sym sy;
            auto g = localValue.find(idOf(id));
            if (g != localValue.end()) {
              sy.hasValue = g->second.hasValue;
              sy.value = g->second.value;
            } else if (init && init->expression().size() == 1) {
              sy.hasValue = evalExpr(init->expression(0), csc, sy.value);
            }
            csc.add(idOf(id), sy);
          }
        }
      for (const auto& [formal, ae] : boundExpr) {
        VP::ExpressionContext* x =
            ae->actual_part()->actual_designator()->expression();
        // One local given to a second formal: the instance's actual again.
        VP::NameContext* nm = bareName(x);
        auto la = (nm && nm->name_literal() && nm->name() == nullptr)
                      ? localActual.find(idOf(nm))
                      : localActual.end();
        if (la != localActual.end()) {
          GenericActual ga =
              genericActual(GenericKind::Constant, la->second, sc);
          VP::Actual_partContext* ap = la->second->actual_part();
          if (!ga.hasValue && ap->actual_designator()->expression() &&
              ap->name() == nullptr) {
            ga.init = ap->actual_designator()->expression();
            ga.initScope = &sc;
          }
          generics[formal] = ga;
          continue;
        }
        GenericActual ga;
        ga.hasValue = evalExpr(x, csc, ga.value);
        // A value that is not static here is not represented.
        if (!ga.hasValue) {
          unsupportedBinding(ae);
          return;
        }
        generics[formal] = ga;
      }
    }
    std::map<std::string, expr*> highConns;
    // In association order; a positional actual of an unknown unit has an
    // empty formal.
    std::vector<std::pair<std::string, expr*>> conns;
    // Ports associated piece by piece: assembled once the instance, and
    // with it the port's range, is elaborated.  The definition's view of the
    // instance leaves them out.
    Partials partial;
    // Output ports whose formal is converted: `f(port) => sig` connects the
    // port to a net of its own type and drives sig with f(net).
    Conversions conv;
    // The index range of each actual that has a static one: an
    // unconstrained port takes it (LRM 6.5.6.3).
    PortBounds portBounds;
    if (ci->port_map_aspect()) {
      for (auto& [local, ae] : associate(
               ci->port_map_aspect()->association_list(), f.ports, unknownUnit,
               (ent || (comp && !rebound) || (unknownUnit && !m_unitMissing))
                   ? &partial
                   : nullptr,
               (unknownUnit || rebound) ? nullptr : &conv)) {
        if (!unknownUnit &&
            noFormal(ae, local, f.ports, false, unitDecl, nullptr))
          continue;
        std::vector<std::string> to{local};
        if (bindPorts) {
          to.clear();  // none: a local the entity lacks
          auto [lo, hi] = portOf.equal_range(local);
          for (auto r = lo; r != hi; ++r) to.push_back(r->second);
        }
        for (const std::string& formal : to) {
          expr* x = buildActual(ae->actual_part(), sc);
          if (x == nullptr) continue;  // open
          if (!formal.empty()) highConns[formal] = x;
          conns.emplace_back(formal, x);
          int64_t bl = 0, br = 0;
          if (m_elab && ent && !formal.empty() &&
              actualBounds(ae->actual_part(), sc, bl, br))
            portBounds[formal] = {bl, br};
        }
      }
      // f(p(1)) => a: a converted piece of the port p, which the pieces of
      // p take in.  The pieces filed under the name of a function that is
      // not a port are all converted pieces, or are left to be reported.
      for (auto it = partial.begin(); it != partial.end();) {
        struct Moved {
          std::string base;
          ConvertedPiece cp;
          VP::Association_elementContext* ae;
        };
        std::vector<Moved> moved;
        bool converted = !unknownUnit && !rebound &&
                         std::find(f.ports.begin(), f.ports.end(), it->first) ==
                             f.ports.end();
        for (VP::Association_elementContext* ae : it->second) {
          if (!converted) break;
          Moved m{{}, {}, ae};
          m.cp.piece =
              convertedPieceOf(ae, f.ports, m.cp.fn, m.base, m.cp.index);
          converted = m.cp.piece != nullptr;
          moved.push_back(std::move(m));
        }
        if (!converted) {
          ++it;
          continue;
        }
        for (Moved& m : moved) {
          m_convertedPieces[m.ae] = std::move(m.cp);
          partial[m.base].push_back(m.ae);
        }
        it = partial.erase(it);
      }
    }
    for (const auto& [formal, ae] : boundPort) {
      expr* x = buildActual(ae->actual_part(), sc);
      if (x == nullptr) continue;
      highConns[formal] = x;
      conns.emplace_back(formal, x);
    }
    // An input of the component left unassociated or open has the default
    // the component declares for it, read where the component is visible.
    // Where the entity declares the same default, which is the rule, the
    // instance reads its own: in its scope the generics the default may
    // name have their values.
    auto entityDefault = [&](const std::string& formal) -> std::string {
      if (ent == nullptr || ent->ctx->port_clause() == nullptr) return "";
      for (VP::Interface_elementContext* ie : ent->ctx->port_clause()
                                                  ->port_list()
                                                  ->interface_list()
                                                  ->interface_element()) {
        VP::Interface_object_declarationContext* o =
            ie->interface_declaration()->interface_object_declaration();
        VP::Interface_signal_declarationContext* sd =
            o ? o->interface_signal_declaration() : nullptr;
        if (sd == nullptr || sd->conditional_expression() == nullptr) continue;
        for (VP::IdentifierContext* id : sd->identifier_list()->identifier())
          if (idOf(id) == formal)
            return lower(sd->conditional_expression()->getText());
      }
      return "";
    };
    if (m_elab && ent && comp && comp->port_clause() && !rebound)
      for (VP::Interface_elementContext* ie : comp->port_clause()
                                                  ->port_list()
                                                  ->interface_list()
                                                  ->interface_element()) {
        VP::Interface_object_declarationContext* o =
            ie->interface_declaration()->interface_object_declaration();
        VP::Interface_signal_declarationContext* sd =
            o ? o->interface_signal_declaration() : nullptr;
        if (sd == nullptr || sd->conditional_expression() == nullptr ||
            sd->mode_view_indication() ||
            (sd->signal_mode() && modeDirection(sd->signal_mode()) != vpiInput))
          continue;
        for (VP::IdentifierContext* id : sd->identifier_list()->identifier()) {
          const std::string formal = idOf(id);
          if (highConns.count(formal) != 0 || partial.count(formal) != 0 ||
              conv.count(formal) != 0 ||
              entityDefault(formal) ==
                  lower(sd->conditional_expression()->getText()))
            continue;
          expr* x = buildConditionalExpr(sd->conditional_expression(), sc);
          if (x == nullptr) continue;
          highConns[formal] = x;
          conns.emplace_back(formal, x);
        }
      }
    // An unconstrained port associated piece by piece has the index range
    // of its pieces.
    // And one of an unconstrained composite type the element subtype of
    // their actuals.
    PortPieceTypes pieceTypes;
    if (m_elab && ent && !bindPorts)
      for (const auto& [formal, els] : partial) {
        int64_t bl = 0, br = 0;
        if (piecesBounds(els, sc, bl, br)) portBounds[formal] = {bl, br};
        pieceTypes[formal] = piecesTypes(els, sc);
      }
    // For an inout port both parts are converted (LRM 6.5.7.1): in
    // `f(port) => g(sig)` the port's value reaches sig through f, and sig's
    // value reaches the port through g.
    if (bindPorts) {
      // The pieces are written over the component's locals too.
      Partials byFormal;
      for (auto& [local, els] : partial) {
        auto r = portOf.find(local);
        if (r != portOf.end()) byFormal[r->second] = std::move(els);
      }
      partial = std::move(byFormal);
    }
    auto convertFormal = [&](const std::string& formal, typespec* nts,
                             typespec* ts, int dir) -> expr* {
      const auto& [fn, ae] = conv.at(formal);
      VP::Actual_partContext* ap = ae->actual_part();
      const bool inout = dir == vpiInout;
      if (inout && (ap == nullptr || ap->name() == nullptr)) {
        unsupported(ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
        return nullptr;
      }
      expr* actual = inout ? buildDesignator(ap->actual_designator(), sc)
                           : buildActual(ap, sc);
      if (actual == nullptr) return nullptr;  // open
      // A VHDL identifier has no double underscore: the name is free.
      const std::string name = label + "__" + formal;
      Sym sy;
      sy.obj = makeNet(name, nts, ae, sc);
      sy.ts = ts;
      addNet(cont, sy.obj);
      sc.add(name, sy);
      cont_assign* a = loc(s.MakeCont_assign(), ae);
      expr* rhs = convert(fn, refTo(name, &sy, ae, sc), ae, sc);
      actual->VpiParent(a);
      rhs->VpiParent(a);
      a->Lhs(actual);
      a->Rhs(rhs);
      addContAssign(cont, a);
      if (inout) {
        cont_assign* b = loc(s.MakeCont_assign(), ae);
        expr* lhs = refTo(name, &sy, ae, sc);
        expr* in = buildActual(ap, sc);
        lhs->VpiParent(b);
        in->VpiParent(b);
        b->Lhs(lhs);
        b->Rhs(in);
        addContAssign(cont, b);
      }
      return refTo(name, &sy, ae, sc);
    };
    // The net an output's piece left open is connected to.
    int openPieces = 0;
    auto openNet = [&](const std::string& formal) {
      return [&, formal](typespec* ts,
                         VP::Association_elementContext* ae) -> expr* {
        // A VHDL identifier has no double underscore: the name is free.
        const std::string name =
            label + "__" + formal + "__open" + std::to_string(openPieces++);
        Sym sy;
        sy.obj = makeNet(name, ts, ae, sc);
        sy.ts = ts;
        addNet(cont, sy.obj);
        sc.add(name, sy);
        return refTo(name, &sy, ae, sc);
      };
    };
    // The net a converted piece of an output is connected to: the actual is
    // driven with its conversion.
    auto convertNet = [&](const std::string& formal) {
      return [&, formal](typespec* ts, VP::Association_elementContext* ae,
                         const std::string& fn) -> expr* {
        expr* actual = buildActual(ae->actual_part(), sc);
        if (actual == nullptr) return nullptr;  // open: reported
        const std::string name =
            label + "__" + formal + "__conv" + std::to_string(openPieces++);
        Sym sy;
        sy.obj = makeNet(name, ts, ae, sc);
        sy.ts = ts;
        addNet(cont, sy.obj);
        sc.add(name, sy);
        cont_assign* a = loc(s.MakeCont_assign(), ae);
        expr* rhs = convert(fn, refTo(name, &sy, ae, sc), ae, sc);
        // A piece of an element type that is not constrained is as wide as
        // the parameter of the conversion.
        const VectorOfrange* rs = rangesOf(ts);
        func_call* fc = any_cast<func_call*>(rhs);
        function* f = fc ? fc->Function() : nullptr;
        io_decl* io = (f && f->Io_decls() && !f->Io_decls()->empty())
                          ? f->Io_decls()->front()
                          : nullptr;
        typespec* its = (io && io->Typespec())
                            ? io->Typespec()->Actual_typespec()
                            : nullptr;
        const VectorOfrange* irs = rangesOf(its);
        if ((rs == nullptr || rs->empty()) && irs && !irs->empty() &&
            any_cast<array_typespec*>(ts) == nullptr)
          if (expr* e = dynamic_cast<expr*>(sy.obj)) e->Typespec(refTs(its, e));
        actual->VpiParent(a);
        rhs->VpiParent(a);
        a->Lhs(actual);
        a->Rhs(rhs);
        addContAssign(cont, a);
        return refTo(name, &sy, ae, sc);
      };
    };
    if (comp && comp->port_clause()) {
      // The component declares the port: its type is known in both views.
      for (VP::Interface_elementContext* ie : comp->port_clause()
                                                  ->port_list()
                                                  ->interface_list()
                                                  ->interface_element()) {
        VP::Interface_object_declarationContext* o =
            ie->interface_declaration()->interface_object_declaration();
        VP::Interface_signal_declarationContext* sd =
            o ? o->interface_signal_declaration() : nullptr;
        if (sd == nullptr) continue;
        for (VP::IdentifierContext* id : sd->identifier_list()->identifier()) {
          auto it = conv.find(idOf(id));
          if (it == conv.end()) continue;
          if (sd->mode_view_indication() || sd->signal_mode() == nullptr ||
              modeDirection(sd->signal_mode()) == vpiInput) {
            unsupported(it->second.second,
                        ErrorDefinition::UHDM_UNSUPPORTED_STMT);
          } else {
            typespec* ts =
                buildInterfaceType(sd->interface_type_indication(), sc);
            typespec* nts =
                intRangeAsVector(ts, sd->interface_type_indication());
            if (expr* x = convertFormal(it->first, nts, ts,
                                        modeDirection(sd->signal_mode()))) {
              highConns[it->first] = x;
              conns.emplace_back(it->first, x);
            }
          }
          conv.erase(it);
        }
      }
    }
    if (ent == nullptr) {
      for (const auto& [formal, fa] : conv)
        unsupported(fa.second, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
      conv.clear();
    }
    if (m_elab && ent == nullptr && comp && comp->port_clause() &&
        !partial.empty()) {
      // A component nothing binds: the port's type is the component's, read
      // with the component's generics at the values this instance gives
      // them.
      VScope csc;
      csc.parent = &sc;
      csc.fullName = sc.fullName + "." + label;
      if (VP::Interface_listContext* gl = genericList(comp->generic_clause()))
        for (VP::Interface_elementContext* ie : gl->interface_element()) {
          VP::Interface_object_declarationContext* o =
              ie->interface_declaration()->interface_object_declaration();
          VP::Conditional_expressionContext* init = nullptr;
          if (o && o->interface_constant_declaration())
            init =
                o->interface_constant_declaration()->conditional_expression();
          else if (o && o->interface_signal_declaration())
            init = o->interface_signal_declaration()->conditional_expression();
          else
            continue;
          for (VP::IdentifierContext* id : interfaceIds(ie)) {
            Sym sy;
            auto g = generics.find(idOf(id));
            if (g != generics.end()) {
              sy.hasValue = g->second.hasValue;
              sy.value = g->second.value;
            } else if (init && init->expression().size() == 1) {
              sy.hasValue = evalExpr(init->expression(0), csc, sy.value);
            }
            csc.add(idOf(id), sy);
          }
        }
      for (VP::Interface_elementContext* ie : comp->port_clause()
                                                  ->port_list()
                                                  ->interface_list()
                                                  ->interface_element()) {
        VP::Interface_object_declarationContext* o =
            ie->interface_declaration()->interface_object_declaration();
        VP::Interface_signal_declarationContext* sd =
            o ? o->interface_signal_declaration() : nullptr;
        if (sd == nullptr || sd->mode_view_indication()) continue;
        for (VP::IdentifierContext* id : sd->identifier_list()->identifier()) {
          auto pit = partial.find(idOf(id));
          if (pit == partial.end()) continue;
          if (sd->signal_mode() &&
              modeDirection(sd->signal_mode()) == vpiOutput) {
            m_openPiece = openNet(pit->first);
            m_convertPiece = convertNet(pit->first);
          }
          if (expr* x = partialHighConn(
                  buildInterfaceType(sd->interface_type_indication(), csc),
                  pit->second, sc))
            conns.emplace_back(pit->first, x);
          m_openPiece = nullptr;
          m_convertPiece = nullptr;
          partial.erase(pit);
        }
      }
      // Pieces of something the component does not declare.
      for (const auto& [formal, els] : partial)
        unsupported(els.front(), ErrorDefinition::UHDM_UNSUPPORTED_STMT);
    }

    // The definition view of an instance of a SystemVerilog module whose
    // interface port is associated member by member: the instance of the
    // interface and the members' assignments, by name.
    if (!m_elab && unknownUnit && !m_unitMissing && !partial.empty())
      if (const module_inst* def =
              svDefinition(isExtendedId(unitName) ? unitName : lower(unitName)))
        for (auto it = partial.begin(); it != partial.end();) {
          const port* p = nullptr;
          if (def->Ports())
            for (const port* q : *def->Ports())
              if (svNameIs(q->VpiName(), it->first)) p = q;
          if (p == nullptr || interfaceOfPort(p) == nullptr) {
            ++it;
            continue;
          }
          if (expr* x = interfaceMemberConn(def, p, nullptr, label, it->second,
                                            sc, cont))
            conns.emplace_back(std::string(p->VpiName()), x);
          it = partial.erase(it);
        }

    // An entity's definition is `<library>@<name>`; a name that designates
    // no entity is a SystemVerilog module, in work.
    const std::string defName =
        ent ? entityKey(ent->library, ent->name) : "work@" + unitName;
    // A generic map that names no formal is the error of this instance:
    // what it leaves without an actual is not reported again.
    // A configuration declaration that binds the instance again, to give
    // the generics it leaves open (incremental binding, LRM 7.3.2.1), is not
    // read: the entity's generics are then not checked.
    bool quiet = badGenericMap;
    if (m_elab && entityKnown && !badGenericMap)
      quiet = noGenericActual(
          ci, comp, *ent, actualLocals, generics, bindGenerics != nullptr,
          genericOf, boundExpr, binding,
          comp && binding && !binding->fromConfig &&
              findBinding(sc, label, unitNameAsWritten, true) != nullptr);
    if (m_elab && ent != nullptr) {
      const ArchInfo* arch = nullptr;
      for (const ArchInfo& a : ent->archs)
        if (archName.empty() || a.name == archName) arch = &a;
      // An entity that instantiates itself without end (a recursive
      // instantiation is bounded by its generics; this one is not).
      if (m_instDepth >= kMaxInstDepth) {
        unsupported(ci, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
        return;
      }
      m_instDepth++;
      m_actualScopes.push_back(&sc);
      m_portBounds = &portBounds;
      m_portPieceTypes = &pieceTypes;
      const PortTypes portTypes =
          (ci->port_map_aspect() && !bindPorts)
              ? actualTypes(ci->port_map_aspect()->association_list(), f.ports,
                            sc)
              : PortTypes();
      m_portTypes = &portTypes;
      m_instConfig = config;
      std::set<std::string> associated;
      for (const auto& [formal, x] : highConns) associated.insert(formal);
      for (const auto& [formal, els] : partial) associated.insert(formal);
      for (const auto& [formal, fa] : conv) associated.insert(formal);
      m_associated = &associated;
      // The ports associated piece by piece: what an input's pieces leave
      // open, or out, is that piece of the port's default.
      std::map<std::string, expr*> pieceDefaults;
      for (const auto& [formal, els] : partial) pieceDefaults[formal] = nullptr;
      m_pieceDefaults = &pieceDefaults;
      if (quiet) m_quietUndecidable++;
      module_inst* child =
          buildModule(*ent, arch, &generics, label, sc.fullName + "." + label);
      if (quiet) m_quietUndecidable--;
      m_actualScopes.pop_back();
      m_instDepth--;
      loc(child, ci);
      child->VhpiCompInstKindP(iu->KW_ENTITY() ? vhpiDirect : vhpiComp);
      if (!iu->KW_ENTITY()) child->VhpiCompNameP(unitName);
      std::set<std::string> usedPieces;
      if (child->Ports()) {
        for (port* p : *child->Ports()) {
          auto it = highConns.find(std::string(p->VpiName()));
          if (it == highConns.end()) {
            auto cit = conv.find(std::string(p->VpiName()));
            if (cit != conv.end()) {
              typespec* ts =
                  p->Typespec() ? p->Typespec()->Actual_typespec() : nullptr;
              if ((p->VpiDirection() != vpiOutput &&
                   p->VpiDirection() != vpiInout) ||
                  ts == nullptr) {
                unsupported(cit->second.second,
                            ErrorDefinition::UHDM_UNSUPPORTED_STMT);
              } else if (expr* x = convertFormal(cit->first, ts, ts,
                                                 p->VpiDirection())) {
                x->VpiParent(p);
                p->High_conn(x);
              }
              continue;
            }
            auto pit = partial.find(std::string(p->VpiName()));
            if (pit == partial.end()) continue;
            typespec* const pts =
                p->Typespec() ? p->Typespec()->Actual_typespec() : nullptr;
            VScope dsc;  // the port's name, for the default's net
            dsc.parent = &sc;
            dsc.fullName = sc.fullName;
            auto dit = pieceDefaults.find(pit->first);
            usedPieces.insert(pit->first);
            if (p->VpiDirection() == vpiOutput || p->Mode_view()) {
              // (Of a port of a mode view, the elements that are outputs.)
              m_openPiece = openNet(pit->first);
              if (p->Mode_view() == nullptr)
                m_convertPiece = convertNet(pit->first);
            } else if (p->VpiDirection() == vpiInput && pts &&
                       dit != pieceDefaults.end() &&
                       any_cast<constant*>(dit->second)) {
              // A net of the port's type holding the default, made when
              // a piece needs it: the piece left open, or not associated
              // at all, is that piece of it.
              const std::string name = label + "__" + pit->first + "__default";
              auto defaultNet = [&, name, dit]() -> any* {
                if (const Sym* have = dsc.find(pit->first);
                    have && have->alias == name)
                  return have->obj;
                Sym sy;
                sy.obj = makeNet(name, pts, ci, sc);
                sy.ts = pts;
                addNet(cont, sy.obj);
                sc.add(name, sy);
                cont_assign* a = loc(s.MakeCont_assign(), ci);
                expr* lhs = refTo(name, &sy, ci, sc);
                lhs->VpiParent(a);
                dit->second->VpiParent(a);
                a->Lhs(lhs);
                a->Rhs(dit->second);
                addContAssign(cont, a);
                sy.alias = name;
                dsc.add(pit->first, sy);
                return sy.obj;
              };
              m_openPieceIsValue = true;
              m_openPiece = [&, defaultNet](
                                typespec*,
                                VP::Association_elementContext* ae) -> expr* {
                defaultNet();
                return buildName(ae->formal_part()->name(0), dsc);
              };
              m_defaultBit = [&, name, defaultNet](int64_t k, Ctx* c) -> expr* {
                bit_select* bs = loc(s.MakeBit_select(), c);
                bs->VpiName(name);
                bs->VpiFullName(sc.fullName + "." + name);
                bs->Actual_group(defaultNet());
                expr* x = intConst(k, c);
                x->VpiParent(bs);
                bs->VpiIndex(x);
                bs->VpiConstantSelect(true);
                return bs;
              };
            }
            if (expr* x =
                    partialHighConn(pts, pit->second, sc, p->Mode_view())) {
              x->VpiParent(p);
              p->High_conn(x);
            }
            m_openPiece = nullptr;
            m_convertPiece = nullptr;
            m_openPieceIsValue = false;
            m_defaultBit = nullptr;
            continue;
          }
          it->second->VpiParent(p);
          p->High_conn(it->second);
        }
      }
      // Pieces of something the entity does not declare.
      for (const auto& [formal, els] : partial)
        if (usedPieces.count(formal) == 0)
          unsupported(els.front(), ErrorDefinition::UHDM_UNSUPPORTED_STMT);
      addModule(cont, child);
      return;
    }
    // A definition, or a unit without an entity: a reference to it.
    ref_module* rm = loc(s.MakeRef_module(), ci);
    rm->VpiName(label);
    rm->VpiDefName(defName);
    VectorOfport* ports = s.MakePortVec();
    for (const auto& [formal, x] : conns) {
      port* p = loc(s.MakePort(), ci);
      p->VpiName(formal);
      x->VpiParent(p);
      p->High_conn(x);
      p->VpiParent(rm);
      ports->push_back(p);
    }
    rm->Ports(ports);
    rm->VpiParent(m_curModule);
    if (m_curModule->Ref_modules() == nullptr)
      m_curModule->Ref_modules(s.MakeRef_moduleVec());
    m_curModule->Ref_modules()->push_back(rm);
  }

  static const io_decl* viewElement(const mode_view* mv,
                                    const std::string& field) {
    if (mv && mv->Io_decls())
      for (const io_decl* io : *mv->Io_decls())
        if (lower(io->VpiName()) == field) return io;
    return nullptr;
  }

  static const typespec* memberType(const typespec* ts,
                                    const std::string& field) {
    const struct_typespec* st = any_cast<const struct_typespec*>(ts);
    if (st && st->Members())
      for (const typespec_member* m : *st->Members())
        if (lower(m->VpiName()) == field)
          return m->Typespec() ? m->Typespec()->Actual_typespec() : nullptr;
    return nullptr;
  }

  // What the selections `chain[1..]` of a port of the view `mv` and the
  // type `ts` select: the view of that subelement (null for an element
  // that has a mode of its own), its direction and its type.  An index
  // selects an element of an array of the record, which has the same view.
  // The direction is 0 when the view does not say.
  static void viewOfPiece(const std::vector<VP::NameContext*>& chain,
                          const mode_view*& mv, int& dir, const typespec*& ts) {
    for (size_t k = 1; k < chain.size(); k++) {
      VP::NameContext* n = chain[k];
      if (n->suffix()) {
        const std::string field = idOf(n->suffix());
        ts = memberType(ts, field);
        if (mv == nullptr) continue;  // inside an element: its mode
        const io_decl* io = viewElement(mv, field);
        if (io == nullptr) {
          mv = nullptr;
          dir = 0;
          return;
        }
        mv = io->Mode_view();
        dir = mv ? viewDirection(mv) : io->VpiDirection();
      } else if (n->association_list()) {
        const array_typespec* at = any_cast<const array_typespec*>(ts);
        ts = (at && at->Elem_typespec())
                 ? at->Elem_typespec()->Actual_typespec()
                 : nullptr;
      }
    }
  }

  // x.field, as a selected name is built.
  expr* fieldOf(expr* x, const std::string& field, const typespec* ts, Ctx* c,
                VScope& sc) {
    hier_path* hp = any_cast<hier_path*>(x);
    if (hp == nullptr) {
      hp = loc(s.MakeHier_path(), c);
      hp->Path_elems(s.MakeAnyVec());
      x->VpiParent(hp);
      hp->Path_elems()->push_back(x);
    }
    ref_obj* f = loc(s.MakeRef_obj(), c);
    f->VpiName(field);
    if (const struct_typespec* st = any_cast<const struct_typespec*>(ts))
      if (st->Members())
        for (typespec_member* m : *st->Members())
          if (lower(m->VpiName()) == field) f->Actual_group(m);
    f->VpiParent(hp);
    hp->Path_elems()->push_back(f);
    std::string full;
    for (any* pe : *hp->Path_elems()) {
      if (!full.empty()) full += ".";
      full += std::string(pe->VpiName());
    }
    hp->VpiName(full);
    hp->VpiFullName(sc.fullName + "." + full);
    return hp;
  }

  // Connects a piece of a block's port of a mode view to its actual: one
  // continuous assignment in the direction `dir` when the piece has one,
  // else one for each element of its view `mv`.  `inner` and `actual`
  // build the two names, once for each assignment.  Reported when an
  // element goes both ways (an inout element), or when the piece is no
  // record the view describes.
  void connectViewPiece(const mode_view* mv, int dir, const typespec* ts,
                        const std::function<expr*()>& inner,
                        const std::function<expr*()>& actual, Ctx* c,
                        gen_scope* gs, VScope& gsc) {
    if (dir == vpiInput || dir == vpiOutput) {
      expr* in = inner();
      expr* ac = actual();
      if (in == nullptr || ac == nullptr) return;
      cont_assign* a = loc(s.MakeCont_assign(), c);
      expr* lhs = dir == vpiInput ? in : ac;
      expr* rhs = dir == vpiInput ? ac : in;
      lhs->VpiParent(a);
      rhs->VpiParent(a);
      a->Lhs(lhs);
      a->Rhs(rhs);
      addContAssign(gs, a);
      return;
    }
    if (mv == nullptr || mv->Io_decls() == nullptr ||
        any_cast<const struct_typespec*>(ts) == nullptr) {
      unsupported(c, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
      return;
    }
    for (const io_decl* io : *mv->Io_decls()) {
      const std::string field = lower(io->VpiName());
      const mode_view* sub = io->Mode_view();
      connectViewPiece(
          sub, sub ? viewDirection(sub) : io->VpiDirection(),
          memberType(ts, field),
          [&]() -> expr* {
            expr* x = inner();
            return x ? fieldOf(x, field, ts, c, gsc) : nullptr;
          },
          [&]() -> expr* {
            expr* x = actual();
            return x ? fieldOf(x, field, ts, c, gsc) : nullptr;
          },
          c, gs, gsc);
    }
  }

  // A block's own interface (LRM 11.2).  A generic is a constant of the
  // block holding its actual; a port is a signal of the block, connected to
  // its actual by a continuous assignment in the direction of its mode.
  // The actuals are written in the enclosing scope `sc`.
  void buildBlockHeader(VP::Block_headerContext* h, VScope& sc, VScope& gsc,
                        gen_scope* gs) {
    const Formals f = formalsOf(h->generic_clause(), h->port_clause());
    if (VP::Generic_clauseContext* g = h->generic_clause()) {
      std::map<std::string, GenericActual> actuals;
      // The generics that are types: their actual is a subtype indication,
      // not a value.
      std::set<std::string> typeGenerics;
      for (VP::Interface_elementContext* ie :
           g->generic_list()->interface_list()->interface_element())
        if (VP::Interface_type_declarationContext* t =
                ie->interface_declaration()->interface_type_declaration())
          typeGenerics.insert(
              idOf(t->interface_incomplete_type_declaration()->identifier()));
      const std::map<std::string, GenericKind> kinds =
          genericKinds(g->generic_list()->interface_list());
      Partials genericPieces;
      if (h->generic_map_aspect())
        for (auto& [formal, ae] :
             associate(h->generic_map_aspect()->association_list(), f.generics,
                       false, &genericPieces)) {
          VP::Actual_designatorContext* ad =
              ae->actual_part() ? ae->actual_part()->actual_designator()
                                : nullptr;
          if (ad == nullptr || ad->KW_OPEN()) continue;
          GenericActual ga;
          if (typeGenerics.count(formal)) {
            ga.type = actualType(ae, sc);
            actuals[formal] = ga;
            continue;
          }
          if (auto k = kinds.find(formal);
              k != kinds.end() && (k->second == GenericKind::Subprogram ||
                                   k->second == GenericKind::Package)) {
            actuals[formal] = genericActual(k->second, ae, sc);
            continue;
          }
          if (ad->expression() && ae->actual_part()->name() == nullptr &&
              evalStatic(ad->expression(), sc, ga.value)) {
            ga.hasValue = true;
          } else {
            ga.ex = buildActual(ae->actual_part(), sc);
            if (ad->expression() && ae->actual_part()->name() == nullptr) {
              ga.init = ad->expression();
              ga.initScope = &sc;
            }
          }
          actuals[formal] = ga;
        }
      for (auto& [formal, els] : genericPieces) {
        GenericActual ga;
        ga.pieces = els;
        ga.piecesScope = &sc;
        actuals[formal] = ga;
      }
      defaultSubprogramActuals(g->generic_list()->interface_list(), sc,
                               actuals);
      for (VP::Interface_elementContext* ie :
           g->generic_list()->interface_list()->interface_element()) {
        VP::Interface_object_declarationContext* o =
            ie->interface_declaration()->interface_object_declaration();
        VP::Interface_type_indicationContext* ti = nullptr;
        VP::Conditional_expressionContext* init = nullptr;
        if (o && o->interface_constant_declaration()) {
          ti = o->interface_constant_declaration()->interface_type_indication();
          init = o->interface_constant_declaration()->conditional_expression();
        } else if (o && o->interface_signal_declaration() &&
                   !o->interface_signal_declaration()->mode_view_indication()) {
          ti = o->interface_signal_declaration()->interface_type_indication();
          init = o->interface_signal_declaration()->conditional_expression();
        } else if (VP::Interface_type_declarationContext* t =
                       ie->interface_declaration()
                           ->interface_type_declaration()) {
          // generic (type t): the type its actual denotes, as an entity's
          // generic type is.  A block is elaborated where it is written, so
          // only an actual that is not a type leaves it unknown.
          VP::IdentifierContext* id =
              t->interface_incomplete_type_declaration()->identifier();
          const std::string gname = idOf(id);
          auto it = actuals.find(gname);
          typespec* ats = it == actuals.end() ? nullptr : it->second.type;
          if (ats == nullptr) {
            unsupported(ie, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
            continue;
          }
          type_parameter* tp = loc(s.MakeType_parameter(), id);
          tp->VpiName(gname);
          tp->VpiFullName(gsc.fullName + "." + gname);
          tp->VpiLocalParam(true);
          tp->Typespec(refTs(ats, tp));
          tp->VpiParent(gs);
          if (gs->Parameters() == nullptr) gs->Parameters(s.MakeAnyVec());
          gs->Parameters()->push_back(tp);
          Sym sy;
          sy.kind = Sym::Type;
          sy.ts = ats;
          gsc.add(gname, sy);
          continue;
        } else if (VP::Interface_subprogram_declarationContext* sd =
                       ie->interface_declaration()
                           ->interface_subprogram_declaration()) {
          // generic (function f (x : t) return t): a call of f in the block
          // is a call of the subprogram its actual, or its default, names.
          buildGenericSubprogram(sd, &actuals, gsc);
          continue;
        } else if (VP::Interface_package_declarationContext* pd =
                       ie->interface_declaration()
                           ->interface_package_declaration()) {
          // generic (package p is new g generic map (...)): the instance
          // the actual names.
          const std::string gname = idOf(pd->identifier());
          auto it = actuals.find(gname);
          if (it == actuals.end() || it->second.pkg == nullptr) {
            unsupported(ie, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
            continue;
          }
          Sym sy;
          sy.kind = Sym::Package;
          sy.pkg = it->second.pkg;
          gsc.add(gname, sy);
          continue;
        } else {
          unsupported(ie, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
          continue;
        }
        typespec* ts = buildInterfaceType(ti, gsc);
        for (VP::IdentifierContext* id : interfaceIds(ie)) {
          const std::string gname = idOf(id);
          auto it = actuals.find(gname);
          makeParameter(gname, ts, init,
                        it == actuals.end() ? nullptr : &it->second, true, id,
                        gsc, gs);
        }
      }
    }
    VP::Port_clauseContext* p = h->port_clause();
    if (p == nullptr) return;
    struct BlockPort {
      Sym sym;
      int dir;
      VP::IdentifierContext* id;
      VP::Conditional_expressionContext* init;
      const mode_view* view = nullptr;
    };
    std::map<std::string, BlockPort> ports;
    // A port of an unconstrained type has the subtype of its actual.
    const PortTypes portTypes =
        h->port_map_aspect()
            ? actualTypes(h->port_map_aspect()->association_list(), f.ports, sc)
            : PortTypes();
    std::set<std::string> connected;
    // A port associated piece by piece: each piece is connected on its own.
    Partials partial;
    // Ports whose formal is converted: `f(port) => sig` drives sig with
    // f(port), the port being an output of the block (LRM 6.5.7.1).
    Conversions conv;
    const std::vector<std::pair<std::string, VP::Association_elementContext*>>
        whole = h->port_map_aspect()
                    ? associate(h->port_map_aspect()->association_list(),
                                f.ports, false, &partial, &conv)
                    : std::vector<std::pair<std::string,
                                            VP::Association_elementContext*>>();
    // An inout port, or one of a view whose elements go both ways, is its
    // actual, not a copy of it (LRM 6.5.6.3: the port and the signal it is
    // associated with are one net): the port's name is another name of the
    // signal, as an alias of it is.
    auto aliasOfActual = [&](const std::string& pname, int dir) {
      if (dir != vpiInout) return false;
      for (const auto& [formal, ae] : whole) {
        if (formal != pname) continue;
        VP::NameContext* an = actualName(ae);
        std::vector<VP::NameContext*> chain;
        if (an) nameChain(an, chain);
        if (chain.size() == 1 && chain[0]->external_name()) {
          // port map (<< signal .top.u.s : t >>): the port is that signal,
          // as an alias of the external name is (buildAlias).
          Sym sy;
          sy.kind = Sym::Object;
          sy.ts =
              buildSubtype(chain[0]->external_name()->subtype_indication(), sc);
          sy.aliasOf = an;
          sy.aliasScope = &sc;
          sy.aliasTransparent = true;
          sy.portDir = dir;
          gsc.add(pname, sy);
          connected.insert(pname);
          return true;
        }
        if (chain.size() != 1 || chain[0]->name_literal() == nullptr ||
            chain[0]->name_literal()->identifier() == nullptr)
          return false;
        const std::string id = idOf(chain[0]->name_literal()->identifier());
        const Sym* t = sc.find(id);
        if (t == nullptr || t->kind != Sym::Object || t->obj == nullptr ||
            t->aliasOf != nullptr)
          return false;
        Sym sy = *t;
        if (sy.alias.empty()) sy.alias = id;
        sy.portDir = dir;
        gsc.add(pname, sy);
        connected.insert(pname);
        return true;
      }
      return false;
    };
    for (VP::Interface_elementContext* ie :
         p->port_list()->interface_list()->interface_element()) {
      VP::Interface_object_declarationContext* o =
          ie->interface_declaration()->interface_object_declaration();
      VP::Interface_signal_declarationContext* sd =
          o ? o->interface_signal_declaration() : nullptr;
      if (sd == nullptr) {
        unsupported(ie, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
        continue;
      }
      typespec* ts = nullptr;
      typespec* nts = nullptr;
      int dir = sd->signal_mode() ? modeDirection(sd->signal_mode()) : vpiInput;
      const mode_view* view = nullptr;
      if (VP::Mode_view_indicationContext* mvi = sd->mode_view_indication()) {
        view = buildViewIndication(mvi, gsc, ts);
        if (view == nullptr) {
          unsupported(ie, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
          continue;
        }
        nts = ts;
        dir = viewDirection(view);
      } else {
        ts = buildInterfaceType(sd->interface_type_indication(), gsc);
        nts = intRangeAsVector(ts, sd->interface_type_indication());
      }
      typespec* const declTs = ts;
      typespec* const declNts = nts;
      for (VP::IdentifierContext* id : sd->identifier_list()->identifier()) {
        const std::string pname = idOf(id);
        if (aliasOfActual(pname, dir)) continue;
        ts = declTs;
        nts = declNts;
        if (auto t = portTypes.find(pname); t != portTypes.end()) {
          ts = constrainedByActual(ts, t->second);
          if (ts != declTs && declNts == declTs) nts = ts;
        } else if (auto pp = partial.find(pname); pp != partial.end()) {
          // An unconstrained port associated piece by piece has the indices
          // of its pieces, and the element subtype of their actuals (LRM
          // 6.5.7.1).
          ts = withPieces(ts, piecesTypes(pp->second, sc), id);
          if (ts != declTs && declNts == declTs) nts = ts;
        }
        any* n = makeNet(pname, nts, id, gsc);
        addNet(gs, n);
        Sym sy;
        sy.obj = n;
        sy.ts = ts;
        sy.portDir = dir;
        gsc.add(pname, sy);
        ports[pname] = {sy, dir, id, sd->conditional_expression(), view};
      }
    }
    auto connect = [&](const std::string& pname, BlockPort& bp, expr* actual,
                       Ctx* c, bool inwards = false) {
      expr* inner = refTo(pname, &bp.sym, bp.id, gsc);
      cont_assign* a = loc(s.MakeCont_assign(), c);
      inwards = inwards || bp.dir == vpiInput;
      expr* lhs = inwards ? inner : actual;
      expr* rhs = inwards ? actual : inner;
      lhs->VpiParent(a);
      rhs->VpiParent(a);
      a->Lhs(lhs);
      a->Rhs(rhs);
      addContAssign(gs, a);
    };
    for (const auto& [formal, ae] : whole) {
      if (connected.count(formal) != 0) continue;  // the actual itself
      auto it = ports.find(formal);
      if (it == ports.end() || it->second.dir == vpiInout) {
        // An inout port is its actual, not a copy of it: only a signal
        // named as a whole is one.
        unsupported(ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
        continue;
      }
      expr* x = buildActual(ae->actual_part(), sc);
      if (x == nullptr) continue;  // open
      connected.insert(formal);
      connect(formal, it->second, x, ae);
    }
    // The output port a converted piece is of: f(p(3 downto 0)) => s.
    auto convertedPieceOf =
        [&](VP::Association_elementContext* ae) -> std::string {
      std::vector<VP::NameContext*> chain;
      nameChain(ae->formal_part()->name(0), chain);
      if (chain.size() != 2 || chain[1]->association_list() == nullptr)
        return "";
      const std::vector<VP::Association_elementContext*> args =
          chain[1]->association_list()->association_element();
      VP::Actual_designatorContext* ad =
          (args.size() == 1 && args[0]->actual_part() &&
           args[0]->formal_part() == nullptr &&
           args[0]->actual_part()->name() == nullptr)
              ? args[0]->actual_part()->actual_designator()
              : nullptr;
      VP::NameContext* arg =
          (ad && ad->expression()) ? bareName(ad->expression()) : nullptr;
      std::vector<VP::NameContext*> piece;
      if (arg) nameChain(arg, piece);
      if (piece.size() < 2 || piece[0]->name_literal() == nullptr ||
          piece[0]->name_literal()->identifier() == nullptr)
        return "";
      const std::string base = idOf(piece[0]->name_literal()->identifier());
      auto pit = ports.find(base);
      return (pit != ports.end() && pit->second.dir == vpiOutput) ? base : "";
    };
    for (const auto& [formal, els] : partial) {
      auto it = ports.find(formal);
      if (it == ports.end()) {
        // A piece of an output on its way out through a conversion: the
        // actual is driven with the conversion of that piece.
        bool converted = true;
        for (VP::Association_elementContext* ae : els)
          converted = converted && !convertedPieceOf(ae).empty();
        if (converted) {
          for (VP::Association_elementContext* ae : els) {
            expr* actual = buildActual(ae->actual_part(), sc);
            if (actual == nullptr) continue;  // open
            expr* rhs = buildName(ae->formal_part()->name(0), gsc);
            if (rhs == nullptr) continue;
            connected.insert(convertedPieceOf(ae));
            cont_assign* a = loc(s.MakeCont_assign(), ae);
            actual->VpiParent(a);
            rhs->VpiParent(a);
            a->Lhs(actual);
            a->Rhs(rhs);
            addContAssign(gs, a);
          }
          continue;
        }
      }
      if (it != ports.end() && it->second.dir == vpiInout && it->second.view) {
        // The pieces of a port of a mode view whose elements go both
        // ways: each element of a piece is connected in the direction the
        // view gives it.
        connected.insert(formal);
        for (VP::Association_elementContext* ae : els) {
          if (isOpen(ae)) continue;
          std::vector<VP::NameContext*> chain;
          nameChain(ae->formal_part()->name(0), chain);
          const mode_view* mv = it->second.view;
          int dir = vpiInout;
          const typespec* pts = it->second.sym.ts;
          viewOfPiece(chain, mv, dir, pts);
          connectViewPiece(
              mv, dir, pts,
              [&]() { return buildName(ae->formal_part()->name(0), gsc); },
              [&]() { return buildActual(ae->actual_part(), sc); }, ae, gs,
              gsc);
        }
        continue;
      }
      if (it == ports.end() || it->second.dir == vpiInout) {
        unsupported(els.front(), ErrorDefinition::UHDM_UNSUPPORTED_STMT);
        continue;
      }
      connected.insert(formal);
      for (VP::Association_elementContext* ae : els) {
        expr* actual = buildActual(ae->actual_part(), sc);
        if (actual == nullptr) continue;  // open
        expr* inner = buildName(ae->formal_part()->name(0), gsc);
        cont_assign* a = loc(s.MakeCont_assign(), ae);
        expr* lhs = it->second.dir == vpiInput ? inner : actual;
        expr* rhs = it->second.dir == vpiInput ? actual : inner;
        lhs->VpiParent(a);
        rhs->VpiParent(a);
        a->Lhs(lhs);
        a->Rhs(rhs);
        addContAssign(gs, a);
      }
    }
    for (const auto& [formal, fa] : conv) {
      const auto& [fn, ae] = fa;
      auto it = ports.find(formal);
      // Only what the block drives is converted on its way out.  For an
      // inout port both parts are converted, as for an instance's: in
      // `f(port) => g(sig)` the port's value reaches sig through f, and
      // sig's value reaches the port through g.
      VP::Actual_partContext* ap = ae->actual_part();
      const bool inout = it != ports.end() && it->second.dir == vpiInout;
      if (it == ports.end() || (it->second.dir != vpiOutput && !inout) ||
          (inout && (ap == nullptr || ap->name() == nullptr))) {
        unsupported(ae, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
        continue;
      }
      expr* actual = inout ? buildDesignator(ap->actual_designator(), sc)
                           : buildActual(ap, sc);
      if (actual == nullptr) continue;  // open
      connected.insert(formal);
      cont_assign* a = loc(s.MakeCont_assign(), ae);
      expr* rhs = convert(
          fn, refTo(formal, &it->second.sym, it->second.id, gsc), ae, gsc);
      actual->VpiParent(a);
      rhs->VpiParent(a);
      a->Lhs(actual);
      a->Rhs(rhs);
      addContAssign(gs, a);
      if (inout) {
        if (expr* in = buildActual(ap, sc))
          connect(formal, it->second, in, ae, true);
      }
    }
    // An input left open takes its default.
    for (auto& [pname, bp] : ports)
      if (bp.dir == vpiInput && bp.init && connected.count(pname) == 0)
        if (expr* x = buildConditionalExpr(bp.init, gsc))
          connect(pname, bp, x, bp.init);
  }

  // ------------------------------------------------------------------ PSL
  // IEEE 1850 in its VHDL flavour, in the shape SystemVerilog assertions
  // have in the model: a directive is a concurrent assertion with a
  // property_spec, a temporal operator the operation SVA has for it
  // (`next` nexttime, `until_` until_with, `abort` accept_on, `{a; b}`
  // a ##1 b, a strong operator the same operation with VpiOpStrong).
  // What SVA has no operator for is reported, never approximated.
  enum class PslKind { Assert, Assume, Cover, Restrict, Other };

  struct PslGuard {
    explicit PslGuard(bool& flag) : m_flag(flag), m_saved(flag) { flag = true; }
    ~PslGuard() { m_flag = m_saved; }
    PslGuard(const PslGuard&) = delete;
    PslGuard& operator=(const PslGuard&) = delete;

   private:
    bool& m_flag;
    const bool m_saved;
  };

  any* pslUnsupported(Ctx* c) {
    unsupported(c, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
    return nullptr;
  }

  static const VScope::PslDecl* findPsl(const std::string& name,
                                        const VScope& sc) {
    for (const VScope* p = &sc; p; p = p->parent) {
      auto it = p->psl.find(name);
      if (it != p->psl.end()) return &it->second;
    }
    return nullptr;
  }

  // The named property or sequence an expression is an instance of, with
  // the instance's actuals.  A formal of the declaration being built hides
  // a declaration of its name.
  const VScope::PslDecl* pslInstance(VP::ExpressionContext* e, const VScope& sc,
                                     std::string& id,
                                     VP::Association_listContext*& args) const {
    args = nullptr;
    VP::NameContext* n = bareName(e);
    if (n == nullptr) return nullptr;
    std::vector<VP::NameContext*> chain;
    nameChain(n, chain);
    VP::Name_literalContext* lit = chain[0]->name_literal();
    if (lit == nullptr || lit->identifier() == nullptr || chain.size() > 2)
      return nullptr;
    if (chain.size() == 2) {
      args = chain[1]->association_list();
      if (args == nullptr) return nullptr;
    }
    id = idOf(lit->identifier());
    if (m_pslFormals.count(id) != 0) return nullptr;
    return findPsl(id, sc);
  }

  // An instance names its declaration, as a SystemVerilog one does: the
  // declaration is the scope's property_decl or sequence_decl of that name.
  any* buildPslInstance(const VScope::PslDecl& d, const std::string& id,
                        VP::Association_listContext* al, Ctx* c, VScope& sc) {
    if (d.decl == nullptr) return pslUnsupported(c);
    VectorOfany* args = s.MakeAnyVec();
    any* inst = nullptr;
    if (d.sequence) {
      sequence_inst* si = loc(s.MakeSequence_inst(), c);
      si->VpiName(id);
      si->Named_event_sequence_expr_groups(args);
      inst = si;
    } else {
      property_inst* pi = loc(s.MakeProperty_inst(), c);
      pi->VpiName(id);
      pi->VpiArguments(args);
      inst = pi;
    }
    if (al == nullptr) return inst;
    for (VP::Association_elementContext* ae : al->association_element()) {
      VP::Actual_partContext* ap = ae->actual_part();
      VP::Actual_designatorContext* ad = ap->actual_designator();
      any* x = nullptr;
      if (ae->formal_part() == nullptr && ap->name() == nullptr && ad &&
          ad->expression() && ad->KW_INERTIAL() == nullptr)
        x = buildPslOperand(ad->expression(), sc);
      else if (ae->formal_part() == nullptr)
        x = buildActual(ap, sc);
      if (x == nullptr) return pslUnsupported(ae);
      x->VpiParent(inst);
      args->push_back(x);
    }
    return inst;
  }

  // A VHDL expression inside a property: a condition, or the instance of a
  // named property or sequence.
  any* buildPslOperand(VP::ExpressionContext* e, VScope& sc) {
    std::string id;
    VP::Association_listContext* al = nullptr;
    if (const VScope::PslDecl* d = pslInstance(e, sc, id, al))
      return buildPslInstance(*d, id, al, e, sc);
    if (expr* x = buildExpr(e, sc)) return x;
    return pslUnsupported(e);
  }

  // A bound of a repetition; `inf` is the unbounded one, SVA's `$`.
  expr* pslBound(VP::ExpressionContext* e, VScope& sc) {
    if (e == nullptr || lower(e->getText()) == "inf")
      return makeConst("STRING:$", 1, vpiUnboundedConst, "$", e);
    return buildExpr(e, sc);
  }

  // b[*n]  b[*lo to hi]  b[*]  b[+]  b[=n]  b[->n]: the operand, then the
  // count or its range.
  any* buildPslRepeat(any* base, VP::Psl_repeatContext* r, VScope& sc) {
    if (base == nullptr) return nullptr;
    int type = vpiConsecutiveRepeatOp;
    if (r->PSL_REP_EQ())
      type = vpiRepeatOp;
    else if (r->PSL_REP_GOTO())
      type = vpiGotoRepeatOp;
    expr* lo = nullptr;
    expr* hi = nullptr;
    bool ranged = false;
    if (VP::Psl_countContext* cnt = r->psl_count()) {
      lo = pslBound(cnt->expression(0), sc);
      ranged = cnt->expression().size() > 1;
      if (ranged) hi = pslBound(cnt->expression(1), sc);
    } else if (r->PSL_REP_GOTO()) {
      lo = intConst(1, r);
    } else {
      lo = intConst(r->PSL_REP_PLUS() ? 1 : 0, r);
      hi = makeConst("STRING:$", 1, vpiUnboundedConst, "$", r);
    }
    if (lo == nullptr || (ranged && hi == nullptr)) return pslUnsupported(r);
    operation* op = makeOp(type, r);
    addOperand(op, base);
    if (hi) {
      range* rg = loc(s.MakeRange(), r);
      lo->VpiParent(rg);
      hi->VpiParent(rg);
      rg->Left_expr(lo);
      rg->Right_expr(hi);
      addOperand(op, rg);
    } else {
      addOperand(op, lo);
    }
    return op;
  }

  // The inside of { }: `;` is a ##1 b, `:` a ##0 b, `&&` intersect, `&` and
  // `|` the and / or of sequences.
  any* buildPslSere(VP::Psl_sereContext* p, VScope& sc) {
    if (p->psl_braced_sere())
      return buildPslSere(p->psl_braced_sere()->psl_sere(), sc);
    const std::vector<VP::Psl_sereContext*> sub = p->psl_sere();
    if (sub.empty()) {
      if (p->expression()) return buildPslOperand(p->expression(), sc);
      // [*n] alone: n cycles of anything.
      return buildPslRepeat(makeConst("BIN:1", 1, vpiBinaryConst, "true", p),
                            p->psl_repeat(), sc);
    }
    any* a = buildPslSere(sub[0], sc);
    if (sub.size() == 1) return buildPslRepeat(a, p->psl_repeat(), sc);
    any* b = buildPslSere(sub[1], sc);
    if (a == nullptr || b == nullptr) return nullptr;
    if (p->SEMI() || p->COLON()) {
      operation* op = makeOp(vpiCycleDelayOp, p);
      addOperand(op, a);
      addOperand(op, intConst(p->SEMI() ? 1 : 0, p));
      addOperand(op, b);
      return op;
    }
    int type = vpiWithinOp;
    if (p->PSL_ANDAND())
      type = vpiIntersectOp;
    else if (p->AMPERSAND())
      type = vpiLogAndOp;
    else if (p->BAR())
      type = vpiLogOrOp;
    operation* op = makeOp(type, p);
    addOperand(op, a);
    addOperand(op, b);
    return op;
  }

  // The clock of a property: rising_edge(c) is posedge c, falling_edge(c)
  // negedge c.  A level (`@clk`, `clk'event and clk = '1'`) samples
  // whenever it holds, which no clocking event says.
  expr* buildPslClock(VP::ExpressionContext* e, VScope& sc) {
    // The parentheses that only group it.
    for (;;) {
      VP::Simple_expressionContext* se = e->simple_expression();
      VP::AggregateContext* ag = (se && se->primary().size() == 1 &&
                                  !se->DOUBLESTAR() && se->sign() == nullptr)
                                     ? se->primary(0)->aggregate()
                                     : nullptr;
      if (ag == nullptr || ag->element_association().size() != 1 ||
          ag->element_association(0)->choices())
        break;
      e = ag->element_association(0)->expression();
    }
    std::vector<VP::NameContext*> chain;
    if (VP::NameContext* n = bareName(e)) nameChain(n, chain);
    if (chain.size() == 2 && chain[0]->name_literal() &&
        chain[0]->name_literal()->identifier() &&
        chain[1]->association_list()) {
      const std::string id = idOf(chain[0]->name_literal()->identifier());
      const std::vector<VP::Association_elementContext*> els =
          chain[1]->association_list()->association_element();
      if (els.size() == 1 && els[0]->formal_part() == nullptr &&
          (id == "rising_edge" || id == "falling_edge")) {
        if (expr* x = buildActual(els[0]->actual_part(), sc)) {
          operation* op =
              makeOp(id == "rising_edge" ? vpiPosedgeOp : vpiNegedgeOp, e);
          addOperand(op, x);
          return op;
        }
      }
    }
    // c'event and c = '1' is the rising edge written out (and c = '0' the
    // falling one); c'event alone is any change of c, the event `@(c)`.
    // c'delayed'event and c'delayed(0 ns)'event are the same change of c
    // one delta cycle later, which like any delay is simulation's.
    auto eventOf = [&](VP::ExpressionContext* x) -> VP::NameContext* {
      std::vector<VP::NameContext*> ch;
      if (VP::NameContext* n = bareName(x)) nameChain(n, ch);
      if (ch.size() > 2 && ch[1]->name_attribute_part() &&
          idOf(ch[1]->name_attribute_part()->attribute_designator()) ==
              "delayed") {
        size_t drop = 1;
        if (ch.size() > 3 && ch[2]->association_list()) {
          std::string d = lower(ch[2]->association_list()->getText());
          if (d.size() > 2 && d.front() == '(' && d.back() == ')')
            d = d.substr(1, d.size() - 2);
          const size_t digits = d.find_first_not_of('0');
          if (digits == 0 || digits == std::string::npos ||
              !std::all_of(d.begin() + static_cast<std::ptrdiff_t>(digits),
                           d.end(),
                           [](unsigned char ch1) { return std::isalpha(ch1); }))
            return nullptr;
          drop = 2;
        }
        ch.erase(ch.begin() + 1,
                 ch.begin() + 1 + static_cast<std::ptrdiff_t>(drop));
      }
      if (ch.size() != 2 || ch[0]->name_literal() == nullptr ||
          ch[1]->name_attribute_part() == nullptr ||
          idOf(ch[1]->name_attribute_part()->attribute_designator()) != "event")
        return nullptr;
      return ch[0];
    };
    if (VP::NameContext* c = eventOf(e)) return buildName(c, sc);
    if (e->expression().size() == 2 && e->logical_operator() &&
        lower(e->logical_operator()->getText()) == "and") {
      for (int k = 0; k < 2; k++) {
        VP::NameContext* c = eventOf(e->expression(k));
        VP::ExpressionContext* lvl = e->expression(1 - k);
        if (c == nullptr || lvl->expression().size() != 2 ||
            lvl->relational_operator() == nullptr ||
            lvl->relational_operator()->getText() != "=")
          continue;
        VP::NameContext* of = bareName(lvl->expression(0));
        const std::string v = lvl->expression(1)->getText();
        if (of == nullptr || lower(of->getText()) != lower(c->getText()) ||
            (v != "'1'" && v != "'0'"))
          continue;
        if (expr* x = buildName(c, sc)) {
          operation* op = makeOp(v == "'1'" ? vpiPosedgeOp : vpiNegedgeOp, e);
          addOperand(op, x);
          return op;
        }
      }
    }
    unsupported(e, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
    return nullptr;
  }

  // The most cycles or occurrences a counting operator is written out for.
  static constexpr int64_t kMaxPslTerms = 64;

  // The static bounds of a count: lo == hi for a single one.
  bool pslCountBounds(VP::Psl_countContext* cnt, VScope& sc, int64_t& lo,
                      int64_t& hi) {
    if (!evalExpr(cnt->expression(0), sc, lo)) return false;
    hi = lo;
    if (cnt->expression().size() > 1 && !evalExpr(cnt->expression(1), sc, hi))
      return false;
    return lo >= 0 && hi >= lo && hi - lo < kMaxPslTerms;
  }

  // The operators that count cycles or occurrences, by what IEEE 1850
  // defines them as:
  //   next_a[i to j](p)  p at every one of the cycles i to j from this one:
  //                      nexttime[i] p and ... and nexttime[j] p
  //   next_e[i to j](p)  p at one of them: the disjunction
  //   next_event(b)[k](p)  p at the k-th cycle b holds in, this one counted:
  //                      b[->k] |-> p, k being 1 when not written
  //   next_event_a(b)[i to j](p), next_event_e: the conjunction and the
  //                      disjunction of next_event(b)[k](p)
  // The strong forms of the next_event family also require those cycles to
  // come, which no SVA operator adds to the implication: reported, and so
  // is a count that is not static.
  any* buildPslNextRange(VP::Psl_propertyContext* p,
                         VP::Psl_next_operatorContext* n, VScope& sc) {
    const bool event =
        n->PSL_NEXT_EVENT() || n->PSL_NEXT_EVENT_A() || n->PSL_NEXT_EVENT_E();
    if (event && n->EXCL()) return pslUnsupported(p);
    int64_t lo = 1, hi = 1;
    if (VP::Psl_countContext* cnt = n->psl_count()) {
      if (!pslCountBounds(cnt, sc, lo, hi)) return pslUnsupported(p);
    } else if (n->expression().size() > 1) {
      if (!evalExpr(n->expression(1), sc, lo)) return pslUnsupported(p);
      hi = lo;
    }
    if (event && lo < 1) return pslUnsupported(p);
    const bool one = n->PSL_NEXT_E() || n->PSL_NEXT_EVENT_E();
    any* result = nullptr;
    for (int64_t k = lo; k <= hi; k++) {
      any* x = buildPslProp(p->psl_property(0), sc);
      if (x == nullptr) return nullptr;
      operation* term = nullptr;
      if (event) {
        expr* b = buildExpr(n->expression(0), sc);
        if (b == nullptr) return pslUnsupported(n);
        operation* rep = makeOp(vpiGotoRepeatOp, n);
        addOperand(rep, b);
        addOperand(rep, intConst(k, n));
        term = makeOp(vpiOverlapImplyOp, p);
        addOperand(term, rep);
      } else {
        term = makeOp(vpiNexttimeOp, p);
        term->VpiOpStrong(n->EXCL() != nullptr);
        addOperand(term, intConst(k, n));
      }
      addOperand(term, x);
      if (result == nullptr) {
        result = term;
        continue;
      }
      operation* op = makeOp(one ? vpiLogOrOp : vpiLogAndOp, p);
      addOperand(op, result);
      addOperand(op, term);
      result = op;
    }
    return result;
  }

  // a before b, of two conditions: a holds in a cycle before the first one
  // b holds in, that is b does not hold until a does without it --
  // (not b) until (a and not b).  a before_ b lets them come together:
  // (not b) until a.  The strong forms are the strong until.
  any* buildPslBefore(VP::Psl_propertyContext* p,
                      VP::Psl_until_operatorContext* u, VScope& sc) {
    const std::vector<VP::Psl_propertyContext*> sub = p->psl_property();
    VP::Psl_propertyContext* pa =
        sub.size() == 2 ? pslUnparen(sub[0]) : nullptr;
    VP::Psl_propertyContext* pb =
        sub.size() == 2 ? pslUnparen(sub[1]) : nullptr;
    std::string id;
    VP::Association_listContext* al = nullptr;
    if (pa == nullptr || !pslName(pa) || !pslName(pb) ||
        pslInstance(pa->expression(), sc, id, al) ||
        pslInstance(pb->expression(), sc, id, al))
      return pslUnsupported(p);
    auto notB = [&]() -> operation* {
      expr* b = buildExpr(pb->expression(), sc);
      if (b == nullptr) return nullptr;
      operation* no = makeOp(vpiNotOp, pb);
      addOperand(no, b);
      return no;
    };
    operation* lhs = notB();
    any* rhs = buildExpr(pa->expression(), sc);
    if (lhs == nullptr || rhs == nullptr) return pslUnsupported(p);
    if (u->UNDERSCORE() == nullptr) {
      operation* nb = notB();
      if (nb == nullptr) return pslUnsupported(p);
      operation* both = makeOp(vpiLogAndOp, p);
      addOperand(both, rhs);
      addOperand(both, nb);
      rhs = both;
    }
    operation* op = makeOp(vpiUntilOp, p);
    op->VpiOpStrong(u->EXCL() != nullptr);
    addOperand(op, lhs);
    addOperand(op, rhs);
    return op;
  }

  // ( property @ clock )
  any* buildPslClocked(VP::Psl_clocked_propertyContext* cp, VScope& sc) {
    if (cp->AT() == nullptr) return buildPslProp(cp->psl_property(), sc);
    expr* ck = buildPslClock(cp->expression(), sc);
    if (ck == nullptr) return nullptr;
    any* x = buildPslProp(cp->psl_property(), sc);
    if (x == nullptr) return nullptr;
    clocked_property* c = loc(s.MakeClocked_property(), cp);
    ck->VpiParent(c);
    x->VpiParent(c);
    c->VpiClockingEvent(ck);
    c->VpiPropertyExpr(x);
    return c;
  }

  // Null when the property has a part the model cannot say: reported.
  any* buildPslProp(VP::Psl_propertyContext* p, VScope& sc) {
    if (VP::Psl_clocked_propertyContext* cp = p->psl_clocked_property())
      return buildPslClocked(cp, sc);
    const std::vector<VP::Psl_propertyContext*> sub = p->psl_property();
    if (sub.empty()) {
      // A strong sequence or condition (`{a; b}!`) has no SVA operation.
      if (p->EXCL()) return pslUnsupported(p);
      any* x = p->psl_braced_sere()
                   ? buildPslSere(p->psl_braced_sere()->psl_sere(), sc)
                   : buildPslOperand(p->expression(), sc);
      for (VP::Psl_repeatContext* r : p->psl_repeat())
        x = buildPslRepeat(x, r, sc);
      return x;
    }
    if (VP::Psl_next_operatorContext* n = p->psl_next_operator()) {
      if (n->KW_NEXT() == nullptr && n->PSL_EVENTUALLY() == nullptr)
        return buildPslNextRange(p, n, sc);
      expr* count = nullptr;
      if (n->KW_NEXT() && !n->expression().empty()) {
        count = buildExpr(n->expression(0), sc);
        if (count == nullptr) return pslUnsupported(n);
      }
      any* x = buildPslProp(sub[0], sc);
      if (x == nullptr) return nullptr;
      operation* op = makeOp(n->KW_NEXT() ? vpiNexttimeOp : vpiEventuallyOp, p);
      op->VpiOpStrong(n->EXCL() != nullptr);
      addOperand(op, count);
      addOperand(op, x);
      return op;
    }
    if (p->PSL_ALWAYS() || p->PSL_NEVER()) {
      any* x = buildPslProp(sub[0], sc);
      if (x == nullptr) return nullptr;
      if (p->PSL_NEVER()) {
        operation* no = makeOp(vpiNotOp, p);
        addOperand(no, x);
        x = no;
      }
      operation* op = makeOp(vpiAlwaysOp, p);
      addOperand(op, x);
      return op;
    }
    if (p->PSL_ABORT() || p->PSL_SYNC_ABORT() || p->PSL_ASYNC_ABORT()) {
      // p abort b holds once b does: accept_on (b) p.  `abort` is the
      // asynchronous one.
      expr* cond = buildExpr(p->expression(), sc);
      if (cond == nullptr) return pslUnsupported(p);
      any* x = buildPslProp(sub[0], sc);
      if (x == nullptr) return nullptr;
      operation* op =
          makeOp(p->PSL_SYNC_ABORT() ? vpiSyncAcceptOnOp : vpiAcceptOnOp, p);
      addOperand(op, cond);
      addOperand(op, x);
      return op;
    }
    int type = 0;
    bool strong = false;
    if (VP::Psl_until_operatorContext* u = p->psl_until_operator()) {
      if (u->PSL_BEFORE()) return buildPslBefore(p, u, sc);
      type = u->UNDERSCORE() ? vpiUntilWithOp : vpiUntilOp;
      strong = u->EXCL() != nullptr;
    } else if (p->PSL_SUFFIX_OVERLAP()) {
      type = vpiOverlapImplyOp;
    } else if (p->PSL_SUFFIX_NONOVERLAP()) {
      type = vpiNonOverlapImplyOp;
    } else if (p->PSL_IMPL()) {
      type = vpiImplyOp;
    } else if (p->PSL_IFF()) {
      type = vpiIffOp;
    } else if (p->KW_AND() || p->PSL_ANDAND()) {
      type = vpiLogAndOp;
    } else if (p->KW_OR() || p->PSL_OROR()) {
      type = vpiLogOrOp;
    } else {
      return pslUnsupported(p);
    }
    any* a = buildPslProp(sub[0], sc);
    any* b = sub.size() > 1 ? buildPslProp(sub[1], sc) : nullptr;
    if (a == nullptr || b == nullptr) return nullptr;
    operation* op = makeOp(type, p);
    op->VpiOpStrong(strong);
    addOperand(op, a);
    addOperand(op, b);
    return op;
  }

  // The property inside the parentheses that only group it.
  static VP::Psl_propertyContext* pslUnparen(VP::Psl_propertyContext* p) {
    while (p->psl_clocked_property() &&
           p->psl_clocked_property()->AT() == nullptr)
      p = p->psl_clocked_property()->psl_property();
    return p;
  }

  // Whether a property holds on every cycle: `always` or `never` leads it,
  // or it is such a named property.  Only these are what a SystemVerilog
  // concurrent assertion checks, which starts an attempt on every clock.
  bool pslInvariant(VP::Psl_propertyContext* p, const VScope& sc) const {
    p = pslUnparen(p);
    if (p->PSL_ALWAYS() || p->PSL_NEVER()) return true;
    std::string id;
    VP::Association_listContext* al = nullptr;
    const VScope::PslDecl* d =
        pslName(p) ? pslInstance(p->expression(), sc, id, al) : nullptr;
    return d && !d->sequence && d->invariant;
  }

  // A property that is one VHDL expression and nothing else.
  static bool pslName(VP::Psl_propertyContext* p) {
    return p->expression() && p->psl_property().empty() &&
           p->psl_repeat().empty() && p->EXCL() == nullptr;
  }

  // The condition of a VHDL concurrent assertion, which is a simulation
  // check, rather than a PSL property.
  bool pslIsVhdlCondition(VP::Psl_clocked_propertyContext* cp,
                          const VScope& sc) const {
    if (cp->AT() || !pslName(cp->psl_property())) return false;
    std::string id;
    VP::Association_listContext* al = nullptr;
    return pslInstance(cp->psl_property()->expression(), sc, id, al) == nullptr;
  }

  // assert / assume / cover <property> [@ clock];
  template <class C>
  void buildPslDirective(PslKind kind, const std::string& label,
                         VP::Psl_clocked_propertyContext* cp, Ctx* stmt,
                         VScope& sc, C* cont) {
    const PslGuard guard(m_inPsl);
    VP::ExpressionContext* clock = cp->AT() ? cp->expression() : nullptr;
    VP::Psl_propertyContext* p = cp->psl_property();
    // ( property @ clock ) as a whole is the directive's own clock.
    while (VP::Psl_clocked_propertyContext* in = p->psl_clocked_property()) {
      if (in->AT()) {
        if (clock) break;
        clock = in->expression();
      }
      p = in->psl_property();
    }
    VScope* csc = &sc;
    if (clock == nullptr) {
      for (VScope* q = &sc; q; q = q->parent) {
        if (q->pslClock == nullptr) continue;
        clock = q->pslClock;
        csc = q;
        break;
      }
    }
    // The _guarantee forms are an assumption and an assertion at once; an
    // unclocked property is checked on every simulation cycle.
    if (kind == PslKind::Other || clock == nullptr) {
      pslUnsupported(stmt);
      return;
    }
    // A cover looks for its sequence from every cycle; anything else holds
    // on every cycle only when it says `always`, as an SVA assertion does.
    // Without it the property is checked once, from the first cycle (what
    // `restrict {reset; not reset[*]}` is for): one attempt, which is what
    // a concurrent assertion in an initial procedure makes.
    const bool once = kind != PslKind::Cover && !pslInvariant(p, sc);
    expr* ck = buildPslClock(clock, *csc);
    if (ck == nullptr) return;
    any* body = nullptr;
    if (!once && kind != PslKind::Cover &&
        (p->PSL_ALWAYS() || p->PSL_NEVER())) {
      // The `always` is the assertion's own; `never p` is not p.
      body = buildPslProp(p->psl_property(0), sc);
      if (body && p->PSL_NEVER()) {
        operation* no = makeOp(vpiNotOp, p);
        addOperand(no, body);
        body = no;
      }
    } else {
      body = buildPslProp(p, sc);
    }
    if (body == nullptr) return;
    property_spec* ps = loc(s.MakeProperty_spec(), cp);
    ck->VpiParent(ps);
    body->VpiParent(ps);
    ps->VpiClockingEvent(ck);
    ps->VpiPropertyExpr(body);
    concurrent_assertions* a = nullptr;
    if (kind == PslKind::Assert) {
      a = loc(s.MakeAssert_stmt(), stmt);
    } else if (kind == PslKind::Assume) {
      a = loc(s.MakeAssume(), stmt);
    } else if (kind == PslKind::Restrict) {
      a = loc(s.MakeRestrict(), stmt);
    } else {
      cover* cv = loc(s.MakeCover(), stmt);
      cv->VpiIsCoverSequence(p->psl_braced_sere() != nullptr ||
                             any_cast<sequence_inst*>(body) != nullptr);
      a = cv;
    }
    if (!label.empty()) {
      a->VpiName(label);
      a->VpiFullName(sc.fullName + "." + label);
    }
    ps->VpiParent(a);
    a->VpiProperty(ps);
    if (once) {
      initial* in = loc(s.MakeInitial(), stmt);
      a->VpiParent(in);
      in->Stmt(a);
      addProcess(cont, in);
      return;
    }
    a->VpiParent(cont);
    if (cont->Assertions() == nullptr) cont->Assertions(s.MakeAnyVec());
    cont->Assertions()->push_back(a);
  }

  template <class C>
  void buildPslStatement(VP::Psl_directiveContext* d, const std::string& label,
                         VScope& sc, C* cont) {
    VP::Psl_directive_kindContext* k = d->psl_directive_kind();
    if (k == nullptr) {  // fairness
      pslUnsupported(d);
      return;
    }
    PslKind kind = PslKind::Other;
    if (k->PSL_ASSUME())
      kind = PslKind::Assume;
    else if (k->PSL_COVER())
      kind = PslKind::Cover;
    else if (k->PSL_RESTRICT())
      kind = PslKind::Restrict;
    buildPslDirective(kind, label, d->psl_clocked_property(), d, sc, cont);
  }

  template <class C>
  void buildPslAssert(VP::Concurrent_assertion_statementContext* as,
                      const std::string& label, VScope& sc, C* cont) {
    // A VHDL assertion (LRM 11.5) is the process that asserts it whenever
    // the condition changes.
    if (pslIsVhdlCondition(as->psl_clocked_property(), sc)) {
      if constexpr (!std::is_same_v<C, package>)
        addProcess(cont, combProcess(buildConcurrentAssertion(as, sc), as));
      return;
    }
    buildPslDirective(PslKind::Assert, label, as->psl_clocked_property(), as,
                      sc, cont);
  }

  // default clock is <event>;  property p [(formals)] is <property>;
  // sequence s [(formals)] is <sequence>;
  template <class C>
  void buildPslDecl(VP::Psl_declarationContext* d, VScope& sc, C* cont) {
    if (VP::Psl_clock_declarationContext* ck = d->psl_clock_declaration()) {
      sc.pslClock = ck->expression();
      return;
    }
    VP::Psl_property_declarationContext* pd = d->psl_property_declaration();
    VP::Psl_sequence_declarationContext* sd = d->psl_sequence_declaration();
    VP::Psl_formal_listContext* fl =
        pd ? pd->psl_formal_list() : sd->psl_formal_list();
    VP::Psl_clocked_propertyContext* cp =
        pd ? pd->psl_clocked_property() : sd->psl_clocked_property();
    const std::string name = idOf(pd ? pd->identifier() : sd->identifier());
    VScope::PslDecl info;
    info.sequence = sd != nullptr;
    info.invariant = pd && pslInvariant(cp->psl_property(), sc);

    const PslGuard guard(m_inPsl);
    std::vector<VP::IdentifierContext*> formals;
    if (fl)
      for (VP::Psl_formalContext* f : fl->psl_formal())
        for (size_t k = 1; k < f->identifier().size(); k++)
          formals.push_back(f->identifier(k));
    m_pslFormals.clear();
    for (VP::IdentifierContext* f : formals) m_pslFormals.insert(idOf(f));

    VP::Psl_propertyContext* p = cp->psl_property();
    any* body = nullptr;
    expr* ck = nullptr;
    // A sequence is braces or a condition, repeated or not.
    if (sd && !p->psl_property().empty())
      pslUnsupported(p);
    else if (cp->AT() == nullptr || (ck = buildPslClock(cp->expression(), sc)))
      body = buildPslProp(p, sc);
    m_pslFormals.clear();
    if (body == nullptr) {
      sc.psl[name] = info;
      return;
    }
    if (sd) {
      sequence_decl* dc = loc(s.MakeSequence_decl(), sd);
      dc->VpiName(name);
      dc->VpiFullName(sc.fullName + "." + name);
      if (!formals.empty()) dc->Seq_formal_decls(s.MakeSeq_formal_declVec());
      for (VP::IdentifierContext* f : formals) {
        seq_formal_decl* fd = loc(s.MakeSeq_formal_decl(), f);
        fd->VpiName(idOf(f));
        fd->VpiParent(dc);
        dc->Seq_formal_decls()->push_back(fd);
      }
      if (ck) {
        clocked_seq* cs = loc(s.MakeClocked_seq(), cp);
        ck->VpiParent(cs);
        body->VpiParent(cs);
        cs->VpiClockingEvent(ck);
        cs->VpiSequenceExpr(body);
        body = cs;
      }
      body->VpiParent(dc);
      dc->Sequence_expr_multiclock_group(body);
      dc->VpiParent(cont);
      if (cont->Sequence_decls() == nullptr)
        cont->Sequence_decls(s.MakeSequence_declVec());
      cont->Sequence_decls()->push_back(dc);
      info.decl = dc;
    } else {
      property_decl* dc = loc(s.MakeProperty_decl(), pd);
      dc->VpiName(name);
      dc->VpiFullName(sc.fullName + "." + name);
      if (!formals.empty()) dc->Prop_formal_decls(s.MakeProp_formal_declVec());
      for (VP::IdentifierContext* f : formals) {
        prop_formal_decl* fd = loc(s.MakeProp_formal_decl(), f);
        fd->VpiName(idOf(f));
        fd->VpiParent(dc);
        dc->Prop_formal_decls()->push_back(fd);
      }
      property_spec* ps = loc(s.MakeProperty_spec(), cp);
      if (ck) {
        ck->VpiParent(ps);
        ps->VpiClockingEvent(ck);
      }
      body->VpiParent(ps);
      ps->VpiPropertyExpr(body);
      ps->VpiParent(dc);
      dc->Property_spec(ps);
      dc->VpiParent(cont);
      if (cont->Property_decls() == nullptr)
        cont->Property_decls(s.MakeProperty_declVec());
      cont->Property_decls()->push_back(dc);
      info.decl = dc;
    }
    sc.psl[name] = info;
  }

  // The PSL name of a built-in function as SVA's system function.
  static const char* pslBuiltin(const std::string& id) {
    static const std::map<std::string, const char*> kBuiltins = {
        {"prev", "$past"},           {"stable", "$stable"},
        {"rose", "$rose"},           {"fell", "$fell"},
        {"onehot", "$onehot"},       {"onehot0", "$onehot0"},
        {"isunknown", "$isunknown"}, {"countones", "$countones"}};
    auto it = kBuiltins.find(id);
    return it == kBuiltins.end() ? nullptr : it->second;
  }

  // The items of a verification unit bound to the architecture being
  // built, as if the architecture declared them.
  // `inherit u;` makes the items of the unit u items of this one (IEEE 1850
  // 7.2): they are built first, once for the architecture -- u may be
  // inherited twice, or be bound to the architecture itself.
  template <class C>
  void buildVunit(const VunitInfo& v, VScope& sc, C* cont,
                  std::set<const Ctx*>& built) {
    if (!built.insert(v.ctx).second) return;
    m_file = v.file;
    m_fileId = v.fileId;
    applyContext(v.context, sc);
    for (VP::Psl_vunit_itemContext* it : v.ctx->psl_vunit_item()) {
      if (it->PSL_INHERIT()) {
        for (VP::NameContext* n : it->name()) {
          auto u = m_vunitByName.find(typeMarkName(n));
          if (u == m_vunitByName.end()) {
            pslUnsupported(it);
            continue;
          }
          buildVunit(u->second, sc, cont, built);
          m_file = v.file;
          m_fileId = v.fileId;
        }
      } else if (it->block_declarative_item())
        buildBlockDeclItem(it->block_declarative_item(), sc, cont);
      else if (it->concurrent_statement())
        buildConcurrent(it->concurrent_statement(), sc, cont);
    }
  }

  // What `label : [component | entity | configuration] n [maps];` is.  The
  // name of a component or of a unit is at most a selected name -- no
  // index, slice or attribute (LRM 11.7.1); `entity e(a)` names the
  // architecture a in what parses as the actuals of a call.  Without a
  // keyword and without maps it is as well a concurrent procedure call
  // (LRM 11.4), which parses the same way: one when the name denotes a
  // procedure, a method of a shared variable, or nothing and has actuals,
  // which no unit's name has.  `why` says what a malformed one names.
  enum class InstShape { Instance, Call, Malformed };
  InstShape instantiationShape(VP::Component_instantiation_statementContext* ci,
                               VScope& sc, std::string& why) {
    VP::Instantiated_unitContext* iu = ci->instantiated_unit();
    VP::NameContext* n = iu->name();
    std::vector<VP::NameContext*> chain;
    nameChain(n, chain);
    const std::string text = n->getText();
    const bool keyword = iu->KW_ENTITY() || iu->KW_CONFIGURATION();
    bool selected = true;
    for (size_t k = 1; k < chain.size(); k++) {
      const bool arch = iu->KW_ENTITY() && k + 1 == chain.size() &&
                        iu->identifier() == nullptr &&
                        !architectureOf(chain[k], nullptr).empty();
      if (chain[k]->suffix() == nullptr && !arch) selected = false;
    }
    if (keyword) {
      if (selected) return InstShape::Instance;
      why = StrCat(iu->KW_ENTITY() ? "entity" : "configuration",
                   " name expected: \"", text, "\"");
      return InstShape::Malformed;
    }
    const bool maps = ci->generic_map_aspect() || ci->port_map_aspect();
    if (!maps && iu->KW_COMPONENT() == nullptr &&
        chain[0]->name_literal() != nullptr &&
        chain[0]->name_literal()->identifier() != nullptr) {
      std::string id;
      const std::vector<Sym>* syms = nullptr;
      const size_t i = resolveBase(chain, sc, id, syms);
      bool component = false;
      bool procedure = false;
      if (syms)
        for (const Sym& sy : *syms) {
          component = component || sy.kind == Sym::Component;
          procedure =
              procedure || (sy.kind == Sym::Subprogram && !sy.isFunction);
        }
      if (procedure && !component) return InstShape::Call;
      if (syms && !syms->empty() && syms->front().kind == Sym::Object &&
          i < chain.size() && protectedOfObject(syms->front().ts))
        return InstShape::Call;
      if (component && selected) return InstShape::Instance;
      if (syms && !syms->empty() && !component) {
        why = StrCat("\"", text,
                     "\" does not designate a procedure or a component");
        return InstShape::Malformed;
      }
      if (syms == nullptr && chain.back()->association_list())
        return InstShape::Call;
      // lib.pkg: a package.
      if (syms == nullptr && selected && chain.size() == 2) {
        std::string library = libraryName(idOf(chain[0]->name_literal()), sc);
        if (library == "work" && !m_unitLibrary.empty())
          library = m_unitLibrary;
        if (m_packages.count(packageKey(library, idOf(chain[1]->suffix())))) {
          why = StrCat("\"", text,
                       "\" does not designate a procedure or a component");
          return InstShape::Malformed;
        }
      }
    }
    if (selected) return InstShape::Instance;
    why = StrCat("component name expected: \"", text, "\"");
    return InstShape::Malformed;
  }

  // Whether the part `p` of a name that selects in a signal keeps it a
  // static name (LRM 8.1): an element of a record, or an index or a slice
  // with static bounds.
  bool staticNamePart(VP::NameContext* p, VScope& sc) {
    if (p->suffix()) return true;
    int64_t v = 0;
    if (VP::Name_slice_partContext* sl = p->name_slice_part())
      return sl->explicit_range() &&
             evalSimple(sl->explicit_range()->simple_expression(0), sc, v) &&
             evalSimple(sl->explicit_range()->simple_expression(1), sc, v);
    VP::Association_listContext* al = p->association_list();
    if (al == nullptr || p->generic_map_aspect()) return false;
    for (VP::Association_elementContext* ae : al->association_element()) {
      VP::Actual_designatorContext* ad =
          ae->actual_part() ? ae->actual_part()->actual_designator() : nullptr;
      if (ad == nullptr || ae->formal_part() || ae->actual_part()->name() ||
          ad->expression() == nullptr || !evalExpr(ad->expression(), sc, v))
        return false;
    }
    return true;
  }

  // The signals `t` reads (LRM 10.2): of a name of a signal, its longest
  // static prefix and the signals the expressions of its other parts read;
  // of any other name and of an expression, those of their parts.
  void signalsRead(antlr4::tree::ParseTree* t, VScope& sc,
                   std::vector<VP::NameContext*>& out) {
    VP::NameContext* n = dynamic_cast<VP::NameContext*>(t);
    // n(x) in an association list: the name n(x) (see actualAsName).
    if (auto* ap = dynamic_cast<VP::Actual_partContext*>(t); ap && ap->name())
      n = actualAsName(ap);
    if (n == nullptr) {
      for (antlr4::tree::ParseTree* c : t->children) signalsRead(c, sc, out);
      return;
    }
    std::vector<VP::NameContext*> chain;
    nameChain(n, chain);
    size_t first = 1;
    if (chain[0]->name_literal() && chain[0]->name_literal()->identifier()) {
      std::string id;
      const std::vector<Sym>* syms = nullptr;
      const size_t i = resolveBase(chain, sc, id, syms);
      first = std::max<size_t>(i, 1);
      if (i > 0 && syms && !syms->empty() &&
          syms->front().kind == Sym::Object &&
          any_cast<const nets*>(syms->front().obj) != nullptr) {
        size_t k = i;
        while (k < chain.size() && staticNamePart(chain[k], sc)) k++;
        const std::string key = lower(chain[k - 1]->getText());
        if (std::none_of(out.begin(), out.end(), [&](VP::NameContext* o) {
              return lower(o->getText()) == key;
            }))
          out.push_back(chain[k - 1]);
        first = k;
      }
    }
    // The parts past the prefix: their indices, ranges and actuals.
    for (size_t k = first; k < chain.size(); k++)
      for (size_t c = 1; c < chain[k]->children.size(); c++)
        signalsRead(chain[k]->children[c], sc, out);
  }

  // `[label :] [postponed] n;`, a concurrent procedure call (LRM 11.4): the
  // process that calls the procedure, then waits on the signals the
  // actuals of its formals of mode in and inout read.  Built as the
  // process `process (those signals)` is, which LRM 11.3 makes the same
  // process; with no such signal its final wait never ends: the procedure
  // is called once.
  template <class C>
  void buildConcurrentCall(VP::NameContext* n, Ctx* at, bool postponed,
                           VScope& sc, C* cont) {
    any* call = buildProcCall(n, at, sc);
    if (call == nullptr) return;
    const task* callee = nullptr;
    if (const task_call* tc = any_cast<const task_call*>(call))
      callee = tc->Task();
    else if (const method_task_call* mc =
                 any_cast<const method_task_call*>(call))
      callee = mc->Task();
    std::vector<VP::NameContext*> sigs;
    std::vector<VP::NameContext*> chain;
    nameChain(n, chain);
    if (VP::Association_listContext* al = chain.back()->association_list()) {
      const std::vector<VP::Association_elementContext*> els =
          al->association_element();
      for (size_t p = 0; p < els.size(); p++) {
        VP::Association_elementContext* ae = els[p];
        VP::Actual_partContext* ap = ae->actual_part();
        if (ap == nullptr ||
            (ap->actual_designator() && ap->actual_designator()->KW_OPEN()))
          continue;
        // The mode of the formal; of a callee unknown, read as in.
        int dir = vpiInput;
        const VectorOfio_decl* ios = callee ? callee->Io_decls() : nullptr;
        const io_decl* io = nullptr;
        if (ios && ae->formal_part() == nullptr && p < ios->size()) {
          io = ios->at(p);
        } else if (ios && ae->formal_part()) {
          VP::Formal_partContext* fp = ae->formal_part();
          for (VP::NameContext* fn : fp->name())
            for (const io_decl* d : *ios)
              if (io == nullptr && lower(d->VpiName()) == typeMarkName(fn))
                io = d;
        }
        if (io) dir = io->VpiDirection();
        if (dir == vpiInput || dir == vpiInout) signalsRead(ap, sc, sigs);
      }
    }
    if (sigs.empty()) {
      initial* in = loc(s.MakeInitial(), at);
      if (postponed) in->VhpiIsPostponedP(true);
      call->VpiParent(in);
      in->Stmt(call);
      addProcess(cont, in);
      return;
    }
    always* a = makeAlways(vpiAlways, at);
    if (postponed) a->VhpiIsPostponedP(true);
    event_control* ec = loc(s.MakeEvent_control(), at);
    if (sigs.size() == 1) {
      expr* x = buildName(sigs[0], sc);
      if (x) x->VpiParent(ec);
      ec->VpiCondition(x);
    } else {
      operation* op = makeOp(vpiEventOrOp, at);
      for (VP::NameContext* sn : sigs) addOperand(op, buildName(sn, sc));
      op->VpiParent(ec);
      ec->VpiCondition(op);
    }
    call->VpiParent(ec);
    ec->Stmt(call);
    ec->VpiParent(a);
    a->Stmt(ec);
    addProcess(cont, a);
  }

  template <class C>
  void buildConcurrent(VP::Concurrent_statementContext* cs, VScope& sc,
                       C* cont) {
    const std::string label = cs->label() ? idOf(cs->label()) : "";
    if (VP::Psl_declarationContext* pd = cs->psl_declaration()) {
      buildPslDecl(pd, sc, cont);
      return;
    }
    if (VP::Component_instantiation_statementContext* ci =
            cs->component_instantiation_statement()) {
      std::string why;
      switch (instantiationShape(ci, sc, why)) {
        case InstShape::Call:
          // `label : p(a, b);` parses as the instance of a component `p`.
          buildConcurrentCall(ci->instantiated_unit()->name(), ci, false, sc,
                              cont);
          break;
        case InstShape::Malformed:
          unsupported(ci->instantiated_unit(),
                      ErrorDefinition::UHDM_WRONG_OBJECT_TYPE, why);
          break;
        case InstShape::Instance:
          buildInstance(ci, label, sc, cont);
          break;
      }
      return;
    }
    if (VP::Generate_statementContext* g = cs->generate_statement()) {
      buildGenerate(g, label, sc, cont);
      return;
    }
    if (VP::Block_statementContext* b = cs->block_statement()) {
      // The header rule matches nothing too: a block without generics or
      // ports still has one.
      VP::Block_headerContext* h = b->block_header();
      VScope gsc;
      gen_scope* gs = openGenScope(label, b, sc, gsc, cont);
      if (VP::ConditionContext* gc = b->condition()) {
        // A guarded block (LRM 11.2): the implicit signal `guard` of the
        // block holds the guard condition, read in the enclosing scope.
        Sym sy;
        sy.ts = builtinType("boolean");
        sy.obj = makeNet("guard", sy.ts, gc, gsc);
        addNet(gs, sy.obj);
        gsc.add("guard", sy);
        cont_assign* a = loc(s.MakeCont_assign(), gc);
        expr* lhs = refTo("guard", &sy, gc, gsc);
        expr* rhs = buildExpr(gc->expression(), sc);
        lhs->VpiParent(a);
        rhs->VpiParent(a);
        a->Lhs(lhs);
        a->Rhs(rhs);
        addContAssign(gs, a);
      }
      if (h) buildBlockHeader(h, sc, gsc, gs);
      buildRegion(b->block_declarative_item(), b->concurrent_statement(), gsc,
                  gs);
      return;
    }
    VP::Concurrent_statement_with_optional_labelContext* c =
        cs->concurrent_statement_with_optional_label();
    if (c == nullptr) return;
    if (c->process_statement()) {
      processBusDrivers(c->process_statement(), sc, cont);
      addProcess(cont, buildProcess(c->process_statement(), sc));
      m_processDrivers.clear();
    } else if (c->concurrent_signal_assignment_statement()) {
      buildConcurrentSignalAssign(c->concurrent_signal_assignment_statement(),
                                  sc, cont);
    } else if (VP::Concurrent_procedure_call_statementContext* pc =
                   c->concurrent_procedure_call_statement()) {
      buildConcurrentCall(
          pc->procedure_call_statement()->procedure_call()->name(), c,
          pc->KW_POSTPONED() != nullptr, sc, cont);
    } else if (c->concurrent_assertion_statement()) {
      buildPslAssert(c->concurrent_assertion_statement(), label, sc, cont);
    } else if (c->psl_directive()) {
      buildPslStatement(c->psl_directive(), label, sc, cont);
    }
  }

  // The constant generics of an entity or a package, as parameters with
  // the instance's actuals.
  void buildGenerics(VP::Generic_clauseContext* g,
                     const std::map<std::string, GenericActual>* actuals,
                     VScope& sc, scope* m) {
    buildGenericList(genericList(g), actuals, sc, m);
  }

  // The family of the type a subprogram generic's type mark denotes: a
  // generic type of the same list is the type of its actual.
  std::string genericMarkFamily(const std::string& mark,
                                const VScope& sc) const {
    if (const std::vector<Sym>* own = sc.own(mark))
      for (const Sym& sy : *own)
        if (sy.kind == Sym::Type && sy.ts) return tsFamily(sy.ts);
    return family(mark);
  }

  // A generic subprogram of an entity, a package or a subprogram
  // (`function f (x : t) return t [is <> | is name]`): a call of the
  // formal is a call of the actual's subprogram, the one of the formal's
  // profile.  Without one -- a predefined operation, a unit that is not
  // instantiated -- the formal declares a subprogram nothing completes.
  void buildGenericSubprogram(
      VP::Interface_subprogram_declarationContext* sd,
      const std::map<std::string, GenericActual>* actuals, VScope& sc) {
    VP::Interface_subprogram_specificationContext* spec =
        sd->interface_subprogram_specification();
    VP::Interface_function_specificationContext* fn =
        spec->interface_function_specification();
    VP::DesignatorContext* des = interfaceDesignator(sd);
    VP::Formal_parameter_listContext* fpl =
        fn ? fn->formal_parameter_list()
           : spec->interface_procedure_specification()->formal_parameter_list();
    Sym formal;
    formal.kind = Sym::Subprogram;
    formal.isFunction = fn != nullptr;
    formal.formals = fpl ? fpl->interface_list() : nullptr;
    setSignature(formal, formal.formals, fn ? fn->type_mark() : nullptr);

    std::vector<Sym> candidates;
    const GenericActual* actual = nullptr;
    if (actuals) {
      auto it = actuals->find(idOf(des));
      if (it != actuals->end()) actual = &it->second;
    }
    if (actual) {
      candidates = actual->subprograms;
    } else if (VP::Interface_subprogram_defaultContext* def =
                   sd->interface_subprogram_default()) {
      if (def->BOX()) {
        visibleSubprograms(designatorKey(des), sc, candidates);
      } else {
        std::vector<VP::NameContext*> chain;
        nameChain(def->name(), chain);
        VP::Name_literalContext* lit = chain[0]->name_literal();
        std::string id;
        const std::vector<Sym>* syms = nullptr;
        if (lit && lit->operator_symbol() && chain.size() == 1) {
          visibleSubprograms(designatorKey(lit), sc, candidates);
        } else if (lit && lit->identifier() &&
                   resolveBase(chain, sc, id, syms) == chain.size()) {
          if (chain.size() == 1)
            visibleSubprograms(id, sc, candidates);
          else if (syms)
            for (const Sym& sy : *syms)
              if (sy.kind == Sym::Subprogram) candidates.push_back(sy);
        } else {
          unsupported(def, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
        }
      }
    }
    for (const Sym& cand : candidates) {
      if (cand.isFunction != formal.isFunction ||
          cand.formalTypes.size() != formal.formalTypes.size())
        continue;
      bool fits = typeFits(family(cand.returnType),
                           genericMarkFamily(formal.returnType, sc));
      for (size_t k = 0; fits && k < cand.formalTypes.size(); k++)
        fits = typeFits(family(cand.formalTypes[k]),
                        genericMarkFamily(formal.formalTypes[k], sc));
      if (!fits) continue;
      // The actual, called through the formal's own parameter names.
      Sym bound = cand;
      bound.formalNames = formal.formalNames;
      sc.add(designatorKey(des), bound);
      return;
    }
    sc.add(designatorKey(des), formal);
  }

  void buildGenericList(VP::Interface_listContext* il,
                        const std::map<std::string, GenericActual>* actuals,
                        VScope& sc, scope* m) {
    if (il == nullptr) return;
    for (VP::Interface_elementContext* ie : il->interface_element()) {
      VP::Interface_object_declarationContext* o =
          ie->interface_declaration()->interface_object_declaration();
      typespec* ts = nullptr;
      VP::Conditional_expressionContext* init = nullptr;
      if (o && o->interface_constant_declaration()) {
        ts = buildInterfaceType(
            o->interface_constant_declaration()->interface_type_indication(),
            sc);
        init = o->interface_constant_declaration()->conditional_expression();
      } else if (o && o->interface_signal_declaration() &&
                 o->interface_signal_declaration()->mode_view_indication()) {
        unsupported(ie, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
        continue;
      } else if (o && o->interface_signal_declaration()) {
        // A generic without a class is a constant.
        ts = buildInterfaceType(
            o->interface_signal_declaration()->interface_type_indication(), sc);
        init = o->interface_signal_declaration()->conditional_expression();
      } else if (VP::Interface_type_declarationContext* t =
                     ie->interface_declaration()
                         ->interface_type_declaration()) {
        // A generic type: the type its actual denotes.  Without one (a
        // definition, a top unit) it stands for a type that is not known.
        VP::IdentifierContext* id =
            t->interface_incomplete_type_declaration()->identifier();
        const std::string gname = idOf(id);
        Sym sy;
        sy.kind = Sym::Type;
        if (actuals) {
          auto it = actuals->find(gname);
          if (it != actuals->end()) sy.ts = it->second.type;
        }
        type_parameter* tp = loc(s.MakeType_parameter(), id);
        tp->VpiName(gname);
        tp->VpiFullName(sc.fullName + "." + gname);
        if (sy.ts) {
          tp->Typespec(refTs(sy.ts, tp));
        } else {
          logic_typespec* u = loc(s.MakeLogic_typespec(), id);
          u->VpiName(gname);
          sy.ts = u;
        }
        if (m->Parameters() == nullptr) m->Parameters(s.MakeAnyVec());
        tp->VpiParent(m);
        m->Parameters()->push_back(tp);
        sc.add(gname, sy);
        continue;
      } else if (VP::Interface_subprogram_declarationContext* sd =
                     ie->interface_declaration()
                         ->interface_subprogram_declaration()) {
        buildGenericSubprogram(sd, actuals, sc);
        continue;
      } else if (VP::Interface_package_declarationContext* pd =
                     ie->interface_declaration()
                         ->interface_package_declaration()) {
        // A generic package: the instance its actual names.  A definition
        // has none, nor has a top unit: the formal then stands for the
        // generic package with the generics its own map gives (`package p
        // is new g generic map (N => WIDTH)`), the others still formal -- as
        // a generic type without an actual stands for an unknown type.
        const std::string gname = idOf(pd->identifier());
        Sym sy;
        sy.kind = Sym::Package;
        bool associated = false;
        if (actuals) {
          auto it = actuals->find(gname);
          if (it != actuals->end()) {
            associated = true;
            sy.pkg = it->second.pkg;
          }
        }
        if (sy.pkg == nullptr && !associated) sy.pkg = formalPackage(pd, sc);
        // In an instance, an actual that names no package instance, or a
        // formal that stands for no package that can be built.
        if (sy.pkg == nullptr && actuals != nullptr) {
          unsupported(ie, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
          continue;
        }
        sc.add(gname, sy);
        continue;
      } else {
        unsupported(ie, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
        continue;
      }
      for (VP::IdentifierContext* id : interfaceIds(ie)) {
        const std::string gname = idOf(id);
        const GenericActual* actual = nullptr;
        if (actuals) {
          auto it = actuals->find(gname);
          if (it != actuals->end()) actual = &it->second;
        }
        makeParameter(gname, ts, init, actual, false, id, sc, m);
      }
    }
  }

  // ----------------------------------------------------------------- units
  module_inst* buildModule(EntityInfo& e, const ArchInfo* a,
                           const std::map<std::string, GenericActual>* actuals,
                           const std::string& name,
                           const std::string& fullName) {
    // A defparam onto a generic of the instance overrides its actual.
    std::map<std::string, GenericActual> overridden;
    if (m_elab && !m_svDefparams.empty()) {
      std::vector<std::pair<std::string, SvDefparamUse*>> dps =
          defparamsOf(fullName);
      if (!dps.empty()) {
        if (actuals) overridden = *actuals;
        const Formals f = formalsOf(e.ctx->generic_clause(), nullptr);
        for (auto& [name, dp] : dps) {
          const std::string generic = lower(name);
          GenericActual ga;
          if (std::find(f.generics.begin(), f.generics.end(), generic) ==
                  f.generics.end() ||
              !genericOfValue(dp->d, ga))
            continue;
          dp->used = true;
          overridden[generic] = ga;
        }
        actuals = &overridden;
      }
    }
    const VConfig* const config = m_instConfig;
    m_instConfig = nullptr;
    const std::string savedFile = m_file;
    const PathId savedFileId = m_fileId;
    VectorOftask_func* savedTf = m_unitTaskFuncs;
    any* savedObj = m_unitObj;
    module_inst* savedModule = m_curModule;
    // `work` in the unit designates the library it is analyzed into.
    const std::string savedLibrary = m_unitLibrary;
    m_unitLibrary = e.library;
    m_file = e.file;
    m_fileId = e.fileId;

    // For this unit only: not for the instances inside it.
    const PortBounds* const portBounds = m_portBounds;
    m_portBounds = nullptr;
    const PortPieceTypes* const pieceTypes = m_portPieceTypes;
    m_portPieceTypes = nullptr;
    const PortTypes* const portTypes = m_portTypes;
    m_portTypes = nullptr;
    const std::set<std::string>* const associated = m_associated;
    m_associated = nullptr;
    std::map<std::string, expr*>* const pieceDefaults = m_pieceDefaults;
    m_pieceDefaults = nullptr;
    module_inst* m = loc(s.MakeModule_inst(), e.ctx);
    m->VpiName(name);
    m->VpiFullName(fullName);
    m->VpiDefName(entityKey(e.library, e.name));
    m->VpiLibrary(e.library);
    m->VhpiLibLogicalNameP(e.library);
    m->VpiLanguage(vpiVhdlLanguage);
    if (a) m->VpiArchitectureName(a->name);
    m_curModule = m;
    m_unitObj = m;
    m_unitTaskFuncs = s.MakeTask_funcVec();

    VScope sc;
    sc.parent = &m_global;
    sc.fullName = fullName;
    const UnitScope unitScope(*this, sc);
    applyContext(e.context, sc);
    if (a) applyContext(a->context, sc);

    buildGenerics(e.ctx->generic_clause(), actuals, sc, m);

    if (VP::Port_clauseContext* p = e.ctx->port_clause()) {
      VectorOfport* ports = s.MakePortVec();
      m->Ports(ports);
      for (VP::Interface_elementContext* ie :
           p->port_list()->interface_list()->interface_element()) {
        VP::Interface_object_declarationContext* o =
            ie->interface_declaration()->interface_object_declaration();
        // port (variable v : inout t), VHDL-2019: the port is the shared
        // variable of a protected type it is associated with.
        PortDecl pd;
        if (!portDeclOf(o, pd)) {
          unsupported(ie, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
          continue;
        }
        const PortDecl* const sd = &pd;
        typespec* ts = nullptr;
        typespec* nts = nullptr;
        int dir = vpiInput;
        int mode = vhpiInMode;
        // A port of a mode view is one port of the record: its direction
        // is the one its elements share, inout when they differ.
        mode_view* view = nullptr;
        if (VP::Mode_view_indicationContext* mvi = sd->mode_view_indication) {
          view = buildViewIndication(mvi, sc, ts);
          if (view == nullptr) {
            unsupported(ie, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
            continue;
          }
          nts = ts;
          dir = viewDirection(view);
          mode = dir == vpiOutput
                     ? vhpiOutMode
                     : (dir == vpiInout ? vhpiInoutMode : vhpiInMode);
        } else {
          ts = buildInterfaceType(sd->interface_type_indication, sc);
          nts = intRangeAsVector(ts, sd->interface_type_indication);
        }
        // Only a protected type has variable ports (LRM 6.5.2).
        if (sd->variable && any_cast<class_typespec*>(ts) == nullptr) {
          unsupported(ie, ErrorDefinition::UHDM_UNSUPPORTED_TYPE);
          continue;
        }
        if (VP::Signal_modeContext* sm = sd->signal_mode) {
          dir = modeDirection(sm);
          if (sm->KW_OUT())
            mode = vhpiOutMode;
          else if (sm->KW_INOUT())
            mode = vhpiInoutMode;
          else if (sm->KW_BUFFER())
            mode = vhpiBufferMode;
          else if (sm->KW_LINKAGE())
            mode = vhpiLinkageMode;
        }
        typespec* const declTs = ts;
        typespec* const declNts = nts;
        if (!m_elab && actuals == nullptr && view == nullptr &&
            sd->conditional_expression == nullptr &&
            partlyUnconstrained(declTs) &&
            m_unconstrainedPorts.count(e.name) == 0)
          m_unconstrainedPorts[e.name] = {sd->identifier_list->identifier(0),
                                          m_file, m_fileId};
        for (VP::IdentifierContext* id : sd->identifier_list->identifier()) {
          const std::string pname = idOf(id);
          ts = declTs;
          nts = declNts;
          if (portBounds && view == nullptr && unconstrainedVector(ts)) {
            // An unconstrained port has the index range of its actual.
            auto b = portBounds->find(pname);
            if (b != portBounds->end()) {
              ts = constrain(ts,
                             {makeRange(intConst(b->second.first, id),
                                        intConst(b->second.second, id), id)},
                             id);
              if (declNts == declTs) nts = ts;
            }
          }
          if (portTypes && ts == declTs) {
            // A port of any other unconstrained type has the subtype of the
            // object it is associated with, and so has one of an anonymous
            // type.
            auto t = portTypes->find(pname);
            if (t != portTypes->end()) {
              const bool anonymous =
                  sd->interface_type_indication &&
                  sd->interface_type_indication->anonymous_type_indication();
              ts = anonymous && t->second ? t->second
                                          : constrainedByActual(ts, t->second);
              if (ts != declTs && declNts == declTs)
                nts = anonymous ? intRangeAsVector(ts, id) : ts;
            }
          }
          if (pieceTypes && ts == declTs) {
            // One associated piece by piece has the subtype its pieces give.
            auto t = pieceTypes->find(pname);
            if (t != pieceTypes->end()) {
              ts = withPieces(ts, t->second, id);
              if (ts != declTs && declNts == declTs) nts = ts;
            }
          }
          any* n = nullptr;
          if (sd->variable) {
            variables* v = makeVar(pname, nts, id, sc);
            v->VpiParent(m);
            if (m->Variables() == nullptr) m->Variables(s.MakeVariablesVec());
            m->Variables()->push_back(v);
            n = v;
          } else {
            n = makeNet(pname, nts, id, sc);
            if (sd->bus) {
              // A port of kind bus is a guarded signal, as a declared one is.
              if (nets* nt = any_cast<nets*>(n)) nt->VhpiSigKindP(vhpiBus);
              m_busSignals.insert(n);
            }
            addNet(m, n);
          }
          Sym sy;
          sy.obj = n;
          sy.ts = ts;
          sy.portDir = dir;
          sc.add(pname, sy);
          // A port's default is its initial value, whatever its mode
          // (uhdm2rtlil #2041: an undriven out / inout port keeps it).
          setInitialValue(n, sd->conditional_expression, sc, ts);
          port* pt = loc(s.MakePort(), id);
          pt->VpiName(pname);
          pt->VpiDirection(dir);
          pt->VhpiModeP(mode);
          if (view) pt->Mode_view(view);
          if (nts) pt->Typespec(refTs(nts, pt));
          ref_obj* lc = refTo(pname, &sy, id, sc);
          lc->VpiParent(pt);
          pt->Low_conn(lc);
          pt->VpiParent(m);
          ports->push_back(pt);
          // An input the instance leaves unassociated or open has the
          // value of its default expression (LRM 6.5.6.3).
          if (pieceDefaults && dir == vpiInput && sd->conditional_expression &&
              pieceDefaults->count(pname) != 0)
            (*pieceDefaults)[pname] =
                buildConditionalExpr(sd->conditional_expression, sc);
          if (associated && dir == vpiInput && sd->conditional_expression &&
              associated->count(pname) == 0) {
            if (expr* x =
                    buildConditionalExpr(sd->conditional_expression, sc)) {
              cont_assign* ca = loc(s.MakeCont_assign(), id);
              expr* lhs = refTo(pname, &sy, id, sc);
              lhs->VpiParent(ca);
              x->VpiParent(ca);
              ca->Lhs(lhs);
              ca->Rhs(x);
              addContAssign(m, ca);
            }
          }
        }
      }
    }

    // The buses the entity declares are its architecture's too.
    ArchBuses entityBuses;
    entityBuses.arch = e.ctx;
    ArchBuses* const savedEntityBuses = m_entityBuses;
    m_entityBuses = &entityBuses;
    for (VP::Entity_declarative_itemContext* it :
         e.ctx->entity_declarative_item())
      buildEntityDeclItem(it, sc, m);
    m_entityBuses = savedEntityBuses;
    // Of the entity's statements, which are simulation checks, the PSL ones
    // are part of the model.
    for (VP::Entity_statementContext* es : e.ctx->entity_statement()) {
      const std::string label = es->label() ? idOf(es->label()) : "";
      if (es->psl_declaration())
        buildPslDecl(es->psl_declaration(), sc, m);
      else if (es->psl_directive())
        buildPslStatement(es->psl_directive(), label, sc, m);
      else if (es->concurrent_assertion_statement())
        buildPslAssert(es->concurrent_assertion_statement(), label, sc, m);
    }
    if (a) {
      // The architecture may be in another file than its entity: what it
      // declares, and what is reported in it, is located there.
      m_file = a->file;
      m_fileId = a->fileId;
      // The bindings of the configuration this instance is elaborated
      // under.  Under none -- the entity itself is instantiated, or is a
      // top -- those of the one configuration declared for this
      // architecture: a design that declares a configuration is elaborated
      // through it.  Several declare as many designs, none of them this
      // one: the default binding then (LRM 7.3.3).  The definition of an
      // architecture that only a block configuration nested in a component
      // configuration configures is that configuration's too: the
      // architecture is used only there.  Its elaborated instance anywhere
      // else is under the default binding.
      const std::vector<VScope::Binding>* bindings = nullptr;
      if (config && config->entity == e.name && config->arch == a->name) {
        bindings = &config->bindings;
      } else if (config == nullptr) {
        auto cb = m_archConfigs.find(e.name + "(" + a->name + ")");
        const VConfig* only = nullptr;
        size_t count = 0;
        if (cb != m_archConfigs.end())
          for (const auto& [c, nested] : cb->second)
            if (!nested || !m_elab) {
              only = c;
              ++count;
            }
        if (count == 1) bindings = &only->bindings;
      }
      if (bindings)
        sc.bindings.insert(sc.bindings.end(), bindings->begin(),
                           bindings->end());
      {
        ArchBuses buses;
        buses.arch = a->ctx;
        buses.buses = std::move(entityBuses.buses);
        buses.order = std::move(entityBuses.order);
        ArchBuses* const savedBuses = m_archBuses;
        m_archBuses = &buses;
        buildRegion(a->ctx->block_declarative_item(),
                    a->ctx->concurrent_statement(), sc, m);
        finishResolvedBuses(buses, sc);
        m_archBuses = savedBuses;
      }
      auto vus = m_vunits.find(e.name);
      if (vus != m_vunits.end()) {
        std::set<const Ctx*> built;
        for (const VunitInfo& v : vus->second)
          if (v.arch.empty() || v.arch == a->name) buildVunit(v, sc, m, built);
      }
    }
    if (m_elab && !m_svBinds.empty()) buildSvBinds(e, sc, m);
    if (!m_unitTaskFuncs->empty()) m->Task_funcs(m_unitTaskFuncs);

    m_file = savedFile;
    m_fileId = savedFileId;
    m_unitTaskFuncs = savedTf;
    m_unitObj = savedObj;
    m_curModule = savedModule;
    m_unitLibrary = savedLibrary;
    return m;
  }

  // The package a formal generic package stands for in a unit that is not
  // instantiated: the generic package it names, built under the unit's
  // name.  Null when that package is not known.
  PackageInfo* formalPackage(VP::Interface_package_declarationContext* pd,
                             VScope& sc) {
    std::vector<VP::NameContext*> chain;
    nameChain(pd->name(), chain);
    const std::string head =
        chain.empty() ? "" : libraryName(typeMarkName(chain.front()), sc);
    std::string library =
        chain.size() > 1 && isLibrary(head) ? head : std::string();
    if (library == "work" && !m_unitLibrary.empty()) library = m_unitLibrary;
    PackageInfo* g = findPackage(library, typeMarkName(pd->name()));
    // Null too for a generic package being built further up (its own
    // formal names it again, `package n is generic (package g is new n
    // ...)`): the formal of the formal would never end.
    if (g == nullptr || g->decl == nullptr || g->inst != nullptr ||
        g->formal != nullptr || g->precompiled || g->building ||
        m_buildingDecls.count(g->decl) != 0)
      return nullptr;
    std::string region = sc.fullName;
    if (const size_t at = region.find('@'); at != std::string::npos)
      region.erase(0, at + 1);
    const std::string name = idOf(pd->identifier());
    PackageInfo*& known = m_localByName[region + "." + name];
    if (known == nullptr) {
      PackageInfo& p = m_localPackages.emplace_back();
      p.name = name;
      p.library = m_unitLibrary.empty() ? "work" : m_unitLibrary;
      p.formal = pd;
      p.instScope = &sc;
      p.decl = g->decl;
      p.body = g->body;
      p.bodyContext = g->bodyContext;
      p.context = g->context;
      p.file = g->file;
      p.fileId = g->fileId;
      p.bodyFile = g->bodyFile;
      p.bodyFileId = g->bodyFileId;
      p.qualName = region + "." + name;
      known = &p;
      ensurePackage(p);
    }
    return known;
  }

  // The generic package an instantiation names, and its actuals.  False,
  // and reported, when the package is not known.
  bool bindPackageInstance(PackageInfo& p,
                           std::map<std::string, GenericActual>& actuals) {
    const std::string savedFile = m_file;
    const PathId savedFileId = m_fileId;
    m_file = p.instFile;
    m_fileId = p.instFileId;
    std::vector<VP::NameContext*> chain;
    nameChain(p.inst->name(), chain);
    const std::string head = chain.empty() ? "" : typeMarkName(chain.front());
    std::string library =
        chain.size() > 1 && isLibrary(head) ? head : std::string();
    // work is the library the instance is analyzed into (LRM 13.2):
    // `package x is new work.g` analyzed into osvvm names osvvm.g.
    if (library == "work") library = p.library;
    PackageInfo* g = nullptr;
    // A generic package declared where the instance is.
    if (p.instScope && chain.size() == 1)
      if (const Sym* sy = p.instScope->find(head);
          sy && sy->kind == Sym::Package && sy->pkg && sy->pkg->declScope)
        g = sy->pkg;
    // pkg.inner, lib.pkg.inner: a generic package declared in a package.
    if (g == nullptr && chain.size() >= 2 && chain.back()->suffix() &&
        (chain.size() == 2 || chain[chain.size() - 2]->suffix())) {
      const std::string outerName =
          chain.size() == 2 ? head : idOf(chain[chain.size() - 2]->suffix());
      PackageInfo* outer =
          findPackage(chain.size() > 2 ? library : std::string(), outerName);
      if (outer && outer != &p) {
        ensurePackage(*outer);
        auto it = outer->scope.syms.find(idOf(chain.back()->suffix()));
        if (it != outer->scope.syms.end() && !it->second.empty() &&
            it->second.front().kind == Sym::Package && it->second.front().pkg &&
            it->second.front().pkg->declScope)
          g = it->second.front().pkg;
      }
    }
    if (g == nullptr) g = findPackage(library, typeMarkName(p.inst->name()));
    const bool ok = g != nullptr && g != &p && g->decl != nullptr &&
                    g->inst == nullptr && !g->precompiled;
    if (ok) {
      p.decl = g->decl;
      p.body = g->body;
      p.declScope = g->declScope;
      p.bodyContext = g->bodyContext;
      p.context = g->context;
      p.file = g->file;
      p.fileId = g->fileId;
      p.bodyFile = g->bodyFile;
      p.bodyFileId = g->bodyFileId;
      if (p.decl->generic_clause()) {
        VScope own;
        own.parent = &m_global;
        own.fullName = p.library + "@" + p.name;
        if (p.instScope == nullptr) applyContext(p.instContext, own);
        VScope& sc = p.instScope ? *p.instScope : own;
        actuals = genericActuals(genericList(p.decl->generic_clause()),
                                 p.inst->generic_map_aspect(), sc);
      }
    } else {
      unsupported(p.inst, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
    }
    m_file = savedFile;
    m_fileId = savedFileId;
    return ok;
  }

  void ensurePackage(PackageInfo& p) {
    if (p.built || p.building) return;
    std::map<std::string, GenericActual> actuals;
    if (p.inst && p.decl == nullptr) {
      p.building = true;
      const bool ok = bindPackageInstance(p, actuals);
      p.building = false;
      if (!ok) {
        p.built = true;
        return;
      }
    }
    if (p.decl == nullptr) return;
    // An uninstantiated generic package declares nothing by itself.
    if (p.inst == nullptr && p.formal == nullptr && p.decl->generic_clause()) {
      p.built = true;
      return;
    }
    // A formal package: the generics its map associates, else none -- the
    // package is then read as a definition, as a unit with generics is.
    std::map<std::string, GenericActual>* bound = &actuals;
    if (p.formal) {
      VP::Generic_map_aspectContext* gm =
          p.formal->interface_package_generic_map_aspect()
              ->generic_map_aspect();
      if (gm == nullptr || p.instScope == nullptr ||
          p.decl->generic_clause() == nullptr)
        bound = nullptr;
      else
        actuals = genericActuals(genericList(p.decl->generic_clause()), gm,
                                 *p.instScope);
    }
    if (p.qualName.empty()) p.qualName = p.name;
    p.building = true;
    m_buildingDecls.insert(p.decl);
    const std::string savedFile = m_file;
    const PathId savedFileId = m_fileId;
    VectorOftask_func* savedTf = m_unitTaskFuncs;
    any* savedObj = m_unitObj;
    const std::string savedLibrary = m_unitLibrary;
    const std::string savedPackage = m_unitPackage;
    m_file = p.file;
    m_fileId = p.fileId;
    m_unitLibrary = p.library;
    m_unitPackage = p.qualName;

    package* pk = loc(s.MakePackage(), p.decl);
    pk->VpiName(p.qualName);
    pk->VpiDefName(p.library + "@" + p.qualName);
    pk->VpiFullName(p.library + "@" + p.qualName);
    pk->VpiLibrary(p.library);
    pk->VhpiLibLogicalNameP(p.library);
    pk->VpiLanguage(vpiVhdlLanguage);
    pk->VpiParent(m_design);
    p.uhdm = pk;
    m_unitObj = pk;
    m_unitTaskFuncs = s.MakeTask_funcVec();
    p.scope.parent = p.declScope ? p.declScope : &m_global;
    p.scope.fullName = p.library + "@" + p.qualName;
    applyContext(p.context, p.scope);
    buildGenerics(p.decl->generic_clause(), bound, p.scope, pk);
    for (VP::Package_declarative_itemContext* it :
         p.decl->package_declarative_item()) {
      if (it->process_or_package_declarative_item())
        buildPackageItem(it->process_or_package_declarative_item(), p.scope,
                         pk);
      else if (it->component_declaration())
        registerComponent(it->component_declaration(), p.scope);
      else if (it->signal_declaration())
        buildSignalDecl(it->signal_declaration(), p.scope, pk);
      else if (it->mode_view_declaration())
        buildModeView(it->mode_view_declaration(), p.scope, pk);
      else
        unsupported(it, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
    }
    if (p.body) {
      m_file = p.bodyFile;
      m_fileId = p.bodyFileId;
      p.scope.inBody = true;
      applyContext(p.bodyContext, p.scope);
      for (VP::Process_declarative_itemContext* it :
           p.body->process_declarative_item())
        buildProcessDeclItem(it, p.scope, pk);
      p.scope.inBody = false;
    }
    if (!m_unitTaskFuncs->empty()) pk->Task_funcs(m_unitTaskFuncs);
    if (m_design->AllPackages() == nullptr)
      m_design->AllPackages(s.MakePackageVec());
    m_design->AllPackages()->push_back(pk);
    if (m_design->TopPackages() == nullptr)
      m_design->TopPackages(s.MakePackageVec());
    m_design->TopPackages()->push_back(pk);

    m_file = savedFile;
    m_fileId = savedFileId;
    m_unitTaskFuncs = savedTf;
    m_unitObj = savedObj;
    m_unitLibrary = savedLibrary;
    m_unitPackage = savedPackage;
    m_buildingDecls.erase(m_buildingDecls.find(p.decl));
    p.building = false;
    p.built = true;
  }

  // ------------------------------------------------------------ discovery
  // The component configurations of a block configuration, those of its
  // nested blocks and generates included: the bindings of one architecture.
  // False when an item is not read.
  bool configBindings(VP::Block_configurationContext* bc,
                      std::vector<VScope::Binding>& out) {
    for (VP::Configuration_itemContext* it : bc->configuration_item()) {
      if (VP::Block_configurationContext* nb = it->block_configuration()) {
        if (!configBindings(nb, out)) return false;
        continue;
      }
      VP::Component_configurationContext* cc = it->component_configuration();
      // A verification unit is not read.
      if (cc == nullptr || !cc->verification_unit_binding_indication().empty())
        return false;
      VP::Block_configurationContext* nested = cc->block_configuration();
      if (nested && nested->configuration_item().empty()) nested = nullptr;
      if (cc->binding_indication() == nullptr && nested == nullptr) continue;
      VScope::Binding b;
      b.fromConfig = true;
      b.file = m_file;
      b.fileId = m_fileId;
      b.bi = cc->binding_indication();
      b.comp = typeMarkName(cc->component_specification()->name());
      for (VP::LabelContext* l :
           cc->component_specification()->instantiation_list()->label())
        b.labels.push_back(lower(l->getText()));
      if (nested) {
        // The configuration of the architecture of the entity bound here:
        // the one the binding names, or the default one, the component's.
        VP::Entity_aspectContext* ea = b.bi ? b.bi->entity_aspect() : nullptr;
        if (nested->block_specification()->generate_specification() ||
            (ea && !ea->KW_ENTITY()))
          return false;
        VConfig sub;
        sub.entity = ea ? typeMarkName(ea->name()) : b.comp;
        sub.arch = lower(nested->block_specification()->label()->getText());
        const std::string bound =
            ea ? architectureOf(ea->name(), ea->identifier()) : "";
        if (!bound.empty() && bound != sub.arch) return false;
        if (!configBindings(nested, sub.bindings)) return false;
        m_nestedConfigs.push_back(std::move(sub));
        b.config = &m_nestedConfigs.back();
      }
      out.push_back(b);
    }
    return true;
  }

  // configuration c of e is for a ... end for; end;  names an entity and
  // one of its architectures, and binds the component instances of that
  // architecture -- and, through the block configurations nested in its
  // component configurations, those of the architectures bound there.
  void registerConfiguration(VP::Configuration_declarationContext* cd,
                             const std::string& library) {
    VP::Block_configurationContext* bc = cd->block_configuration();
    VConfig ci;
    ci.entity = typeMarkName(cd->name());
    ci.library = library;
    ci.arch = lower(bc->block_specification()->label()->getText());
    if (!cd->verification_unit_binding_indication().empty() ||
        bc->block_specification()->generate_specification() ||
        !configBindings(bc, ci.bindings)) {
      unsupported(cd, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
      return;
    }
    const std::string name = idOf(cd->identifier(0));
    if (m_configs.count(name)) {
      m_configs[name] = std::move(ci);
      return;
    }
    const VConfig& c = m_configs[name] = std::move(ci);
    if (!c.bindings.empty())
      m_archConfigs[c.entity + "(" + c.arch + ")"].emplace_back(&c, false);
    registerNestedConfigs(c.bindings);
  }

  // The block configurations nested in the component configurations of
  // `bindings`, at any depth, under the architecture each configures.
  void registerNestedConfigs(const std::vector<VScope::Binding>& bindings) {
    for (const VScope::Binding& b : bindings) {
      if (b.config == nullptr) continue;
      if (!b.config->bindings.empty())
        m_archConfigs[b.config->entity + "(" + b.config->arch + ")"]
            .emplace_back(b.config, true);
      registerNestedConfigs(b.config->bindings);
    }
  }

  // The entities the configuration specifications of a declarative part
  // bind: instantiated under a component's name.
  static void collectBound(
      const std::vector<VP::Block_declarative_itemContext*>& decls,
      std::set<std::string>& out) {
    for (VP::Block_declarative_itemContext* d : decls) {
      VP::Configuration_specificationContext* cf =
          d->configuration_specification();
      if (cf == nullptr) continue;
      VP::Binding_indicationContext* bi = nullptr;
      if (auto s1 = cf->simple_configuration_specification())
        bi = s1->binding_indication();
      else if (auto s2 = cf->compound_configuration_specification())
        bi = s2->binding_indication();
      addBound(bi, out);
    }
  }

  // The entity, or the configuration, a binding indication names.
  static void addBound(VP::Binding_indicationContext* bi,
                       std::set<std::string>& out) {
    if (bi && bi->entity_aspect() && !bi->entity_aspect()->KW_OPEN())
      out.insert(typeMarkName(bi->entity_aspect()->name()));
  }

  void collectInstantiated(
      const std::vector<VP::Concurrent_statementContext*>& sts,
      std::set<std::string>& out) {
    for (VP::Concurrent_statementContext* cs : sts) {
      if (auto ci = cs->component_instantiation_statement()) {
        out.insert(typeMarkName(ci->instantiated_unit()->name()));
      } else if (auto b = cs->block_statement()) {
        collectBound(b->block_declarative_item(), out);
        collectInstantiated(b->concurrent_statement(), out);
      } else if (auto g = cs->generate_statement()) {
        if (auto fg = g->for_generate_statement()) {
          collectBound(fg->generate_statement_body()->block_declarative_item(),
                       out);
          collectInstantiated(
              fg->generate_statement_body()->concurrent_statement(), out);
        }
        if (auto ig = g->if_generate_statement())
          for (auto body : ig->generate_statement_body()) {
            collectBound(body->block_declarative_item(), out);
            collectInstantiated(body->concurrent_statement(), out);
          }
        if (auto cg = g->case_generate_statement())
          for (auto alt : cg->case_generate_alternative()) {
            collectBound(
                alt->generate_statement_body()->block_declarative_item(), out);
            collectInstantiated(
                alt->generate_statement_body()->concurrent_statement(), out);
          }
      }
    }
  }

  // ------------------------------------------- VHDL packages mirrored to SV
 public:
  // The spellings SystemVerilog gives the VHDL name `name` (which has no
  // case): those of its identifiers that are `name` without case, else the
  // name itself.
  static std::vector<std::string> svSpellings(
      const std::string& name, const std::set<std::string>& words) {
    std::vector<std::string> out;
    for (const std::string& w : words)
      if (lower(w) == name) out.push_back(w);
    if (out.empty()) out.push_back(name);
    return out;
  }

  // A typespec as a SystemVerilog data type: `base` precedes the name,
  // `unpacked` (its unpacked dimensions) follows it; an empty base when it
  // has none here.  `names`: the types already declared, by their SV name.
  // An array of a scalar logic or bit is packed; an array of anything else
  // (vectors, records, enumerations) is unpacked.
  struct SvType {
    std::string base;
    std::string unpacked;
  };
  using SvNames = std::map<const typespec*, std::string>;
  static SvType svTypeOf(const typespec* ts, const std::set<std::string>& words,
                         const SvNames* names = nullptr) {
    SvType out;
    if (ts == nullptr) return out;
    if (names)
      if (auto it = names->find(ts); it != names->end()) {
        out.base = it->second;
        return out;
      }
    auto ranges = [](const VectorOfrange* rs, std::string& out) {
      if (rs == nullptr) return true;
      for (const range* r : *rs) {
        int64_t l = 0, h = 0;
        if (!constValue(r->Left_expr(), l) || !constValue(r->Right_expr(), h))
          return false;
        StrAppend(&out, " [", l, ":", h, "]");
      }
      return true;
    };
    if (const logic_typespec* lt = any_cast<const logic_typespec*>(ts)) {
      if (lt->Elem_typespec()) return out;
      std::string b = lt->VpiSigned() ? "logic signed" : "logic";
      if (!ranges(lt->Ranges(), b)) return out;
      out.base = b;
    } else if (const bit_typespec* bt = any_cast<const bit_typespec*>(ts)) {
      std::string b = "bit";
      if (!ranges(bt->Ranges(), b)) return out;
      out.base = b;
    } else if (any_cast<const int_typespec*>(ts) ||
               any_cast<const integer_typespec*>(ts)) {
      out.base = "int";
    } else if (const enum_typespec* et = any_cast<const enum_typespec*>(ts)) {
      // Literals in order, each at its position (LRM 5.2.2.1); a character
      // literal has no SystemVerilog name.
      if (et->Enum_consts() == nullptr || et->Enum_consts()->empty())
        return out;
      const size_t n = et->Enum_consts()->size();
      int64_t w = 1;
      while ((int64_t{1} << w) < static_cast<int64_t>(n)) w++;
      std::string b = StrCat("enum logic [", w - 1, ":0] {");
      for (size_t i = 0; i < n; i++) {
        const std::string lit(et->Enum_consts()->at(i)->VpiName());
        if (lit.empty() || lit[0] == '\'') return out;
        const std::vector<std::string> sp = svSpellings(lit, words);
        StrAppend(&b, i ? ", " : "", sp.front());
      }
      out.base = b + "}";
    } else if (const struct_typespec* st =
                   any_cast<const struct_typespec*>(ts)) {
      if (st->Members() == nullptr) return out;
      std::string b = "struct packed {";
      for (const typespec_member* m : *st->Members()) {
        const SvType t =
            svTypeOf(m->Typespec() ? m->Typespec()->Actual_typespec() : nullptr,
                     words, names);
        // A packed struct has no unpacked member.
        if (t.base.empty() || !t.unpacked.empty()) return out;
        const std::vector<std::string> sp =
            svSpellings(std::string(m->VpiName()), words);
        // A field has one name: the one SystemVerilog spells, if only one.
        StrAppend(&b, " ", t.base, " ",
                  sp.size() == 1 ? sp[0] : std::string(m->VpiName()), ";");
      }
      out.base = b + " }";
    } else if (const array_typespec* at = any_cast<const array_typespec*>(ts)) {
      // Constrained only: an unconstrained array type has no SV type.
      if (at->Ranges() == nullptr || at->Ranges()->empty()) return out;
      const typespec* ets = at->Elem_typespec()
                                ? at->Elem_typespec()->Actual_typespec()
                                : nullptr;
      std::string dims;
      if (!ranges(at->Ranges(), dims)) return out;
      const SvType e = svTypeOf(ets, words, names);
      if (e.base.empty()) return out;
      const bool scalar = (e.base == "logic" || e.base == "bit") &&
                          e.unpacked.empty() &&
                          !any_cast<const enum_typespec*>(ets);
      if (scalar) {
        out.base = e.base + dims;
      } else {
        out.base = e.base;
        out.unpacked = dims + e.unpacked;
      }
    }
    return out;
  }

  // A value of the interpreter as a SystemVerilog constant of type `ts`;
  // empty when it has no spelling.
  static std::string svValueOf(const Val& v, const typespec* ts,
                               const std::set<std::string>& words) {
    if (v.kind == Val::Int) {
      if (const enum_typespec* et = any_cast<const enum_typespec*>(ts)) {
        if (et->Enum_consts() == nullptr || v.i < 0 ||
            v.i >= static_cast<int64_t>(et->Enum_consts()->size()))
          return "";
        return svSpellings(std::string(et->Enum_consts()->at(v.i)->VpiName()),
                           words)
            .front();
      }
      if (v.boolean) return v.i ? "1'b1" : "1'b0";
      return std::to_string(v.i);
    }
    if (v.kind == Val::Char && (v.cls == Val::Bit || v.cls == Val::Logic)) {
      const char c = static_cast<char>(v.i);
      return StrCat("1'b", c == '0' || c == 'L'   ? "0"
                           : c == '1' || c == 'H' ? "1"
                           : c == 'Z'             ? "z"
                                                  : "x");
    }
    if (v.kind == Val::Record) {
      const struct_typespec* st = any_cast<const struct_typespec*>(ts);
      if (st == nullptr || st->Members() == nullptr ||
          st->Members()->size() != v.elems.size())
        return "";
      std::string out = "'{";
      for (size_t i = 0; i < v.elems.size(); i++) {
        const typespec_member* m = st->Members()->at(i);
        const std::string e = svValueOf(
            v.elems[i],
            m->Typespec() ? m->Typespec()->Actual_typespec() : nullptr, words);
        if (e.empty()) return "";
        StrAppend(&out, i ? ", " : "", e);
      }
      return out + "}";
    }
    if (v.kind != Val::Array || v.elems.empty()) return "";
    // A vector: its bits, leftmost first.
    bool bits = true;
    for (const Val& e : v.elems)
      bits = bits && e.kind == Val::Char &&
             (e.cls == Val::Bit || e.cls == Val::Logic);
    if (bits) {
      std::string b;
      for (const Val& e : v.elems) {
        const char c = static_cast<char>(e.i);
        b += c == '0' || c == 'L'   ? '0'
             : c == '1' || c == 'H' ? '1'
             : c == 'Z'             ? 'z'
                                    : 'x';
      }
      return StrCat(b.size(), "'b", b);
    }
    // An array of composites: an assignment pattern, leftmost first.
    const array_typespec* at = any_cast<const array_typespec*>(ts);
    const typespec* ets = (at && at->Elem_typespec())
                              ? at->Elem_typespec()->Actual_typespec()
                              : nullptr;
    if (ets == nullptr) return "";
    std::string out = "'{";
    for (size_t i = 0; i < v.elems.size(); i++) {
      const std::string e = svValueOf(v.elems[i], ets, words);
      if (e.empty()) return "";
      StrAppend(&out, i ? ", " : "", e);
    }
    return out + "}";
  }

  // The SystemVerilog source of the VHDL packages of `d` that `mirror`
  // names: their types, and their constants with the values elaboration
  // folds -- a call, an aggregate.
  std::string svMirrorSource(const design* d, const SvMirror& mirror) {
    std::string src;
    if (d->AllPackages() == nullptr) return src;
    for (const std::string& svName : mirror.packages) {
      if (mirror.declared.count(svName) != 0) continue;
      const package* pkg = nullptr;
      for (const package* p : *d->AllPackages())
        if (p->VpiLanguage() == vpiVhdlLanguage &&
            p->VpiDefName() == StrCat("work@", lower(svName)))
          pkg = p;
      if (pkg == nullptr) continue;
      auto pit = m_packages.find(packageKey("work", lower(svName)));
      VScope* psc = pit != m_packages.end() ? &pit->second.scope : nullptr;
      // The symbol `name` declares in the package itself, of `kind`.
      auto local = [&](const std::string& name, Sym::Kind kind,
                       const any* obj) -> const Sym* {
        if (psc == nullptr) return nullptr;
        auto it = psc->syms.find(lower(name));
        if (it == psc->syms.end()) return nullptr;
        for (const Sym& sy : it->second)
          if (sy.kind == kind &&
              (obj == nullptr || sy.obj == obj || sy.ts == obj))
            return &sy;
        return nullptr;
      };
      StrAppend(&src, "package ", svName, ";\n");
      SvNames names;
      std::set<std::string> enumLits;  // an SV enum literal is declared once
      if (pkg->Typespecs())
        for (const typespec* ts : *pkg->Typespecs()) {
          const std::string name(ts->VpiName());
          // Only a type the package declares; once.
          if (name.empty() || names.count(ts) ||
              local(name, Sym::Type, ts) == nullptr)
            continue;
          const SvType t = svTypeOf(ts, mirror.words, &names);
          if (t.base.empty()) continue;
          if (const enum_typespec* et = any_cast<const enum_typespec*>(ts)) {
            bool clash = false;
            for (const enum_const* c : *et->Enum_consts())
              clash = clash || enumLits.count(std::string(c->VpiName()));
            if (clash) continue;
            for (const enum_const* c : *et->Enum_consts())
              enumLits.insert(std::string(c->VpiName()));
          }
          const std::vector<std::string> sp = svSpellings(name, mirror.words);
          for (const std::string& n : sp)
            StrAppend(&src, "  typedef ", t.base, " ", n, t.unpacked, ";\n");
          names.emplace(ts, sp.front());
        }
      if (pkg->Param_assigns())
        for (const param_assign* pa : *pkg->Param_assigns()) {
          const parameter* p = any_cast<const parameter*>(pa->Lhs());
          if (p == nullptr) continue;
          const typespec* pts =
              p->Typespec() ? p->Typespec()->Actual_typespec() : nullptr;
          std::string lit;
          SvType t;
          const constant* k = any_cast<const constant*>(pa->Rhs());
          if (k && k->VpiValue().rfind("STRING:", 0) == 0) {
            if (!VhdlUhdmBuilder::svLiteralOf(k->VpiValue(), k->VpiSize(), lit))
              continue;
            t.base = "string";
          } else {
            if (pts == nullptr || any_cast<const integer_typespec*>(pts))
              t.base = "int";
            else
              t = svTypeOf(pts, mirror.words, &names);
            if (t.base.empty()) continue;
            Val v;
            const Sym* sy = local(std::string(p->VpiName()), Sym::Object, p);
            if (sy && psc && symVal(*sy, *psc, v))
              lit = svValueOf(v, pts, mirror.words);
            else if (k && !any_cast<const enum_typespec*>(pts))
              VhdlUhdmBuilder::svLiteralOf(k->VpiValue(), k->VpiSize(), lit);
          }
          if (lit.empty()) continue;
          for (const std::string& n :
               svSpellings(std::string(p->VpiName()), mirror.words))
            StrAppend(&src, "  localparam ", t.base, " ", n, t.unpacked, " = ",
                      lit, ";\n");
        }
      src += "endpackage\n";
    }
    return src;
  }

 private:
  // ------------------------------------------------- mixed-language binding
  // The VHDL entity a SystemVerilog instance designates, when SystemVerilog
  // elaboration left the instance without a definition of its own.
  EntityInfo* vhdlEntityOf(const module_inst* inst) {
    if (inst->VpiLanguage() == vpiVhdlLanguage) return nullptr;
    return vhdlEntityOf(inst->VpiDefName());
  }

  // `def` is a definition name as SystemVerilog spells it: `work@e`,
  // `work@parent::e` (an undefined module) or a bare `e`.
  EntityInfo* vhdlEntityOf(std::string_view def) {
    if (size_t p = def.rfind("::"); p != std::string_view::npos)
      def = def.substr(p + 2);
    // SystemVerilog names its own library `work`; another VHDL library
    // designates the entity of that library.
    std::string library;
    if (size_t p = def.rfind('@'); p != std::string_view::npos) {
      library = lower(def.substr(0, p));
      if (library == "work" || !isLibrary(library)) library.clear();
      def = def.substr(p + 1);
    }
    EntityInfo* e = findEntity(lower(def), library);
    if (e == nullptr) return nullptr;
    // A SystemVerilog module of that name takes precedence.
    if (m_design->AllModules())
      for (const module_inst* m : *m_design->AllModules())
        if (m->VpiLanguage() != vpiVhdlLanguage &&
            m->VpiDefName() == StrCat("work@", def))
          return nullptr;
    return e;
  }

  module_inst* bindSvInstance(module_inst* sv, EntityInfo& e) {
    std::map<std::string, GenericActual> generics;
    if (sv->Param_assigns()) {
      for (param_assign* pa : *sv->Param_assigns()) {
        if (pa->Lhs() == nullptr) continue;
        GenericActual ga;
        if (typespec* ts = dynamic_cast<typespec*>(pa->Rhs())) {
          // A type: the actual of a generic type (`#(.T(logic [5:0]))`).
          ga.type = ts;
        } else if (constValue(pa->Rhs(), ga.value)) {
          ga.hasValue = true;
        } else {
          ga.ex = dynamic_cast<expr*>(pa->Rhs());
          // A string: its characters, for what is folded from it.
          if (const constant* k = any_cast<const constant*>(pa->Rhs());
              k && k->VpiValue().rfind("STRING:", 0) == 0) {
            ga.hasStr = true;
            ga.str = std::string(k->VpiValue().substr(7));
          }
        }
        generics[lower(pa->Lhs()->VpiName())] = ga;
      }
    }
    // A type override (`#(.T(logic [5:0]))`) is a type_parameter of the
    // instance, not a param_assign: the actual of a generic type.
    if (sv->Parameters()) {
      for (any* p : *sv->Parameters()) {
        type_parameter* tp = any_cast<type_parameter*>(p);
        if (tp == nullptr || tp->Typespec() == nullptr) continue;
        typespec* ts = const_cast<typespec*>(tp->Typespec()->Actual_typespec());
        if (ts == nullptr) continue;
        GenericActual& ga = generics[lower(tp->VpiName())];
        if (ga.type == nullptr && !ga.hasValue && ga.ex == nullptr)
          ga.type = ts;
      }
    }
    // An unconstrained port has the index range of its actual (LRM
    // 6.5.6.3): of the SystemVerilog object, or part-select, connected to
    // it, by name or by position.
    PortBounds portBounds;
    if (sv->Ports()) {
      const Formals f = formalsOf(nullptr, e.ctx->port_clause());
      for (size_t i = 0; i < sv->Ports()->size(); i++) {
        const port* svp = sv->Ports()->at(i);
        const std::string formal =
            !svp->VpiName().empty()
                ? lower(svp->VpiName())
                : (i < f.ports.size() ? f.ports[i] : std::string());
        int64_t l = 0, r = 0;
        if (!formal.empty() && svActualBounds(svp->High_conn(), l, r))
          portBounds[formal] = {l, r};
      }
    }
    m_portBounds = &portBounds;
    module_inst* m =
        buildModule(e, e.archs.empty() ? nullptr : &e.archs.back(), &generics,
                    std::string(sv->VpiName()), std::string(sv->VpiFullName()));
    m->VpiFile(sv->VpiFile());
    m->VpiLineNo(sv->VpiLineNo());
    m->VpiColumnNo(sv->VpiColumnNo());
    m->VpiEndLineNo(sv->VpiEndLineNo());
    m->VpiEndColumnNo(sv->VpiEndColumnNo());
    m->VpiParent(sv->VpiParent());
    // Connections: by name (SystemVerilog keeps the case it was written
    // in), or by position.
    if (m->Ports() && sv->Ports()) {
      for (size_t i = 0; i < sv->Ports()->size(); i++) {
        port* svp = sv->Ports()->at(i);
        if (svp->High_conn() == nullptr) continue;
        port* target = nullptr;
        if (!svp->VpiName().empty()) {
          target = findPort(m, lower(svp->VpiName()));
        } else if (i < m->Ports()->size()) {
          target = m->Ports()->at(i);
        }
        if (target == nullptr) {
          // A connection to a port the entity does not declare.
          reportAt(svp, ErrorDefinition::UHDM_UNSUPPORTED_STMT,
                   StrCat(e.name, ".", svp->VpiName()));
          continue;
        }
        svp->High_conn()->VpiParent(target);
        target->High_conn(svp->High_conn());
      }
    }
    return m;
  }

  // The index range of a SystemVerilog actual of one packed dimension with
  // static bounds: a vector object, or a part-select of one.
  static bool svActualBounds(const any* x, int64_t& l, int64_t& r) {
    if (x == nullptr) return false;
    if (const part_select* ps = any_cast<const part_select*>(x))
      return constValue(ps->Left_range(), l) &&
             constValue(ps->Right_range(), r);
    const ref_obj* ro = any_cast<const ref_obj*>(x);
    const any* obj = ro ? ro->Actual_group() : nullptr;
    const ref_typespec* rt = nullptr;
    if (const nets* n = any_cast<const nets*>(obj))
      rt = n->Typespec();
    else if (const variables* v = any_cast<const variables*>(obj))
      rt = v->Typespec();
    const typespec* ts = rt ? rt->Actual_typespec() : nullptr;
    const VectorOfrange* rs = rangesOf(ts);
    return rs && rs->size() == 1 &&
           (any_cast<const logic_typespec*>(ts) ||
            any_cast<const bit_typespec*>(ts)) &&
           rangeBounds(ts, l, r);
  }

  static port* findPort(module_inst* m, const std::string& name) {
    for (port* p : *m->Ports())
      if (p->VpiName() == name) return p;
    return nullptr;
  }

  // Replaces, under `modules`, every SystemVerilog instance of a VHDL entity
  // by the entity's elaboration; recurses into the SystemVerilog hierarchy.
  void bindSvModules(VectorOfmodule_inst* modules,
                     VectorOfgen_scope_array* gens,
                     std::set<std::string>& bound) {
    if (modules) {
      for (module_inst*& m : *modules) {
        if (EntityInfo* e = vhdlEntityOf(m)) {
          m = bindSvInstance(m, *e);
          bound.insert(e->name);
        } else if (m->VpiLanguage() != vpiVhdlLanguage) {
          bindSvModules(m->Modules(), m->Gen_scope_arrays(), bound);
        }
      }
    }
    if (gens)
      for (gen_scope_array* ga : *gens)
        if (ga->Gen_scopes())
          for (gen_scope* gs : *ga->Gen_scopes())
            bindSvModules(gs->Modules(), gs->Gen_scope_arrays(), bound);
  }

 public:
  std::string build(design* d, const std::vector<VhdlParseFile*>& files,
                    const std::vector<std::string>& requestedTops) {
    m_design = d;
    struct PendingArch {
      std::string entity;
      std::string library;  // an architecture is of its library's entity
      ArchInfo info;
    };
    std::vector<PendingArch> archs;
    std::vector<VunitInfo> unbound;
    for (VhdlParseFile* f : files) {
      auto* df = dynamic_cast<VP::Design_fileContext*>(f->getTree());
      if (df == nullptr) continue;
      const std::string file(FileSystem::getInstance()->toPath(f->getFileId()));
      const std::string library = lower(f->getLibrary());
      m_libraries.insert(library);
      for (VP::Design_unitContext* du : df->design_unit()) {
        VP::Context_clauseContext* cc = du->context_clause();
        VP::Library_unitContext* lu = du->library_unit();
        if (VP::Primary_unitContext* pu = lu->primary_unit()) {
          if (VP::Entity_declarationContext* ed = pu->entity_declaration()) {
            const std::string name = idOf(ed->identifier(0));
            const std::string key = entityKey(library, name);
            EntityInfo& e = m_entities[key];
            if (e.ctx == nullptr) m_entityOrder.push_back(key);
            e.name = name;
            e.library = library;
            e.ctx = ed;
            e.context = cc;
            e.file = file;
            e.fileId = f->getFileId();
            e.libraryCell = f->isLibraryCell();
          } else if (VP::Package_declarationContext* pd =
                         pu->package_declaration()) {
            const std::string name = idOf(pd->identifier(0));
            PackageInfo& p = m_packages[packageKey(library, name)];
            p.name = name;
            p.library = library;
            p.decl = pd;
            p.context = cc;
            p.file = file;
            p.fileId = f->getFileId();
          } else if (VP::Package_instantiation_declarationContext* pi =
                         pu->package_instantiation_declaration()) {
            const std::string name = idOf(pi->identifier());
            PackageInfo& p = m_packages[packageKey(library, name)];
            p.name = name;
            p.library = library;
            p.inst = pi;
            p.instContext = cc;
            p.instFile = file;
            p.instFileId = f->getFileId();
          } else if (VP::Configuration_declarationContext* cd =
                         pu->configuration_declaration()) {
            m_file = file;
            m_fileId = f->getFileId();
            registerConfiguration(cd, library);
          } else if (VP::Context_declarationContext* cx =
                         pu->context_declaration()) {
            m_contexts[packageKey(library, idOf(cx->identifier(0)))] =
                cx->context_clause();
          } else if (VP::Verification_unitContext* vu = pu->verification_unit();
                     vu && vu->KW_VUNIT()) {
            // vunit v (ent) / vunit v (ent(arch)): built with the
            // architecture it is bound to.  vunit v: with the units that
            // inherit it.
            VunitInfo v;
            v.ctx = vu;
            v.context = cc;
            v.file = file;
            v.fileId = f->getFileId();
            m_vunitByName[idOf(vu->identifier())] = v;
            for (VP::Psl_vunit_itemContext* it : vu->psl_vunit_item())
              if (it->PSL_INHERIT())
                for (VP::NameContext* n : it->name())
                  m_inheritedVunits.insert(typeMarkName(n));
            std::vector<VP::NameContext*> chain;
            if (vu->name()) nameChain(vu->name(), chain);
            VP::Association_listContext* al =
                chain.size() == 2 ? chain[1]->association_list() : nullptr;
            if (vu->name() == nullptr) {
              unbound.push_back(v);
            } else if (chain.size() == 1 ||
                       (al && al->association_element().size() == 1)) {
              if (al) v.arch = lower(al->association_element(0)->getText());
              m_vunits[typeMarkName(chain[0])].push_back(v);
            } else {
              m_file = file;
              m_fileId = f->getFileId();
              unsupported(pu, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
            }
          } else {
            m_file = file;
            m_fileId = f->getFileId();
            unsupported(pu, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
          }
        } else if (VP::Secondary_unitContext* su = lu->secondary_unit()) {
          if (VP::Architecture_bodyContext* ab = su->architecture_body()) {
            PendingArch pa;
            pa.entity = typeMarkName(ab->name());
            pa.library = library;
            pa.info.name = idOf(ab->identifier(0));
            pa.info.ctx = ab;
            pa.info.context = cc;
            pa.info.file = file;
            pa.info.fileId = f->getFileId();
            archs.push_back(pa);
          } else if (VP::Package_bodyContext* pb = su->package_body()) {
            PackageInfo& p =
                m_packages[packageKey(library, idOf(pb->identifier(0)))];
            p.body = pb;
            p.bodyContext = cc;
            p.bodyFile = file;
            p.bodyFileId = f->getFileId();
          }
        }
      }
    }
    for (PendingArch& pa : archs) {
      auto it = m_entities.find(entityKey(pa.library, pa.entity));
      if (it == m_entities.end()) {
        m_file = pa.info.file;
        m_fileId = pa.info.fileId;
        unsupported(pa.info.ctx, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
        continue;
      }
      // A later architecture of the same name replaces the earlier one.
      std::vector<ArchInfo>& v = it->second.archs;
      v.erase(std::remove_if(
                  v.begin(), v.end(),
                  [&](const ArchInfo& a) { return a.name == pa.info.name; }),
              v.end());
      v.push_back(pa.info);
    }
    // A verification unit bound to nothing and that nothing inherits
    // checks nothing.
    for (const VunitInfo& v : unbound) {
      if (m_inheritedVunits.count(idOf(v.ctx->identifier())) != 0) continue;
      m_file = v.file;
      m_fileId = v.fileId;
      unsupported(v.ctx, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
    }
    // A verification unit of an entity or an architecture that is not
    // there checks nothing.
    for (const auto& [entity, units] : m_vunits) {
      EntityInfo* ent = findEntity(entity);
      for (const VunitInfo& v : units) {
        bool bound = ent != nullptr;
        if (bound && !v.arch.empty()) {
          bound = false;
          for (const ArchInfo& a : ent->archs)
            bound = bound || a.name == v.arch;
        }
        if (bound) continue;
        m_file = v.file;
        m_fileId = v.fileId;
        unsupported(v.ctx, ErrorDefinition::UHDM_UNSUPPORTED_STMT);
      }
    }

    for (auto& [name, p] : m_packages) ensurePackage(p);

    // Definitions, elaborated with the generic defaults.
    if (d->AllModules() == nullptr) d->AllModules(s.MakeModule_instVec());
    m_elab = false;
    for (const std::string& key : m_entityOrder) {
      EntityInfo& e = m_entities[key];
      module_inst* m = buildModule(
          e, e.archs.empty() ? nullptr : &e.archs.back(), nullptr, key, key);
      m->VpiParent(d);
      d->AllModules()->push_back(m);
    }

    // The SystemVerilog grammar cannot tell a positional instance of an
    // unknown name from a UDP instance, so a definition holds a positional
    // instance of a VHDL entity as a `udp` with no definition, where a named
    // one is absent.  It is a module instance: drop it from the definition
    // too.  The elaborated instance is bound below.
    if (d->AllModules())
      for (module_inst* m : *d->AllModules()) {
        if (m->VpiLanguage() == vpiVhdlLanguage || !m->Primitives()) continue;
        VectorOfprimitive* prims = m->Primitives();
        prims->erase(std::remove_if(prims->begin(), prims->end(),
                                    [this](const primitive* p) {
                                      const udp* u = any_cast<const udp*>(p);
                                      return u && !u->Udp_defn() &&
                                             vhdlEntityOf(u->VpiDefName());
                                    }),
                     prims->end());
      }

    // SystemVerilog instances of VHDL entities.
    std::set<std::string> boundFromSv;
    m_elab = true;
    if (d->TopModules()) {
      const std::string bindName = StrCat("work@", kSvBindModule);
      for (module_inst* top : *d->TopModules())
        if (top->VpiDefName() == bindName) m_svBind = top;
    }
    if (d->TopModules()) {
      VectorOfmodule_inst* svTops = d->TopModules();
      for (module_inst* top : *svTops)
        bindSvModules(top->Modules(), top->Gen_scope_arrays(), boundFromSv);
    }

    // Tops (entity keys): the requested ones, `e` or `lib@e`, or the
    // entities nothing instantiates.
    std::vector<std::string> tops;
    for (const std::string& t : requestedTops) {
      std::string n = lower(t);
      std::string library;
      if (size_t at = n.find('@'); at != std::string::npos) {
        library = n.substr(0, at);
        n = n.substr(at + 1);
      }
      if (EntityInfo* e = findEntity(n, library))
        tops.push_back(entityKey(e->library, e->name));
    }
    if (requestedTops.empty()) {
      std::set<std::string> instantiated;
      for (auto& [name, e] : m_entities)
        for (ArchInfo& a : e.archs) {
          collectBound(a.ctx->block_declarative_item(), instantiated);
          collectInstantiated(a.ctx->concurrent_statement(), instantiated);
        }
      for (const auto& [name, ci] : m_configs)
        for (const VScope::Binding& b : ci.bindings)
          addBound(b.bi, instantiated);
      for (const VConfig& ci : m_nestedConfigs)
        for (const VScope::Binding& b : ci.bindings)
          addBound(b.bi, instantiated);
      // A configuration instantiated or bound is its entity.
      for (const auto& [name, ci] : m_configs)
        if (instantiated.count(name)) instantiated.insert(ci.entity);
      // An entity with a generic that has no default is no root of a
      // hierarchy (LRM 14.2), as a SystemVerilog module with a parameter
      // without a default is not implicitly instantiated: its definition is
      // all there is of it until something instantiates it.  Nor is one
      // with a port that is unconstrained and has no default, which cannot
      // be at the top of a design at all.
      // (Instances are collected by the entity's simple name.)
      for (const std::string& key : m_entityOrder) {
        const EntityInfo& e = m_entities[key];
        if (!instantiated.count(e.name) && !boundFromSv.count(e.name) &&
            !e.libraryCell && !e.archs.empty() &&
            !hasUnboundGeneric(e.ctx->generic_clause()) &&
            m_unconstrainedPorts.count(e.name) == 0)
          tops.push_back(key);
      }
    }
    if (!tops.empty() && d->TopModules() == nullptr)
      d->TopModules(s.MakeModule_instVec());
    m_elab = true;
    for (const std::string& key : tops) {
      EntityInfo& e = m_entities[key];
      // A top requested by name is elaborated, with the error: its
      // unconstrained port leaves the generates that read it undecided.
      const auto up = m_unconstrainedPorts.find(e.name);
      const bool illegalTop = up != m_unconstrainedPorts.end();
      if (illegalTop) {
        m_file = up->second.file;
        m_fileId = up->second.fileId;
        report(up->second.id, ErrorDefinition::ELAB_UNCONSTRAINED_TOP_PORT,
               StrCat("\"", e.ctx->identifier(0)->getText(),
                      "\", whose port \"", up->second.id->getText(),
                      "\" is unconstrained and has no default value"));
        m_quietUndecidable++;
      }
      module_inst* m = buildModule(
          e, e.archs.empty() ? nullptr : &e.archs.back(), nullptr, key, key);
      if (illegalTop) m_quietUndecidable--;
      m->VpiTop(true);
      m->VpiTopModule(true);
      m->VpiParent(d);
      d->TopModules()->push_back(m);
    }
    // kSvBindModule only carried the instances VHDL took.
    if (m_svBind) {
      const std::string bindName = StrCat("work@", kSvBindModule);
      auto isBind = [&](const module_inst* m) {
        return m->VpiDefName() == bindName;
      };
      for (VectorOfmodule_inst* v : {d->TopModules(), d->AllModules()})
        if (v) v->erase(std::remove_if(v->begin(), v->end(), isBind), v->end());
    }
    reportUnusedDefparams();
    reportUnmatchedBindInstances();
    dropUnusedPrecompiled();
    return tops.empty() ? std::string() : m_entities[tops.front()].name;
  }

  std::vector<SvRequest> probe(design* d,
                               const std::vector<VhdlParseFile*>& files,
                               const std::vector<std::string>& requestedTops) {
    m_probe = true;
    build(d, files, requestedTops);
    return std::move(m_requests);
  }

  void setPrecompiledDir(const std::filesystem::path& dir,
                         bool garbageCollected) {
    m_precompiledDir = dir;
    m_garbageCollected = garbageCollected;
  }

  void setSvInstances(const std::multimap<std::string, std::string>* inst) {
    m_svInstances = inst;
    m_svFree.clear();
  }

  const std::vector<SvRequest>& askedSvRequests() const { return m_requests; }

  void setSvBinds(std::vector<SvBind> binds) {
    m_svBinds = std::move(binds);
    m_svBindHits.assign(m_svBinds.size(), {});
  }

  void setSvDefparams(std::vector<SvDefparam> defparams) {
    m_svDefparams.clear();
    for (SvDefparam& d : defparams) {
      SvDefparamUse u;
      u.lowerPath = lower(d.path);
      u.d = std::move(d);
      m_svDefparams.push_back(std::move(u));
    }
  }
};

bool VhdlUhdmBuilder::svLiteralOf(std::string_view v, int64_t size,
                                  std::string& out) {
  const size_t colon = v.find(':');
  if (colon == std::string_view::npos) return false;
  const std::string_view kind = v.substr(0, colon);
  const std::string body(v.substr(colon + 1));
  if (kind == "INT" || kind == "UINT" || kind == "DEC" || kind == "REAL") {
    out = body;
  } else if (kind == "BIN" || kind == "HEX" || kind == "OCT") {
    if (body.empty()) return false;
    const char base = kind == "BIN" ? 'b' : (kind == "HEX" ? 'h' : 'o');
    out = (size > 0 ? std::to_string(size) : "") + "'" + base + body;
  } else if (kind == "STRING") {
    out = "\"";
    for (char ch : body) {
      if (ch == '"' || ch == '\\') out.push_back('\\');
      out.push_back(ch);
    }
    out.push_back('"');
  } else {
    return false;
  }
  return true;
}

std::string VhdlUhdmBuilder::SvRequest::key() const {
  std::string k = module;
  for (const auto& [formal, value] : params)
    StrAppend(&k, "|", formal, "=", value);
  return k;
}

std::vector<VhdlUhdmBuilder::SvRequest> VhdlUhdmBuilder::probe(
    const std::vector<VhdlParseFile*>& files,
    const std::vector<std::string>& requestedTops, const SvMirror* mirror,
    std::string* mirrorSource, const std::filesystem::path& precompiledDir,
    bool garbageCollected) {
  // A model and reports of its own, both discarded.
  Serializer scratch;
  SymbolTable symbols;
  ErrorContainer errors(&symbols);
  Impl impl(scratch, &symbols, &errors);
  impl.setPrecompiledDir(precompiledDir, garbageCollected);
  design* d = scratch.MakeDesign();
  std::vector<SvRequest> requests = impl.probe(d, files, requestedTops);
  if (mirror && mirrorSource) *mirrorSource = impl.svMirrorSource(d, *mirror);
  return requests;
}

std::string VhdlUhdmBuilder::svBindSource(
    const std::vector<SvRequest>& requests,
    std::multimap<std::string, std::string>& instances) {
  std::string src = StrCat(
      "// Generated by Surelog: the SystemVerilog instances of the VHDL "
      "design.\nmodule ",
      kSvBindModule, ";\n");
  size_t n = 0;
  for (const SvRequest& r : requests) {
    const std::string inst = StrCat("u", n++);
    instances.emplace(r.key(), inst);
    // An extended identifier names a SystemVerilog name exactly, which an
    // escaped identifier spells whatever its characters.
    auto svId = [](const std::string& id) {
      return isExtendedId(id) ? StrCat("\\", svNameOf(id), " ") : id;
    };
    StrAppend(&src, "  ", svId(r.module));
    if (!r.params.empty()) {
      src += " #(";
      for (size_t i = 0; i < r.params.size(); i++) {
        const auto& [formal, value] = r.params[i];
        if (i) src += ", ";
        if (formal.empty())
          src += value;
        else
          StrAppend(&src, ".", svId(formal), "(", value, ")");
      }
      src += ")";
    }
    StrAppend(&src, " ", inst, " ();\n");
  }
  src += "endmodule\n";
  return src;
}

void VhdlUhdmBuilder::setPrecompiledDir(const std::filesystem::path& dir,
                                        bool garbageCollected) {
  m_impl->setPrecompiledDir(dir, garbageCollected);
}

void VhdlUhdmBuilder::setSvInstances(
    const std::multimap<std::string, std::string>* instances) {
  m_impl->setSvInstances(instances);
}

void VhdlUhdmBuilder::setSvBinds(std::vector<SvBind> binds) {
  m_impl->setSvBinds(std::move(binds));
}

void VhdlUhdmBuilder::setSvDefparams(std::vector<SvDefparam> defparams) {
  m_impl->setSvDefparams(std::move(defparams));
}

const std::vector<VhdlUhdmBuilder::SvRequest>&
VhdlUhdmBuilder::askedSvRequests() const {
  return m_impl->askedSvRequests();
}

VhdlUhdmBuilder::VhdlUhdmBuilder(Serializer& serializer, SymbolTable* symbols,
                                 ErrorContainer* errors)
    : m_impl(new Impl(serializer, symbols, errors)) {}

VhdlUhdmBuilder::~VhdlUhdmBuilder() { delete m_impl; }

std::string VhdlUhdmBuilder::build(
    design* d, const std::vector<VhdlParseFile*>& files,
    const std::vector<std::string>& requestedTops) {
  return m_impl->build(d, files, requestedTops);
}

}  // namespace SURELOG
