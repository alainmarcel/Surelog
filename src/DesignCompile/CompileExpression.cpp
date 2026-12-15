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
 * File:   CompileExpression.cpp
 * Author: alain
 *
 * Created on May 14, 2019, 8:03 PM
 */

#include <uhdm/BaseClass.h>
#include <uhdm/expr.h>
#include <uhdm/uhdm_types.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Surelog/CommandLine/CommandLineParser.h"
#include "Surelog/Common/FileSystem.h"
#include "Surelog/Common/NodeId.h"
#include "Surelog/Common/PathId.h"
#include "Surelog/Design/DataType.h"
#include "Surelog/Design/DesignElement.h"
#include "Surelog/Design/Enum.h"
#include "Surelog/Design/FileContent.h"
#include "Surelog/Design/ModuleDefinition.h"
#include "Surelog/Design/ModuleInstance.h"
#include "Surelog/Design/Netlist.h"
#include "Surelog/Design/ParamAssign.h"
#include "Surelog/Design/Parameter.h"
#include "Surelog/Design/SimpleType.h"
#include "Surelog/Design/Struct.h"
#include "Surelog/Design/TimeInfo.h"
#include "Surelog/Design/Union.h"
#include "Surelog/Design/ValuedComponentI.h"
#include "Surelog/DesignCompile/CompileDesign.h"
#include "Surelog/DesignCompile/CompileHelper.h"
#include "Surelog/DesignCompile/NetlistElaboration.h"
#include "Surelog/DesignCompile/UhdmWriter.h"
#include "Surelog/ErrorReporting/Error.h"
#include "Surelog/ErrorReporting/ErrorDefinition.h"
#include "Surelog/ErrorReporting/Location.h"
#include "Surelog/Package/Package.h"
#include "Surelog/SourceCompile/Compiler.h"
#include "Surelog/SourceCompile/SymbolTable.h"
#include "Surelog/SourceCompile/VObjectTypes.h"
#include "Surelog/Testbench/TypeDef.h"
#include "Surelog/Utils/NumUtils.h"
#include "Surelog/Utils/StringUtils.h"

// UHDM
#include <uhdm/ElaboratorListener.h>
#include <uhdm/ExprEval.h>
#include <uhdm/clone_tree.h>
#include <uhdm/sv_vpi_user.h>
#include <uhdm/uhdm.h>
#include <uhdm/vpi_user.h>
#include <uhdm/vpi_visitor.h>

namespace SURELOG {

using namespace UHDM;  // NOLINT (using a bunch of them)

bool CompileHelper::substituteAssignedValue(const UHDM::any *oper,
                                            CompileDesign *compileDesign) {
  bool substitute = true;
  if (!oper) {
    return false;
  }
  UHDM_OBJECT_TYPE opType = oper->UhdmType();
  if (opType == uhdmoperation) {
    operation *op = (operation *)oper;
    int32_t opType = op->VpiOpType();
    if (opType == vpiAssignmentPatternOp || opType == vpiConcatOp) {
      substitute = compileDesign->getCompiler()
                       ->getCommandLineParser()
                       ->getParametersSubstitution();
    }
    for (auto operand : *op->Operands()) {
      if (!substituteAssignedValue(operand, compileDesign)) {
        return false;
      }
    }
  }
  return substitute;
}

any *CompileHelper::getParamTypespec(std::string_view name,
                                     DesignComponent *component,
                                     CompileDesign *compileDesign) {
  // A PACKAGE-qualified parameter (`sbox_pkg::SBOX4[k]`): the declaring
  // component is the package, not the one reducing the expression.  Without
  // this the element-select fold had no typespec to size the element by and
  // degraded to a BIT select -- `pkg::TABLE[10]` on a `logic [15:0][3:0]`
  // table returned bit 10 of the packed value.
  if (compileDesign && name.find("::") != std::string_view::npos) {
    std::vector<std::string_view> res;
    StringUtils::tokenizeMulti(name, "::", res);
    if (res.size() > 1) {
      Design *design = compileDesign->getCompiler()->getDesign();
      if (Package *pack = design->getPackage(res[0]))
        if (any *ts = getParamTypespec(res[1], pack, nullptr)) return ts;
    }
  }
  if (component == nullptr) return nullptr;
  if (UHDM::VectorOfparam_assign *pas = component->getParam_assigns()) {
    for (UHDM::param_assign *pa : *pas) {
      if (pa && pa->Lhs() && pa->Lhs()->VpiName() == name) {
        if (const UHDM::parameter *p =
                any_cast<const UHDM::parameter *>(pa->Lhs())) {
          if (const UHDM::ref_typespec *rt = p->Typespec()) {
            return (UHDM::any *)rt->Actual_typespec();
          }
        }
      }
    }
  }
  return nullptr;
}

any *CompileHelper::getObject(std::string_view name, DesignComponent *component,
                              CompileDesign *compileDesign,
                              ValuedComponentI *instance, const any *pexpr) {
  any *result = nullptr;
  while (pexpr) {
    if (const UHDM::scope *s = any_cast<const scope *>(pexpr)) {
      if ((result == nullptr) && s->Variables()) {
        for (auto o : *s->Variables()) {
          if (o->VpiName() == name) {
            result = o;
            break;
          }
        }
      }
    }
    if (const UHDM::task_func *s = any_cast<const task_func *>(pexpr)) {
      if ((result == nullptr) && s->Io_decls()) {
        for (auto o : *s->Io_decls()) {
          if (o->VpiName() == name) {
            result = o;
            break;
          }
        }
      }
    }
    if (result) break;
    pexpr = pexpr->VpiParent();
  }
  if ((result == nullptr) && instance) {
    if (ModuleInstance *inst =
            valuedcomponenti_cast<ModuleInstance *>(instance)) {
      while (inst) {
        Netlist *netlist = inst->getNetlist();
        if (netlist) {
          if ((result == nullptr) && netlist->array_nets()) {
            for (auto o : *netlist->array_nets()) {
              if (o->VpiName() == name) {
                result = o;
                break;
              }
            }
          }
          if ((result == nullptr) && netlist->nets()) {
            for (auto o : *netlist->nets()) {
              if (o->VpiName() == name) {
                result = o;
                break;
              }
            }
          }
          if ((result == nullptr) && netlist->variables()) {
            for (auto o : *netlist->variables()) {
              if (o->VpiName() == name) {
                result = o;
                break;
              }
            }
          }
          if ((result == nullptr) && netlist->ports()) {
            for (auto o : *netlist->ports()) {
              if (o->VpiName() == name) {
                result = o;
                break;
              }
            }
          }
          if ((result == nullptr) && netlist->param_assigns()) {
            for (auto o : *netlist->param_assigns()) {
              const std::string_view pname = o->Lhs()->VpiName();
              if (pname == name) {
                result = o;
                break;
              }
            }
          }
        }
        if ((result == nullptr) ||
            (result && (result->UhdmType() != uhdmconstant) &&
             (result->UhdmType() != uhdmparam_assign))) {
          if (expr *complex = instance->getComplexValue(name)) {
            result = complex;
          }
        }
        if (result) break;
        if (inst) {
          VObjectType insttype = inst->getType();
          if ((insttype != VObjectType::paInterface_instantiation) &&
              (insttype != VObjectType::paConditional_generate_construct) &&
              (insttype != VObjectType::paLoop_generate_construct) &&
              (insttype != VObjectType::paGenerate_item) &&
              (insttype !=
               VObjectType::paGenerate_module_conditional_statement) &&
              (insttype !=
               VObjectType::paGenerate_interface_conditional_statement) &&
              (insttype != VObjectType::paGenerate_module_loop_statement) &&
              (insttype != VObjectType::paGenerate_interface_loop_statement) &&
              (insttype != VObjectType::paGenerate_module_named_block) &&
              (insttype != VObjectType::paGenerate_interface_named_block) &&
              (insttype != VObjectType::paGenerate_module_block) &&
              (insttype != VObjectType::paGenerate_interface_block) &&
              (insttype != VObjectType::paGenerate_module_item) &&
              (insttype != VObjectType::paGenerate_interface_item) &&
              (insttype != VObjectType::paGenerate_begin_end_block)) {
            break;
          } else {
            inst = inst->getParent();
          }
        }
      }
    }
  }
  // Instance component or package component
  if ((result == nullptr) && component) {
    for (ParamAssign *pass : component->getParamAssignVec()) {
      if (param_assign *p = pass->getUhdmParamAssign()) {
        const std::string_view pname = p->Lhs()->VpiName();
        if (pname == name) {
          if (substituteAssignedValue(p->Rhs(), compileDesign)) {
            result = p->Rhs();
            break;
          }
        }
      }
    }
    const DataType *dtype = component->getDataType(name);
    if ((result == nullptr) && dtype) {
      dtype = dtype->getActual();
      if (dtype->getTypespec()) result = dtype->getTypespec();
    }

    Signal *sig = nullptr;
    for (auto s : component->getPorts()) {
      if (s->getName() == name) {
        sig = s;
        break;
      }
    }
    if (sig == nullptr) {
      for (auto s : component->getSignals()) {
        if (s->getName() == name) {
          sig = s;
          break;
        }
      }
    }
    if (sig) {
      if (sig->getTypeSpecId()) {
        result = compileTypespec(component, sig->getFileContent(),
                                 sig->getTypeSpecId(), compileDesign,
                                 Reduce::No, nullptr, instance, true);
      }
    }
  }

  if ((result == nullptr) && instance) {
    if (ModuleInstance *inst =
            valuedcomponenti_cast<ModuleInstance *>(instance)) {
      // Instance component
      if (DesignComponent *comp = inst->getDefinition()) {
        for (ParamAssign *pass : comp->getParamAssignVec()) {
          if (param_assign *p = pass->getUhdmParamAssign()) {
            const std::string_view pname = p->Lhs()->VpiName();
            if (pname == name) {
              if (substituteAssignedValue(p->Rhs(), compileDesign)) {
                result = p->Rhs();
                break;
              }
            }
          }
        }

        const DataType *dtype = comp->getDataType(name);
        if ((result == nullptr) && dtype) {
          dtype = dtype->getActual();
          if (dtype->getTypespec()) result = dtype->getTypespec();
        }
      }
    }
  }

  if (result && (result->UhdmType() == uhdmref_obj)) {
    ref_obj *ref = (ref_obj *)result;
    const std::string_view refname = ref->VpiName();
    if (refname != name)
      result = getObject(refname, component, compileDesign, instance, pexpr);
    if (result) {
      if (UHDM::param_assign *passign = any_cast<param_assign *>(result)) {
        result = passign->Rhs();
      }
    }
  }
  if (result && result->UhdmType() == uhdmconstant) {
    if (instance) {
      Value *sval = instance->getValue(name);
      if (sval && sval->isValid()) {
        setRange((constant *)result, sval, compileDesign);
      }
    }
  }
  // A complex value handed back as a bare pattern OPERATION loses its
  // parameter's typespec, and ExprEval's member/element selection then has
  // no geometry — `Implementation.UnitTypes[opgrp]` on a >64-bit struct
  // parameter (resolved through the complex value) bit-selected instead of
  // element-selecting, stamping garbage localparam values (fpnew_top).
  // Attach the declaring parameter's typespec (monotone: only when absent).
  if (result && result->UhdmType() == uhdmoperation) {
    operation *op0 = (operation *)result;
    if (op0->Typespec() == nullptr) {
      const parameter *p0 = nullptr;
      auto scan_component = [&](DesignComponent *dc, std::string_view pname) {
        if (!dc || p0) return;
        for (ParamAssign *pass : dc->getParamAssignVec()) {
          if (param_assign *pa = pass->getUhdmParamAssign()) {
            if (pa->Lhs() && (pa->Lhs()->VpiName() == pname ||
                              pa->Lhs()->VpiName() == name)) {
              p0 = any_cast<const parameter *>(pa->Lhs());
              break;
            }
          }
        }
      };
      if (name.find("::") != std::string_view::npos) {
        std::vector<std::string_view> res;
        StringUtils::tokenizeMulti(name, "::", res);
        if (res.size() > 1) {
          Design *design = compileDesign->getCompiler()->getDesign();
          if (Package *pack = design->getPackage(res[0]))
            scan_component(pack, res[1]);
        }
      }
      scan_component(component, name);
      if (p0 && p0->Typespec() && p0->Typespec()->Actual_typespec()) {
        UHDM::Serializer &ser = compileDesign->getSerializer();
        ref_typespec *rt0 = ser.MakeRef_typespec();
        rt0->Actual_typespec((typespec *)p0->Typespec()->Actual_typespec());
        rt0->VpiParent(op0);
        op0->Typespec(rt0);
      }
    }
  }
  return result;
}

UHDM::task_func *getFuncFromPackage(std::string_view name,
                                    DesignComponent *component,
                                    std::set<DesignComponent *> &visited) {
  for (Package *pack : component->getAccessPackages()) {
    if (pack->getTask_funcs()) {
      for (UHDM::task_func *tf : *pack->getTask_funcs()) {
        if (tf->VpiName() == name) {
          return tf;
        }
      }
    }
    if (visited.find(pack) == visited.end()) {
      visited.insert(pack);
      UHDM::task_func *res = getFuncFromPackage(name, pack, visited);
      if (res) {
        return res;
      }
    }
  }
  return nullptr;
}

std::pair<UHDM::task_func *, DesignComponent *> CompileHelper::getTaskFunc(
    std::string_view name, DesignComponent *component,
    CompileDesign *compileDesign, ValuedComponentI *instance, any *pexpr) {
  std::pair<UHDM::task_func *, DesignComponent *> result = {nullptr, nullptr};
  DesignComponent *comp = component;
  if (name.find("::") != std::string::npos) {
    std::vector<std::string_view> res;
    StringUtils::tokenizeMulti(name, "::", res);
    if (res.size() > 1) {
      const std::string_view packName = res[0];
      const std::string_view funcName = res[1];
      Design *design = compileDesign->getCompiler()->getDesign();
      if (Package *pack = design->getPackage(packName)) {
        if (pack->getTask_funcs()) {
          for (UHDM::task_func *tf : *pack->getTask_funcs()) {
            if (tf->VpiName() == funcName) {
              result = std::make_pair(tf, pack);
              return result;
            }
          }
        }
      }
    }
  }
  while (comp) {
    if (comp->getTask_funcs()) {
      for (UHDM::task_func *tf : *comp->getTask_funcs()) {
        if (tf->VpiName() == name) {
          result = std::make_pair(tf, component);
          return result;
        }
      }
    }
    comp = valuedcomponenti_cast<DesignComponent *>(
        (DesignComponent *)comp->getParentScope());
  }
  if (component) {
    for (const FileContent *cfC : component->getFileContents()) {
      FileContent *fC = (FileContent *)cfC;
      if (fC->getTask_funcs()) {
        for (UHDM::task_func *tf : *fC->getTask_funcs()) {
          if (tf->VpiName() == name) {
            result = std::make_pair(tf, component);
            return result;
          }
        }
      }
    }
  }
  if (component) {
    std::set<DesignComponent *> visited;
    task_func *res = getFuncFromPackage(name, component, visited);
    if (res) {
      result = std::make_pair(res, component);
      return result;
    }
  }
  if (instance) {
    ModuleInstance *inst = valuedcomponenti_cast<ModuleInstance *>(instance);
    while (inst) {
      DesignComponent *def = inst->getDefinition();
      if (def) {
        if (def->getTask_funcs()) {
          for (UHDM::task_func *tf : *def->getTask_funcs()) {
            if (tf->VpiName() == name) {
              result = std::make_pair(tf, def);
              return result;
            }
          }
        }
      }
      inst = inst->getParent();
    }
  }
  Design *design = compileDesign->getCompiler()->getDesign();
  auto &all_files = design->getAllFileContents();
  for (const auto &file : all_files) {
    FileContent *fC = file.second;
    if (fC->getTask_funcs()) {
      for (UHDM::task_func *tf : *fC->getTask_funcs()) {
        if (tf->VpiName() == name) {
          result = std::make_pair(tf, component);
          return result;
        }
      }
    }
  }
  // Unqualified call inside a package function body evaluated from a
  // module/gen-scope context (fpnew_pkg::get_conv_lane_int_formats calling
  // get_conv_lane_formats): the caller's component chain never reaches the
  // enclosing package, the eval scope carries no owning-package link, and the
  // file-content scan above does not cover package-scoped functions.  Search
  // every package as the true last resort (same spirit as the all-files scan).
  for (Package *pack : design->getOrderedPackageDefinitions()) {
    if (pack && pack->getTask_funcs()) {
      for (UHDM::task_func *tf : *pack->getTask_funcs()) {
        if (tf->VpiName() == name) {
          result = std::make_pair(tf, pack);
          return result;
        }
      }
    }
  }
  return result;
}

static bool largeInt(std::string_view str) {
  bool isSigned = false;
  size_t pos = str.find('\'');
  if (pos != std::string::npos) {
    if (str.find_first_of("sS") != std::string::npos) {
      isSigned = true;
      str = str.substr(pos + 3);
    } else {
      str = str.substr(pos + 2);
    }
  }
  std::string value(str);
  value = StringUtils::replaceAll(value, "_", "");
  bool isLarge = false;
  if (value.size() > 20) {
    isLarge = true;
  } else if (value.size() == 20) {
    if (isSigned) {
      int64_t test = 0;
      isLarge = NumUtils::parseInt64(value, &test) == nullptr;
    } else {
      uint64_t test = 0;
      isLarge = NumUtils::parseUint64(value, &test) == nullptr;
    }
  }
  return isLarge;
}

// `component` only scales a time literal to the enclosing module's time unit
// (its DesignElement carries the `timescale` / `timeunit` in force).
constant *compileConst(const FileContent *fC, NodeId child, Serializer &s,
                       const DesignComponent *component = nullptr) {
  VObjectType objtype = fC->Type(child);
  constant *result = nullptr;
  switch (objtype) {
    case VObjectType::slIntConst: {
      // Do not evaluate the constant, keep it as in the source text:
      UHDM::constant *c = s.MakeConstant();
      fC->populateCoreMembers(child, child, c);
      std::string value = std::string(fC->SymName(child));
      value.erase(std::remove(value.begin(), value.end(), '_'), value.end());
      std::string v;
      c->VpiDecompile(value);
      bool tickNumber = (value.find('\'') != std::string::npos);
      if (tickNumber || largeInt(value)) {
        char base = 'd';
        uint32_t i = 0;
        bool isSigned = false;
        std::string size(value);
        if (tickNumber) {
          for (i = 0; i < value.size(); i++) {
            if (value[i] == '\'') {
              base = value[i + 1];
              if (base == 's' || base == 'S') base = value[i + 2];
              break;
            }
          }
          if (value.find_first_of("sS") != std::string::npos) {
            isSigned = true;
            v = value.substr(i + 3);
          } else {
            v = value.substr(i + 2);
          }
        } else {
          v = value;
          size = "";
        }
        v = StringUtils::replaceAll(v, "#", "");
        v = StringUtils::replaceAll(v, "_", "");
        size = StringUtils::rtrim_until(size, '\'');
        if (size.empty()) {
          c->VpiSize(-1);
        } else {
          int32_t s = 0;
          if (NumUtils::parseInt32(size, &s) == nullptr) {
            s = 0;
          }
          c->VpiSize(s);
        }
        if (isSigned) {
          int_typespec *tps = s.MakeInt_typespec();
          tps->VpiSigned(true);
          ref_typespec *const rt = s.MakeRef_typespec();
          rt->VpiParent(c);
          c->Typespec(rt);
          rt->Actual_typespec(tps);
        }
        switch (base) {
          case 'h':
          case 'H': {
            v = "HEX:" + v;
            c->VpiConstType(vpiHexConst);
            break;
          }
          case 'b':
          case 'B': {
            v = "BIN:" + v;
            c->VpiConstType(vpiBinaryConst);
            break;
          }
          case 'o':
          case 'O': {
            v = "OCT:" + v;
            c->VpiConstType(vpiOctConst);
            break;
          }
          case 'd':
          case 'D': {
            v = "DEC:" + v;
            c->VpiConstType(vpiDecConst);
            break;
          }
          default: {
            v = "BIN:" + v;
            c->VpiConstType(vpiBinaryConst);
            break;
          }
        }
      } else {
        if (!value.empty() && value[0] == '-') {
          v.assign("INT:").append(value);
          c->VpiConstType(vpiIntConst);
        } else {
          v.assign("UINT:").append(value);
          c->VpiConstType(vpiUIntConst);
          v = StringUtils::replaceAll(v, "#", "");
        }
        c->VpiSize(64);
      }

      c->VpiValue(v);
      result = c;
      break;
    }
    case VObjectType::slRealConst: {
      UHDM::constant *c = s.MakeConstant();
      const std::string_view value = fC->SymName(child);
      c->VpiDecompile(value);
      // A real literal may carry digit separators (`236.123_763_e-12`, LRM
      // 5.7.2); strtod stops at the first one, so the stored value lost its
      // trailing digits AND its exponent (236.123 instead of 2.36e-10).  The
      // decompile keeps the spelling, the value is stored bare.
      std::string bare(value);
      bare.erase(std::remove(bare.begin(), bare.end(), '_'), bare.end());
      c->VpiValue(StrCat("REAL:", bare));
      c->VpiConstType(vpiRealConst);
      c->VpiSize(64);
      result = c;
      break;
    }
    case VObjectType::paNumber_1Tickb1:
    case VObjectType::paNumber_1TickB1:
    case VObjectType::paInitVal_1Tickb1:
    case VObjectType::paInitVal_1TickB1:
    case VObjectType::paScalar_1Tickb1:
    case VObjectType::paScalar_1TickB1:
    case VObjectType::pa1: {
      UHDM::constant *c = s.MakeConstant();
      std::string value = "BIN:1";
      c->VpiValue(value);
      c->VpiConstType(vpiBinaryConst);
      c->VpiSize(1);
      c->VpiDecompile("1'b1");
      fC->populateCoreMembers(child, child, c);
      result = c;
      break;
    }
    case VObjectType::paScalar_Tickb1:
    case VObjectType::paScalar_TickB1:
    case VObjectType::paNumber_Tickb1:
    case VObjectType::paNumber_TickB1: {
      UHDM::constant *c = s.MakeConstant();
      std::string value = "BIN:1";
      c->VpiValue(value);
      c->VpiConstType(vpiBinaryConst);
      c->VpiSize(0);
      c->VpiDecompile("'b1");
      result = c;
      break;
    }
    case VObjectType::paNumber_Tick1: {
      UHDM::constant *c = s.MakeConstant();
      std::string value = "BIN:1";
      c->VpiValue(value);
      c->VpiConstType(vpiBinaryConst);
      c->VpiSize(-1);
      c->VpiDecompile("'1");
      result = c;
      break;
    }
    case VObjectType::paNumber_1Tickb0:
    case VObjectType::paNumber_1TickB0:
    case VObjectType::paInitVal_1Tickb0:
    case VObjectType::paInitVal_1TickB0:
    case VObjectType::paScalar_1Tickb0:
    case VObjectType::paScalar_1TickB0:
    case VObjectType::pa0: {
      UHDM::constant *c = s.MakeConstant();
      std::string value = "BIN:0";
      c->VpiValue(value);
      c->VpiConstType(vpiBinaryConst);
      c->VpiSize(1);
      c->VpiDecompile("1'b0");
      fC->populateCoreMembers(child, child, c);
      result = c;
      break;
    }
    case VObjectType::paScalar_Tickb0:
    case VObjectType::paScalar_TickB0:
    case VObjectType::paNumber_Tickb0:
    case VObjectType::paNumber_TickB0: {
      UHDM::constant *c = s.MakeConstant();
      std::string value = "BIN:0";
      c->VpiValue(value);
      c->VpiConstType(vpiBinaryConst);
      c->VpiSize(0);
      c->VpiDecompile("'b0");
      fC->populateCoreMembers(child, child, c);
      result = c;
      break;
    }
    case VObjectType::paNumber_Tick0: {
      UHDM::constant *c = s.MakeConstant();
      std::string value = "BIN:0";
      c->VpiValue(value);
      c->VpiConstType(vpiBinaryConst);
      c->VpiSize(-1);
      c->VpiDecompile("'0");
      fC->populateCoreMembers(child, child, c);
      result = c;
      break;
    }
    case VObjectType::paZ: {
      UHDM::constant *c = s.MakeConstant();
      std::string value = "BIN:Z";
      c->VpiValue(value);
      c->VpiConstType(vpiBinaryConst);
      c->VpiSize(-1);
      c->VpiDecompile("'Z");
      result = c;
      break;
    }
    case VObjectType::paX: {
      UHDM::constant *c = s.MakeConstant();
      std::string value = "BIN:X";
      c->VpiValue(value);
      c->VpiConstType(vpiBinaryConst);
      c->VpiSize(-1);
      c->VpiDecompile("'X");
      result = c;
      break;
    }
    case VObjectType::paNumber_1TickBX:
    case VObjectType::paNumber_1TickbX:
    case VObjectType::paNumber_1Tickbx:
    case VObjectType::paNumber_1TickBx:
    case VObjectType::paInitVal_1Tickbx:
    case VObjectType::paInitVal_1TickbX:
    case VObjectType::paInitVal_1TickBx:
    case VObjectType::paInitVal_1TickBX: {
      UHDM::constant *c = s.MakeConstant();
      std::string value = "BIN:X";
      c->VpiValue(value);
      c->VpiConstType(vpiBinaryConst);
      c->VpiSize(1);
      c->VpiDecompile("1'bX");
      result = c;
      break;
    }
    case VObjectType::paTime_literal: {
      NodeId intC = fC->Child(child);
      const std::string_view value = fC->SymName(intC);
      NodeId unitId = fC->Sibling(intC);
      TimeInfo::Unit unit = TimeInfo::unitFromString(fC->SymName(unitId));
      // A time literal is a value in the ENCLOSING MODULE's time unit, rounded
      // to its precision (LRM 5.8, 3.14): under `timescale 100ps/10ps`, 1ns is
      // 10, 1us is 10000 and 2.1ms is 21000000.  It was parsed as an integer
      // (2.1 -> 2), converted to picoseconds with the ns and us factors
      // swapped, and never related to the module's unit at all.
      std::string bare(value);
      bare.erase(std::remove(bare.begin(), bare.end(), '_'), bare.end());
      double magnitude = 0;
      if (NumUtils::parseDouble(bare, &magnitude) == nullptr) {
        magnitude = 0;
      }
      auto unitFs = [](TimeInfo::Unit u) -> double {
        switch (u) {
          case TimeInfo::Unit::Second:
            return 1e15;
          case TimeInfo::Unit::Millisecond:
            return 1e12;
          case TimeInfo::Unit::Microsecond:
            return 1e9;
          case TimeInfo::Unit::Nanosecond:
            return 1e6;
          case TimeInfo::Unit::Picosecond:
            return 1e3;
          case TimeInfo::Unit::Femtosecond:
            return 1;
        }
        return 1e6;
      };
      double fs = magnitude * unitFs(unit);
      // Unit and precision default to 1ns when the module declares neither.
      double moduleUnitFs = 1e6;
      double precisionFs = 1e6;
      if (component != nullptr) {
        if (const DesignElement *elem = component->getDesignElement()) {
          const TimeInfo &ti = elem->m_timeInfo;
          if (ti.m_type != TimeInfo::Type::None) {
            moduleUnitFs = ti.m_timeUnitValue * unitFs(ti.m_timeUnit);
            precisionFs = ti.m_timePrecisionValue * unitFs(ti.m_timePrecision);
            if (moduleUnitFs <= 0) moduleUnitFs = 1e6;
            if (precisionFs <= 0) precisionFs = moduleUnitFs;
          }
        }
      }
      fs = std::round(fs / precisionFs) * precisionFs;
      uint64_t val = static_cast<uint64_t>(std::llround(fs / moduleUnitFs));
      UHDM::constant *c = s.MakeConstant();
      c->VpiValue("UINT:" + std::to_string(val));
      c->VpiConstType(vpiUIntConst);
      c->VpiSize(64);
      result = c;
      break;
    }
    case VObjectType::slStringLiteral: {
      UHDM::constant *c = s.MakeConstant();
      std::string_view value = StringUtils::unquoted(fC->SymName(child));
      c->VpiDecompile(fC->SymName(child));
      c->VpiSize(value.length() * 8);
      c->VpiValue(StrCat("STRING:", value));
      c->VpiConstType(vpiStringConst);
      result = c;
      break;
    }
    default:
      break;
  }
  return result;
}

any *CompileHelper::decodeHierPath(hier_path *path, bool &invalidValue,
                                   DesignComponent *component,
                                   CompileDesign *compileDesign, Reduce reduce,
                                   ValuedComponentI *instance, PathId fileId,
                                   uint32_t lineNumber, any *pexpr,
                                   bool muteErrors, bool returnTypespec) {
  UHDM::GetObjectFunctor getObjectFunctor =
      [&](std::string_view name, const any *inst,
          const any *pexpr) -> UHDM::any * {
    return getObject(name, component, compileDesign, instance, pexpr);
  };
  UHDM::GetObjectFunctor getValueFunctor =
      [&](std::string_view name, const any *inst,
          const any *pexpr) -> UHDM::any * {
    return (expr *)getValue(name, component, compileDesign, Reduce::Yes,
                            instance, fileId, lineNumber, (any *)pexpr, false);
  };
  UHDM::GetTaskFuncFunctor getTaskFuncFunctor =
      [&](std::string_view name, const any *inst) -> UHDM::task_func * {
    auto ret = getTaskFunc(name, component, compileDesign, instance, pexpr);
    return ret.first;
  };
  UHDM::GetObjectFunctor getTypespecFunctor =
      [&](std::string_view name, const any *inst,
          const any *pexpr) -> UHDM::any * {
    // A TYPE parameter: the type bound on the instance, never the component's
    // default (ExprEval asks for it when it folds a cast to that parameter).
    if (instance && isTypeParameterName(name, component, instance)) {
      if (const UHDM::typespec *bound =
              bindTypespec(name, instance, compileDesign->getSerializer()))
        return (UHDM::any *)bound;
    }
    if (UHDM::any *ts = getParamTypespec(name, component, compileDesign))
      return ts;
    // A `P[k]` element-select reduced from inside a GENERATE SCOPE reduces with
    // the gen-scope component, which does not carry the enclosing module's
    // localparams — so getParamTypespec above misses `P`.  Walk the instance
    // hierarchy's netlist param_assigns the same way getObject() resolves the
    // value, and return the parameter's DECLARED typespec (OpenTitan prim_count
    // instantiates prim_flop with `.ResetValue(ResetValues[k])` and reads
    // `cnt_d[k] = ... ResetValues[k]` in a `for (genvar k...)` loop).
    if (ModuleInstance *mi =
            valuedcomponenti_cast<ModuleInstance *>(instance)) {
      while (mi) {
        if (Netlist *nl = mi->getNetlist()) {
          if (nl->param_assigns()) {
            for (auto pa : *nl->param_assigns()) {
              if (pa->Lhs() && pa->Lhs()->VpiName() == name) {
                if (const UHDM::parameter *p =
                        any_cast<const UHDM::parameter *>(pa->Lhs())) {
                  if (const UHDM::ref_typespec *rt = p->Typespec())
                    return (UHDM::any *)rt->Actual_typespec();
                }
              }
            }
          }
        }
        mi = mi->getParent();
      }
    }
    return nullptr;
  };
  UHDM::ExprEval eval(muteErrors);
  eval.setGetObjectFunctor(getObjectFunctor);
  eval.setGetValueFunctor(getValueFunctor);
  eval.setGetTaskFuncFunctor(getTaskFuncFunctor);
  eval.setGetTypespecFunctor(getTypespecFunctor);
  if (m_exprEvalPlaceHolder == nullptr) {
    m_exprEvalPlaceHolder = compileDesign->getSerializer().MakeModule_inst();
    m_exprEvalPlaceHolder->Param_assigns(
        compileDesign->getSerializer().MakeParam_assignVec());
  } else {
    m_exprEvalPlaceHolder->Param_assigns()->erase(
        m_exprEvalPlaceHolder->Param_assigns()->begin(),
        m_exprEvalPlaceHolder->Param_assigns()->end());
  }
  any *res =
      eval.decodeHierPath(path, invalidValue, m_exprEvalPlaceHolder, pexpr,
                          returnTypespec ? UHDM::ExprEval::ReturnType::TYPESPEC
                                         : UHDM::ExprEval::ReturnType::VALUE,
                          muteErrors);

  if (res == nullptr) {
    if ((reduce == Reduce::Yes) && (!muteErrors)) {
      ErrorContainer *errors =
          compileDesign->getCompiler()->getErrorContainer();
      SymbolTable *symbols = compileDesign->getCompiler()->getSymbolTable();
      // std::string fileContent = FileUtils::getFileContent(fileName);
      // std::string_view lineText =
      //     StringUtils::getLineInString(fileContent, lineNumber);
      const std::string_view lineText = path->VpiFullName();
      Location loc(fileId, lineNumber, 0, symbols->registerSymbol(lineText));
      Error err(ErrorDefinition::UHDM_UNRESOLVED_HIER_PATH, loc);
      errors->addError(err);
    }
  }
  return res;
}

expr *CompileHelper::reduceExpr(any *result, bool &invalidValue,
                                DesignComponent *component,
                                CompileDesign *compileDesign,
                                ValuedComponentI *instance, PathId fileId,
                                uint32_t lineNumber, any *pexpr,
                                bool muteErrors) {
  UHDM::GetObjectFunctor getObjectFunctor =
      [&](std::string_view name, const any *inst,
          const any *pexpr) -> UHDM::any * {
    return getObject(name, component, compileDesign, instance, pexpr);
  };
  UHDM::GetObjectFunctor getValueFunctor =
      [&](std::string_view name, const any *inst,
          const any *pexpr) -> UHDM::any * {
    return (expr *)getValue(name, component, compileDesign, Reduce::Yes,
                            instance, fileId, lineNumber, (any *)pexpr,
                            muteErrors);
  };
  UHDM::GetTaskFuncFunctor getTaskFuncFunctor =
      [&](std::string_view name, const any *inst) -> UHDM::task_func * {
    auto ret = getTaskFunc(name, component, compileDesign, instance, pexpr);
    return ret.first;
  };
  UHDM::GetObjectFunctor getTypespecFunctor =
      [&](std::string_view name, const any *inst,
          const any *pexpr) -> UHDM::any * {
    // A TYPE parameter: the type bound on the instance, never the component's
    // default (ExprEval asks for it when it folds a cast to that parameter).
    if (instance && isTypeParameterName(name, component, instance)) {
      if (const UHDM::typespec *bound =
              bindTypespec(name, instance, compileDesign->getSerializer()))
        return (UHDM::any *)bound;
    }
    if (UHDM::any *ts = getParamTypespec(name, component, compileDesign))
      return ts;
    // A `P[k]` element-select reduced from inside a GENERATE SCOPE reduces with
    // the gen-scope component, which does not carry the enclosing module's
    // localparams — so getParamTypespec above misses `P`.  Walk the instance
    // hierarchy's netlist param_assigns the same way getObject() resolves the
    // value, and return the parameter's DECLARED typespec (OpenTitan prim_count
    // instantiates prim_flop with `.ResetValue(ResetValues[k])` and reads
    // `cnt_d[k] = ... ResetValues[k]` in a `for (genvar k...)` loop).
    if (ModuleInstance *mi =
            valuedcomponenti_cast<ModuleInstance *>(instance)) {
      while (mi) {
        if (Netlist *nl = mi->getNetlist()) {
          if (nl->param_assigns()) {
            for (auto pa : *nl->param_assigns()) {
              if (pa->Lhs() && pa->Lhs()->VpiName() == name) {
                if (const UHDM::parameter *p =
                        any_cast<const UHDM::parameter *>(pa->Lhs())) {
                  if (const UHDM::ref_typespec *rt = p->Typespec())
                    return (UHDM::any *)rt->Actual_typespec();
                }
              }
            }
          }
        }
        mi = mi->getParent();
      }
    }
    return nullptr;
  };
  UHDM::ExprEval eval(muteErrors);
  eval.setGetObjectFunctor(getObjectFunctor);
  eval.setGetValueFunctor(getValueFunctor);
  eval.setGetTaskFuncFunctor(getTaskFuncFunctor);
  eval.setGetTypespecFunctor(getTypespecFunctor);
  if (m_exprEvalPlaceHolder == nullptr) {
    m_exprEvalPlaceHolder = compileDesign->getSerializer().MakeModule_inst();
    m_exprEvalPlaceHolder->Param_assigns(
        compileDesign->getSerializer().MakeParam_assignVec());
  } else {
    m_exprEvalPlaceHolder->Param_assigns()->erase(
        m_exprEvalPlaceHolder->Param_assigns()->begin(),
        m_exprEvalPlaceHolder->Param_assigns()->end());
  }
  expr *res = eval.reduceExpr(result, invalidValue, m_exprEvalPlaceHolder,
                              pexpr, muteErrors);
  // If loop was detected, drop the partially constructed new value!
  return m_unwind ? nullptr : res;
}

// A >64-bit parameter's value resolves through its complex value — a bare
// pattern operation carrying no typespec.  Attach the declaring parameter's
// typespec so downstream member/element selection (ExprEval) knows the
// struct geometry (e.g. fpnew Implementation.UnitTypes[opgrp]).
static void attachDeclParamTypespec(any *result, const any *lhs,
                                    UHDM::Serializer &s) {
  if (!result || !lhs) return;
  if (result->UhdmType() != uhdmoperation) return;
  operation *rop = (operation *)result;
  if (rop->Typespec() != nullptr) return;
  const parameter *lp = any_cast<const parameter *>(lhs);
  if (!lp || !lp->Typespec() || !lp->Typespec()->Actual_typespec()) return;
  ref_typespec *rt0 = s.MakeRef_typespec();
  rt0->Actual_typespec((typespec *)lp->Typespec()->Actual_typespec());
  rt0->VpiParent(rop);
  rop->Typespec(rt0);
}

// The first parameter named `bare` in package order, as a scan of every
// package's parameters finds it: in each package only the first element of
// that name counts, and it counts only if it is a `parameter`.  Scanning
// was ~3% of a large elaboration (every Value-store constant with no
// typespec looked its name up in every package); the index belongs to the
// design and is rebuilt when the packages or their parameter lists change
// size.
static const UHDM::parameter *findPackageParameter(Design *design,
                                                   std::string_view bare,
                                                   DesignComponent *&declc) {
  struct Index {
    std::vector<size_t> sizes;
    std::unordered_map<std::string,
                       std::vector<std::pair<UHDM::any *, Package *>>>
        firsts;
  };
  std::shared_ptr<void> &slot = design->packageParameterIndex();
  if (!slot) slot = std::make_shared<Index>();
  Index &idx = *static_cast<Index *>(slot.get());
  std::vector<size_t> sizes;
  for (auto &pentry : design->getPackageDefinitions()) {
    Package *pack = pentry.second;
    sizes.push_back((pack && pack->getParameters())
                        ? pack->getParameters()->size() + 1
                        : 0);
  }
  if (idx.sizes != sizes) {
    idx = Index();
    idx.sizes = sizes;
    for (auto &pentry : design->getPackageDefinitions()) {
      Package *pack = pentry.second;
      if (pack == nullptr || pack->getParameters() == nullptr) continue;
      std::set<std::string_view> seen;
      for (auto p : *pack->getParameters()) {
        if (!seen.insert(p->VpiName()).second) continue;
        idx.firsts[std::string(p->VpiName())].emplace_back(p, pack);
      }
    }
  }
  auto it = idx.firsts.find(std::string(bare));
  if (it == idx.firsts.end()) return nullptr;
  for (auto &[p, pack] : it->second) {
    // A stale entry (an element renamed in place) falls back to the scan.
    if (p->VpiName() != bare) {
      idx = Index();
      return findPackageParameter(design, bare, declc);
    }
    if (const UHDM::parameter *declp = any_cast<const UHDM::parameter *>(p)) {
      declc = pack;
      return declp;
    }
  }
  return nullptr;
}

any *CompileHelper::getValue(std::string_view name, DesignComponent *component,
                             CompileDesign *compileDesign, Reduce reduce,
                             ValuedComponentI *instance, PathId fileId,
                             uint32_t lineNumber, any *pexpr, bool muteErrors) {
  Serializer &s = compileDesign->getSerializer();
  Value *sval = nullptr;
  any *result = nullptr;
  if (loopDetected(fileId, lineNumber, compileDesign, instance)) {
    return nullptr;
  }
  if (m_checkForLoops) {
    m_stackLevel++;
  }
  if (name.find("::") != std::string::npos) {
    std::vector<std::string_view> res;
    StringUtils::tokenizeMulti(name, "::", res);
    if (res.size() > 1) {
      const std::string_view packName = res[0];
      const std::string_view varName = res[1];
      Design *design = compileDesign->getCompiler()->getDesign();
      if (Package *pack = design->getPackage(packName)) {
        if (expr *val = pack->getComplexValue(varName)) {
          result = val;
          if (result && (result->UhdmType() == uhdmoperation)) {
            operation *op = (operation *)result;
            // A >64-bit package parameter resolves through its complex
            // value: a bare pattern operation with no typespec. Attach the
            // declaring parameter's typespec so pattern flattening and
            // member/element selection know the struct geometry
            // (fpnew_pkg::Implementation.UnitTypes[opgrp]).
            if (op->Typespec() == nullptr) {
              if (UHDM::VectorOfparam_assign *ppa = pack->getParam_assigns()) {
                for (param_assign *pa : *ppa) {
                  if (pa && pa->Lhs() && pa->Lhs()->VpiName() == varName) {
                    if (const parameter *lp =
                            any_cast<const parameter *>(pa->Lhs())) {
                      if (lp->Typespec() && lp->Typespec()->Actual_typespec()) {
                        ref_typespec *rt0 = s.MakeRef_typespec();
                        rt0->Actual_typespec(
                            (typespec *)lp->Typespec()->Actual_typespec());
                        rt0->VpiParent(op);
                        op->Typespec(rt0);
                      }
                    }
                    break;
                  }
                }
              }
            }
            const UHDM::typespec *opts = nullptr;
            if (ref_typespec *rt = op->Typespec()) {
              opts = rt->Actual_typespec();
            }
            UHDM::ExprEval eval;
            if (expr *res = eval.flattenPatternAssignments(
                    s, opts, (UHDM::expr *)result)) {
              if (res->UhdmType() == uhdmoperation) {
                op->Operands(((operation *)res)->Operands());
              }
            }
          }
        }
        if (result == nullptr) {
          if (Value *sval = pack->getValue(varName)) {
            UHDM::constant *c = s.MakeConstant();
            c->VpiValue(sval->uhdmValue());
            setRange(c, sval, compileDesign);
            c->VpiDecompile(sval->decompiledValue());
            c->VpiConstType(sval->vpiValType());
            c->VpiSize(sval->getSize());
            result = c;
          }
        }

        if (UHDM::VectorOfparam_assign *param_assigns =
                pack->getParam_assigns()) {
          for (param_assign *param : *param_assigns) {
            if (param && param->Lhs()) {
              const std::string_view param_name = param->Lhs()->VpiName();
              if (param_name == varName) {
                if (substituteAssignedValue(param->Rhs(), compileDesign)) {
                  if (param->Rhs()->UhdmType() == uhdmoperation) {
                    operation *op = (operation *)param->Rhs();
                    int32_t opType = op->VpiOpType();
                    if (opType == vpiAssignmentPatternOp) {
                      const any *lhs = param->Lhs();
                      any *rhs = param->Rhs();
                      const typespec *ts = nullptr;
                      if (lhs->UhdmType() == uhdmparameter) {
                        if (const ref_typespec *rt =
                                ((parameter *)lhs)->Typespec()) {
                          ts = rt->Actual_typespec();
                        }
                      }
                      rhs = expandPatternAssignment(ts, (expr *)rhs, component,
                                                    compileDesign, instance);
                      param->Rhs(rhs);
                      reorderAssignmentPattern(component, lhs, rhs,
                                               compileDesign, instance, 0);
                    }
                  }

                  ElaboratorContext elaboratorContext(&s, false, true);
                  result = UHDM::clone_tree(param->Rhs(), &elaboratorContext);
                  if (result != nullptr) result->VpiParent(param);
                  // Bare pattern operation (>64-bit complex value): give the
                  // clone the declaring parameter's typespec so member /
                  // element selection downstream knows the struct geometry.
                  if (result && result->UhdmType() == uhdmoperation) {
                    operation *rop = (operation *)result;
                    if (rop->Typespec() == nullptr) {
                      if (const parameter *lp =
                              any_cast<const parameter *>(param->Lhs())) {
                        if (lp->Typespec() &&
                            lp->Typespec()->Actual_typespec()) {
                          ref_typespec *rt0 = s.MakeRef_typespec();
                          rt0->Actual_typespec(
                              (typespec *)lp->Typespec()->Actual_typespec());
                          rt0->VpiParent(rop);
                          rop->Typespec(rt0);
                        }
                      }
                    }
                  }
                  break;
                }
              }
            }
          }
        }
      }
    }
  }

  if ((result == nullptr) && instance) {
    if (expr *val = instance->getComplexValue(name)) {
      result = val;
      if (result->UhdmType() == uhdmoperation &&
          ((operation *)result)->Typespec() == nullptr) {
        ValuedComponentI *ti = instance;
        while (ti) {
          if (ModuleInstance *mi =
                  valuedcomponenti_cast<ModuleInstance *>(ti)) {
            if (Netlist *nl = mi->getNetlist()) {
              if (UHDM::VectorOfparam_assign *pas = nl->param_assigns()) {
                for (param_assign *pa : *pas) {
                  if (pa && pa->Lhs() && pa->Lhs()->VpiName() == name) {
                    attachDeclParamTypespec(result, pa->Lhs(), s);
                    break;
                  }
                }
              }
            }
          }
          if (((operation *)result)->Typespec() != nullptr) break;
          ti = (ValuedComponentI *)ti->getParentScope();
        }
      }
      if (result->UhdmType() == uhdmconstant) {
        sval = instance->getValue(name);
        if (sval && sval->isValid()) {
          setRange((constant *)result, sval, compileDesign);
        }
      }
    }
    if (result == nullptr) {
      sval = instance->getValue(name);
      if (sval && sval->isValid()) {
        UHDM::constant *c = s.MakeConstant();
        c->VpiValue(sval->uhdmValue());
        setRange(c, sval, compileDesign);
        c->VpiDecompile(sval->decompiledValue());
        c->VpiConstType(sval->vpiValType());
        c->VpiSize(sval->getSize());
        result = c;
      }
    }
  }

  ValuedComponentI *tmpInstance = instance;
  while ((result == nullptr) && tmpInstance) {
    if (ModuleInstance *inst =
            valuedcomponenti_cast<ModuleInstance *>(tmpInstance)) {
      Netlist *netlist = inst->getNetlist();
      if (netlist) {
        UHDM::VectorOfparam_assign *param_assigns = netlist->param_assigns();
        if (param_assigns) {
          // The param_assigns named `name`, from the netlist's index (a
          // linear scan of every instance's list was ~4% of a large
          // elaboration); the whole list when the index cannot answer.
          std::vector<param_assign *> named;
          bool scan = false;
          if (const std::vector<uint32_t> *at =
                  netlist->paramAssignsNamed(name)) {
            for (uint32_t i : *at) {
              param_assign *pa = (*param_assigns)[i];
              if (!pa || !pa->Lhs() || pa->Lhs()->VpiName() != name) {
                scan = true;
                break;
              }
              named.push_back(pa);
            }
          } else {
            scan = true;
          }
          for (param_assign *param : scan ? *param_assigns : named) {
            if (param && param->Lhs()) {
              const std::string_view param_name = param->Lhs()->VpiName();
              if (param_name == name) {
                if (substituteAssignedValue(param->Rhs(), compileDesign)) {
                  if (param->Rhs()->UhdmType() == uhdmoperation) {
                    operation *op = (operation *)param->Rhs();
                    int32_t opType = op->VpiOpType();
                    if (opType == vpiAssignmentPatternOp) {
                      const any *lhs = param->Lhs();
                      any *rhs = param->Rhs();
                      const typespec *ts = nullptr;
                      if (lhs->UhdmType() == uhdmparameter) {
                        if (const ref_typespec *rt =
                                ((parameter *)lhs)->Typespec()) {
                          ts = rt->Actual_typespec();
                        }
                      }
                      rhs = expandPatternAssignment(ts, (expr *)rhs, component,
                                                    compileDesign, instance);
                      param->Rhs(rhs);
                      reorderAssignmentPattern(component, lhs, rhs,
                                               compileDesign, instance, 0);
                    }
                  }

                  ElaboratorContext elaboratorContext(&s, false, true);
                  result = UHDM::clone_tree(param->Rhs(), &elaboratorContext);
                  attachDeclParamTypespec(result, param->Lhs(), s);
                  break;
                }
              }
            }
          }
        }
        if (auto variables = netlist->variables()) {
          std::vector<UHDM::variables *> named;
          bool scan = false;
          if (const std::vector<uint32_t> *at = netlist->variablesNamed(name)) {
            for (uint32_t i : *at) {
              UHDM::variables *v = (*variables)[i];
              if (!v || v->VpiName() != name) {
                scan = true;
                break;
              }
              named.push_back(v);
            }
          } else {
            scan = true;
          }
          for (auto var : scan ? *variables : named) {
            if (var->VpiName() == name) {
              if (const expr *exp = var->Expr()) {
                UHDM_OBJECT_TYPE vartype = var->UhdmType();
                if (vartype == uhdmint_var || vartype == uhdminteger_var ||
                    vartype == uhdmreal_var || vartype == uhdmshort_int_var ||
                    vartype == uhdmlong_int_var)
                  result = (expr *)exp;
                break;
              }
            }
          }
        }
      }
    }
    if (result) break;
    if (ModuleInstance *inst =
            valuedcomponenti_cast<ModuleInstance *>(tmpInstance)) {
      tmpInstance = (ValuedComponentI *)inst->getParentScope();
    } else if (FScope *inst = valuedcomponenti_cast<FScope *>(tmpInstance)) {
      tmpInstance = (ValuedComponentI *)inst->getParentScope();
    } else {
      tmpInstance = nullptr;
    }
  }

  if (result == nullptr) {
    if (instance) {
      if (expr *val = instance->getComplexValue(name)) {
        result = val;
      }
      if (result == nullptr) {
        sval = instance->getValue(name);
        if (sval && sval->isValid()) {
          UHDM::constant *c = s.MakeConstant();
          c->VpiValue(sval->uhdmValue());
          setRange(c, sval, compileDesign);
          c->VpiDecompile(sval->decompiledValue());
          c->VpiConstType(sval->vpiValType());
          c->VpiSize(sval->getSize());
          result = c;
        }
      }
    }
  }

  if (component && (result == nullptr)) {
    if (expr *val = component->getComplexValue(name)) {
      result = val;
    }
    if (result == nullptr) {
      sval = component->getValue(name);
      if (sval && sval->isValid()) {
        UHDM::constant *c = s.MakeConstant();
        c->VpiValue(sval->uhdmValue());
        setRange(c, sval, compileDesign);
        c->VpiDecompile(sval->decompiledValue());
        c->VpiConstType(sval->vpiValType());
        c->VpiSize(sval->getSize());
        result = c;
      }
    }
  }

  if (component && (result == nullptr)) {
    if (UHDM::VectorOfparam_assign *param_assigns =
            component->getParam_assigns()) {
      for (param_assign *param : *param_assigns) {
        if (param && param->Lhs()) {
          const std::string_view param_name = param->Lhs()->VpiName();
          if (param_name == name) {
            if (substituteAssignedValue(param->Rhs(), compileDesign)) {
              if (param->Rhs()->UhdmType() == uhdmoperation) {
                operation *op = (operation *)param->Rhs();
                int32_t opType = op->VpiOpType();
                if (opType == vpiAssignmentPatternOp) {
                  const any *lhs = param->Lhs();
                  any *rhs = param->Rhs();
                  const typespec *ts = nullptr;
                  if (lhs->UhdmType() == uhdmparameter) {
                    if (const ref_typespec *rt =
                            ((parameter *)lhs)->Typespec()) {
                      ts = rt->Actual_typespec();
                    }
                  }
                  rhs = expandPatternAssignment(ts, (expr *)rhs, component,
                                                compileDesign, instance);
                  param->Rhs(rhs);
                  reorderAssignmentPattern(component, lhs, rhs, compileDesign,
                                           instance, 0);
                }
              }

              ElaboratorContext elaboratorContext(&s, false, true);
              result = UHDM::clone_tree(param->Rhs(), &elaboratorContext);
              if (result != nullptr) result->VpiParent(param);
              break;
            }
          }
        }
      }
    }
  }
  if (component && (result == nullptr)) {
    for (const auto &tp : component->getTypeDefMap()) {
      TypeDef *tpd = tp.second;
      typespec *tps = tpd->getTypespec();
      if (tps && tps->UhdmType() == uhdmenum_typespec) {
        enum_typespec *etps = (enum_typespec *)tps;
        for (auto n : *etps->Enum_consts()) {
          if (n->VpiName() == name) {
            UHDM::constant *c = s.MakeConstant();
            c->VpiValue(n->VpiValue());
            setRange(c, sval, compileDesign);
            c->VpiSize(64);
            c->VpiConstType(vpiUIntConst);
            result = c;
          }
        }
      }
    }
  }

  if (result) {
    UHDM_OBJECT_TYPE resultType = result->UhdmType();
    if (resultType == uhdmconstant) {
    } else if (resultType == uhdmref_obj) {
      if (result->VpiName() != name) {
        if (any *tmp = getValue(result->VpiName(), component, compileDesign,
                                Reduce::Yes, instance, fileId, lineNumber,
                                pexpr, muteErrors)) {
          result = tmp;
        }
      }
    } else if (resultType == uhdmoperation || resultType == uhdmhier_path ||
               resultType == uhdmbit_select ||
               resultType == uhdmsys_func_call) {
      if (reduce == Reduce::Yes) {
        bool invalidValue = false;
        if (any *tmp =
                reduceExpr(result, invalidValue, component, compileDesign,
                           instance, fileId, lineNumber, pexpr, muteErrors)) {
          result = tmp;
        }
      }
    } else {
      int32_t setBreakpointHere = 1;
      setBreakpointHere++;
    }
  }
  // A Value-store constant carries no typespec, so an ascending-range base
  // read (`CPK_FORMATS[fmt]` on fpnew_pkg's `logic [0:4]`) later defaults to
  // DESCENDING index mapping and reads MIRRORED — the CPK term of
  // get_conv_lane_formats never fired and every CONV lane above 0 lost its
  // FP64/CPK width.  Re-attach the declaring parameter's typespec: search
  // the component chain, then every package (same last-resort spirit as
  // getTaskFunc).
  if (result != nullptr && result->UhdmType() == uhdmconstant &&
      ((UHDM::constant *)result)->Typespec() == nullptr) {
    std::string_view bare = name;
    if (auto pos = name.rfind("::"); pos != std::string_view::npos)
      bare = name.substr(pos + 2);
    const UHDM::parameter *declp = nullptr;
    DesignComponent *declc = nullptr;
    for (DesignComponent *comp = component; comp && !declp;
         comp = valuedcomponenti_cast<DesignComponent *>(
             (DesignComponent *)comp->getParentScope())) {
      if (comp->getParameters()) {
        for (auto p : *comp->getParameters()) {
          if (p->VpiName() == bare) {
            declp = any_cast<const UHDM::parameter *>(p);
            declc = comp;
            break;
          }
        }
      }
    }
    if (declp == nullptr) {
      Design *design = compileDesign->getCompiler()->getDesign();
      declp = findPackageParameter(design, bare, declc);
    }
    // Attach ONLY for a provably ASCENDING single-range logic vector — the
    // one shape where the missing typespec flips the read (everything else
    // keeps the historical typeless behavior, containing the blast radius).
    if (declp && declp->Typespec() && declp->Typespec()->Actual_typespec()) {
      const UHDM::typespec *dts0 = declp->Typespec()->Actual_typespec();
      if (const UHDM::logic_typespec *lts =
              any_cast<const UHDM::logic_typespec *>(dts0)) {
        if (lts->Ranges() && lts->Ranges()->size() == 1) {
          UHDM::range *r0 = lts->Ranges()->at(0);
          bool ok = false;
          int64_t lv = 0, rv = 0;
          if (r0->Left_expr() && r0->Right_expr()) {
            bool inv = false;
            UHDM::expr *le = reduceExpr(
                (any *)r0->Left_expr(), inv, declc ? declc : component,
                compileDesign, nullptr, fileId, lineNumber, nullptr, true);
            UHDM::expr *re = reduceExpr(
                (any *)r0->Right_expr(), inv, declc ? declc : component,
                compileDesign, nullptr, fileId, lineNumber, nullptr, true);
            if (!inv && le && re && le->UhdmType() == uhdmconstant &&
                re->UhdmType() == uhdmconstant) {
              UHDM::ExprEval eval;
              bool giv = false;
              lv = eval.get_value(giv, le);
              rv = eval.get_value(giv, re);
              ok = !giv;
            }
          }
          if (ok && lv < rv) {
            ref_typespec *rt = s.MakeRef_typespec();
            rt->Actual_typespec((UHDM::typespec *)dts0);
            rt->VpiParent(result);
            ((UHDM::constant *)result)->Typespec(rt);
          }
        }
      }
    }
  }
  if (m_checkForLoops) {
    m_stackLevel--;
  }
  return result;
}

UHDM::any *CompileHelper::resolveInterfacePortMember(
    DesignComponent *component, UHDM::hier_path *path,
    CompileDesign *compileDesign, const FileContent *fC, NodeId locId,
    ValuedComponentI *instance) {
  if (path == nullptr || path->Path_elems() == nullptr ||
      path->Path_elems()->size() < 2)
    return nullptr;
  const std::string baseName =
      std::string(path->Path_elems()->at(0)->VpiName());
  // Walk up the enclosing-scope chain: when the read sits inside a nested
  // generate block (`generate if (ALIGNED) begin: aligned for (i<sub.BYT)
  // ...`), `component` is the gen-scope definition, which has no ports — the
  // interface port `sub` lives on the enclosing MODULE definition (the degu SoC
  // logsize2byteena aligned/unaligned byte-enable loops).
  for (const ValuedComponentI *scope = component; scope;
       scope = scope->getParentScope()) {
    const DesignComponent *dc =
        valuedcomponenti_cast<const DesignComponent *>(scope);
    if (dc == nullptr) continue;
    for (Signal *port : const_cast<DesignComponent *>(dc)->getPorts()) {
      if (port->getName() != baseName) continue;
      if (!port->isInterface()) return nullptr;
      DesignComponent *ifaceDef = port->getInterfaceDef();
      if (ifaceDef == nullptr) {
        const std::string tn = port->getInterfaceTypeName();
        if (!tn.empty()) {
          Design *des = compileDesign->getCompiler()->getDesign();
          ifaceDef = des->getComponentDefinition(tn);
          if (ifaceDef == nullptr)
            ifaceDef = des->getComponentDefinition(StrCat("work@", tn));
        }
      }
      // The interface INSTANCE connected to this port of the instance being
      // elaborated.  A module with an interface port is elaborated from what
      // is connected to it: `if (sub.DLY == 0) ... else ...` on a DLY=1 bus
      // and on a DLY=0 bus are two different branches.  Evaluating the
      // member in the interface DEFINITION gave every instance the branch of
      // the default value (rp32 SoC: tcb_lite_lib_demultiplexer on the DLY=0
      // peripheral bus got the registered response select of DLY=1).
      // `instance` can be a generate scope inside the module: walk up to the
      // instance of the definition that owns the port.
      ModuleInstance *ifaceInst = nullptr;
      for (ModuleInstance *mi =
               valuedcomponenti_cast<ModuleInstance *>(instance);
           mi; mi = mi->getParent()) {
        if (mi->getDefinition() != dc) continue;
        ifaceInst =
            NetlistElaboration::getInterfaceInstance(mi, baseName, true);
        break;
      }
      if (ifaceInst != nullptr) {
        if (DesignComponent *connectedDef = ifaceInst->getDefinition())
          ifaceDef = connectedDef;
        else
          ifaceInst = nullptr;
      }
      if (ifaceDef == nullptr) return nullptr;
      UHDM::VectorOfany &elems = *path->Path_elems();
      if (elems.size() == 2) {
        // `sub.BYT`: a single param/localparam read — evaluate the member in
        // the connected interface instance (its overridden params), or in
        // the interface definition's own context when it is not known.
        if (any *v =
                getValue(std::string(elems.at(1)->VpiName()), ifaceDef,
                         compileDesign, Reduce::Yes, ifaceInst, fC->getFileId(),
                         fC->Line(locId), nullptr, true)) {
          if (v->UhdmType() == uhdmconstant) return v;
        }
        return nullptr;
      }
      // `sub.CFG.HSK.DLY`: a nested struct-PARAMETER field chain (`CFG` is a
      // struct param of the interface, `.HSK.DLY` walks its members).  Build a
      // sub-path from the member elements (dropping the interface-port base)
      // and decode it in the interface definition, where the struct-param-field
      // navigation resolves it to a constant.  Needed for the degu SoC
      // demultiplexer / register generate conditions `if (sub.CFG.HSK.DLY==N)`.
      UHDM::Serializer &s = compileDesign->getSerializer();
      UHDM::hier_path *sub = s.MakeHier_path();
      UHDM::VectorOfany *sub_elems = s.MakeAnyVec();
      std::string sub_name;
      for (size_t i = 1; i < elems.size(); i++) {
        sub_elems->push_back(elems.at(i));
        if (i > 1) sub_name += ".";
        sub_name += std::string(elems.at(i)->VpiName());
      }
      sub->Path_elems(sub_elems);
      sub->VpiName(sub_name);
      sub->VpiFullName(sub_name);
      bool invalid = false;
      if (any *v = decodeHierPath(sub, invalid, ifaceDef, compileDesign,
                                  Reduce::Yes, ifaceInst, fC->getFileId(),
                                  fC->Line(locId), nullptr, true, false)) {
        if (!invalid && v->UhdmType() == uhdmconstant) return v;
      }
      return nullptr;
    }
  }
  return nullptr;
}

UHDM::any *CompileHelper::compileSelectExpression(
    DesignComponent *component, const FileContent *fC, NodeId Bit_select,
    std::string_view name, CompileDesign *compileDesign, Reduce reduce,
    UHDM::any *pexpr, ValuedComponentI *instance, bool muteErrors) {
  UHDM::Serializer &s = compileDesign->getSerializer();
  UHDM::any *result = nullptr;
  if ((fC->Type(Bit_select) == VObjectType::paConstant_bit_select) &&
      (!fC->Sibling(Bit_select))) {
    Bit_select = fC->Child(Bit_select);
  }
  if ((fC->Type(Bit_select) == VObjectType::paBit_select) &&
      (!fC->Sibling(Bit_select))) {
    Bit_select = fC->Child(Bit_select);
  }
  if (fC->Child(Bit_select) && fC->Sibling(Bit_select)) {
    // More than one
    UHDM::var_select *var_select = s.MakeVar_select();
    VectorOfexpr *exprs = s.MakeExprVec();
    var_select->Exprs(exprs);
    var_select->VpiName(name);
    if (name.find("::") != std::string::npos) {
      var_select->VpiFullName(name);
    }
    var_select->VpiParent(pexpr);
    result = var_select;
  }
  NodeId lastBitExp;
  while (Bit_select) {
    if (fC->Type(Bit_select) == VObjectType::paBit_select ||
        fC->Type(Bit_select) == VObjectType::paConstant_bit_select ||
        fC->Type(Bit_select) == VObjectType::paConstant_primary ||
        fC->Type(Bit_select) == VObjectType::paConstant_expression ||
        fC->Type(Bit_select) == VObjectType::paExpression) {
      NodeId bitexp = fC->Child(Bit_select);
      bool advanceBitSelect = false;
      if (fC->Type(Bit_select) == VObjectType::paConstant_expression) {
        bitexp = Bit_select;
        advanceBitSelect = true;
      }
      if (fC->Type(Bit_select) == VObjectType::paExpression) {
        bitexp = Bit_select;
        advanceBitSelect = true;
      }
      if (bitexp) {
        while (bitexp) {
          if ((fC->Type(bitexp) != VObjectType::paConstant_expression) &&
              (fC->Type(bitexp) != VObjectType::paExpression)) {
            break;
          }
          expr *sel =
              (expr *)compileExpression(component, fC, bitexp, compileDesign,
                                        reduce, pexpr, instance, muteErrors);

          if (result) {
            UHDM::var_select *var_select = (UHDM::var_select *)result;
            var_select->VpiParent(pexpr);
            VectorOfexpr *exprs = var_select->Exprs();
            exprs->push_back(sel);
            sel->VpiParent(var_select);
          } else if (fC->Child(Bit_select) && fC->Sibling(Bit_select)) {
            UHDM::var_select *var_select = s.MakeVar_select();
            VectorOfexpr *exprs = s.MakeExprVec();
            var_select->Exprs(exprs);
            var_select->VpiName(name);
            if (name.find("::") != std::string::npos) {
              var_select->VpiFullName(name);
            }
            var_select->VpiParent(pexpr);
            sel->VpiParent(var_select);
            exprs->push_back(sel);
            result = var_select;
          } else {
            bit_select *bit_select = s.MakeBit_select();
            bit_select->VpiName(name);
            if (name.find("::") != std::string::npos) {
              bit_select->VpiFullName(name);
            }
            bit_select->VpiIndex(sel);
            bit_select->VpiParent(pexpr);
            sel->VpiParent(bit_select);
            fC->populateCoreMembers(Bit_select, Bit_select, bit_select);
            result = bit_select;
          }
          lastBitExp = bitexp;
          if (advanceBitSelect) Bit_select = bitexp;
          bitexp = fC->Sibling(bitexp);
        }
      }
    } else if (fC->Type(Bit_select) == VObjectType::paPart_select_range ||
               fC->Type(Bit_select) ==
                   VObjectType::paConstant_part_select_range) {
      NodeId Constant_range = fC->Child(Bit_select);
      expr *sel = (expr *)compilePartSelectRange(component, fC, Constant_range,
                                                 name, compileDesign, reduce,
                                                 pexpr, instance, muteErrors);
      if (result) {
        UHDM::var_select *var_select = (UHDM::var_select *)result;
        VectorOfexpr *exprs = var_select->Exprs();
        exprs->push_back(sel);
        sel->VpiParent(var_select);
      } else if (fC->Child(Bit_select) && fC->Sibling(Bit_select)) {
        UHDM::var_select *var_select = s.MakeVar_select();
        VectorOfexpr *exprs = s.MakeExprVec();
        var_select->Exprs(exprs);
        var_select->VpiName(name);
        if (name.find("::") != std::string::npos) {
          var_select->VpiFullName(name);
        }
        var_select->VpiParent(pexpr);
        exprs->push_back(sel);
        sel->VpiParent(var_select);
      } else {
        result = sel;
      }
    } else if ((fC->Type(Bit_select) == VObjectType::slStringConst) ||
               (fC->Type(Bit_select) ==
                VObjectType::paPs_or_hierarchical_identifier)) {
      std::string hname(name);
      hier_path *path = s.MakeHier_path();
      UHDM::VectorOfany *elems = s.MakeAnyVec();
      ref_obj *r1 = s.MakeRef_obj();
      r1->VpiName(name);
      r1->VpiFullName(name);
      path->Path_elems(elems);
      elems->push_back(r1);
      r1->VpiParent(path);
      fC->populateCoreMembers(Bit_select, Bit_select, r1);
      while (Bit_select) {
        if ((fC->Type(Bit_select) ==
             VObjectType::paPs_or_hierarchical_identifier)) {
          ref_obj *r = s.MakeRef_obj();
          NodeId nameId = fC->Child(Bit_select);
          r->VpiName(fC->SymName(nameId));
          r->VpiParent(path);
          elems->push_back(r);
          hname.append(".").append(fC->SymName(nameId));
        } else if ((fC->Type(Bit_select) == VObjectType::paSelect)) {
          NodeId nameId = fC->Child(Bit_select);
          if (nameId && (fC->Type(nameId) == VObjectType::slStringConst)) {
            ref_obj *r = s.MakeRef_obj();
            r->VpiName(fC->SymName(nameId));
            r->VpiParent(path);
            elems->push_back(r);
            hname.append(".").append(fC->SymName(nameId));
          }
        } else if (fC->Type(Bit_select) == VObjectType::slStringConst) {
          // A field name inside a hier_path is followed by a chain of
          // selects in the Select grammar.  Walk the chain and emit a
          // Path_elem for each operation:
          //   `field`               → ref_obj(field)
          //   `field[hi:lo]`        → part_select(field, hi, lo)
          //   `field[idx]`          → bit_select(field, idx)
          //   `field[i0][i1]...`    → var_select(field, [i0,i1,...])
          //   `field[idx][hi:lo]`   → bit_select(field, idx) + part_select(_,
          //   hi, lo)
          //
          // The Select grammar interleaves empty paBit_select sentinels
          // between an indexed paBit_select and a trailing range, so
          // peek past them.  Without this, part-selects following an
          // indexed bit-select silently vanish (issue exposed by
          // `svtypes_struct_array` umbrella test, e.g. `s2.a[7][1:0]`).
          std::string field_name(fC->SymName(Bit_select));

          // Collect indexed bit-selects on the field.  Surelog's
          // grammar may bundle multiple consecutive indices into a
          // single paBit_select whose children are sibling Expression
          // nodes (e.g., `a[0][0][2:3]` → one paBit_select with two
          // Expression children + a trailing paPart_select_range), so
          // walk both the outer paBit_select chain AND the Expression
          // children of each.
          std::vector<NodeId> idx_exprs;  // Expression NodeIds (one per index)
          NodeId last_indexed;  // last paBit_select containing indices
          NodeId cursor = fC->Sibling(Bit_select);
          while (cursor &&
                 (fC->Type(cursor) == VObjectType::paBit_select ||
                  fC->Type(cursor) == VObjectType::paConstant_bit_select) &&
                 fC->Child(cursor)) {
            last_indexed = cursor;
            NodeId bitexp = fC->Child(cursor);
            while (bitexp &&
                   (fC->Type(bitexp) == VObjectType::paExpression ||
                    fC->Type(bitexp) == VObjectType::paConstant_expression)) {
              idx_exprs.push_back(bitexp);
              bitexp = fC->Sibling(bitexp);
            }
            cursor = fC->Sibling(cursor);
          }
          // Detect a trailing part-select range (possibly behind an
          // empty paBit_select sentinel).
          NodeId rangeNode;
          if (cursor &&
              (fC->Type(cursor) == VObjectType::paBit_select ||
               fC->Type(cursor) == VObjectType::paConstant_bit_select) &&
              !fC->Child(cursor)) {
            NodeId after = fC->Sibling(cursor);
            VObjectType afterType = fC->Type(after);
            if (afterType == VObjectType::paPart_select_range ||
                afterType == VObjectType::paConstant_part_select_range) {
              rangeNode = after;
            }
          } else if (cursor &&
                     (fC->Type(cursor) == VObjectType::paPart_select_range ||
                      fC->Type(cursor) ==
                          VObjectType::paConstant_part_select_range)) {
            rangeNode = cursor;
          }
          NodeId advance_to = Bit_select;

          if (idx_exprs.empty() && !rangeNode) {
            // Bare ref_obj (no selects).
            ref_obj *r2 = s.MakeRef_obj();
            r2->VpiName(field_name);
            r2->VpiFullName(field_name);
            r2->VpiParent(path);
            fC->populateCoreMembers(Bit_select, Bit_select, r2);
            elems->push_back(r2);
            hname.append(".").append(field_name);
          } else if (idx_exprs.empty() && rangeNode) {
            // `field[hi:lo]`.
            NodeId Constant_range = fC->Child(rangeNode);
            if (expr *sel = (expr *)compilePartSelectRange(
                    component, fC, Constant_range, field_name, compileDesign,
                    reduce, path, instance, muteErrors)) {
              fC->populateCoreMembers(Bit_select, rangeNode, sel);
              sel->VpiParent(path);
              elems->push_back(sel);
              hname.append(".").append(field_name).append(decompileHelper(sel));
            }
            advance_to = rangeNode;
          } else {
            // One or more indexed bit-selects on the field, possibly
            // followed by a trailing range.  Emit a bit_select (single
            // index) or var_select (multiple indices) carrying the
            // field name and the index value(s); then emit a part_select
            // for the trailing range if present.
            std::string idx_str;
            if (idx_exprs.size() == 1) {
              bit_select *bsel = s.MakeBit_select();
              bsel->VpiName(field_name);
              bsel->VpiParent(path);
              if (expr *idx = (expr *)compileExpression(
                      component, fC, idx_exprs[0], compileDesign, reduce, bsel,
                      instance, muteErrors)) {
                bsel->VpiIndex(idx);
                idx->VpiParent(bsel);
                idx_str = "[" + decompileHelper(idx) + "]";
              }
              fC->populateCoreMembers(Bit_select, last_indexed, bsel);
              elems->push_back(bsel);
            } else {
              var_select *vsel = s.MakeVar_select();
              vsel->VpiName(field_name);
              vsel->VpiParent(path);
              VectorOfexpr *vexprs = s.MakeExprVec();
              vsel->Exprs(vexprs);
              for (NodeId iexpr : idx_exprs) {
                if (expr *idx = (expr *)compileExpression(
                        component, fC, iexpr, compileDesign, reduce, vsel,
                        instance, muteErrors)) {
                  vexprs->push_back(idx);
                  idx->VpiParent(vsel);
                  idx_str += "[" + decompileHelper(idx) + "]";
                }
              }
              fC->populateCoreMembers(Bit_select, last_indexed, vsel);
              elems->push_back(vsel);
            }
            hname.append(".").append(field_name).append(idx_str);
            advance_to = last_indexed;

            if (rangeNode) {
              NodeId Constant_range = fC->Child(rangeNode);
              if (expr *psel = (expr *)compilePartSelectRange(
                      component, fC, Constant_range, "", compileDesign, reduce,
                      path, instance, muteErrors)) {
                fC->populateCoreMembers(rangeNode, rangeNode, psel);
                psel->VpiParent(path);
                elems->push_back(psel);
                hname.append(decompileHelper(psel));
              }
              advance_to = rangeNode;
            }
          }
          Bit_select = advance_to;
        }
        Bit_select = fC->Sibling(Bit_select);
      }
      path->VpiName(hname);
      path->VpiFullName(hname);
      fC->populateCoreMembers(Bit_select, Bit_select, path);
      path->VpiParent(pexpr);
      result = path;
      // Fast-path: a value read of an interface-port localparam `sub.BYT`
      // (e.g. a generate-for bound `for (i=0; i<sub.CFG_BUS_BYT; i++)` in a
      // module that takes an interface port — the degu SoC logsize2byteena
      // byte-enable loops).  The interface INSTANCE isn't bound to the port yet
      // at generate-elaboration time, so resolve the member from the port's
      // interface TYPE definition and return its constant; otherwise the bound
      // stays a non-constant hier_path and the loop/branch silently drops.  A
      // plain dotted `base.member[.field...]` (no array selects/brackets)
      // qualifies — either a direct localparam (`sub.BYT`) or a nested
      // struct-parameter field chain (`sub.CFG.HSK.DLY`).
      if (reduce == Reduce::Yes && component &&
          hname.find('[') == std::string::npos &&
          hname.find('.') != std::string::npos) {
        if (any *v = resolveInterfacePortMember(component, path, compileDesign,
                                                fC, Bit_select, instance)) {
          result = v;
        }
      }
      break;
    }
    Bit_select = fC->Sibling(Bit_select);
    if (lastBitExp && (Bit_select == lastBitExp)) {
      Bit_select = fC->Sibling(Bit_select);
    }
  }
  return result;
}

// This is a a very large function and probably should be split into
// smaller chunks.
// A concatenation (or replication) operand is self-determined, and a left
// shift's self-determined width is its LEFT operand's (IEEE 1800-2017
// 11.6.1).  Reduced, `1'b1 << 8` keeps every bit (9 bits, 256), which is
// right under a context at least that wide but not here: `{1'b1 << 8, 1'b0}`
// is 2'b00, and a port actual folded with the wider value carried 256.
UHDM::any *CompileHelper::concatOperandAtSelfWidth(
    DesignComponent *component, const FileContent *fC, NodeId operandId,
    UHDM::any *exp, CompileDesign *compileDesign, Reduce reduce,
    UHDM::any *pexpr, ValuedComponentI *instance) {
  if ((exp == nullptr) || (reduce != Reduce::Yes) ||
      (exp->UhdmType() != UHDM::uhdmconstant))
    return exp;
  UHDM::constant *c = (UHDM::constant *)exp;
  if (c->VpiConstType() != vpiUIntConst) return exp;
  // A binary expression is `lhs op rhs`.
  NodeId lhs = fC->Child(operandId);
  if (!lhs) return exp;
  NodeId opn = fC->Sibling(lhs);
  if (!opn) return exp;
  const VObjectType t = fC->Type(opn);
  if ((t != VObjectType::paBinOp_ShiftLeft) &&
      (t != VObjectType::paBinOp_ArithShiftLeft))
    return exp;
  UHDM::any *l = compileExpression(component, fC, lhs, compileDesign,
                                   Reduce::Yes, pexpr, instance, true);
  if ((l == nullptr) || (l->UhdmType() != UHDM::uhdmconstant)) return exp;
  const int32_t w0 = ((UHDM::constant *)l)->VpiSize();
  if ((w0 <= 0) || (w0 >= 64) || (c->VpiSize() <= w0)) return exp;
  bool invalid = false;
  UHDM::ExprEval eval;
  uint64_t v = eval.get_uvalue(invalid, c);
  if (invalid) return exp;
  v &= (((uint64_t)1) << w0) - 1;
  UHDM::Serializer &s = compileDesign->getSerializer();
  UHDM::constant *cut = s.MakeConstant();
  cut->VpiValue("UINT:" + std::to_string(v));
  cut->VpiDecompile(std::to_string(v));
  cut->VpiSize(w0);
  cut->VpiConstType(vpiUIntConst);
  cut->VpiParent(pexpr);
  fC->populateCoreMembers(operandId, operandId, cut);
  return cut;
}

UHDM::any *CompileHelper::compileExpression(
    DesignComponent *component, const FileContent *fC, NodeId parent,
    CompileDesign *compileDesign, Reduce reduce, UHDM::any *pexpr,
    ValuedComponentI *instance, bool muteErrors) {
  if (m_checkForLoops) {
    m_stackLevel++;
  }
  FileSystem *const fileSystem = FileSystem::getInstance();
  UHDM::Serializer &s = compileDesign->getSerializer();
  UHDM::any *result = nullptr;
  VObjectType parentType = fC->Type(parent);
  UHDM::VectorOfattribute *attributes = nullptr;
  if (parentType == VObjectType::paAttribute_instance) {
    attributes =
        compileAttributes(component, fC, parent, compileDesign, nullptr);
    while (fC->Type(parent) == VObjectType::paAttribute_instance)
      parent = fC->Sibling(parent);
  }
  parentType = fC->Type(parent);
  NodeId child = fC->Child(parent);
  VObjectType childType = VObjectType::sl_INVALID_;
  if (child) {
    childType = fC->Type(child);
  }
  // `type(a) == type(logic [5:0])` (IEEE 1800-2023 6.23): an equality
  // between two type references is a constant, true when the types match.
  if ((parentType == VObjectType::paExpression ||
       parentType == VObjectType::paConstant_expression) &&
      child) {
    if (any *folded = foldTypeEquality(component, fC, child, compileDesign,
                                       pexpr, instance)) {
      if (m_checkForLoops) m_stackLevel--;
      return folded;
    }
  }
  switch (parentType) {
    case VObjectType::paIntegerAtomType_Byte: {
      result = s.MakeByte_var();
      result->VpiParent(pexpr);
      break;
    }
    case VObjectType::paIntegerAtomType_Int: {
      result = s.MakeInt_var();
      result->VpiParent(pexpr);
      break;
    }
    case VObjectType::paIntegerAtomType_Integer: {
      result = s.MakeInteger_var();
      result->VpiParent(pexpr);
      break;
    }
    case VObjectType::paIntegerAtomType_LongInt: {
      result = s.MakeLong_int_var();
      result->VpiParent(pexpr);
      break;
    }
    case VObjectType::paIntegerAtomType_Shortint: {
      result = s.MakeShort_int_var();
      result->VpiParent(pexpr);
      break;
    }
    // `$bits(time)`, `$bits(real)`: like the integer atoms above.
    case VObjectType::paIntegerAtomType_Time: {
      result = s.MakeTime_var();
      result->VpiParent(pexpr);
      break;
    }
    case VObjectType::paNonIntType_Real:
    case VObjectType::paNonIntType_RealTime: {
      result = s.MakeReal_var();
      result->VpiParent(pexpr);
      break;
    }
    case VObjectType::paNonIntType_ShortReal: {
      result = s.MakeShort_real_var();
      result->VpiParent(pexpr);
      break;
    }
    case VObjectType::paValue_range: {
      UHDM::operation *list_op = s.MakeOperation();
      fC->populateCoreMembers(parent, parent, list_op);
      list_op->VpiOpType(vpiListOp);
      list_op->VpiParent(pexpr);
      UHDM::VectorOfany *operands = s.MakeAnyVec();
      list_op->Operands(operands);
      NodeId lexpr = child;
      NodeId rexpr = fC->Sibling(lexpr);
      if (rexpr && (fC->Type(rexpr) == VObjectType::paAbs_tolerance ||
                    fC->Type(rexpr) == VObjectType::paRel_tolerance)) {
        // IEEE 1800-2023 11.4.13 tolerance range: [A +/- B] is [A-B : A+B]
        // and [A +%- B] is [A - A*B/100.0 : A + A*B/100.0].  Emit the two
        // bounds of the equivalent range, so a consumer sees the same
        // two-operand vpiListOp as for [lo : hi].
        const bool relative = fC->Type(rexpr) == VObjectType::paRel_tolerance;
        const NodeId tol = fC->Sibling(rexpr);
        auto compileOperand = [&](NodeId id, any *p) -> expr * {
          return any_cast<expr *>(compileExpression(component, fC, id,
                                                    compileDesign, reduce, p,
                                                    instance, muteErrors));
        };
        auto makeBound = [&](int32_t opType) -> expr * {
          operation *bound = s.MakeOperation();
          fC->populateCoreMembers(lexpr, tol, bound);
          bound->VpiOpType(opType);
          bound->VpiParent(list_op);
          VectorOfany *bops = s.MakeAnyVec();
          bound->Operands(bops);
          expr *center = compileOperand(lexpr, bound);
          expr *delta = nullptr;
          if (relative) {
            // A*B/100.0
            operation *mul = s.MakeOperation();
            fC->populateCoreMembers(lexpr, tol, mul);
            mul->VpiOpType(vpiMultOp);
            VectorOfany *mops = s.MakeAnyVec();
            mul->Operands(mops);
            if (expr *a = compileOperand(lexpr, mul)) mops->push_back(a);
            if (expr *b = compileOperand(tol, mul)) mops->push_back(b);
            operation *div = s.MakeOperation();
            fC->populateCoreMembers(lexpr, tol, div);
            div->VpiOpType(vpiDivOp);
            div->VpiParent(bound);
            VectorOfany *dops = s.MakeAnyVec();
            div->Operands(dops);
            mul->VpiParent(div);
            dops->push_back(mul);
            constant *hundred = s.MakeConstant();
            fC->populateCoreMembers(tol, tol, hundred);
            hundred->VpiValue("REAL:100.0");
            hundred->VpiDecompile("100.0");
            hundred->VpiConstType(vpiRealConst);
            hundred->VpiSize(64);
            hundred->VpiParent(div);
            dops->push_back(hundred);
            delta = div;
          } else {
            delta = compileOperand(tol, bound);
          }
          if (center == nullptr || delta == nullptr) return nullptr;
          bops->push_back(center);
          bops->push_back(delta);
          return bound;
        };
        if (expr *lo = makeBound(vpiSubOp)) operands->push_back(lo);
        if (expr *hi = makeBound(vpiAddOp)) operands->push_back(hi);
        rexpr = InvalidNodeId;
      } else if (expr *op = any_cast<expr *>(compileExpression(
                     component, fC, lexpr, compileDesign, reduce, list_op,
                     instance, muteErrors))) {
        operands->push_back(op);
      }
      if (rexpr) {
        if (expr *op = any_cast<expr *>(
                compileExpression(component, fC, rexpr, compileDesign, reduce,
                                  list_op, instance, muteErrors))) {
          operands->push_back(op);
        }
      }
      if (attributes != nullptr) {
        list_op->Attributes(attributes);
        for (auto a : *attributes) a->VpiParent(list_op);
      }
      result = list_op;
      fC->populateCoreMembers(parent, parent, result);
      if (m_checkForLoops) {
        m_stackLevel--;
      }
      return result;
    }
    case VObjectType::paNet_lvalue: {
      UHDM::operation *operation = s.MakeOperation();
      UHDM::VectorOfany *operands = s.MakeAnyVec();
      if (attributes != nullptr) {
        operation->Attributes(attributes);
        for (auto a : *attributes) a->VpiParent(operation);
      }
      result = operation;
      operation->VpiParent(pexpr);
      operation->Operands(operands);
      operation->VpiOpType(vpiConcatOp);
      fC->populateCoreMembers(parent, parent, result);
      // Callers reach this two ways.  Usually `parent` is the FIRST ELEMENT of
      // a net_lvalue concatenation and the remaining elements are its
      // siblings, so the walk below starts here.  But a net_lvalue that IS the
      // concatenation `{a, b}` has another net_lvalue as its own child, and
      // then its siblings are NOT part of it: in a POSITIONAL port connection
      // list they are the following ports' actuals.  `inst u({r2,r1}, y)`
      // therefore gave port `a` the value `{{r2,r1}, y}` -- absorbing y, whose
      // own port got a duplicate connection -- and the instance was
      // mis-driven.  CORE-V Wally's aes64e/aes64d do exactly this with
      // `aesshiftrows64 srow({rs2,rs1}, ShiftRowsOut)`, leaving SboxEIn[7:0]
      // undriven and diverging on 300 of 301 co-sim cycles.  Named connections
      // were unaffected: they do not come through here.
      NodeId Expression = parent;
      if (fC->Type(fC->Child(parent)) == VObjectType::paNet_lvalue)
        Expression = fC->Child(parent);
      while (Expression) {
        if (UHDM::any *exp = compileExpression(
                component, fC, fC->Child(Expression), compileDesign, reduce,
                operation, instance, muteErrors)) {
          operands->push_back(exp);
        }
        Expression = fC->Sibling(Expression);
      }
      if (m_checkForLoops) {
        m_stackLevel--;
      }
      return result;
    }
    case VObjectType::paConcatenation:
    case VObjectType::paConstant_concatenation: {
      UHDM::operation *operation = s.MakeOperation();
      UHDM::VectorOfany *operands = s.MakeAnyVec();
      if (attributes != nullptr) {
        operation->Attributes(attributes);
        for (auto a : *attributes) a->VpiParent(operation);
      }
      result = operation;
      operation->VpiParent(pexpr);
      operation->Operands(operands);
      operation->VpiOpType(vpiConcatOp);
      fC->populateCoreMembers(parent, parent, result);
      NodeId Expression = fC->Child(parent);
      while (Expression) {
        UHDM::any *exp =
            compileExpression(component, fC, Expression, compileDesign, reduce,
                              operation, instance, muteErrors);
        exp = concatOperandAtSelfWidth(component, fC, Expression, exp,
                                       compileDesign, reduce, operation,
                                       instance);
        if (exp) operands->push_back(exp);
        Expression = fC->Sibling(Expression);
      }
      child = InvalidNodeId;  // Use parent for location info computation down
                              // below!
      break;
    }
    case VObjectType::paDelay2:
    case VObjectType::paDelay3: {
      NodeId MinTypMax = child;
      if (fC->Sibling(MinTypMax)) {
        UHDM::operation *operation = s.MakeOperation();
        UHDM::VectorOfany *operands = s.MakeAnyVec();
        operation->Operands(operands);
        operation->VpiOpType(vpiListOp);
        operation->VpiParent(pexpr);
        fC->populateCoreMembers(parent, parent, operation);
        result = operation;
        NodeId Expression = MinTypMax;
        while (Expression) {
          UHDM::any *exp =
              compileExpression(component, fC, Expression, compileDesign,
                                reduce, operation, instance, muteErrors);
          if (exp) operands->push_back(exp);
          Expression = fC->Sibling(Expression);
        }
        if (m_checkForLoops) {
          m_stackLevel--;
        }
        return result;
      }
      break;
    }
    case VObjectType::paConstant_mintypmax_expression:
    case VObjectType::paMintypmax_expression: {
      NodeId Expression = child;
      // A specparam's value (`specparam d = 1;`) is a mintypmax expression;
      // with a single expression it IS that expression (LRM A.8.3).
      if (!fC->Sibling(child) &&
          fC->Type(fC->Parent(parent)) == VObjectType::paSpecparam_assignment) {
        if (m_checkForLoops) {
          m_stackLevel--;
        }
        return compileExpression(component, fC, child, compileDesign, reduce,
                                 pexpr, instance, muteErrors);
      }
      operation *op = s.MakeOperation();
      op->VpiOpType(vpiMinTypMaxOp);
      op->VpiParent(pexpr);
      fC->populateCoreMembers(parent, parent, op);
      UHDM::VectorOfany *operands = s.MakeAnyVec();
      op->Operands(operands);
      result = op;
      while (Expression) {
        expr *sExpr =
            (expr *)compileExpression(component, fC, Expression, compileDesign,
                                      reduce, op, instance, muteErrors);
        if (sExpr) operands->push_back(sExpr);
        Expression = fC->Sibling(Expression);
      }
      if (m_checkForLoops) {
        m_stackLevel--;
      }
      return result;
    }
    case VObjectType::paExpression: {
      NodeId Iff = fC->Sibling(parent);
      if (fC->Type(Iff) == VObjectType::paIFF) {
        operation *op = s.MakeOperation();
        op->VpiOpType(vpiIffOp);
        op->VpiParent(pexpr);
        fC->populateCoreMembers(parent, parent, op);
        UHDM::VectorOfany *operands = s.MakeAnyVec();
        op->Operands(operands);
        result = op;
        expr *lExpr =
            (expr *)compileExpression(component, fC, child, compileDesign,
                                      reduce, op, instance, muteErrors);
        if (lExpr) operands->push_back(lExpr);
        NodeId Expr = fC->Sibling(Iff);
        expr *rExpr =
            (expr *)compileExpression(component, fC, Expr, compileDesign,
                                      reduce, op, instance, muteErrors);
        if (rExpr) operands->push_back(rExpr);
        if (m_checkForLoops) {
          m_stackLevel--;
        }
        return result;
      }
      break;
    }
    case VObjectType::paClass_new: {
      UHDM::method_func_call *sys = s.MakeMethod_func_call();
      sys->VpiName("new");
      sys->VpiParent(pexpr);
      NodeId argListNode = child;
      // `C::new`: the class scope names the class to construct; it is not
      // a constructor argument.
      if (fC->Type(child) == VObjectType::paClass_scope) {
        if (UHDM::ref_obj *prefix =
                classNewPrefix(fC, child, sys, compileDesign))
          sys->Prefix(prefix);
        argListNode = fC->Sibling(child);
      }
      UHDM::VectorOfany *arguments =
          compileTfCallArguments(component, fC, argListNode, compileDesign,
                                 reduce, sys, instance, muteErrors);
      sys->Tf_call_args(arguments);
      result = sys;
      if (m_checkForLoops) {
        m_stackLevel--;
      }
      return result;
    }
    case VObjectType::paPort_expression: {
      operation *op = s.MakeOperation();
      op->VpiParent(pexpr);
      op->VpiOpType(vpiConcatOp);
      op->Operands(s.MakeAnyVec());
      fC->populateCoreMembers(parent, parent, op);
      auto ops = op->Operands();
      result = op;
      NodeId Port_reference = child;
      while (Port_reference) {
        NodeId Name = fC->Child(Port_reference);
        NodeId Constant_select = fC->Sibling(Name);

        if (fC->Type(Constant_select) == VObjectType::paConstant_select) {
          Constant_select = fC->Child(Constant_select);
        }
        if (fC->Child(Constant_select) || fC->Sibling(Constant_select)) {
          if (any *select = compileSelectExpression(
                  component, fC, Constant_select, "", compileDesign, reduce, op,
                  instance, muteErrors)) {
            ops->push_back(select);
          }
        } else {
          ref_obj *ref = s.MakeRef_obj();
          ops->push_back(ref);
          const std::string_view name = fC->SymName(Name);
          ref->VpiName(name);
          ref->VpiParent(op);
          fC->populateCoreMembers(Port_reference, Port_reference, ref);
          if (pexpr) {
            if (UHDM::any *var =
                    bindVariable(component, pexpr, name, compileDesign))
              ref->Actual_group(var);
            else if (component)
              component->needLateBinding(ref);
          } else if (instance) {
            if (UHDM::any *var =
                    bindVariable(component, instance, name, compileDesign))
              ref->Actual_group(var);
            else if (component)
              component->needLateBinding(ref);
          } else if (component) {
            component->needLateBinding(ref);
          }
        }
        unsupported_typespec *tps = s.MakeUnsupported_typespec();
        if (op->Typespec() == nullptr) {
          ref_typespec *rttps = s.MakeRef_typespec();
          rttps->VpiParent(op);
          op->Typespec(rttps);
        }
        op->Typespec()->Actual_typespec(tps);
        component->needLateTypedefBinding(op);
        Port_reference = fC->Sibling(Port_reference);
      }
      break;
    }
    default:
      break;
  }

  if ((parentType == VObjectType::paVariable_lvalue) &&
      (childType == VObjectType::paVariable_lvalue)) {
    UHDM::operation *operation = s.MakeOperation();
    UHDM::VectorOfany *operands = s.MakeAnyVec();
    if (attributes != nullptr) {
      operation->Attributes(attributes);
      for (auto a : *attributes) a->VpiParent(operation);
    }
    result = operation;
    operation->VpiParent(pexpr);
    operation->Operands(operands);
    operation->VpiOpType(vpiConcatOp);
    fC->populateCoreMembers(parent, parent, result);
    NodeId Expression = child;
    while (Expression) {
      NodeId n = fC->Child(Expression);
      if (fC->Type(n) == VObjectType::paVariable_lvalue) {
        n = Expression;
      }
      if (UHDM::any *exp =
              compileExpression(component, fC, n, compileDesign, reduce,
                                operation, instance, muteErrors)) {
        operands->push_back(exp);
      }
      Expression = fC->Sibling(Expression);
    }
    if (m_checkForLoops) {
      m_stackLevel--;
    }
    return result;
  }

  if (result == nullptr) {
    if (child) {
      switch (childType) {
        case VObjectType::paNull_keyword: {
          UHDM::constant *c = s.MakeConstant();
          c->VpiValue("UINT:0");
          c->VpiDecompile("0");
          c->VpiSize(64);
          c->VpiConstType(vpiNullConst);
          result = c;
          break;
        }
        case VObjectType::paDollar_keyword: {
          UHDM::constant *c = s.MakeConstant();
          c->VpiConstType(vpiUnboundedConst);
          c->VpiValue("STRING:$");
          c->VpiDecompile("$");
          c->VpiSize(1);
          result = c;
          break;
        }
        case VObjectType::paType_reference:
          // `type(T)` as an operand (IEEE 1800-2017 6.23).
          result = compileTypeOperator(component, fC, child, compileDesign,
                                       pexpr, instance);
          break;
        case VObjectType::paDollar_root: {
          // A bare `$root`: the root of the hierarchy, as a scope argument.
          UHDM::ref_obj *ref = s.MakeRef_obj();
          ref->VpiName("$root");
          fC->populateCoreMembers(child, child, ref);
          result = ref;
          break;
        }
        case VObjectType::paThis_keyword:
        case VObjectType::paSuper_keyword:
        case VObjectType::paThis_dot_super: {
          result = compileComplexFuncCall(component, fC, parent, compileDesign,
                                          reduce, pexpr, instance, muteErrors);
          break;
        }
        case VObjectType::paArray_member_label: {
          UHDM::operation *operation = s.MakeOperation();
          UHDM::VectorOfany *operands = s.MakeAnyVec();
          if (attributes != nullptr) {
            operation->Attributes(attributes);
            for (auto a : *attributes) a->VpiParent(operation);
          }
          result = operation;
          operation->VpiParent(pexpr);
          operation->Operands(operands);
          operation->VpiOpType(vpiConcatOp);
          fC->populateCoreMembers(parent, parent, result);
          NodeId Expression = child;
          bool odd = true;
          while (Expression) {
            NodeId the_exp = fC->Child(Expression);
            if (!the_exp) {
              ref_obj *ref = s.MakeRef_obj();
              ref->VpiName("default");
              operands->push_back(ref);
              ref->VpiParent(operation);
              ref->VpiStructMember(true);
            } else {
              if (UHDM::any *exp = compileExpression(
                      component, fC, the_exp, compileDesign, reduce, operation,
                      instance, muteErrors)) {
                operands->push_back(exp);
                if (odd && (exp->UhdmType() == uhdmref_obj)) {
                  ((ref_obj *)exp)->VpiStructMember(true);
                }
              }
            }
            Expression = fC->Sibling(Expression);
            odd = !odd;
          }
          if (m_checkForLoops) {
            m_stackLevel--;
          }
          return result;
        }
        case VObjectType::paIncDec_PlusPlus:
        case VObjectType::paIncDec_MinusMinus:
        case VObjectType::paUnary_Minus:
        case VObjectType::paUnary_Plus:
        case VObjectType::paUnary_Tilda:
        case VObjectType::paUnary_Not:
        case VObjectType::paNOT:
        case VObjectType::paUnary_BitwOr:
        case VObjectType::paUnary_BitwAnd:
        case VObjectType::paUnary_BitwXor:
        case VObjectType::paUnary_ReductNand:
        case VObjectType::paUnary_ReductNor:
        case VObjectType::paUnary_ReductXnor1:
        case VObjectType::paUnary_ReductXnor2: {
          uint32_t vopType = UhdmWriter::getVpiOpType(childType);
          // This is the PREFIX (pre-increment/pre-decrement) case:
          // operator comes before operand. Map to vpiPreIncOp/vpiPreDecOp.
          if (vopType == vpiPostIncOp)
            vopType = vpiPreIncOp;
          else if (vopType == vpiPostDecOp)
            vopType = vpiPreDecOp;
          if (vopType) {
            UHDM::operation *op = s.MakeOperation();
            op->VpiOpType(vopType);
            op->VpiParent(pexpr);
            if (attributes != nullptr) {
              op->Attributes(attributes);
              for (auto a : *attributes) a->VpiParent(op);
            }
            fC->populateCoreMembers(parent, parent, op);
            UHDM::VectorOfany *operands = s.MakeAnyVec();
            NodeId var = fC->Sibling(child);
            if (fC->Type(var) == VObjectType::paVariable_lvalue) {
              var = fC->Child(var);
            }
            if (UHDM::any *operand =
                    compileExpression(component, fC, var, compileDesign, reduce,
                                      op, instance, muteErrors)) {
              operands->push_back(operand);
            }
            op->Operands(operands);
            fC->populateCoreMembers(parent, parent, op);
            result = op;
          }
          break;
        }
        case VObjectType::paEdge_Posedge: {
          UHDM::operation *op = s.MakeOperation();
          op->VpiOpType(vpiPosedgeOp);
          op->VpiParent(pexpr);
          if (attributes != nullptr) {
            op->Attributes(attributes);
            for (auto a : *attributes) a->VpiParent(op);
          }
          if (UHDM::any *operand = compileExpression(
                  component, fC, fC->Sibling(child), compileDesign, reduce, op,
                  instance, muteErrors)) {
            UHDM::VectorOfany *operands = s.MakeAnyVec();
            operands->push_back(operand);
            op->Operands(operands);
            fC->populateCoreMembers(parent, parent, op);
          }
          result = op;
          break;
        }
        case VObjectType::paEdge_Edge: {
          UHDM::operation *op = s.MakeOperation();
          op->VpiOpType(vpiAnyEdge);
          op->VpiParent(pexpr);
          if (attributes != nullptr) {
            op->Attributes(attributes);
            for (auto a : *attributes) a->VpiParent(op);
          }
          if (UHDM::any *operand = compileExpression(
                  component, fC, fC->Sibling(child), compileDesign, reduce, op,
                  instance, muteErrors)) {
            UHDM::VectorOfany *operands = s.MakeAnyVec();
            operands->push_back(operand);
            op->Operands(operands);
            fC->populateCoreMembers(parent, parent, op);
          }
          result = op;
          break;
        }
        case VObjectType::paEdge_Negedge: {
          UHDM::operation *op = s.MakeOperation();
          op->VpiOpType(vpiNegedgeOp);
          op->VpiParent(pexpr);
          if (attributes != nullptr) {
            op->Attributes(attributes);
            for (auto a : *attributes) a->VpiParent(op);
          }
          if (UHDM::any *operand = compileExpression(
                  component, fC, fC->Sibling(child), compileDesign, reduce, op,
                  instance, muteErrors)) {
            UHDM::VectorOfany *operands = s.MakeAnyVec();
            operands->push_back(operand);
            op->Operands(operands);
            fC->populateCoreMembers(parent, parent, op);
          }
          result = op;
          break;
        }
        case VObjectType::paExpression_or_cond_pattern: {
          // cond_predicate ::= expression_or_cond_pattern
          //                    { &&& expression_or_cond_pattern }
          // The &&& token is not kept in the tree: the terms are siblings.
          // Chain them with vpiCompAndOp (LRM 12.6), left-associative.
          result = compileExpression(component, fC, child, compileDesign,
                                     reduce, pexpr, instance, muteErrors);
          NodeId next = fC->Sibling(child);
          while (result && next &&
                 fC->Type(next) == VObjectType::paExpression_or_cond_pattern) {
            operation *andOp = s.MakeOperation();
            andOp->VpiOpType(vpiCompAndOp);
            andOp->VpiParent(pexpr);
            fC->populateCoreMembers(child, next, andOp);
            UHDM::VectorOfany *operands = s.MakeAnyVec();
            andOp->Operands(operands);
            result->VpiParent(andOp);
            operands->push_back(result);
            if (any *rhs =
                    compileExpression(component, fC, next, compileDesign,
                                      reduce, andOp, instance, muteErrors)) {
              operands->push_back(rhs);
            }
            result = andOp;
            next = fC->Sibling(next);
          }
          break;
        }
        case VObjectType::paDOTSTAR: {
          // `.*` wildcard pattern (LRM 12.6)
          any_pattern *pattern = s.MakeAny_pattern();
          pattern->VpiName("*");
          pattern->VpiParent(pexpr);
          fC->populateCoreMembers(child, child, pattern);
          result = pattern;
          break;
        }
        case VObjectType::paImplicit_class_handle:
        case VObjectType::paInc_or_dec_expression:
        case VObjectType::paConstant_primary:
        case VObjectType::paPrimary_literal:
        case VObjectType::paPrimary:
        case VObjectType::paSystem_task:
        case VObjectType::paParam_expression:
        case VObjectType::paConstant_param_expression:
        case VObjectType::paAssignment_pattern_expression:
        case VObjectType::paConstant_assignment_pattern_expression:
        case VObjectType::paConst_or_range_expression:
          result = compileExpression(component, fC, child, compileDesign,
                                     reduce, pexpr, instance, muteErrors);
          break;
        case VObjectType::paExpression_or_dist: {
          result = compileExpression(component, fC, child, compileDesign,
                                     reduce, pexpr, instance, muteErrors);
          if (NodeId dist = fC->Sibling(child)) {
            operation *op = s.MakeOperation();
            op->VpiParent(pexpr);
            fC->populateCoreMembers(parent, parent, op);
            UHDM::VectorOfany *operands = s.MakeAnyVec();
            op->Operands(operands);
            operands->push_back(result);
            VObjectType distType = fC->Type(dist);
            if (distType == VObjectType::paBoolean_abbrev) {
              NodeId repetition = fC->Child(dist);
              VObjectType repetType = fC->Type(repetition);
              op->VpiOpType(UhdmWriter::getVpiOpType(repetType));
              if ((repetType == VObjectType::paConsecutive_repetition) &&
                  (fC->Child(repetition) == InvalidNodeId)) {
              } else {
                if (any *rep = compileExpression(component, fC, repetition,
                                                 compileDesign, reduce, op,
                                                 instance, muteErrors)) {
                  operands->push_back(rep);
                }
              }
              result = op;
            } else if (distType == VObjectType::paTHROUGHOUT ||
                       distType == VObjectType::paWITHIN ||
                       distType == VObjectType::paINTERSECT) {
              NodeId repetition = fC->Sibling(dist);
              op->VpiOpType(UhdmWriter::getVpiOpType(distType));
              if (any *rep = compileExpression(component, fC, repetition,
                                               compileDesign, reduce, op,
                                               instance, muteErrors)) {
                operands->push_back(rep);
              }
              result = op;
            }
          }
          break;
        }
        case VObjectType::paComplex_func_call: {
          result = compileComplexFuncCall(component, fC, fC->Child(child),
                                          compileDesign, reduce, pexpr,
                                          instance, muteErrors);
          break;
        }
        case VObjectType::paDOT: {
          NodeId Identifier = fC->Sibling(child);
          if (fC->Type(parent) == VObjectType::paPattern) {
            // `.name` pattern variable (LRM 12.6): an any_pattern carrying
            // the variable's name, so a consumer can bind the matched value.
            any_pattern *pattern = s.MakeAny_pattern();
            pattern->VpiName(fC->SymName(Identifier));
            pattern->VpiParent(pexpr);
            fC->populateCoreMembers(parent, parent, pattern);
            result = pattern;
            break;
          }
          ref_obj *ref = s.MakeRef_obj();
          ref->VpiName(fC->SymName(Identifier));
          ref->VpiParent(pexpr);
          fC->populateCoreMembers(Identifier, Identifier, ref);
          result = ref;
          break;
        }
        case VObjectType::paConstant_mintypmax_expression:
        case VObjectType::paMintypmax_expression: {
          NodeId Expression = fC->Child(child);
          NodeId Sibling = fC->Sibling(Expression);
          if (!Sibling) {
            NodeId Constant_primary = fC->Child(Expression);
            NodeId Constant_expression = fC->Child(Constant_primary);
            NodeId TmpSibling = fC->Sibling(Constant_expression);
            if (TmpSibling &&
                (fC->Type(TmpSibling) == VObjectType::paConstant_expression)) {
              Sibling = TmpSibling;
              Expression = Constant_primary;
            }
          }
          if (Sibling) {
            operation *op = s.MakeOperation();
            op->VpiOpType(vpiMinTypMaxOp);
            op->VpiParent(pexpr);
            fC->populateCoreMembers(parent, parent, op);
            UHDM::VectorOfany *operands = s.MakeAnyVec();
            op->Operands(operands);
            result = op;
            if (expr *cExpr = (expr *)compileExpression(
                    component, fC, Expression, compileDesign, reduce, op,
                    instance, muteErrors)) {
              operands->push_back(cExpr);
            }
            while (Sibling) {
              if (expr *sExpr = (expr *)compileExpression(
                      component, fC, Sibling, compileDesign, reduce, op,
                      instance, muteErrors)) {
                operands->push_back(sExpr);
              }
              Sibling = fC->Sibling(Sibling);
            }
          } else {
            result = (expr *)compileExpression(component, fC, Expression,
                                               compileDesign, reduce, pexpr,
                                               instance, muteErrors);
          }
          break;
        }
        case VObjectType::paRandomize_call: {
          result = compileRandomizeCall(component, fC, fC->Child(child),
                                        compileDesign, pexpr);
          break;
        }
        case VObjectType::paPattern: {
          NodeId Sibling = fC->Sibling(child);
          if (Sibling) {
            operation *op = s.MakeOperation();
            op->VpiOpType(vpiListOp);
            op->VpiParent(pexpr);
            fC->populateCoreMembers(parent, parent, op);
            UHDM::VectorOfany *operands = s.MakeAnyVec();
            op->Operands(operands);
            result = op;
            // Compile the element Pattern node itself (as the siblings
            // below are), so a `.name` element reaches the paDOT case with
            // its Pattern parent and becomes an any_pattern.
            if (expr *cExpr = (expr *)compileExpression(
                    component, fC,
                    fC->Type(fC->Child(child)) == VObjectType::paDOT
                        ? child
                        : fC->Child(child),
                    compileDesign, reduce, op, instance, muteErrors)) {
              operands->push_back(cExpr);
            }
            while (Sibling) {
              if (expr *sExpr = (expr *)compileExpression(
                      component, fC, Sibling, compileDesign, reduce, op,
                      instance, muteErrors)) {
                operands->push_back(sExpr);
              }
              Sibling = fC->Sibling(Sibling);
            }
          } else {
            result = (expr *)compileExpression(
                component, fC,
                fC->Type(fC->Child(child)) == VObjectType::paDOT
                    ? child
                    : fC->Child(child),
                compileDesign, reduce, pexpr, instance, muteErrors);
          }
          break;
        }
        case VObjectType::paTAGGED: {
          NodeId Identifier = fC->Sibling(child);
          NodeId Expression = fC->Sibling(Identifier);
          UHDM::tagged_pattern *pattern = s.MakeTagged_pattern();
          pattern->VpiName(fC->SymName(Identifier));
          pattern->VpiParent(pexpr);
          fC->populateCoreMembers(child, child, pattern);
          if (Expression) {
            pattern->Pattern(compileExpression(component, fC, Expression,
                                               compileDesign, reduce, pattern,
                                               instance, muteErrors));
          }
          result = pattern;
          break;
        }
        case VObjectType::paEvent_expression: {
          NodeId subExpr = child;
          UHDM::any *opL =
              compileExpression(component, fC, subExpr, compileDesign, reduce,
                                pexpr, instance, muteErrors);
          result = opL;
          NodeId op = fC->Sibling(subExpr);
          UHDM::operation *operation = nullptr;
          UHDM::VectorOfany *operands = nullptr;
          while (op) {
            if (operation == nullptr) {
              operation = s.MakeOperation();
              operation->VpiParent(pexpr);
              if (attributes != nullptr) {
                operation->Attributes(attributes);
                for (auto a : *attributes) a->VpiParent(operation);
              }
              operands = s.MakeAnyVec();
              operation->Operands(operands);
              operands->push_back(opL);
              opL->VpiParent(operation);
              result = operation;
            }
            if (fC->Type(op) == VObjectType::paOr_operator) {
              operation->VpiOpType(vpiEventOrOp);
              NodeId subRExpr = fC->Sibling(op);
              if (UHDM::any *opR = compileExpression(
                      component, fC, subRExpr, compileDesign, reduce, operation,
                      instance, muteErrors)) {
                operands->push_back(opR);
              }
              op = fC->Sibling(subRExpr);
            } else if (fC->Type(op) == VObjectType::paComma_operator) {
              operation->VpiOpType(vpiListOp);
              NodeId subRExpr = fC->Sibling(op);
              if (UHDM::any *opR = compileExpression(
                      component, fC, subRExpr, compileDesign, reduce, operation,
                      instance, muteErrors)) {
                operands->push_back(opR);
              }
              op = fC->Sibling(subRExpr);
            }
          }
          if ((operation != nullptr) && (operation->VpiLineNo() == 0)) {
            fC->populateCoreMembers(parent, parent, operation);
          }
          break;
        }
        case VObjectType::paExpression:
        case VObjectType::paConstant_expression: {
          UHDM::any *opL =
              compileExpression(component, fC, child, compileDesign, reduce,
                                pexpr, instance, muteErrors);
          NodeId op = fC->Sibling(child);
          if ((!op) || (fC->Type(op) == VObjectType::paConstant_expression)) {
            result = opL;
            break;
          }
          VObjectType opType = fC->Type(op);
          uint32_t vopType = UhdmWriter::getVpiOpType(opType);
          if (opType == VObjectType::paQMARK ||
              opType == VObjectType::paConditional_operator) {  // Ternary op
            if ((reduce == Reduce::Yes) && (opL->UhdmType() == uhdmconstant)) {
              UHDM::ExprEval eval;
              bool invalidValue = false;
              int64_t cond = eval.get_value(invalidValue, (expr *)opL);
              if (cond) {
                NodeId rval = fC->Sibling(op);
                result = compileExpression(component, fC, rval, compileDesign,
                                           reduce, pexpr, instance, muteErrors);
                break;
              } else {
                NodeId rval = fC->Sibling(op);
                rval = fC->Sibling(rval);
                result = compileExpression(component, fC, rval, compileDesign,
                                           reduce, pexpr, instance, muteErrors);
                break;
              }
            }
          }

          UHDM::operation *operation = s.MakeOperation();
          UHDM::VectorOfany *operands = s.MakeAnyVec();
          result = operation;
          operation->VpiParent(pexpr);
          if (attributes != nullptr) {
            operation->Attributes(attributes);
            for (auto a : *attributes) a->VpiParent(operation);
          }
          fC->populateCoreMembers(parent, parent, operation);
          if (opL) {
            opL->VpiParent(operation);
            operands->push_back(opL);
          }
          if (vopType == 0) {
            result = nullptr;
          }
          operation->VpiOpType(vopType);

          operation->Operands(operands);
          NodeId rval = fC->Sibling(op);

          if (fC->Type(rval) == VObjectType::paAttribute_instance) {
            if (UHDM::VectorOfattribute *attributes = compileAttributes(
                    component, fC, rval, compileDesign, operation)) {
              operation->Attributes(attributes);
              for (auto a : *attributes) a->VpiParent(operation);
            }
            while (fC->Type(rval) == VObjectType::paAttribute_instance)
              rval = fC->Sibling(rval);
          }
          if (opType == VObjectType::paINSIDE) {
            // When ANY `[lo:hi]` range member is present, the braces parse as
            // a true Open_range_list (each member wrapped in a Value_range
            // node) instead of the false-Concatenation shape below.  The old
            // navigation (Child(Child(rval))) then landed INSIDE the first
            // Value_range and compiled ONLY its low bound — `rm inside
            // {[3'b000:3'b010]}` lost the range entirely (CVA6 decoder FP
            // rounding-mode checks flagged legal instructions illegal).
            // compileExpression on a Value_range node builds the proper
            // vpiListOp(lo, hi).
            if (fC->Type(rval) == VObjectType::paOpen_range_list) {
              NodeId Member = fC->Child(rval);
              while (Member) {
                if (UHDM::any *exp = compileExpression(
                        component, fC, Member, compileDesign, reduce, operation,
                        instance, muteErrors)) {
                  operands->push_back(exp);
                }
                Member = fC->Sibling(Member);
              }
              // RHS is done, skip handling below
              break;
            }
            // Because open_range_list is stored in { }, it is being interpreted
            // as a concatenation operation. Code below constructs it manually.
            // Example tree:
            // n<> u<164> t<InsideOp> p<180> s<179> l<9>
            // n<> u<179> t<Expression> p<180> c<178> l<9>
            //    n<> u<178> t<Primary> p<179> c<177> l<9>
            //        n<> u<177> t<Concatenation> p<178> c<168> l<9>
            //            n<> u<168> t<Expression> p<177> c<167> s<172> l<9>
            //                n<> u<167> t<Primary> p<168> c<166> l<9>
            //                    n<> u<166> t<Primary_literal> p<167> c<165>
            //                    l<9>
            //                        n<OP_1> u<165> t<StringConst> p<166> l<9>
            //            n<> u<172> t<Expression> p<177> c<171> s<176> l<10>
            //                n<> u<171> t<Primary> p<172> c<170> l<10>
            //                    n<> u<170> t<Primary_literal> p<171> c<169>
            //                    l<10>
            //                        n<OP_2> u<169> t<StringConst> p<170> l<10>
            //            n<> u<176> t<Expression> p<177> c<175> l<11>
            //                n<> u<175> t<Primary> p<176> c<174> l<11>
            //                    n<> u<174> t<Primary_literal> p<175> c<173>
            //                    l<11>
            //                        n<OP_3> u<173> t<StringConst> p<174> l<11>
            NodeId false_concat = fC->Child(fC->Child(rval));
            NodeId Expression = fC->Child(false_concat);
            // Open range list members
            while (Expression) {
              if (UHDM::any *exp = compileExpression(
                      component, fC, Expression, compileDesign, reduce,
                      operation, instance, muteErrors)) {
                operands->push_back(exp);
              }
              Expression = fC->Sibling(Expression);
            }
            // RHS is done, skip handling below
            break;
          } else if (opType == VObjectType::paOpen_range_list) {
            NodeId Value_range = fC->Child(op);
            NodeId Expression = fC->Child(Value_range);
            while (Expression) {
              if (UHDM::any *exp = compileExpression(
                      component, fC, Expression, compileDesign, reduce,
                      operation, instance, muteErrors)) {
                operands->push_back(exp);
              }
              Expression = fC->Sibling(Expression);
            }
            // RHS is done, skip handling below
            break;
          }

          if (UHDM::any *opR =
                  compileExpression(component, fC, rval, compileDesign, reduce,
                                    operation, instance, muteErrors)) {
            opR->VpiParent(operation);
            operands->push_back(opR);
          }
          if (opType == VObjectType::paMatches ||
              opType == VObjectType::paCOND_PRED_OP) {
            // expression matches pattern { &&& expr } ? e1 : e2, or
            // expr &&& expr { &&& expr } ? e1 : e2 (LRM 11.4.11 / 12.6):
            // the cond_predicate (vpiCompAndOp over the terms when there
            // is more than one) is the condition of a vpiConditionOp.
            NodeId qmark = fC->Sibling(rval);
            UHDM::any *predicate = operation;
            if (opType == VObjectType::paCOND_PRED_OP) {
              // `operation` was built as op(opL, rval): retype it.
              operation->VpiOpType(vpiCompAndOp);
            }
            while (qmark && fC->Type(qmark) == VObjectType::paCOND_PRED_OP) {
              NodeId guard = fC->Sibling(qmark);
              if (!guard) break;
              UHDM::operation *andOp = nullptr;
              if (predicate->UhdmType() == uhdmoperation &&
                  ((UHDM::operation *)predicate)->VpiOpType() == vpiCompAndOp) {
                andOp = (UHDM::operation *)predicate;
              } else {
                andOp = s.MakeOperation();
                andOp->VpiOpType(vpiCompAndOp);
                andOp->VpiParent(pexpr);
                andOp->Operands(s.MakeAnyVec());
                predicate->VpiParent(andOp);
                andOp->Operands()->push_back(predicate);
                fC->populateCoreMembers(child, guard, andOp);
              }
              if (UHDM::any *g =
                      compileExpression(component, fC, guard, compileDesign,
                                        reduce, andOp, instance, muteErrors)) {
                g->VpiParent(andOp);
                andOp->Operands()->push_back(g);
              }
              predicate = andOp;
              qmark = fC->Sibling(guard);
            }
            if (qmark && fC->Type(qmark) == VObjectType::paQMARK) {
              NodeId tval = fC->Sibling(qmark);
              while (tval &&
                     fC->Type(tval) == VObjectType::paAttribute_instance)
                tval = fC->Sibling(tval);
              NodeId fval = tval ? fC->Sibling(tval) : NodeId();
              UHDM::operation *cond = s.MakeOperation();
              cond->VpiOpType(vpiConditionOp);
              cond->VpiParent(pexpr);
              UHDM::VectorOfany *cops = s.MakeAnyVec();
              cond->Operands(cops);
              predicate->VpiParent(cond);
              cops->push_back(predicate);
              for (NodeId v : {tval, fval}) {
                if (!v) continue;
                if (UHDM::any *e =
                        compileExpression(component, fC, v, compileDesign,
                                          reduce, cond, instance, muteErrors)) {
                  e->VpiParent(cond);
                  cops->push_back(e);
                }
              }
              fC->populateCoreMembers(child, fval ? fval : rval, cond);
              fC->populateCoreMembers(child, rval, operation);
              result = cond;
              break;
            }
          }
          if (opType == VObjectType::paQMARK ||
              opType == VObjectType::paConditional_operator) {  // Ternary op
            rval = fC->Sibling(rval);
            if (UHDM::any *opR = compileExpression(
                    component, fC, rval, compileDesign, reduce, operation,
                    instance, muteErrors)) {
              opR->VpiParent(operation);
              operands->push_back(opR);
            }
          }
          fC->populateCoreMembers(child, rval, operation);
          break;
        }
        case VObjectType::paSystem_task_names: {
          // Node example:
          // n<> u<23> t<System_task_names> p<29> c<22> s<28> l<2>
          //     n<$unsigned> u<22> t<StringConst> p<23> l<2>
          // n<> u<28> t<List_of_arguments> p<29> c<27> l<2>
          //     n<> u<27> t<Expression> p<28> c<26> l<2>
          //         n<> u<26> t<Primary> p<27> c<25> l<2>
          //             n<> u<25> t<Primary_literal> p<26> c<24> l<2>
          //                 n<a> u<24> t<StringConst> p<25> l<2>

          NodeId n = fC->Child(child);
          const std::string_view name = fC->SymName(n);
          if (name == "$bits") {
            NodeId List_of_arguments = fC->Sibling(child);
            result =
                compileBits(component, fC, List_of_arguments, compileDesign,
                            reduce, pexpr, instance, false, muteErrors);
          } else if (name == "$size") {
            NodeId List_of_arguments = fC->Sibling(child);
            result =
                compileBits(component, fC, List_of_arguments, compileDesign,
                            reduce, pexpr, instance, true, muteErrors);
          } else if (name == "$high" || name == "$low" || name == "$left" ||
                     name == "$right") {
            NodeId List_of_arguments = fC->Sibling(child);
            result =
                compileBound(component, fC, List_of_arguments, compileDesign,
                             reduce, pexpr, instance, muteErrors, name);
          } else if (name == "$clog2") {
            NodeId List_of_arguments = fC->Sibling(child);
            result =
                compileClog2(component, fC, List_of_arguments, compileDesign,
                             reduce, pexpr, instance, muteErrors);
          } else if (name == "$typename") {
            NodeId List_of_arguments = fC->Sibling(child);
            result = compileTypename(component, fC, List_of_arguments,
                                     compileDesign, reduce, pexpr, instance);
          } else {
            UHDM::sys_func_call *sys = s.MakeSys_func_call();
            sys->VpiName(name);
            sys->VpiParent(pexpr);
            NodeId argListNode = fC->Sibling(child);
            VectorOfany *arguments = compileTfCallArguments(
                component, fC, argListNode, compileDesign, reduce, sys,
                instance, muteErrors);
            sys->Tf_call_args(arguments);
            result = sys;
          }
          break;
        }
        case VObjectType::paVariable_lvalue: {
          UHDM::any *variable =
              compileExpression(component, fC, fC->Child(child), compileDesign,
                                reduce, pexpr, instance, muteErrors);
          NodeId op = fC->Sibling(child);
          if (op) {
            fC->populateCoreMembers(child, child, variable);

            VObjectType opType = fC->Type(op);
            uint32_t vopType = UhdmWriter::getVpiOpType(opType);
            const bool is_assign_op =
                (opType == VObjectType::paAssignOp_Assign ||
                 opType == VObjectType::paAssignOp_Add ||
                 opType == VObjectType::paAssignOp_Sub ||
                 opType == VObjectType::paAssignOp_Mult ||
                 opType == VObjectType::paAssignOp_Div ||
                 opType == VObjectType::paAssignOp_Modulo ||
                 opType == VObjectType::paAssignOp_BitwAnd ||
                 opType == VObjectType::paAssignOp_BitwOr ||
                 opType == VObjectType::paAssignOp_BitwXor ||
                 opType == VObjectType::paAssignOp_BitwLeftShift ||
                 opType == VObjectType::paAssignOp_BitwRightShift ||
                 opType == VObjectType::paAssignOp_ArithShiftLeft ||
                 opType == VObjectType::paAssignOp_ArithShiftRight);
            if (is_assign_op) {
              // An assignment used as an EXPRESSION, `( lvalue <op>= expr )`.
              // A COMPOUND form is desugared to the plain one with the
              // operation on the right -- `(a -= 1)` is
              // `operation(vpiAssignmentOp, [a, operation(vpiSubOp, [a, 1])])`
              // -- so a consumer sees exactly what the statement form means
              // (the statement form keeps the operator on the assignment
              // node; an operation node has no second slot for it).  The
              // operator used to be dropped at parse time and this became
              // `(a = 1)`.
              UHDM::operation *operation = s.MakeOperation();
              UHDM::VectorOfany *operands = s.MakeAnyVec();
              if (attributes != nullptr) {
                operation->Attributes(attributes);
                for (auto a : *attributes) a->VpiParent(operation);
              }
              fC->populateCoreMembers(parent, parent, operation);
              operation->VpiParent(pexpr);
              operation->VpiOpType(vpiAssignmentOp);
              operation->Operands(operands);
              operands->push_back(variable);
              variable->VpiParent(operation);
              result = operation;
              NodeId rval = fC->Sibling(op);
              while (fC->Type(rval) == VObjectType::paAttribute_instance)
                rval = fC->Sibling(rval);
              UHDM::any *rexp =
                  compileExpression(component, fC, rval, compileDesign, reduce,
                                    operation, instance, muteErrors);
              if (rexp == nullptr) {
                // fall through to the plain shape with no RHS
              } else if (opType == VObjectType::paAssignOp_Assign) {
                operands->push_back(rexp);
                rexp->VpiParent(operation);
              } else {
                UHDM::operation *binop = s.MakeOperation();
                UHDM::VectorOfany *bops = s.MakeAnyVec();
                fC->populateCoreMembers(parent, parent, binop);
                binop->VpiParent(operation);
                binop->VpiOpType(vopType);
                binop->Operands(bops);
                // a second, independent read of the lvalue for the operand
                UHDM::any *lhs_read = compileExpression(
                    component, fC, fC->Child(child), compileDesign, reduce,
                    binop, instance, muteErrors);
                if (lhs_read) {
                  bops->push_back(lhs_read);
                  lhs_read->VpiParent(binop);
                }
                bops->push_back(rexp);
                rexp->VpiParent(binop);
                operands->push_back(binop);
              }
            } else if (vopType) {
              // Post increment/decrement
              UHDM::operation *operation = s.MakeOperation();
              UHDM::VectorOfany *operands = s.MakeAnyVec();
              if (attributes != nullptr) {
                operation->Attributes(attributes);
                for (auto a : *attributes) a->VpiParent(operation);
              }
              fC->populateCoreMembers(parent, parent, operation);
              operation->VpiParent(pexpr);
              operation->VpiOpType(vopType);
              operation->Operands(operands);
              operands->push_back(variable);
              variable->VpiParent(operation);
              result = operation;
              NodeId rval = fC->Sibling(op);
              if (fC->Type(rval) == VObjectType::paAttribute_instance) {
                if (UHDM::VectorOfattribute *attributes = compileAttributes(
                        component, fC, rval, compileDesign, operation)) {
                  operation->Attributes(attributes);
                  for (auto a : *attributes) a->VpiParent(operation);
                }
                while (fC->Type(rval) == VObjectType::paAttribute_instance)
                  rval = fC->Sibling(rval);
              }
            } else if (opType == VObjectType::paExpression) {
              // Assignment
              UHDM::operation *operation = s.MakeOperation();
              UHDM::VectorOfany *operands = s.MakeAnyVec();
              if (attributes != nullptr) {
                operation->Attributes(attributes);
                for (auto a : *attributes) a->VpiParent(operation);
              }
              fC->populateCoreMembers(parent, parent, operation);
              operation->VpiParent(pexpr);
              operation->VpiOpType(vpiAssignmentOp);
              operation->Operands(operands);
              operands->push_back(variable);
              result = operation;

              NodeId rval = op;
              if (fC->Type(rval) == VObjectType::paAttribute_instance) {
                if (UHDM::VectorOfattribute *attributes = compileAttributes(
                        component, fC, rval, compileDesign, operation)) {
                  operation->Attributes(attributes);
                  for (auto a : *attributes) a->VpiParent(operation);
                }
                while (fC->Type(rval) == VObjectType::paAttribute_instance)
                  rval = fC->Sibling(rval);
              }

              if (UHDM::any *rexp = compileExpression(
                      component, fC, rval, compileDesign, reduce, operation,
                      instance, muteErrors)) {
                operands->push_back(rexp);
              }
            }
          } else {
            result = variable;
          }
          break;
        }
        case VObjectType::paAssignment_pattern: {
          result = compileAssignmentPattern(component, fC, child, compileDesign,
                                            reduce, pexpr, instance);
          break;
        }
        case VObjectType::paAssignment_pattern_variable_lvalue:
        case VObjectType::paAssignment_pattern_net_lvalue: {
          // An assignment pattern as a TARGET (IEEE 1800-2023 10.8),
          // `'{x, y, z} = s;`: each element is itself an lvalue that receives
          // the corresponding member (or element) of the right-hand side.
          // Emit the same vpiAssignmentPatternOp a pattern on the right gets,
          // with the lvalues as its operands.
          UHDM::operation *operation = s.MakeOperation();
          UHDM::VectorOfany *operands = s.MakeAnyVec();
          if (attributes != nullptr) {
            operation->Attributes(attributes);
            for (auto a : *attributes) a->VpiParent(operation);
          }
          fC->populateCoreMembers(child, child, operation);
          operation->VpiParent(pexpr);
          operation->VpiOpType(vpiAssignmentPatternOp);
          operation->Operands(operands);
          for (NodeId elem = fC->Child(child); elem; elem = fC->Sibling(elem)) {
            // Each element is a Variable_lvalue / Net_lvalue.  A plain
            // (possibly selected) name compiles from its
            // Ps_or_hierarchical_identifier, the way a statement's own lvalue
            // does (compileBlockingAssignment); a nested pattern or
            // concatenation compiles from the lvalue node itself.
            NodeId target = elem;
            NodeId first = fC->Child(elem);
            if (first &&
                fC->Type(first) == VObjectType::paPs_or_hierarchical_identifier)
              target = first;
            if (any *lv = compileExpression(component, fC, target,
                                            compileDesign, reduce, operation,
                                            instance, muteErrors)) {
              lv->VpiParent(operation);
              operands->push_back(lv);
            }
          }
          result = operation;
          break;
        }
        case VObjectType::paSequence_instance: {
          NodeId Ps_or_hierarchical_sequence_identifier = fC->Child(child);
          NodeId Ps_or_hierarchical_array_identifier =
              fC->Child(Ps_or_hierarchical_sequence_identifier);
          NodeId NameId = fC->Child(Ps_or_hierarchical_array_identifier);
          const std::string_view name = fC->SymName(NameId);
          sequence_inst *seqinst = s.MakeSequence_inst();
          fC->populateCoreMembers(child, child, seqinst);
          seqinst->VpiName(name);
          seqinst->VpiParent(pexpr);
          NodeId Sequence_list_of_arguments =
              fC->Sibling(Ps_or_hierarchical_sequence_identifier);
          NodeId Sequence_actual_arg = fC->Child(Sequence_list_of_arguments);
          VectorOfany *args = s.MakeAnyVec();
          seqinst->Named_event_sequence_expr_groups(args);
          while (Sequence_actual_arg) {
            NodeId arg = Sequence_actual_arg;
            if (fC->Type(Sequence_actual_arg) == VObjectType::paSequence_arg) {
              arg = fC->Child(Sequence_actual_arg);
            }
            if (arg) {
              NodeId Event_expression = fC->Child(arg);
              if (any *exp = compileExpression(component, fC, Event_expression,
                                               compileDesign, reduce, seqinst,
                                               instance, muteErrors)) {
                args->push_back(exp);
              }
            } else {
              constant *c = s.MakeConstant();
              c->VpiValue("INT:0");
              c->VpiDecompile("0");
              c->VpiSize(64);
              c->VpiConstType(vpiIntConst);
              fC->populateCoreMembers(Sequence_actual_arg, Sequence_actual_arg,
                                      c);
              args->push_back(c);
            }
            Sequence_actual_arg = fC->Sibling(Sequence_actual_arg);
          }
          result = seqinst;
          break;
        }
        case VObjectType::paSequence_expr: {
          result = compileExpression(component, fC, child, compileDesign,
                                     reduce, pexpr, instance, muteErrors);
          if (NodeId oper = fC->Sibling(child)) {
            VObjectType type = fC->Type(oper);
            operation *operation = s.MakeOperation();
            operation->VpiParent(pexpr);
            UHDM::VectorOfany *operands = s.MakeAnyVec();
            operation->Operands(operands);
            result->VpiParent(operation);
            operands->push_back(result);
            fC->populateCoreMembers(parent, parent, operation);
            int32_t operationType = UhdmWriter::getVpiOpType(type);
            if (NodeId subOp1 = fC->Child(oper)) {
              VObjectType subOp1type = fC->Type(subOp1);
              if (subOp1type == VObjectType::paPound_Pound_delay) {
                if (NodeId subOp2 = fC->Sibling(subOp1)) {
                  VObjectType subOp2type = fC->Type(subOp2);
                  if (subOp2type == VObjectType::paAssociative_dimension) {
                    operationType = vpiConsecutiveRepeatOp;
                  } else if (subOp2type ==
                             VObjectType::
                                 paCycle_delay_const_range_expression) {
                    UHDM::range *r = s.MakeRange();
                    NodeId lhs = fC->Child(subOp2);
                    NodeId rhs = fC->Sibling(lhs);
                    r->Left_expr((expr *)compileExpression(
                        component, fC, lhs, compileDesign, reduce, r, instance,
                        muteErrors));
                    r->Right_expr((expr *)compileExpression(
                        component, fC, rhs, compileDesign, reduce, r, instance,
                        muteErrors));
                    fC->populateCoreMembers(subOp2, subOp2, r);
                    operands->push_back(r);
                  }
                } else {
                  std::string_view val = fC->SymName(subOp1);
                  val.remove_prefix(2);
                  UHDM::constant *c = s.MakeConstant();
                  c->VpiValue(StrCat("UINT:", val));
                  c->VpiDecompile(val);
                  c->VpiSize(64);
                  c->VpiConstType(vpiUIntConst);
                  fC->populateCoreMembers(subOp1, subOp1, c);
                  operands->push_back(c);
                }
              }
            }
            operation->VpiOpType(operationType);
            if (any *rhs = compileExpression(component, fC, fC->Sibling(oper),
                                             compileDesign, reduce, operation,
                                             instance, muteErrors)) {
              operands->push_back(rhs);
            }
            result = operation;
          }
          break;
        }
        case VObjectType::paConstant_cast:
        case VObjectType::paCast: {
          NodeId Casting_type = fC->Child(child);
          NodeId Simple_type = fC->Child(Casting_type);
          UHDM::any *operand = nullptr;
          bool patternUnderCast = false;
          if (Casting_type) {
            NodeId Expression = fC->Sibling(Casting_type);
            // `type'{...}` -- an assignment pattern under a CAST -- parses as a
            // Concatenation, not an Assignment_pattern: the parser only builds
            // the latter for a BARE `'{...}`.  Compiled as an ordinary
            // expression the named field labels become operands in their own
            // right, so `linked_data_t'{free: 1'b1, default: '0}` came out as a
            // concat whose operands were ref_objs named `free` and `default`
            // -- signals that do not exist, left undriven, and a value of the
            // wrong width (2 bits instead of the struct's 6 in the reduced
            // case; common_cells cc_id_queue's FFARNC reset).
            //
            // The parse tree does carry the structure -- Array_member_label /
            // Expression pairs, exactly the child shape
            // compileAssignmentPattern walks (its `with_key` stays true when
            // the first child is not an Expression) -- so route it there.
            patternUnderCast =
                (fC->Type(Expression) == VObjectType::paConcatenation) &&
                (fC->Type(fC->Child(Expression)) ==
                 VObjectType::paArray_member_label);
            if (patternUnderCast) {
              operand = compileAssignmentPattern(component, fC, Expression,
                                                 compileDesign, reduce, nullptr,
                                                 instance);
            } else {
              operand =
                  compileExpression(component, fC, Expression, compileDesign,
                                    reduce, nullptr, instance, muteErrors);
            }
          }
          if ((fC->Type(Simple_type) == VObjectType::paSigning_Unsigned) ||
              (fC->Type(Simple_type) == VObjectType::paSigning_Signed)) {
            UHDM::sys_func_call *sys = s.MakeSys_func_call();
            if (fC->Type(Simple_type) == VObjectType::paSigning_Unsigned)
              sys->VpiName("$unsigned");
            else
              sys->VpiName("$signed");
            sys->VpiParent(pexpr);
            VectorOfany *arguments = s.MakeAnyVec();
            sys->Tf_call_args(arguments);
            if (operand) {
              arguments->push_back(operand);
              operand->VpiParent(sys);
            }
            result = sys;
          } else {
            UHDM::operation *operation = s.MakeOperation();
            UHDM::VectorOfany *operands = s.MakeAnyVec();
            if (attributes != nullptr) {
              operation->Attributes(attributes);
              for (auto a : *attributes) a->VpiParent(operation);
            }
            operation->Operands(operands);
            operation->VpiOpType(vpiCastOp);
            operation->VpiParent(pexpr);
            fC->populateCoreMembers(parent, parent, operation);
            if (operand) {
              operands->push_back(operand);
              operand->VpiParent(operation);
            }
            // SIZE cast `PARAM'(expr)` vs TYPE cast `typename'(expr)`.  When
            // the casting type is a bare identifier that resolves to a VALUE
            // parameter/localparam (e.g. `localparam int ConcatW = W+InW;
            // ConcatW'(x)`), this is a size cast whose width is the parameter's
            // VALUE, NOT a type cast to the parameter's data type.  Surelog
            // would otherwise compileTypespec() the identifier to the
            // localparam's declared type (`int` -> 32 bits), silently
            // truncating the operand (prim_packer `ConcatW'(shiftr_data) <<
            // pos_q` dropped the high bits).  Emit a logic_typespec with an
            // unreduced `[PARAM-1:0]` packed range so the width stays
            // parameter-dependent and resolves per-instance during elaboration
            // (a folded value here would use the definition's DEFAULT params,
            // wrong for overridden instances).  A typedef / TYPE parameter
            // keeps the existing type-cast path.
            UHDM::typespec *sizeCastTps = nullptr;
            if (NodeId Ident = fC->Child(Simple_type)) {
              if (fC->Type(Ident) == VObjectType::paPs_type_identifier) {
                if (NodeId nameId = fC->Child(Ident)) {
                  if (fC->Type(nameId) == VObjectType::slStringConst) {
                    const std::string_view pname = fC->SymName(nameId);
                    bool isValueParam = false;
                    if (component) {
                      const auto &pmap = component->getParameterMap();
                      auto it = pmap.find(pname);
                      if (it != pmap.end() && it->second &&
                          !it->second->isTypeParam())
                        isValueParam = true;
                    }
                    UHDM::any *widthRef =
                        isValueParam ? compileExpression(
                                           component, fC, nameId, compileDesign,
                                           Reduce::No, nullptr, instance, true)
                                     : nullptr;
                    if (isValueParam && widthRef &&
                        widthRef->UhdmType() != uhdmunsupported_typespec) {
                      UHDM::constant *one = s.MakeConstant();
                      one->VpiValue("UINT:1");
                      one->VpiConstType(vpiUIntConst);
                      one->VpiSize(64);
                      UHDM::operation *sub = s.MakeOperation();
                      sub->VpiOpType(vpiSubOp);
                      UHDM::VectorOfany *subOps = s.MakeAnyVec();
                      subOps->push_back(widthRef);
                      subOps->push_back(one);
                      sub->Operands(subOps);
                      widthRef->VpiParent(sub);
                      one->VpiParent(sub);
                      UHDM::constant *zero = s.MakeConstant();
                      zero->VpiValue("UINT:0");
                      zero->VpiConstType(vpiUIntConst);
                      zero->VpiSize(64);
                      UHDM::range *rng = s.MakeRange();
                      rng->Left_expr(sub);
                      rng->Right_expr(zero);
                      sub->VpiParent(rng);
                      zero->VpiParent(rng);
                      UHDM::VectorOfrange *ranges = s.MakeRangeVec();
                      ranges->push_back(rng);
                      UHDM::logic_typespec *lts = s.MakeLogic_typespec();
                      lts->Ranges(ranges);
                      rng->VpiParent(lts);
                      fC->populateCoreMembers(Simple_type, Simple_type, lts);
                      sizeCastTps = lts;
                    }
                  }
                }
              }
            }
            UHDM::typespec *tps =
                sizeCastTps
                    ? sizeCastTps
                    : compileTypespec(component, fC, Simple_type, compileDesign,
                                      reduce, operation, instance, false);
            // `pt.MEMBER'(x)` — the casting type is a hierarchical VALUE
            // (a member of a struct-valued parameter: VeeR's
            // `pt.ICCM_BANK_BITS'(bank)`).  The parse tree is a StringConst
            // followed by a Constant_select; compileTypespec() of the bare
            // name resolved `pt` to the struct TYPE, so the cast took the
            // whole struct's width (128) and the surrounding concatenation
            // lost its other operands.  Compile the whole hierarchical name
            // as an expression and make it a size cast, as for a bare value
            // parameter above.
            //
            // The same shape inside a GENERATE BLOCK (VeeR's
            // `pt.BHT_ARRAY_DEPTH'(bht_wr_en0[i] << bht_wr_addr0)` under
            // `for (genvar i...) begin : BANKS`) does not even get that far:
            // the generate scope does not see the module's parameters, so
            // compileTypespec() returns an unsupported_typespec named `pt`,
            // and on the elaborated instance the member's OWN type (a 15-bit
            // logic) came back instead of its value -- the 256-entry BHT
            // write enable was cast to 15 bits.  A dotted casting type is a
            // VALUE whenever its base is a value parameter of the component,
            // or nothing usable came back as a type.
            bool dottedCast = false;
            if (!sizeCastTps &&
                fC->Type(Simple_type) == VObjectType::slStringConst) {
              NodeId sel = fC->Sibling(Simple_type);
              if (sel && fC->Type(sel) == VObjectType::paConstant_select &&
                  fC->Child(sel) &&
                  fC->Type(fC->Child(sel)) == VObjectType::slStringConst) {
                const std::string_view baseName = fC->SymName(Simple_type);
                bool baseIsValueParam = false;
                if (component) {
                  const auto &pmap = component->getParameterMap();
                  auto it = pmap.find(baseName);
                  if (it != pmap.end() && it->second &&
                      !it->second->isTypeParam())
                    baseIsValueParam = true;
                }
                // During elaboration `component` is the generate block's own
                // scope, which has no parameters of its own; the enclosing
                // instance holds the bound value (a struct parameter is a
                // complex value).
                if (!baseIsValueParam && instance) {
                  ModuleInstance *mi =
                      valuedcomponenti_cast<ModuleInstance *>(instance);
                  for (int depth = 0; mi && depth < 8;
                       depth++, mi = mi->getParent()) {
                    if (mi->getValue(baseName, m_exprBuilder) ||
                        mi->getComplexValue(baseName)) {
                      baseIsValueParam = true;
                      break;
                    }
                  }
                }
                dottedCast = baseIsValueParam || tps == nullptr ||
                             tps->UhdmType() == uhdmstruct_typespec ||
                             tps->UhdmType() == uhdmunion_typespec ||
                             tps->UhdmType() == uhdmunsupported_typespec;
              }
            }
            if (dottedCast) {
              NodeId sel = fC->Sibling(Simple_type);
              {
                UHDM::any *widthRef =
                    compileExpression(component, fC, Simple_type, compileDesign,
                                      Reduce::No, nullptr, instance, true);
                if (widthRef &&
                    widthRef->UhdmType() != uhdmunsupported_typespec) {
                  UHDM::constant *one = s.MakeConstant();
                  one->VpiValue("UINT:1");
                  one->VpiConstType(vpiUIntConst);
                  one->VpiSize(64);
                  UHDM::operation *sub = s.MakeOperation();
                  sub->VpiOpType(vpiSubOp);
                  UHDM::VectorOfany *subOps = s.MakeAnyVec();
                  subOps->push_back(widthRef);
                  subOps->push_back(one);
                  sub->Operands(subOps);
                  widthRef->VpiParent(sub);
                  one->VpiParent(sub);
                  UHDM::constant *zero = s.MakeConstant();
                  zero->VpiValue("UINT:0");
                  zero->VpiConstType(vpiUIntConst);
                  zero->VpiSize(64);
                  UHDM::range *rng = s.MakeRange();
                  rng->Left_expr(sub);
                  rng->Right_expr(zero);
                  sub->VpiParent(rng);
                  zero->VpiParent(rng);
                  UHDM::VectorOfrange *ranges = s.MakeRangeVec();
                  ranges->push_back(rng);
                  UHDM::logic_typespec *lts = s.MakeLogic_typespec();
                  lts->Ranges(ranges);
                  rng->VpiParent(lts);
                  fC->populateCoreMembers(Simple_type, sel, lts);
                  sizeCastTps = lts;
                  tps = lts;
                }
              }
            }
            if (tps) {
              if (operation->Typespec() == nullptr) {
                ref_typespec *rttps = s.MakeRef_typespec();
                rttps->VpiParent(operation);
                operation->Typespec(rttps);
              }
              operation->Typespec()->Actual_typespec(tps);
              if (tps->UhdmType() == uhdmunsupported_typespec) {
                component->needLateTypedefBinding(operation);
              }
              // A cast to a TYPE PARAMETER compiled on the definition (no
              // instance) can only carry the parameter's DEFAULT type; the
              // elaborated instances reduce this same operation later, and
              // ExprEval needs the parameter's NAME to pick up the type bound
              // on the instance (see the vpiCastOp case there).
              if (!sizeCastTps) {
                if (NodeId Ident = fC->Child(Simple_type)) {
                  if (fC->Type(Ident) == VObjectType::paPs_type_identifier) {
                    if (NodeId nameId = fC->Child(Ident)) {
                      if (fC->Type(nameId) == VObjectType::slStringConst) {
                        const std::string_view tpname = fC->SymName(nameId);
                        if (isTypeParameterName(tpname, component, instance))
                          operation->Typespec()->VpiName(tpname);
                      }
                    }
                  }
                }
              }
              // Give the assignment pattern the SAME typespec as the cast.
              // `t'{field: v, default: v}` is a pattern whose type IS the cast
              // type, and a consumer needs it to know which member each tag
              // names: without it `'{free: 1'b1, default: '0}` cannot tell that
              // `free` is a member, falls back to filling everything with the
              // default, and the reset value comes out all-zeros instead of
              // free=1.  Only for the pattern-under-cast case; an ordinary cast
              // operand keeps its own type.
              if (patternUnderCast && operand &&
                  operand->UhdmType() == uhdmoperation) {
                UHDM::operation *pat = (UHDM::operation *)operand;
                if (pat->VpiOpType() == vpiAssignmentPatternOp &&
                    pat->Typespec() == nullptr) {
                  ref_typespec *prt = s.MakeRef_typespec();
                  prt->VpiParent(pat);
                  pat->Typespec(prt);
                  pat->Typespec()->Actual_typespec(tps);
                }
              }
            }
            result = operation;
          }
          break;
        }
        case VObjectType::paPackage_scope:
        case VObjectType::paClass_type:
        case VObjectType::paHierarchical_identifier:
        case VObjectType::slStringConst: {
          std::string name;
          Value *sval = nullptr;
          if (childType == VObjectType::paPackage_scope) {
            const std::string_view packageName = fC->SymName(fC->Child(child));
            NodeId paramId = fC->Sibling(child);
            NodeId selectId = fC->Sibling(paramId);
            const std::string_view n = fC->SymName(paramId);
            name.assign(packageName).append("::").append(n);
            if (m_elabMode) {
              Package *pack =
                  compileDesign->getCompiler()->getDesign()->getPackage(
                      packageName);
              if (pack) {
                UHDM::VectorOfparam_assign *param_assigns =
                    pack->getParam_assigns();
                if (param_assigns) {
                  for (param_assign *param : *param_assigns) {
                    if (param && param->Lhs()) {
                      const std::string_view param_name =
                          param->Lhs()->VpiName();
                      if (param_name == n) {
                        if (substituteAssignedValue(param->Rhs(),
                                                    compileDesign)) {
                          ElaboratorContext elaboratorContext(&s, false, true);
                          result = UHDM::clone_tree(param->Rhs(),
                                                    &elaboratorContext);
                          result->VpiParent(pexpr);
                          fC->populateCoreMembers(child, child, result);
                        }
                        break;
                      }
                    }
                  }
                }
                if (result && selectId) {
                  if (fC->Type(selectId) == VObjectType::paConstant_select) {
                    selectId = fC->Child(selectId);
                  }
                  if (fC->Child(selectId) || fC->Sibling(selectId))
                    result = compileSelectExpression(
                        component, fC, selectId, name, compileDesign, reduce,
                        pexpr, instance, muteErrors);
                }
                if (result == nullptr) sval = pack->getValue(n);
              }
            } else {
              // create ref_obj down below
            }
          } else if (childType == VObjectType::paClass_type) {
            const std::string_view packageName = fC->SymName(fC->Child(child));
            name = packageName;
            std::string n;
            if (fC->Sibling(parent)) {
              n = fC->SymName(fC->Sibling(parent));
              name += "::" + n;
            }
            Package *pack =
                compileDesign->getCompiler()->getDesign()->getPackage(
                    packageName);
            if (m_elabMode) {
              if (pack) {
                UHDM::VectorOfparam_assign *param_assigns =
                    pack->getParam_assigns();
                if (param_assigns) {
                  for (param_assign *param : *param_assigns) {
                    if (param && param->Lhs()) {
                      const std::string_view param_name =
                          param->Lhs()->VpiName();
                      if (param_name == n) {
                        if (substituteAssignedValue(param->Rhs(),
                                                    compileDesign)) {
                          ElaboratorContext elaboratorContext(&s, false, true);
                          result = UHDM::clone_tree(param->Rhs(),
                                                    &elaboratorContext);
                          fC->populateCoreMembers(child, child, result);
                        }
                        break;
                      }
                    }
                  }
                }
                if (result == nullptr) sval = pack->getValue(n);
              }
            } else {
              // create ref_obj down below
            }
          } else {
            NodeId rhs;
            if (parentType == VObjectType::paHierarchical_identifier ||
                parentType == VObjectType::paPs_or_hierarchical_identifier) {
              rhs = parent;
            } else {
              rhs = child;
            }
            if (fC->Name(child))
              name = fC->SymName(child);
            else {
              NodeId tmp = fC->Child(child);
              if (fC->Type(tmp) == VObjectType::paDollar_root_keyword) {
                tmp = fC->Sibling(tmp);
              }
              name = fC->SymName(tmp);
            }
            NodeId rhsbackup = rhs;
            while ((rhs = fC->Sibling(rhs))) {
              VObjectType type = fC->Type(rhs);
              if (type == VObjectType::slStringConst) {
                if (fC->Type(rhsbackup) == VObjectType::paPackage_scope) {
                  name.append("::").append(fC->SymName(rhs));
                } else {
                  name.append(".").append(fC->SymName(rhs));
                }
              } else if (type == VObjectType::paSelect ||
                         type == VObjectType::paConstant_select) {
                NodeId Bit_select = fC->Child(rhs);
                result = compileSelectExpression(component, fC, Bit_select,
                                                 name, compileDesign, reduce,
                                                 pexpr, instance, muteErrors);
                if (result != nullptr) {
                  fC->populateCoreMembers(rhsbackup, rhs, result);
                }
              } else if (type == VObjectType::paIncDec_PlusPlus ||
                         type == VObjectType::paIncDec_MinusMinus) {
                uint32_t vopType = UhdmWriter::getVpiOpType(type);
                if (vopType) {
                  UHDM::operation *op = s.MakeOperation();
                  op->Attributes(attributes);
                  op->VpiOpType(vopType);
                  op->VpiParent(pexpr);
                  UHDM::VectorOfany *operands = s.MakeAnyVec();
                  UHDM::ref_obj *ref = s.MakeRef_obj();
                  ref->VpiName(name);
                  ref->VpiParent(pexpr);
                  if (pexpr) {
                    if (UHDM::any *var =
                            bindVariable(component, pexpr, name, compileDesign))
                      ref->Actual_group(var);
                    else if (component)
                      component->needLateBinding(ref);
                  } else if (instance) {
                    if (UHDM::any *var = bindVariable(component, instance, name,
                                                      compileDesign))
                      ref->Actual_group(var);
                    else if (component)
                      component->needLateBinding(ref);
                  } else if (component) {
                    component->needLateBinding(ref);
                  }
                  operands->push_back(ref);
                  op->Operands(operands);
                  result = op;
                }
              }
              if (result) break;
            }
            if (result) break;
            if ((reduce == Reduce::Yes) && instance)
              sval = instance->getValue(name);
          }
          if (result) break;

          if (sval == nullptr || (sval && !sval->isValid())) {
            expr *complexValue = nullptr;
            if (instance) {
              if (ModuleInstance *inst =
                      valuedcomponenti_cast<ModuleInstance *>(instance)) {
                if (Netlist *netlist = inst->getNetlist()) {
                  if (UHDM::VectorOfparam_assign *param_assigns =
                          netlist->param_assigns()) {
                    for (param_assign *param_ass : *param_assigns) {
                      if (param_ass && param_ass->Lhs()) {
                        const std::string_view param_name =
                            param_ass->Lhs()->VpiName();
                        if (param_name == name) {
                          if ((reduce == Reduce::Yes) ||
                              (param_ass->Rhs() &&
                               (param_ass->Rhs()->UhdmType() ==
                                uhdmconstant))) {
                            if (substituteAssignedValue(param_ass->Rhs(),
                                                        compileDesign)) {
                              ElaboratorContext elaboratorContext(&s, false,
                                                                  true);
                              result = UHDM::clone_tree(param_ass->Rhs(),
                                                        &elaboratorContext);
                              result->VpiParent(param_ass);
                              fC->populateCoreMembers(child, child, result);
                              typespec *tps = nullptr;
                              const any *lhs = param_ass->Lhs();
                              if (lhs->UhdmType() == UHDM::uhdmtype_parameter) {
                                if (ref_typespec *lhs_rt =
                                        ((UHDM::type_parameter *)lhs)
                                            ->Typespec()) {
                                  tps = lhs_rt->Actual_typespec();
                                }
                              } else if (lhs->UhdmType() ==
                                         UHDM::uhdmparameter) {
                                if (ref_typespec *lhs_rt =
                                        ((UHDM::parameter *)lhs)->Typespec()) {
                                  tps = lhs_rt->Actual_typespec();
                                }
                              }
                              expr *res = (expr *)result;
                              if (tps && (res->Typespec() == nullptr)) {
                                ref_typespec *tps_rt = s.MakeRef_typespec();
                                tps_rt->VpiParent(res);
                                tps_rt->Actual_typespec(tps);
                                res->Typespec(tps_rt);
                              }
                              break;
                            }
                          }
                        }
                      }
                    }
                  }
                }
                if (expr *complex = inst->getComplexValue(name)) {
                  complexValue = complex;
                }
              }
            }
            if (component && (result == nullptr)) {
              if (UHDM::VectorOfparam_assign *param_assigns =
                      component->getParam_assigns()) {
                for (param_assign *param_ass : *param_assigns) {
                  if (param_ass && param_ass->Lhs()) {
                    const std::string_view param_name =
                        param_ass->Lhs()->VpiName();
                    bool paramFromPackage = false;
                    if ((valuedcomponenti_cast<Package *>(component)) &&
                        (reduce == Reduce::Yes)) {
                      paramFromPackage = true;
                    }
                    if (param_ass->Lhs()->UhdmType() == uhdmparameter) {
                      const parameter *tp = (parameter *)param_ass->Lhs();
                      if (!tp->VpiImported().empty()) {
                        paramFromPackage = true;
                      }
                    }
                    if (param_name == name) {
                      if ((reduce == Reduce::Yes) ||
                          (paramFromPackage &&
                           (param_ass->Rhs()->UhdmType() == uhdmconstant))) {
                        if (substituteAssignedValue(param_ass->Rhs(),
                                                    compileDesign)) {
                          if (complexValue) {
                            result = complexValue;
                          } else {
                            ElaboratorContext elaboratorContext(&s, false,
                                                                true);
                            result = UHDM::clone_tree(param_ass->Rhs(),
                                                      &elaboratorContext);
                            result->VpiParent(param_ass);
                            fC->populateCoreMembers(child, child, result);
                          }
                          typespec *tps = nullptr;
                          const any *lhs = param_ass->Lhs();
                          if (lhs->UhdmType() == UHDM::uhdmtype_parameter) {
                            if (ref_typespec *lhs_rt =
                                    ((UHDM::type_parameter *)lhs)->Typespec()) {
                              tps = lhs_rt->Actual_typespec();
                            }
                          } else if (lhs->UhdmType() == UHDM::uhdmparameter) {
                            if (ref_typespec *lhs_rt =
                                    ((UHDM::parameter *)lhs)->Typespec()) {
                              tps = lhs_rt->Actual_typespec();
                            }
                          }

                          expr *res = (expr *)result;
                          if (tps && (res->Typespec() == nullptr)) {
                            ref_typespec *tps_rt = s.MakeRef_typespec();
                            tps_rt->VpiParent(res);
                            tps_rt->Actual_typespec(tps);
                            res->Typespec(tps_rt);
                          }
                          break;
                        }
                      }
                    }
                  }
                }
              }
            }
            // A $unit localparam declared in ANOTHER file: the compilation
            // unit is shared, so the name is visible everywhere, but neither
            // the instance, the component nor a package owns it.  When the
            // caller needs a VALUE (a generate-for bound, `for (genvar gi =
            // 0; gi < FETCH_WIDTH; gi++)` with FETCH_WIDTH at file scope in
            // RSD's BasicTypes.sv) the lookup below handed back a ref_obj,
            // the comparison had no value and the loop elaborated to ZERO
            // scopes, silently.  Same last resort as compileTypespec's
            // typedef lookup: scan every file's own parameter assignments.
            if ((result == nullptr) && (reduce == Reduce::Yes) &&
                !compileDesign->getCompiler()
                     ->getCommandLineParser()
                     ->fileunit()) {
              Design *design = compileDesign->getCompiler()->getDesign();
              for (const auto &file : design->getAllFileContents()) {
                FileContent *fileC = file.second;
                if (fileC == nullptr || fileC == component) continue;
                UHDM::VectorOfparam_assign *fparams = fileC->getParam_assigns();
                if (fparams == nullptr) continue;
                for (param_assign *param_ass : *fparams) {
                  if (param_ass == nullptr || param_ass->Lhs() == nullptr)
                    continue;
                  if (param_ass->Lhs()->VpiName() != name) continue;
                  if (substituteAssignedValue(param_ass->Rhs(),
                                              compileDesign)) {
                    ElaboratorContext elaboratorContext(&s, false, true);
                    result =
                        UHDM::clone_tree(param_ass->Rhs(), &elaboratorContext);
                    result->VpiParent(param_ass);
                    fC->populateCoreMembers(child, child, result);
                  }
                  break;
                }
                if (result) break;
              }
            }
            if (result == nullptr) {
              UHDM::ref_obj *ref = s.MakeRef_obj();
              ref->VpiName(name);
              ref->VpiParent(pexpr);
              fC->populateCoreMembers(parent, parent, ref);
              if (pexpr) {
                if (UHDM::any *var =
                        bindVariable(component, pexpr, name, compileDesign))
                  ref->Actual_group(var);
                else if (component)
                  component->needLateBinding(ref);
              } else if (instance) {
                if (UHDM::any *var =
                        bindVariable(component, instance, name, compileDesign))
                  ref->Actual_group(var);
                else if (component)
                  component->needLateBinding(ref);
              } else if (component) {
                component->needLateBinding(ref);
              }
              result = ref;
            }
          } else {
            UHDM::constant *c = s.MakeConstant();
            c->VpiValue(sval->uhdmValue());
            c->VpiDecompile(sval->decompiledValue());
            c->VpiConstType(sval->vpiValType());
            c->VpiSize(sval->getSize());
            if (sval->isSigned()) {
              int_typespec *ts = s.MakeInt_typespec();
              ts->VpiSigned(true);
              ref_typespec *rt = s.MakeRef_typespec();
              rt->VpiParent(c);
              rt->Actual_typespec(ts);
              c->Typespec(rt);
            }
            result = c;
          }
          break;
        }
        case VObjectType::slIntConst:
        case VObjectType::slRealConst:
        case VObjectType::paNumber_1Tickb1:
        case VObjectType::paNumber_1TickB1:
        case VObjectType::paInitVal_1Tickb1:
        case VObjectType::paInitVal_1TickB1:
        case VObjectType::paScalar_1Tickb1:
        case VObjectType::paScalar_1TickB1:
        case VObjectType::pa1:
        case VObjectType::paScalar_Tickb1:
        case VObjectType::paScalar_TickB1:
        case VObjectType::paNumber_Tickb1:
        case VObjectType::paNumber_TickB1:
        case VObjectType::paNumber_Tick1:
        case VObjectType::paNumber_1Tickb0:
        case VObjectType::paNumber_1TickB0:
        case VObjectType::paInitVal_1Tickb0:
        case VObjectType::paInitVal_1TickB0:
        case VObjectType::paScalar_1Tickb0:
        case VObjectType::paScalar_1TickB0:
        case VObjectType::pa0:
        case VObjectType::paScalar_Tickb0:
        case VObjectType::paScalar_TickB0:
        case VObjectType::paNumber_Tickb0:
        case VObjectType::paNumber_TickB0:
        case VObjectType::paNumber_Tick0:
        case VObjectType::paNumber_1TickBX:
        case VObjectType::paNumber_1TickbX:
        case VObjectType::paNumber_1Tickbx:
        case VObjectType::paNumber_1TickBx:
        case VObjectType::paInitVal_1Tickbx:
        case VObjectType::paInitVal_1TickbX:
        case VObjectType::paInitVal_1TickBx:
        case VObjectType::paInitVal_1TickBX:
        case VObjectType::paX:
        case VObjectType::paZ:
        case VObjectType::paTime_literal:
        case VObjectType::slStringLiteral: {
          result = compileConst(fC, child, s, component);
          break;
        }
        case VObjectType::paStreaming_concatenation: {
          UHDM::operation *operation = s.MakeOperation();
          UHDM::VectorOfany *operands = s.MakeAnyVec();
          if (attributes != nullptr) {
            operation->Attributes(attributes);
            for (auto a : *attributes) a->VpiParent(operation);
          }
          operation->VpiParent(pexpr);
          operation->Operands(operands);
          result = operation;
          NodeId Stream_operator = fC->Child(child);
          NodeId Stream_direction = fC->Child(Stream_operator);
          NodeId Slice_size = fC->Sibling(Stream_operator);
          UHDM::any *exp_slice = nullptr;
          NodeId Stream_concatenation;
          if (fC->Type(Slice_size) == VObjectType::paSlice_size) {
            NodeId Constant_expression = fC->Child(Slice_size);
            if (fC->Type(Constant_expression) == VObjectType::paSimple_type) {
              NodeId Integer_type = fC->Child(Constant_expression);
              NodeId Type = fC->Child(Integer_type);
              // `slice_size ::= simple_type | constant_expression`: a bare
              // identifier parses as a simple_type (ps_type_identifier) even
              // when it names a VALUE parameter (`{<<LfsrIdxDw{col}}` in
              // prim_lfsr's non-linear output layer).  $bits of a non-type
              // silently produced a 0 slice size (read as 1: a full bit
              // reversal instead of a 6-bit-slice reversal).  Resolve a value
              // parameter as the constant expression it is.
              bool isValueParam = false;
              if (fC->Type(Integer_type) == VObjectType::paPs_type_identifier &&
                  fC->Type(Type) == VObjectType::slStringConst && component) {
                const std::string_view nm = fC->SymName(Type);
                const auto &pmap = component->getParameterMap();
                auto it = pmap.find(nm);
                if (it != pmap.end() && it->second &&
                    !it->second->isTypeParam()) {
                  isValueParam = true;
                } else {
                  // A function declared inside a generate block compiles with
                  // the generate scope as its component, whose parameter map
                  // does not hold the enclosing module's parameters
                  // (prim_lfsr's gen_out_non_linear).  getValue walks the
                  // instance / generate-scope chain (and, for a type name,
                  // yields its typespec instead).
                  UHDM::any *v = getValue(
                      nm, component, compileDesign, Reduce::No, instance,
                      fC->getFileId(Type), fC->Line(Type), operation, true);
                  if (v && (dynamic_cast<UHDM::typespec *>(v) == nullptr))
                    isValueParam = true;
                  else if (v == nullptr &&
                           component->getDataType(nm) == nullptr)
                    isValueParam = true;
                }
              }
              if (isValueParam) {
                exp_slice =
                    compileExpression(component, fC, Type, compileDesign,
                                      reduce, operation, instance, muteErrors);
              } else {
                exp_slice =
                    compileBits(component, fC, Type, compileDesign, Reduce::Yes,
                                operation, instance, false, muteErrors);
              }
            } else {
              exp_slice = compileExpression(component, fC, Constant_expression,
                                            compileDesign, reduce, operation,
                                            instance, muteErrors);
            }
            Stream_concatenation = fC->Sibling(Slice_size);
          } else {
            Stream_concatenation = Slice_size;
          }

          fC->populateCoreMembers(Stream_concatenation, Stream_concatenation,
                                  operation);
          if (fC->Type(Stream_direction) == VObjectType::paBinOp_ShiftRight)
            operation->VpiOpType(vpiStreamLROp);
          else
            operation->VpiOpType(vpiStreamRLOp);
          if (exp_slice) operands->push_back(exp_slice);

          UHDM::operation *concat_op = s.MakeOperation();
          UHDM::VectorOfany *concat_ops = s.MakeAnyVec();
          operands->push_back(concat_op);
          concat_op->VpiParent(operation);
          concat_op->Operands(concat_ops);
          concat_op->VpiOpType(vpiConcatOp);
          fC->populateCoreMembers(parent, parent, concat_op);

          NodeId Stream_expression = fC->Child(Stream_concatenation);
          while (Stream_expression) {
            NodeId Expression = fC->Child(Stream_expression);
            if (UHDM::any *exp_var = compileExpression(
                    component, fC, Expression, compileDesign, reduce, concat_op,
                    instance, muteErrors)) {
              concat_ops->push_back(exp_var);
            }
            Stream_expression = fC->Sibling(Stream_expression);
          }
          break;
        }
        case VObjectType::paEmpty_queue: {
          UHDM::array_var *var = s.MakeArray_var();
          ref_typespec *rt = s.MakeRef_typespec();
          rt->VpiParent(var);
          rt->Actual_typespec(s.MakeArray_typespec());
          var->Typespec(rt);
          var->VpiArrayType(vpiQueueArray);
          result = var;
          break;
        }
        case VObjectType::paConstant_concatenation:
        case VObjectType::paConcatenation: {
          UHDM::VectorOfany *operands = s.MakeAnyVec();
          NodeId Expression = fC->Child(child);
          UHDM::operation *operation = s.MakeOperation();
          if (attributes != nullptr) {
            operation->Attributes(attributes);
            for (auto a : *attributes) a->VpiParent(operation);
          }
          result = operation;
          while (Expression) {
            if (UHDM::any *exp = compileExpression(
                    component, fC, Expression, compileDesign, reduce, operation,
                    instance, muteErrors)) {
              operands->push_back(concatOperandAtSelfWidth(
                  component, fC, Expression, exp, compileDesign, reduce,
                  operation, instance));
            }
            Expression = fC->Sibling(Expression);
          }
          operation->VpiParent(pexpr);
          operation->Operands(operands);
          operation->VpiOpType(vpiConcatOp);
          fC->populateCoreMembers(parent, parent, operation);
          // `{b, c}[9:6]` / `{b, c}[3]`: primary = concatenation followed by a
          // range_expression (LRM A.8.4).  The select was silently DROPPED and
          // the bare concatenation handed over (sv-tests concat_op-bit_select:
          // the 4-bit target read c[3:0] instead of {b[1:0], c[7:6]}).  A
          // select has no name here: the operation is its Actual_group.
          if (UHDM::any *sel = compileSelectOnExpression(
                  component, fC, fC->Sibling(child), operation, compileDesign,
                  reduce, pexpr, instance, muteErrors)) {
            result = sel;
          }
          break;
        }
        case VObjectType::paConstant_multiple_concatenation:
        case VObjectType::paMultiple_concatenation: {
          UHDM::operation *operation = s.MakeOperation();
          UHDM::VectorOfany *operands = s.MakeAnyVec();
          if (attributes != nullptr) {
            operation->Attributes(attributes);
            for (auto a : *attributes) a->VpiParent(operation);
          }
          result = operation;
          operation->VpiParent(pexpr);
          operation->Operands(operands);
          operation->VpiOpType(vpiMultiConcatOp);
          fC->populateCoreMembers(parent, parent, operation);
          NodeId NCopy = fC->Child(child);
          if (UHDM::any *exp =
                  compileExpression(component, fC, NCopy, compileDesign, reduce,
                                    operation, instance, muteErrors)) {
            operands->push_back(exp);
          }
          NodeId Concatenation = fC->Sibling(NCopy);
          if (UHDM::any *exp =
                  compileExpression(component, fC, Concatenation, compileDesign,
                                    reduce, operation, instance, muteErrors)) {
            operands->push_back(exp);
          }
          break;
        }
        case VObjectType::paSubroutine_call: {
          NodeId Dollar_keyword = fC->Child(child);
          NodeId nameId;
          if (fC->Type(Dollar_keyword) == VObjectType::slStringConst) {
            nameId = Dollar_keyword;
          } else {
            nameId = fC->Sibling(Dollar_keyword);
          }
          NodeId List_of_arguments = fC->Sibling(nameId);
          std::string name(fC->SymName(nameId));
          if (name == "bits") {
            NodeId Expression = fC->Child(List_of_arguments);
            result = compileBits(component, fC, Expression, compileDesign,
                                 reduce, pexpr, instance, false, muteErrors);
          } else if (name == "size") {
            NodeId Expression = fC->Child(List_of_arguments);
            result = compileBits(component, fC, Expression, compileDesign,
                                 reduce, pexpr, instance, true, muteErrors);
          } else if (name == "clog2") {
            result =
                compileClog2(component, fC, List_of_arguments, compileDesign,
                             reduce, pexpr, instance, muteErrors);
          } else if (name == "high" || name == "low" || name == "left" ||
                     name == "right") {
            result =
                compileBound(component, fC, List_of_arguments, compileDesign,
                             reduce, pexpr, instance, muteErrors, name);
          } else if (name == "typename") {
            result = compileTypename(component, fC, List_of_arguments,
                                     compileDesign, reduce, pexpr, instance);
          } else if (fC->Type(Dollar_keyword) == VObjectType::slStringConst ||
                     fC->Type(Dollar_keyword) == VObjectType::paClass_scope) {
            if (fC->Type(Dollar_keyword) == VObjectType::paClass_scope) {
              NodeId Class_type = fC->Child(Dollar_keyword);
              NodeId Class_type_name = fC->Child(Class_type);
              NodeId Class_scope_name = fC->Sibling(Dollar_keyword);
              name.assign(fC->SymName(Class_type_name))
                  .append("::")
                  .append(fC->SymName(Class_scope_name));
            }
            NodeId Select = fC->Sibling(Dollar_keyword);
            if (fC->Type(Select) == VObjectType::paConstant_bit_select ||
                fC->Type(Select) == VObjectType::paBit_select) {
              result = compileExpression(component, fC, Dollar_keyword,
                                         compileDesign, reduce, pexpr, instance,
                                         muteErrors);
            } else {
              bool invalidValue = false;
              UHDM::func_call *fcall = s.MakeFunc_call();
              fcall->VpiName(name);
              fcall->VpiParent(pexpr);
              fC->populateCoreMembers(Dollar_keyword, Dollar_keyword, fcall);

              auto [func, actual_comp] =
                  getTaskFunc(name, component, compileDesign, instance, pexpr);
              fcall->Function(any_cast<function *>(func));
              VectorOfany *args = compileTfCallArguments(
                  component, fC, List_of_arguments, compileDesign, reduce,
                  fcall, instance, muteErrors);
              if (reduce == Reduce::Yes) {
                PathId fileId = fC->getFileId();
                uint32_t lineNumber = fC->Line(nameId);
                if (func == nullptr) {
                  ErrorContainer *errors =
                      compileDesign->getCompiler()->getErrorContainer();
                  SymbolTable *symbols =
                      compileDesign->getCompiler()->getSymbolTable();
                  Location loc(fileId, lineNumber, fC->Column(nameId),
                               symbols->registerSymbol(name));
                  Error err(ErrorDefinition::COMP_UNDEFINED_USER_FUNCTION, loc);
                  errors->addError(err);
                }
                result = EvalFunc(
                    any_cast<function *>(func), args, invalidValue,
                    (instance) ? actual_comp : component, compileDesign,
                    instance, fileId, lineNumber, pexpr);
              }
              if (result == nullptr || invalidValue == true) {
                fcall->Tf_call_args(args);
                result = fcall;
              }
            }
          } else {
            UHDM::sys_func_call *sys = s.MakeSys_func_call();
            sys->VpiName("$" + name);
            sys->VpiParent(pexpr);
            if (VectorOfany *arguments = compileTfCallArguments(
                    component, fC, List_of_arguments, compileDesign, reduce,
                    sys, instance, muteErrors)) {
              sys->Tf_call_args(arguments);
            }
            result = sys;
          }
          break;
        }
        case VObjectType::paData_type:
          // When trying to evaluate type parameters
          if (m_checkForLoops) {
            m_stackLevel--;
          }
          return nullptr;
        case VObjectType::paCycle_delay_const_range_expression: {
          UHDM::range *r = s.MakeRange();
          NodeId lhs = fC->Child(child);
          NodeId rhs = fC->Sibling(lhs);
          r->Left_expr((expr *)compileExpression(component, fC, lhs,
                                                 compileDesign, reduce, r,
                                                 instance, muteErrors));
          r->Right_expr((expr *)compileExpression(component, fC, rhs,
                                                  compileDesign, reduce, r,
                                                  instance, muteErrors));
          fC->populateCoreMembers(parent, parent, r);
          result = r;
          break;
        }
        case VObjectType::paCycle_delay_range: {
          VObjectType type = fC->Type(child);
          operation *operation = s.MakeOperation();
          operation->VpiParent(pexpr);
          UHDM::VectorOfany *operands = s.MakeAnyVec();
          operation->Operands(operands);
          fC->populateCoreMembers(parent, parent, operation);
          int32_t operationType = UhdmWriter::getVpiOpType(type);
          if (NodeId subOp1 = fC->Child(child)) {
            VObjectType subOp1type = fC->Type(subOp1);
            if (subOp1type == VObjectType::paPound_Pound_delay) {
              operationType = vpiUnaryCycleDelayOp;
              if (NodeId subOp2 = fC->Sibling(subOp1)) {
                VObjectType subOp2type = fC->Type(subOp2);
                if (subOp2type == VObjectType::paAssociative_dimension) {
                  operationType = vpiConsecutiveRepeatOp;
                } else if (subOp2type ==
                           VObjectType::paCycle_delay_const_range_expression) {
                  UHDM::range *r = s.MakeRange();
                  NodeId lhs = fC->Child(subOp2);
                  NodeId rhs = fC->Sibling(lhs);
                  r->Left_expr((expr *)compileExpression(
                      component, fC, lhs, compileDesign, reduce, r, instance,
                      muteErrors));
                  r->Right_expr((expr *)compileExpression(
                      component, fC, rhs, compileDesign, reduce, r, instance,
                      muteErrors));
                  fC->populateCoreMembers(subOp2, subOp2, r);
                  operands->push_back(r);
                }
              } else {
                std::string_view val = fC->SymName(subOp1);
                val.remove_prefix(2);
                UHDM::constant *c = s.MakeConstant();
                c->VpiValue(StrCat("UINT:", val));
                c->VpiDecompile(val);
                c->VpiSize(64);
                c->VpiConstType(vpiUIntConst);
                fC->populateCoreMembers(subOp1, subOp1, c);
                operands->push_back(c);
              }
            }
          }
          operation->VpiOpType(operationType);
          if (any *rhs = compileExpression(component, fC, fC->Sibling(child),
                                           compileDesign, reduce, operation,
                                           instance, muteErrors)) {
            operands->push_back(rhs);
          }
          result = operation;
          break;
        }
        case VObjectType::paProperty_expr: {
          expr *subexp =
              (expr *)compileExpression(component, fC, child, compileDesign,
                                        reduce, pexpr, instance, muteErrors);
          if (NodeId sib = fC->Sibling(child)) {
            VObjectType type = fC->Type(sib);
            switch (type) {
              case VObjectType::paOR:
              case VObjectType::paAND:
              case VObjectType::paUNTIL:
              case VObjectType::paS_UNTIL:
              case VObjectType::paUNTIL_WITH:
              case VObjectType::paS_UNTIL_WITH: {
                int32_t optype = UhdmWriter::getVpiOpType(type);
                operation *oper = s.MakeOperation();
                oper->VpiOpType(optype);
                fC->populateCoreMembers(parent, parent, oper);
                UHDM::VectorOfany *operands = s.MakeAnyVec();
                oper->Operands(operands);
                subexp->VpiParent(oper);
                operands->push_back(subexp);
                NodeId nop = fC->Sibling(sib);
                if (expr *nexp = (expr *)compileExpression(
                        component, fC, nop, compileDesign, reduce, oper,
                        instance, muteErrors)) {
                  operands->push_back(nexp);
                }
                result = oper;
                break;
              }
              default:
                break;
            };
          } else {
            result = subexp;
          }
          break;
        }
        case VObjectType::paClass_scope: {
          NodeId Class_type = fC->Child(child);
          NodeId Class_type_name = fC->Child(Class_type);
          NodeId Class_scope_name = fC->Sibling(child);
          std::string name = StrCat(fC->SymName(Class_type_name),
                                    "::", fC->SymName(Class_scope_name));
          ref_obj *ref = s.MakeRef_obj();
          ref->VpiName(name);
          ref->VpiParent(pexpr);
          fC->populateCoreMembers(child, child, ref);
          result = ref;
          break;
        }
        case VObjectType::paACCEPT_ON:
        case VObjectType::paREJECT_ON:
        case VObjectType::paSYNC_ACCEPT_ON:
        case VObjectType::paSYNC_REJECT_ON:
        case VObjectType::paALWAYS:
        case VObjectType::paS_ALWAYS:
        case VObjectType::paEVENTUALLY:
        case VObjectType::paS_EVENTUALLY:
        case VObjectType::paNEXTTIME:
        case VObjectType::paS_NEXTTIME: {
          VObjectType type = childType;
          operation *operation = s.MakeOperation();
          operation->VpiParent(pexpr);
          UHDM::VectorOfany *operands = s.MakeAnyVec();
          operation->Operands(operands);
          fC->populateCoreMembers(parent, parent, operation);
          int32_t operationType = UhdmWriter::getVpiOpType(type);
          operation->VpiOpType(operationType);
          if (any *rhs = compileExpression(component, fC, fC->Sibling(child),
                                           compileDesign, reduce, operation,
                                           instance, muteErrors)) {
            operands->push_back(rhs);
          }
          result = operation;
          break;
        }
        case VObjectType::paClocking_event: {
          if (fC->Type(fC->Sibling(child)) == VObjectType::paSequence_expr) {
            UHDM::clocked_seq *seq = s.MakeClocked_seq();
            if (any *cev = compileExpression(component, fC, fC->Child(child),
                                             compileDesign, reduce, seq,
                                             instance, muteErrors)) {
              seq->VpiClockingEvent((expr *)cev);
            }
            if (any *ex = compileExpression(component, fC, fC->Sibling(child),
                                            compileDesign, reduce, seq,
                                            instance, muteErrors)) {
              seq->VpiSequenceExpr(ex);
            }
            result = seq;
          } else {
            UHDM::clocked_property *prop = s.MakeClocked_property();
            if (any *cev = compileExpression(component, fC, fC->Child(child),
                                             compileDesign, reduce, prop,
                                             instance, muteErrors)) {
              prop->VpiClockingEvent((expr *)cev);
            }
            if (any *ex = compileExpression(component, fC, fC->Sibling(child),
                                            compileDesign, reduce, prop,
                                            instance, muteErrors)) {
              prop->VpiPropertyExpr(ex);
            }
            result = prop;
          }
          break;
        }
        default:
          break;
      }
    } else {
      VObjectType type = fC->Type(parent);
      switch (type) {
        case VObjectType::paIncDec_PlusPlus:
        case VObjectType::paIncDec_MinusMinus:
        case VObjectType::paUnary_Minus:
        case VObjectType::paUnary_Plus:
        case VObjectType::paUnary_Tilda:
        case VObjectType::paUnary_Not:
        case VObjectType::paUnary_BitwOr:
        case VObjectType::paUnary_BitwAnd:
        case VObjectType::paUnary_BitwXor:
        case VObjectType::paUnary_ReductNand:
        case VObjectType::paUnary_ReductNor:
        case VObjectType::paUnary_ReductXnor1:
        case VObjectType::paUnary_ReductXnor2: {
          uint32_t vopType = UhdmWriter::getVpiOpType(type);
          // This is the PREFIX (pre-increment/pre-decrement) case:
          // operator comes before operand. Map to vpiPreIncOp/vpiPreDecOp.
          if (vopType == vpiPostIncOp)
            vopType = vpiPreIncOp;
          else if (vopType == vpiPostDecOp)
            vopType = vpiPreDecOp;
          if (vopType) {
            UHDM::operation *op = s.MakeOperation();
            if (attributes != nullptr) {
              op->Attributes(attributes);
              for (auto a : *attributes) a->VpiParent(op);
            }
            op->VpiOpType(vopType);
            op->VpiParent(pexpr);
            fC->populateCoreMembers(parent, parent, op);
            UHDM::VectorOfany *operands = s.MakeAnyVec();
            if (UHDM::any *operand = compileExpression(
                    component, fC, fC->Sibling(parent), compileDesign, reduce,
                    op, instance, muteErrors)) {
              operands->push_back(operand);
            }
            op->Operands(operands);
            result = op;
          }
          break;
        }
        case VObjectType::paNull_keyword: {
          UHDM::constant *c = s.MakeConstant();
          c->VpiValue("UINT:0");
          c->VpiDecompile("0");
          c->VpiSize(64);
          c->VpiConstType(vpiNullConst);
          result = c;
          break;
        }
        case VObjectType::paDollar_keyword: {
          UHDM::constant *c = s.MakeConstant();
          c->VpiConstType(vpiUnboundedConst);
          c->VpiValue("STRING:$");
          c->VpiDecompile("$");
          c->VpiSize(1);
          result = c;
          break;
        }
        case VObjectType::paType_reference:
          // `type(T)` as an operand (IEEE 1800-2017 6.23).
          result = compileTypeOperator(component, fC, parent, compileDesign,
                                       pexpr, instance);
          break;
        case VObjectType::paDollar_root: {
          // A bare `$root`: the root of the hierarchy, as a scope argument.
          UHDM::ref_obj *ref = s.MakeRef_obj();
          ref->VpiName("$root");
          fC->populateCoreMembers(parent, parent, ref);
          result = ref;
          break;
        }
        case VObjectType::paThis_keyword: {
          // TODO: To be changed to class var
          UHDM::constant *c = s.MakeConstant();
          c->VpiConstType(vpiStringConst);
          c->VpiValue("STRING:this");
          c->VpiDecompile("this");
          c->VpiSize(4);
          result = c;
          break;
        }
        case VObjectType::paSuper_keyword: {
          // TODO: To be changed to class var
          UHDM::constant *c = s.MakeConstant();
          c->VpiConstType(vpiStringConst);
          c->VpiValue("STRING:super");
          c->VpiDecompile("super");
          c->VpiSize(5);
          result = c;
          break;
        }
        case VObjectType::paThis_dot_super: {
          // TODO: To be changed to class var
          UHDM::constant *c = s.MakeConstant();
          c->VpiConstType(vpiStringConst);
          c->VpiValue("STRING:this.super");
          c->VpiDecompile("this.super");
          c->VpiSize(10);
          result = c;
          break;
        }
        case VObjectType::paConstraint_block: {
          // Empty constraint block
          UHDM::constraint *cons = s.MakeConstraint();
          result = cons;
          break;
        }
        case VObjectType::slIntConst:
        case VObjectType::slRealConst:
        case VObjectType::paNumber_1Tickb1:
        case VObjectType::paNumber_1TickB1:
        case VObjectType::paInitVal_1Tickb1:
        case VObjectType::paInitVal_1TickB1:
        case VObjectType::paScalar_1Tickb1:
        case VObjectType::paScalar_1TickB1:
        case VObjectType::pa1:
        case VObjectType::paScalar_Tickb1:
        case VObjectType::paScalar_TickB1:
        case VObjectType::paNumber_Tickb1:
        case VObjectType::paNumber_TickB1:
        case VObjectType::paNumber_Tick1:
        case VObjectType::paNumber_1Tickb0:
        case VObjectType::paNumber_1TickB0:
        case VObjectType::paInitVal_1Tickb0:
        case VObjectType::paInitVal_1TickB0:
        case VObjectType::paScalar_1Tickb0:
        case VObjectType::paScalar_1TickB0:
        case VObjectType::pa0:
        case VObjectType::paScalar_Tickb0:
        case VObjectType::paScalar_TickB0:
        case VObjectType::paNumber_Tickb0:
        case VObjectType::paNumber_TickB0:
        case VObjectType::paNumber_Tick0:
        case VObjectType::paNumber_1TickBX:
        case VObjectType::paNumber_1TickbX:
        case VObjectType::paNumber_1Tickbx:
        case VObjectType::paNumber_1TickBx:
        case VObjectType::paInitVal_1Tickbx:
        case VObjectType::paInitVal_1TickbX:
        case VObjectType::paInitVal_1TickBx:
        case VObjectType::paInitVal_1TickBX:
        case VObjectType::paX:
        case VObjectType::paZ:
        case VObjectType::paTime_literal:
        case VObjectType::slStringLiteral: {
          result = compileConst(fC, parent, s, component);
          break;
        }
        case VObjectType::slStringConst:
        case VObjectType::paDollar_root_keyword: {
          result = compileComplexFuncCall(component, fC, parent, compileDesign,
                                          reduce, pexpr, instance, muteErrors);
          break;
        }
        case VObjectType::paArray_member_label: {
          ref_obj *ref = s.MakeRef_obj();
          ref->VpiName("default");
          ref->VpiParent(pexpr);
          ref->VpiStructMember(true);
          result = ref;
          break;
        }
        default:
          break;
      }
    }
  }

  NodeId the_node;
  if (child) {
    the_node = child;
  } else {
    the_node = parent;
  }
  if ((result == nullptr) && (muteErrors == false)) {
    VObjectType exprtype = fC->Type(the_node);
    if (exprtype != VObjectType::paEND) {
      ErrorContainer *errors =
          compileDesign->getCompiler()->getErrorContainer();
      SymbolTable *symbols = compileDesign->getCompiler()->getSymbolTable();
      unsupported_expr *exp = s.MakeUnsupported_expr();
      std::string lineText;
      fileSystem->readLine(fC->getFileId(), fC->Line(the_node), lineText);
      Location loc(fC->getFileId(the_node), fC->Line(the_node),
                   fC->Column(the_node),
                   symbols->registerSymbol(
                       StrCat("<", fC->printObject(the_node), "> ", lineText)));
      Error err(ErrorDefinition::UHDM_UNSUPPORTED_EXPR, loc);
      errors->addError(err);
      exp->VpiValue(StrCat("STRING:", lineText));
      fC->populateCoreMembers(the_node, the_node, exp);
      exp->VpiParent(pexpr);
      result = exp;
    }
  }

  if ((result != nullptr) && (reduce == Reduce::Yes)) {
    // Reduce
    bool invalidValue = false;
    if (any *tmp = reduceExpr(result, invalidValue, component, compileDesign,
                              instance, fC->getFileId(the_node),
                              fC->Line(the_node), pexpr, muteErrors)) {
      if (!invalidValue) result = tmp;
    }
  }

  if (result && (result->VpiLineNo() == 0)) {
    if (child) {
      fC->populateCoreMembers(child, child, result);
    } else {
      fC->populateCoreMembers(parent, parent, result);
    }
  }
  if (m_checkForLoops) {
    m_stackLevel--;
  }
  return result;
}

UHDM::any *CompileHelper::compileAssignmentPattern(
    DesignComponent *component, const FileContent *fC,
    NodeId Assignment_pattern, CompileDesign *compileDesign, Reduce reduce,
    UHDM::any *pexpr, ValuedComponentI *instance) {
  FileSystem *const fileSystem = FileSystem::getInstance();
  UHDM::Serializer &s = compileDesign->getSerializer();
  UHDM::any *result = nullptr;
  UHDM::operation *operation = s.MakeOperation();
  UHDM::VectorOfany *operands = s.MakeAnyVec();
  result = operation;
  operation->VpiParent(pexpr);
  operation->VpiOpType(vpiAssignmentPatternOp);
  operation->Operands(operands);
  fC->populateCoreMembers(Assignment_pattern, Assignment_pattern, operation);

  if (component && valuedcomponenti_cast<Package *>(component)) {
    reduce = Reduce::Yes;
  } else if (instance) {
    reduce = Reduce::Yes;
  }
  // Page 1035: For an operation of type vpiAssignmentPatternOp, the operand
  // iteration shall return the expressions as if the assignment pattern were
  // written with the positional notation. Nesting of assignment patterns shall
  // be preserved.

  // We forward the structure without reordering the bits or interpreting,
  // we deviate from the Standard by forwarding the complete spec to the client
  // and letting them do the reordering if need be.
  NodeId Structure_pattern_key = fC->Child(Assignment_pattern);
  bool with_key = true;
  if (fC->Type(Structure_pattern_key) == VObjectType::paExpression ||
      fC->Type(Structure_pattern_key) == VObjectType::paConstant_expression) {
    with_key = false;
  }
  if (!with_key &&
      fC->Type(Structure_pattern_key) == VObjectType::paConstant_expression) {
    // '{2{1}}
    NodeId Expression = Structure_pattern_key;
    if (any *exp = compileExpression(component, fC, Expression, compileDesign,
                                     reduce, operation, instance, false)) {
      Expression = fC->Sibling(Expression);
      operands->push_back(exp);
      operation->VpiOpType(vpiMultiAssignmentPatternOp);
      UHDM::operation *concat = s.MakeOperation();
      concat->VpiOpType(vpiConcatOp);
      fC->populateCoreMembers(Expression, Expression, concat);
      operands->push_back(concat);
      concat->VpiParent(operation);
      UHDM::VectorOfany *suboperands = s.MakeAnyVec();
      concat->Operands(suboperands);
      while (Expression) {
        if (any *val =
                compileExpression(component, fC, Expression, compileDesign,
                                  reduce, concat, instance, false)) {
          suboperands->push_back(val);
        }
        Expression = fC->Sibling(Expression);
      }
    }
    return result;
  }
  while (Structure_pattern_key) {
    NodeId Expression;
    if (!with_key) {
      Expression = Structure_pattern_key;
      if (Expression) {
        // No key '{1,2,...}
        if (any *exp =
                compileExpression(component, fC, Expression, compileDesign,
                                  reduce, operation, instance, false)) {
          operands->push_back(exp);
        }
      }
    } else {
      Expression =
          fC->Sibling(Structure_pattern_key);  // With key '{a: 1, b: 2,...}

      if (Expression) {
        if (any *exp =
                compileExpression(component, fC, Expression, compileDesign,
                                  reduce, operation, instance, false)) {
          // If reduce mode returned a typespec instead of an expression value
          // (e.g., struct_typespec returned for a signal reference like
          // pipe[3].f1[63:0]), recompile without reduction to get the actual
          // expression (hier_path).
          if (any_cast<typespec *>(exp)) {
            if (any *tmp =
                    compileExpression(component, fC, Expression, compileDesign,
                                      Reduce::No, operation, instance, false)) {
              exp = tmp;
            }
          }
          if (reduce == Reduce::Yes) {
            if (exp->UhdmType() == uhdmoperation) {
              UHDM::operation *op = (UHDM::operation *)exp;
              bool reduceMore = true;
              int32_t opType = op->VpiOpType();
              if (opType == vpiConcatOp) {
                if (op->Operands()->size() != 1) {
                  reduceMore = false;
                }
              }
              if (reduceMore) {
                bool invalidValue = false;
                if (any *tmp = reduceExpr(
                        exp, invalidValue, component, compileDesign, instance,
                        fileSystem->toPathId(op->VpiFile(),
                                             fC->getSymbolTable()),
                        op->VpiLineNo(), nullptr, true)) {
                  if (!invalidValue) exp = tmp;
                }
              }
            }
          }
          tagged_pattern *pattern = s.MakeTagged_pattern();
          fC->populateCoreMembers(Expression, Expression, pattern);
          // Substituting the value here resolves against the MODULE
          // DEFINITION, where a parameter still holds its default.  The
          // definition's cont_assigns are what every elaborated instance
          // carries, so for a name declared by THIS component the stale
          // constant outlives the override:
          //
          //   module child #(parameter W = 32'd0);
          //     localparam AxiSize = size_t'($clog2(W/8));
          //     assign plain = AxiSize;                       // re-resolved: 3
          //     assign c = '{size: AxiSize, ...};             // frozen at 0
          //   child #(.W(64)) u (...);
          //
          // PULP axi_lite_to_axi emits aw.size/ar.size = 0 instead of 3 that
          // way.  Leaving the ref_obj lets elaboration resolve it per instance,
          // exactly as the plain assignment already does.
          //
          // Only where the value can actually vary per instance, though.
          // That needs BOTH: the name is declared by this component (a package
          // localparam such as `'{default: pkg::D}` is fixed for every
          // instance), AND the component takes overridable parameters at all.
          // A module with no parameter ports -- or one referring to a
          // localparam of its own that derives from none -- folds exactly as
          // before, which consumers rely on.
          bool ownParam = false;
          if ((exp->UhdmType() == uhdmref_obj) && component &&
              component->getParameter(((ref_obj *)exp)->VpiName()) != nullptr) {
            for (const auto &entry : component->getParameterMap()) {
              if (entry.second && entry.second->isPortParam()) {
                ownParam = true;
                break;
              }
            }
          }
          if (!ownParam && exp->UhdmType() == uhdmref_obj) {
            ref_obj *ref = (ref_obj *)exp;
            const std::string_view name = ref->VpiName();
            if (any *tmp = getValue(name, component, compileDesign, Reduce::Yes,
                                    instance, fC->getFileId(),
                                    fC->Line(Expression), pattern, true)) {
              exp = tmp;
              if (exp->VpiLineNo() == 0) {
                fC->populateCoreMembers(Expression, Expression, exp);
              }
            }
          }
          pattern->Pattern(exp);
          NodeId Constant_expression = fC->Child(Structure_pattern_key);
          NodeId Constant_primary = fC->Child(Constant_expression);
          if (!Constant_primary) {
            UHDM::string_typespec *tps = s.MakeString_typespec();
            if (fC->Type(Constant_expression) == VObjectType::slStringConst) {
              tps->VpiName(fC->SymName(Constant_expression));
            } else {
              tps->VpiName("default");
            }
            fC->populateCoreMembers(Constant_expression, Constant_expression,
                                    tps);
            tps->VpiParent(pattern);
            if (pattern->Typespec() == nullptr) {
              ref_typespec *rt = s.MakeRef_typespec();
              rt->VpiParent(pattern);
              pattern->Typespec(rt);
            }
            pattern->Typespec()->Actual_typespec(tps);
          } else {
            NodeId Primary_literal = Constant_primary;
            if (fC->Type(Primary_literal) != VObjectType::paPrimary_literal)
              Primary_literal = fC->Child(Constant_primary);
            NodeId literal = fC->Child(Primary_literal);
            if (fC->Type(Primary_literal) == VObjectType::paPrimary_literal &&
                (fC->Type(literal) == VObjectType::slIntConst)) {
              // An INDEX key of an array pattern (`'{1: v, default: 0}`, LRM
              // 10.9.1): name the tagged_pattern after the index so a consumer
              // walking keys by NAME sees it (a type key has a typespec and no
              // name; `default` is a string_typespec named "default").  The
              // integer_typespec carrying the index as its value stays, for
              // ExprEval's pattern flattening and every existing consumer.
              pattern->VpiName(fC->SymName(literal));
            }
            if (typespec *tps = compileTypespec(component, fC, Primary_literal,
                                                compileDesign, Reduce::Yes,
                                                nullptr, instance, false)) {
              if (pattern->Typespec() == nullptr) {
                ref_typespec *rt = s.MakeRef_typespec();
                rt->VpiParent(pattern);
                pattern->Typespec(rt);
              }
              pattern->Typespec()->Actual_typespec(tps);
            }
          }
          pattern->VpiParent(operation);
          operands->push_back(pattern);
        }
      }
      Structure_pattern_key = fC->Sibling(Structure_pattern_key);
    }

    if (Structure_pattern_key)
      Structure_pattern_key = fC->Sibling(Structure_pattern_key);
  }
  return result;
}

bool CompileHelper::errorOnNegativeConstant(DesignComponent *component,
                                            Value *value,
                                            CompileDesign *compileDesign,
                                            ValuedComponentI *instance) {
  if (value == nullptr) return false;
  const std::string &val = value->uhdmValue();
  return errorOnNegativeConstant(component, val, compileDesign, instance,
                                 BadPathId, 0, 0);
}

bool CompileHelper::errorOnNegativeConstant(DesignComponent *component,
                                            expr *exp,
                                            CompileDesign *compileDesign,
                                            ValuedComponentI *instance) {
  FileSystem *const fileSystem = FileSystem::getInstance();
  if (exp == nullptr) return false;
  if (exp->UhdmType() != uhdmconstant) return false;
  const std::string_view val = exp->VpiValue();
  return errorOnNegativeConstant(
      component, val, compileDesign, instance,
      fileSystem->toPathId(exp->VpiFile(),
                           compileDesign->getCompiler()->getSymbolTable()),
      exp->VpiLineNo(), exp->VpiColumnNo());
}

bool CompileHelper::errorOnNegativeConstant(DesignComponent *component,
                                            std::string_view val,
                                            CompileDesign *compileDesign,
                                            ValuedComponentI *instance,
                                            PathId fileId, uint32_t lineNo,
                                            uint16_t columnNo) {
  FileSystem *const fileSystem = FileSystem::getInstance();
  if (val[4] == '-') {
    std::string instanceName;
    if (instance) {
      if (ModuleInstance *inst =
              valuedcomponenti_cast<ModuleInstance *>(instance)) {
        instanceName = inst->getFullPathName();
      }
    } else if (component) {
      instanceName = component->getName();
    }
    std::string message;
    StrAppend(&message, '"', instanceName, "\"\n");
    SymbolTable *symbols = compileDesign->getCompiler()->getSymbolTable();
    std::string lineText;
    fileSystem->readLine(fileId, lineNo, lineText);
    StrAppend(&message, "             text: ", lineText, "\n");
    StrAppend(&message, "             value: ", val);
    ErrorContainer *errors = compileDesign->getCompiler()->getErrorContainer();
    Location loc(fileId, lineNo, columnNo, symbols->registerSymbol(message));
    Error err(ErrorDefinition::ELAB_NEGATIVE_VALUE, loc);

    bool replay = false;
    // GDB: p replay=true
    if (replay) {
      if (instance) {
        ModuleInstance *inst =
            valuedcomponenti_cast<ModuleInstance *>(instance);
        while (inst) {
          std::cout << "Instance:" << inst->getFullPathName() << " "
                    << inst->getFileId() << "\n";
          std::cout << "Mod: " << inst->getModuleName() << " "
                    << fileSystem->toPath(
                           component->getFileContents()[0]->getFileId())
                    << "\n";

          for (const auto &ps : inst->getMappedValues()) {
            const std::string &name = ps.first;
            Value *val = ps.second.first;
            std::cout << std::string("    " + name + " = " + val->uhdmValue() +
                                     "\n");
          }
          for (const auto &ps : inst->getComplexValues()) {
            const std::string &name = ps.first;
            std::cout << std::string("    " + name + " =  complex\n");
          }
          if (inst->getNetlist() && inst->getNetlist()->param_assigns()) {
            for (auto ps : *inst->getNetlist()->param_assigns()) {
              std::cout << ps->Lhs()->VpiName() << " = "
                        << "\n";
              decompile(ps->Rhs());
            }
          }
          inst = inst->getParent();
        }
      }
    }
    errors->addError(err);
    return true;
  }
  return false;
}

std::vector<UHDM::range *> *CompileHelper::compileRanges(
    DesignComponent *component, const FileContent *fC, NodeId Packed_dimension,
    CompileDesign *compileDesign, Reduce reduce, UHDM::any *pexpr,
    ValuedComponentI *instance, int32_t &size, bool muteErrors) {
  FileSystem *const fileSystem = FileSystem::getInstance();
  UHDM::Serializer &s = compileDesign->getSerializer();
  VectorOfrange *ranges = nullptr;
  size = 0;
  if (Packed_dimension &&
      ((fC->Type(Packed_dimension) == VObjectType::paPacked_dimension) ||
       (fC->Type(Packed_dimension) == VObjectType::paUnpacked_dimension) ||
       (fC->Type(Packed_dimension) == VObjectType::paVariable_dimension) ||
       (fC->Type(Packed_dimension) == VObjectType::paConstant_range) ||
       (fC->Type(Packed_dimension) == VObjectType::paUnsized_dimension))) {
    ranges = s.MakeRangeVec();
    size = 1;
    while (Packed_dimension) {
      NodeId Constant_range = fC->Child(Packed_dimension);
      if (fC->Type(Packed_dimension) == VObjectType::paConstant_range) {
        Constant_range = Packed_dimension;
      }
      if (fC->Type(Constant_range) == VObjectType::paUnpacked_dimension ||
          fC->Type(Constant_range) == VObjectType::paPacked_dimension) {
        Constant_range = fC->Child(Constant_range);
      }
      if (fC->Type(Constant_range) == VObjectType::paConstant_range) {
        // Specified by range
        NodeId lexpr = fC->Child(Constant_range);
        NodeId rexpr = fC->Sibling(lexpr);
        UHDM::range *range = s.MakeRange();

        expr *lexp = any_cast<expr *>(
            compileExpression(component, fC, lexpr, compileDesign, reduce,
                              pexpr, instance, muteErrors));
        if (reduce == Reduce::Yes) {
          if (errorOnNegativeConstant(component, lexp, compileDesign,
                                      instance)) {
            bool replay = false;
            // GDB: p replay=true
            if (replay) {
              compileExpression(component, fC, lexpr, compileDesign, reduce,
                                pexpr, instance, muteErrors);
            }
          }
        }

        if (lexp) {
          lexp->VpiParent(range);
          range->Left_expr(lexp);
        }
        expr *rexp = any_cast<expr *>(
            compileExpression(component, fC, rexpr, compileDesign, reduce,
                              pexpr, instance, muteErrors));
        if (reduce == Reduce::Yes) {
          if (errorOnNegativeConstant(component, rexp, compileDesign,
                                      instance)) {
            bool replay = false;
            // GDB: p replay=true
            if (replay) {
              compileExpression(component, fC, rexpr, compileDesign, reduce,
                                pexpr, instance, muteErrors);
            }
          }
        }
        if (rexp) {
          rexp->VpiParent(range);
          range->Right_expr(rexp);
        }
        if ((lexp) && (rexp)) {
          if (reduce == Reduce::Yes) {
            UHDM::ExprEval eval;
            bool invalidValue = false;
            lexp = reduceExpr(lexp, invalidValue, component, compileDesign,
                              instance, fC->getFileId(), fC->Line(lexpr), pexpr,
                              muteErrors);
            rexp = reduceExpr(rexp, invalidValue, component, compileDesign,
                              instance, fC->getFileId(), fC->Line(rexpr), pexpr,
                              muteErrors);
            uint64_t lint = eval.get_value(invalidValue, lexp);
            uint64_t rint = eval.get_value(invalidValue, rexp);
            if (lexp) {
              lexp->VpiParent(range);
              range->Left_expr(lexp);
            }
            if (rexp) {
              rexp->VpiParent(range);
              range->Right_expr(rexp);
            }
            if (!invalidValue) {
              uint64_t tmp = (lint > rint) ? lint - rint + 1 : rint - lint + 1;
              size = size * tmp;
            }
          }
        }
        fC->populateCoreMembers(Packed_dimension, Packed_dimension, range);
        ranges->push_back(range);
        range->VpiParent(pexpr);
      } else if (fC->Type(Constant_range) ==
                 VObjectType::paConstant_expression) {
        // Specified by size
        NodeId rexpr = Constant_range;
        UHDM::range *range = s.MakeRange();
        range->VpiParent(pexpr);
        fC->populateCoreMembers(Constant_range, Constant_range, range);

        constant *lexpc = s.MakeConstant();
        lexpc->VpiConstType(vpiUIntConst);
        lexpc->VpiSize(64);
        lexpc->VpiValue("UINT:0");
        lexpc->VpiDecompile("0");
        range->Left_expr(lexpc);
        lexpc->VpiParent(range);
        bool sized = false;
        if (reduce == Reduce::Yes) {
          Value *rightV = m_exprBuilder.evalExpr(fC, rexpr, instance, true);
          if (rightV->isValid()) {
            int64_t rint = rightV->getValueL();
            size = size * rint;
            sized = true;
          }
        }

        expr *rexp = any_cast<expr *>(
            compileExpression(component, fC, rexpr, compileDesign, reduce,
                              range, instance, muteErrors));
        // evalExpr cannot see a parameter OVERRIDE of the instance being
        // elaborated, which compileExpression resolves: an interface-array
        // PORT `bus_if.master arr[N]` of a child elaborated with `.N(2)`
        // reduced its dimension to the constant 2 but kept size 1, so only
        // arr[0] was ever created (povik/sv-elab#304).  Size the dimension
        // from the folded constant then.
        if ((reduce == Reduce::Yes) && !sized && rexp &&
            (rexp->UhdmType() == uhdmconstant)) {
          UHDM::ExprEval eval;
          bool invalidValue = false;
          int64_t rint = eval.get_value(invalidValue, rexp);
          if (!invalidValue && (rint > 0)) size = size * rint;
        }
        bool associativeArray = false;
        if (rexp && rexp->UhdmType() == uhdmconstant) {
          constant *c = (constant *)rexp;
          const std::string_view val = c->VpiValue();
          if ((reduce == Reduce::Yes) &&
              ((val == "UINT:0") || (val == "INT:0") || (val[4] == '-'))) {
            ErrorContainer *errors =
                compileDesign->getCompiler()->getErrorContainer();
            SymbolTable *symbols =
                compileDesign->getCompiler()->getSymbolTable();
            std::string instanceName;
            if (instance) {
              if (ModuleInstance *inst =
                      valuedcomponenti_cast<ModuleInstance *>(instance)) {
                instanceName = inst->getFullPathName();
              }
            } else if (component) {
              instanceName = component->getName();
            }
            std::string message;
            StrAppend(&message, '"', instanceName, "\"\n");
            std::string lineText;
            fileSystem->readLine(fC->getFileId(), fC->Line(rexpr), lineText);
            StrAppend(&message, "             text: ", lineText, "\n");
            StrAppend(&message, "             value: ", val);

            Location loc(fC->getFileId(), fC->Line(rexpr), fC->Column(rexpr),
                         symbols->registerSymbol(message));
            Error err(ErrorDefinition::ELAB_ILLEGAL_ZERO_VALUE, loc);
            errors->addError(err);
          }
          if (c->VpiConstType() == vpiUnboundedConst) associativeArray = true;
        }
        if (rexp && (rexp->UhdmType() == uhdmref_obj) &&
            (reduce == Reduce::Yes)) {
          // A dimension written `[ name ]` whose name did not reduce to a
          // value is an ASSOCIATIVE array only if the name is a TYPE.  A
          // $unit localparam declared in ANOTHER file is not visible to the
          // reduce at this point, and treating that name as a key type turned
          // `input logic x [W]` into an associative array with no size at all
          // (RSD: SourceCAM's `dispatchedSrcRegNum
          // [DISPATCH_WIDTH][SRC_OP_NUM]` with DISPATCH_WIDTH from
          // BasicTypes.sv -- the consumer read the "associative" marker's bytes
          // as the element count).  An unknown name compiles to an
          // unsupported_typespec, which is not a type: leave the dimension as
          // the expression, to be resolved at elaboration like every other
          // parameter reference.
          typespec *assoc_tps =
              compileTypespec(component, fC, rexpr, compileDesign, reduce,
                              nullptr, instance, true);
          if (assoc_tps &&
              (assoc_tps->UhdmType() != uhdmunsupported_typespec)) {
            associativeArray = true;
            UHDM::range *range = s.MakeRange();

            constant *lexpc = s.MakeConstant();
            lexpc->VpiConstType(vpiUIntConst);
            lexpc->VpiSize(64);
            lexpc->VpiValue("UINT:0");
            lexpc->VpiDecompile("0");
            lexpc->VpiParent(range);
            fC->populateCoreMembers(Packed_dimension, Packed_dimension, lexpc);
            lexpc->VpiEndColumnNo(fC->Column(Packed_dimension) + 1);
            range->Left_expr(lexpc);

            constant *rexpc = s.MakeConstant();
            rexpc->VpiConstType(vpiStringConst);
            rexpc->VpiSize(0);
            rexpc->VpiValue("STRING:associative");
            rexpc->VpiDecompile("associative");
            rexpc->VpiParent(range);
            fC->populateCoreMembers(Packed_dimension, Packed_dimension, range);
            fC->populateCoreMembers(Packed_dimension, Packed_dimension, rexpc);
            rexpc->VpiEndColumnNo(fC->Column(Packed_dimension) + 1);
            range->Right_expr(rexpc);

            ref_typespec *assoc_tps_rt = s.MakeRef_typespec();
            assoc_tps_rt->VpiParent(rexpc);
            assoc_tps_rt->Actual_typespec(assoc_tps);
            rexpc->Typespec(assoc_tps_rt);

            range->VpiParent(pexpr);
            ranges->push_back(range);
            Packed_dimension = fC->Sibling(Packed_dimension);
            continue;
          }
        }
        if (!associativeArray) {
          operation *op = s.MakeOperation();  // Decr by 1
          op->VpiOpType(vpiSubOp);
          op->Operands(s.MakeAnyVec());
          op->Operands()->push_back(rexp);
          fC->populateCoreMembers(Constant_range, Constant_range, op);

          constant *one = s.MakeConstant();
          one->VpiValue("INT:1");
          one->VpiConstType(vpiIntConst);
          one->VpiSize(64);
          op->Operands()->push_back(one);
          rexp->VpiParent(op);
          rexp = op;
        }

        if (rexp) {
          rexp->VpiParent(range);
          range->Right_expr(rexp);
        }
        fC->populateCoreMembers(Constant_range, Constant_range, range);
        ranges->push_back(range);
        range->VpiParent(pexpr);
      } else if ((fC->Type(fC->Child(Packed_dimension)) ==
                  VObjectType::paUnsized_dimension) ||
                 (fC->Type(Packed_dimension) ==
                  VObjectType::paUnsized_dimension)) {
        UHDM::range *range = s.MakeRange();

        fC->populateCoreMembers(Packed_dimension, Packed_dimension, range);
        constant *lexpc = s.MakeConstant();
        lexpc->VpiConstType(vpiUIntConst);
        lexpc->VpiSize(64);
        lexpc->VpiValue("UINT:0");
        lexpc->VpiDecompile("0");
        fC->populateCoreMembers(Packed_dimension, Packed_dimension, lexpc);
        lexpc->VpiEndColumnNo(fC->Column(Packed_dimension) + 1);
        range->Left_expr(lexpc);
        lexpc->VpiParent(range);

        constant *rexpc = s.MakeConstant();
        rexpc->VpiConstType(vpiStringConst);
        rexpc->VpiSize(0);
        rexpc->VpiValue("STRING:unsized");
        rexpc->VpiDecompile("unsized");
        fC->populateCoreMembers(Packed_dimension, Packed_dimension, rexpc);
        rexpc->VpiEndColumnNo(fC->Column(Packed_dimension) + 1);
        range->Right_expr(rexpc);
        range->VpiParent(pexpr);
        rexpc->VpiParent(range);
        ranges->push_back(range);
      } else if (fC->Type(fC->Child(Packed_dimension)) ==
                 VObjectType::paAssociative_dimension) {
        NodeId DataType = fC->Child(fC->Child(Packed_dimension));
        UHDM::range *range = s.MakeRange();
        fC->populateCoreMembers(Packed_dimension, Packed_dimension, range);

        constant *lexpc = s.MakeConstant();
        lexpc->VpiConstType(vpiUIntConst);
        lexpc->VpiSize(64);
        lexpc->VpiValue("UINT:0");
        lexpc->VpiDecompile("0");
        lexpc->VpiParent(range);
        range->Left_expr(lexpc);

        constant *rexpc = s.MakeConstant();
        rexpc->VpiConstType(vpiStringConst);
        rexpc->VpiSize(0);
        rexpc->VpiValue("STRING:associative");
        rexpc->VpiDecompile("associative");
        rexpc->VpiParent(range);
        range->Right_expr(rexpc);

        if (typespec *assoc_tps =
                compileTypespec(component, fC, DataType, compileDesign, reduce,
                                nullptr, instance, true)) {
          ref_typespec *assoc_tps_rt = s.MakeRef_typespec();
          assoc_tps_rt->VpiParent(rexpc);
          assoc_tps_rt->Actual_typespec(assoc_tps);
          rexpc->Typespec(assoc_tps_rt);
        }

        range->VpiParent(pexpr);
        ranges->push_back(range);
      }
      Packed_dimension = fC->Sibling(Packed_dimension);
    }
  }
  return ranges;
}

// A select applied to an EXPRESSION (a concatenation primary followed by a
// range_expression): a nameless part_select / bit_select whose Actual_group is
// the expression.  Returns nullptr when `Range_expression` is not one.
UHDM::any *CompileHelper::compileSelectOnExpression(
    DesignComponent *component, const FileContent *fC, NodeId Range_expression,
    UHDM::expr *base, CompileDesign *compileDesign, Reduce reduce,
    UHDM::any *pexpr, ValuedComponentI *instance, bool muteErrors) {
  if (!Range_expression ||
      fC->Type(Range_expression) != VObjectType::paRange_expression)
    return nullptr;
  UHDM::Serializer &s = compileDesign->getSerializer();
  NodeId sel = fC->Child(Range_expression);
  UHDM::any *result = nullptr;
  if (fC->Type(sel) == VObjectType::paPart_select_range) {
    NodeId Constant_range = fC->Child(sel);
    result =
        compilePartSelectRange(component, fC, Constant_range, "", compileDesign,
                               reduce, pexpr, instance, muteErrors);
  } else {
    UHDM::bit_select *bs = s.MakeBit_select();
    if (UHDM::expr *idx =
            (expr *)compileExpression(component, fC, sel, compileDesign, reduce,
                                      bs, instance, muteErrors)) {
      bs->VpiIndex(idx);
    }
    bs->VpiParent(pexpr);
    fC->populateCoreMembers(Range_expression, Range_expression, bs);
    result = bs;
  }
  if (UHDM::ref_obj *ro = any_cast<UHDM::ref_obj *>(result)) {
    ro->Actual_group(base);
    base->VpiParent(ro);
  }
  return result;
}

UHDM::any *CompileHelper::compilePartSelectRange(
    DesignComponent *component, const FileContent *fC, NodeId Constant_range,
    std::string_view name, CompileDesign *compileDesign, Reduce reduce,
    UHDM::any *pexpr, ValuedComponentI *instance, bool muteErrors) {
  UHDM::Serializer &s = compileDesign->getSerializer();
  UHDM::any *result = nullptr;
  NodeId Constant_expression = fC->Child(Constant_range);
  if (fC->Type(Constant_range) == VObjectType::paConstant_range) {
    UHDM::part_select *part_select = s.MakePart_select();
    if (name.find("::") != std::string::npos) {
      part_select->VpiFullName(name);
    }
    fC->populateCoreMembers(Constant_expression,
                            fC->Sibling(Constant_expression), part_select);
    if (UHDM::expr *lexp = (expr *)compileExpression(
            component, fC, Constant_expression, compileDesign, Reduce::No,
            part_select, instance)) {
      part_select->Left_range(lexp);
    }
    if (UHDM::expr *rexp = (expr *)compileExpression(
            component, fC, fC->Sibling(Constant_expression), compileDesign,
            Reduce::No, part_select, instance)) {
      part_select->Right_range(rexp);
    }
    if (!name.empty() && (name != "CREATE_UNNAMED_PARENT")) {
      part_select->VpiName(name);
      part_select->VpiDefName(name);
    }
    part_select->VpiParent(pexpr);
    part_select->VpiConstantSelect(true);
    result = part_select;
  } else {
    // constant_indexed_range
    UHDM::indexed_part_select *part_select = s.MakeIndexed_part_select();
    if (UHDM::expr *lexp = (expr *)compileExpression(
            component, fC, Constant_expression, compileDesign, reduce,
            part_select, instance, muteErrors)) {
      part_select->Base_expr(lexp);
    }
    NodeId op = fC->Sibling(Constant_expression);
    if (UHDM::expr *rexp = (expr *)compileExpression(
            component, fC, fC->Sibling(op), compileDesign, reduce, part_select,
            instance, muteErrors)) {
      part_select->Width_expr(rexp);
    }
    if (fC->Type(op) == VObjectType::paIncPartSelectOp)
      part_select->VpiIndexedPartSelectType(vpiPosIndexed);
    else
      part_select->VpiIndexedPartSelectType(vpiNegIndexed);
    if (!name.empty() && (name != "CREATE_UNNAMED_PARENT")) {
      part_select->VpiName(name);
      part_select->VpiDefName(name);
    }
    part_select->VpiParent(pexpr);
    part_select->VpiConstantSelect(true);
    result = part_select;

    if ((reduce == Reduce::Yes) &&
        (part_select->Base_expr()->UhdmType() == uhdmconstant) &&
        (part_select->Width_expr()->UhdmType() == uhdmconstant)) {
      bool invalidValue = false;
      result = reduceExpr(result, invalidValue, component, compileDesign,
                          instance, BadPathId, 0, pexpr, muteErrors);
    }
  }
  if (result != nullptr) {
    fC->populateCoreMembers(Constant_range, Constant_range, result);
  }
  return result;
}

uint64_t CompileHelper::Bits(const UHDM::any *typespec, bool &invalidValue,
                             DesignComponent *component,
                             CompileDesign *compileDesign, Reduce reduce,
                             ValuedComponentI *instance, PathId fileId,
                             uint32_t lineNumber, bool sizeMode) {
  if (loopDetected(fileId, lineNumber, compileDesign, instance)) {
    return 0;
  }
  if (m_checkForLoops) {
    m_stackLevel++;
  }
  if (typespec) {
    const std::string_view name = typespec->VpiName();
    if (name.find("::") != std::string::npos) {
      std::vector<std::string_view> res;
      StringUtils::tokenizeMulti(name, "::", res);
      if (res.size() > 1) {
        const std::string_view packName = res[0];
        Design *design = compileDesign->getCompiler()->getDesign();
        if (Package *pack = design->getPackage(packName)) {
          component = pack;
        }
      }
    }
  }

  UHDM::GetObjectFunctor getObjectFunctor =
      [&](std::string_view name, const any *inst,
          const any *pexpr) -> UHDM::any * {
    return getObject(name, component, compileDesign, instance, pexpr);
  };
  UHDM::GetObjectFunctor getValueFunctor =
      [&](std::string_view name, const any *inst,
          const any *pexpr) -> UHDM::any * {
    return (expr *)getValue(name, component, compileDesign, Reduce::Yes,
                            instance, fileId, lineNumber, (any *)pexpr, false);
  };
  UHDM::GetTaskFuncFunctor getTaskFuncFunctor =
      [&](std::string_view name, const any *inst) -> UHDM::task_func * {
    auto ret = getTaskFunc(name, component, compileDesign, instance, nullptr);
    return ret.first;
  };
  UHDM::GetObjectFunctor getTypespecFunctor =
      [&](std::string_view name, const any *inst,
          const any *pexpr) -> UHDM::any * {
    // A TYPE parameter: the type bound on the instance, never the component's
    // default (ExprEval asks for it when it folds a cast to that parameter).
    if (instance && isTypeParameterName(name, component, instance)) {
      if (const UHDM::typespec *bound =
              bindTypespec(name, instance, compileDesign->getSerializer()))
        return (UHDM::any *)bound;
    }
    if (UHDM::any *ts = getParamTypespec(name, component, compileDesign))
      return ts;
    // A `P[k]` element-select reduced from inside a GENERATE SCOPE reduces with
    // the gen-scope component, which does not carry the enclosing module's
    // localparams — so getParamTypespec above misses `P`.  Walk the instance
    // hierarchy's netlist param_assigns the same way getObject() resolves the
    // value, and return the parameter's DECLARED typespec (OpenTitan prim_count
    // instantiates prim_flop with `.ResetValue(ResetValues[k])` and reads
    // `cnt_d[k] = ... ResetValues[k]` in a `for (genvar k...)` loop).
    if (ModuleInstance *mi =
            valuedcomponenti_cast<ModuleInstance *>(instance)) {
      while (mi) {
        if (Netlist *nl = mi->getNetlist()) {
          if (nl->param_assigns()) {
            for (auto pa : *nl->param_assigns()) {
              if (pa->Lhs() && pa->Lhs()->VpiName() == name) {
                if (const UHDM::parameter *p =
                        any_cast<const UHDM::parameter *>(pa->Lhs())) {
                  if (const UHDM::ref_typespec *rt = p->Typespec())
                    return (UHDM::any *)rt->Actual_typespec();
                }
              }
            }
          }
        }
        mi = mi->getParent();
      }
    }
    return nullptr;
  };
  UHDM::ExprEval eval;
  eval.setGetObjectFunctor(getObjectFunctor);
  eval.setGetValueFunctor(getValueFunctor);
  eval.setGetTaskFuncFunctor(getTaskFuncFunctor);
  eval.setGetTypespecFunctor(getTypespecFunctor);
  if (m_exprEvalPlaceHolder == nullptr) {
    m_exprEvalPlaceHolder = compileDesign->getSerializer().MakeModule_inst();
    m_exprEvalPlaceHolder->Param_assigns(
        compileDesign->getSerializer().MakeParam_assignVec());
  } else {
    m_exprEvalPlaceHolder->Param_assigns()->erase(
        m_exprEvalPlaceHolder->Param_assigns()->begin(),
        m_exprEvalPlaceHolder->Param_assigns()->end());
  }
  // A struct whose members are typed by TYPE PARAMETERS is sized here with
  // the parameters' DEFAULTS: the struct typespec is built once, at
  // definition time, so its members point at `parameter type tag_t = logic`
  // (1 bit) no matter what the instance overrides them with.  CVA6's
  // hpdcache_mshr computes `$bits(mshr_entry_t)` that way and got 10 bits
  // instead of 57, mis-sizing the whole MSHR RAM (every ack field read out
  // of the wrong slice).  Substitute each member typed by a type parameter
  // with THIS instance's override before summing.
  if (typespec && (typespec->UhdmType() == uhdmstruct_typespec) && !sizeMode) {
    if (ModuleInstance *minst =
            valuedcomponenti_cast<ModuleInstance *>(instance)) {
      const struct_typespec *sts = (const struct_typespec *)typespec;
      // The instance's type-param override may not have its UHDM object
      // built yet at this point in elaboration; fall back to compiling the
      // override's declared type from the Parameter's own source node (the
      // same path ElaborationStep uses when uparam has no typespec).
      auto param_ts = [&](Parameter *p, DesignComponent *comp,
                          ValuedComponentI *ctx) -> const UHDM::typespec * {
        if (p == nullptr) return nullptr;
        if (any *up = p->getUhdmParam())
          if (type_parameter *tp = any_cast<type_parameter *>(up))
            if (const ref_typespec *rt = tp->Typespec())
              if (const UHDM::typespec *a = rt->Actual_typespec()) return a;
        if (p->getFileContent() && p->getNodeType())
          return compileTypespec(comp ? comp : component, p->getFileContent(),
                                 p->getNodeType(), compileDesign, Reduce::Yes,
                                 nullptr, ctx, false);
        return nullptr;
      };
      // Same declaration site => same type (clone_tree copies compare equal
      // here even when the pointers differ).
      auto same_decl = [](const UHDM::typespec *a,
                          const UHDM::typespec *b) -> bool {
        if (a == b) return true;
        if ((a == nullptr) || (b == nullptr)) return false;
        return (a->UhdmType() == b->UhdmType()) &&
               (a->VpiFile() == b->VpiFile()) &&
               (a->VpiLineNo() == b->VpiLineNo()) &&
               (a->VpiColumnNo() == b->VpiColumnNo()) &&
               (a->VpiEndLineNo() == b->VpiEndLineNo()) &&
               (a->VpiEndColumnNo() == b->VpiEndColumnNo());
      };
      // Each substitute is sized in the scope that DECLARES it, not here: its
      // range names that scope's parameters.  A relay (`.tag_t(tag_t)` where
      // tag_t is the relaying module's own type parameter) is followed up to
      // the module that declares the typedef.  Sized from memctrl instead,
      // `typedef logic [TW-1:0] tag_t` in the top read a same-named `TW` of an
      // intermediate module (its default), and CVA6's
      // `logic [HPDcacheCfg.tagWidth-1:0]` did not fold at all, so the
      // substitution was abandoned and `$bits(hpdcache_dir_entry_t)` fell
      // back to the 5-bit default again.
      struct Subst {
        const UHDM::typespec *def;
        const UHDM::typespec *ov;
        ModuleInstance *scope;
      };
      std::vector<Subst> subst;
      // The struct may have been DECLARED in an ancestor and handed down as
      // a type parameter -- HPDcache's `hpdcache_dir_entry_t` is a typedef of
      // hpdcache.sv whose `tag` member is typed by hpdcache's OWN
      // `parameter type hpdcache_tag_t = logic`, relayed through
      // hpdcache_ctrl to hpdcache_memctrl, which sizes its directory SRAMs
      // with `$bits(hpdcache_dir_entry_t)`.  memctrl's own type parameters
      // (even a same-named `hpdcache_tag_t`) are declared at OTHER source
      // sites and never matched the member, so the struct measured 1+1+1+1+1
      // = 5 instead of 48 and every directory entry was read back as a 5-bit
      // slice -- a cache that never hits.  Collect the overrides of every
      // ancestor instance too, nearest first, each compiled in the scope
      // that declares it.
      for (ModuleInstance *ai = minst; ai != nullptr; ai = ai->getParent()) {
        DesignComponent *aidef = ai->getDefinition();
        for (Parameter *p : ai->getTypeParams()) {
          // The override is declared in the PARENT's scope.
          ModuleInstance *apar = ai->getParent();
          ValuedComponentI *povr =
              apar ? (ValuedComponentI *)apar : (ValuedComponentI *)ai;
          const UHDM::typespec *ov =
              param_ts(p, apar ? apar->getDefinition() : aidef, povr);
          if (ov == nullptr) continue;
          const UHDM::typespec *def = nullptr;
          if (aidef)
            def = param_ts(aidef->getParameter(p->getName()), aidef, ai);
          if ((def != nullptr) && !same_decl(def, ov)) {
            ModuleInstance *scope = apar;
            const std::string_view ovName = ov->VpiName();
            while ((scope != nullptr) && (scope->getParent() != nullptr) &&
                   !ovName.empty()) {
              DesignComponent *sdef = scope->getDefinition();
              Parameter *sp = sdef ? sdef->getParameter(ovName) : nullptr;
              if ((sp == nullptr) || !sp->isTypeParam()) break;
              scope = scope->getParent();
            }
            subst.push_back({def, ov, scope});
          }
        }
      }
      if (!subst.empty() && (sts->Members() != nullptr)) {
        bool ok = true;
        bool any_subst = false;
        // Recurse into members that are structs themselves: a type parameter
        // can sit one struct deeper -- CVA6 hpdcache_ctrl's `rtab_entry_t` is
        // `{ hpdcache_req_x_t { hpdcache_req_t req; 3 flags }, way_t }`, and
        // only `way_t` was substituted, so hpdcache_rtab's
        // `$bits(rtab_entry_t)` came out 7 bits instead of 155.
        std::function<uint64_t(const struct_typespec *, int)> sumMembers =
            [&](const struct_typespec *st, int depth) -> uint64_t {
          uint64_t total = 0;
          if ((st->Members() == nullptr) || (depth > 16)) {
            ok = false;
            return 0;
          }
          for (typespec_member *memb : *st->Members()) {
            const UHDM::typespec *mt = nullptr;
            if (const ref_typespec *rt = memb->Typespec())
              mt = rt->Actual_typespec();
            if (mt == nullptr) {
              ok = false;
              return 0;
            }
            const UHDM::typespec *use = mt;
            ModuleInstance *useScope = nullptr;
            bool substituted = false;
            for (const auto &sub : subst) {
              if (same_decl(mt, sub.def)) {
                use = sub.ov;
                useScope = sub.scope;
                any_subst = true;
                substituted = true;
                break;
              }
            }
            uint64_t w = 0;
            if (!substituted && (mt->UhdmType() == uhdmstruct_typespec)) {
              w = sumMembers((const struct_typespec *)mt, depth + 1);
              if (!ok) return 0;
            } else {
              bool iv = false;
              // The evaluator's functors capture `component` / `instance` by
              // reference: point them at the declaring scope for this one
              // size.
              DesignComponent *savedComponent = component;
              ValuedComponentI *savedInstance = instance;
              if ((useScope != nullptr) &&
                  (useScope->getDefinition() != nullptr)) {
                component = useScope->getDefinition();
                instance = useScope;
              }
              w = eval.size(use, iv, m_exprEvalPlaceHolder, nullptr, true);
              component = savedComponent;
              instance = savedInstance;
              if (iv) w = 0;
            }
            if (w == 0) {
              ok = false;
              return 0;
            }
            total += w;
          }
          return total;
        };
        uint64_t total = sumMembers(sts, 0);
        if (ok && any_subst && (total > 0)) {
          if (m_checkForLoops) {
            m_stackLevel--;
          }
          return total;
        }
      }
    }
  }
  uint64_t size = eval.size(typespec, invalidValue, m_exprEvalPlaceHolder,
                            nullptr, !sizeMode);
  if (m_checkForLoops) {
    m_stackLevel--;
  }
  return size;
}

const typespec *getMemberTypespec(const typespec *tpss,
                                  const std::vector<std::string> &suffixes,
                                  uint32_t index) {
  const typespec *result = nullptr;
  if (tpss == nullptr) return result;
  if (tpss->UhdmType() == uhdmstruct_typespec) {
    const struct_typespec *ts = (const struct_typespec *)tpss;
    for (typespec_member *memb : *ts->Members()) {
      if (memb->VpiName() == suffixes[index]) {
        if (const UHDM::ref_typespec *rt = memb->Typespec()) {
          result = rt->Actual_typespec();
        }
        if (result && (index < (suffixes.size() - 1))) {
          if (result->UhdmType() == uhdmstruct_typespec) {
            result = getMemberTypespec(result, suffixes, index + 1);
          }
        }
        break;
      }
    }
  }
  return result;
}

// The interface instance an INTERFACE port of `inst` is bound to, found
// through the parent's instantiation: `.port(actual)` names an interface
// instance declared in the parent (or in one of its enclosing generate
// scopes), or one of the PARENT's own interface ports, followed up again.
static ModuleInstance *boundInterfaceInstance(
    ModuleInstance *inst, std::string_view portName, int32_t portIndex,
    const std::function<bool(const FileContent *, NodeId, ModuleInstance *,
                             int64_t &)> &evalIndex) {
  // A generate scope's definition is named `<module>.<block>`; a module
  // that merely CONTAINS a generate region also carries a gen-block id, so
  // that cannot be the test.
  auto isGenScope = [](ModuleInstance *mi) {
    DesignComponent *dc = mi->getDefinition();
    if (dc == nullptr) return false;
    std::string_view n = dc->getName();
    return n.find('.') != std::string_view::npos;
  };
  std::string port(portName);
  for (int32_t hop = 0; inst != nullptr && hop < 16; ++hop) {
    while (inst->getParent() && isGenScope(inst)) inst = inst->getParent();
    ModuleInstance *parent = inst->getParent();
    const FileContent *fC = inst->getFileContent();
    NodeId node = inst->getNodeId();
    if (parent == nullptr || fC == nullptr || !node) return nullptr;
    // The Hierarchical_instance of THIS instance (a Module_instantiation may
    // instantiate several).
    NodeId hier;
    if (fC->Type(node) == VObjectType::paHierarchical_instance) {
      hier = node;
    } else {
      for (NodeId h :
           fC->sl_collect_all(node, VObjectType::paHierarchical_instance)) {
        NodeId n = fC->sl_collect(h, VObjectType::paName_of_instance);
        if (n && fC->SymName(fC->Child(n)) == inst->getInstanceName()) {
          hier = h;
          break;
        }
      }
    }
    if (!hier) return nullptr;
    std::string actual;
    for (NodeId c :
         fC->sl_collect_all(hier, VObjectType::paNamed_port_connection)) {
      NodeId formal = fC->Child(c);
      if (!formal || fC->SymName(formal) != port) continue;
      if (NodeId e = fC->sl_collect(c, VObjectType::paExpression)) {
        if (NodeId id = fC->sl_collect(e, VObjectType::slStringConst))
          actual = fC->SymName(id);
        // `.port(arr[k])`: an ELEMENT of an interface array, whose instance
        // is named `arr[<k>]` (axis_pipeline_register's `link[i]` inside its
        // generate loop).  The index is evaluated where the instantiation
        // sits -- the scope that owns the genvar.
        if (!actual.empty())
          if (NodeId bs = fC->sl_collect(e, VObjectType::paBit_select))
            if (NodeId ix = fC->Child(bs)) {
              int64_t v = 0;
              if (!evalIndex(fC, ix, inst->getParent(), v)) return nullptr;
              actual.append("[").append(std::to_string(v)).append("]");
            }
      }
      break;
    }
    if (actual.empty() && portIndex >= 0) {
      std::vector<NodeId> ord =
          fC->sl_collect_all(hier, VObjectType::paOrdered_port_connection);
      if (portIndex < (int32_t)ord.size())
        if (NodeId id =
                fC->sl_collect(ord[portIndex], VObjectType::slStringConst))
          actual = fC->SymName(id);
    }
    if (actual.empty()) return nullptr;
    // Pass-through: the actual is one of the parent's own interface ports.
    // Tested FIRST: elaboration also gives the parent a child instance named
    // after each of its interface PORTS (`work@dut.u_mid.inp`), which carries
    // none of the bound instance's type-parameter overrides, so stopping
    // there measured a `user_t` member at the interface's default type.
    ModuleInstance *mod = parent;
    while (mod->getParent() && isGenScope(mod)) mod = mod->getParent();
    DesignComponent *pdef = mod->getDefinition();
    if (pdef == nullptr) return nullptr;
    int32_t idx = 0, found = -1;
    for (Signal *ps : pdef->getPorts()) {
      if (ps->getName() == actual && ps->isInterface()) {
        found = idx;
        break;
      }
      ++idx;
    }
    if (found < 0) {
      // An interface instance of that name in the parent or an enclosing
      // generate scope.
      for (ModuleInstance *p = parent; p != nullptr; p = p->getParent()) {
        if (ModuleInstance *c = p->getChildByName(actual)) {
          if (valuedcomponenti_cast<const ModuleDefinition *>(
                  c->getDefinition()))
            return c;
        }
        if (!isGenScope(p)) break;
      }
      return nullptr;
    }
    inst = mod;
    port = actual;
    portIndex = found;
  }
  return nullptr;
}

const typespec *CompileHelper::boundInterfaceMemberTypespec_(
    Signal *port, const std::vector<std::string> &members,
    CompileDesign *compileDesign, Reduce reduce, ValuedComponentI *instance) {
  ModuleInstance *inst = valuedcomponenti_cast<ModuleInstance *>(instance);
  if (inst == nullptr || members.empty()) return nullptr;
  int32_t portIndex = -1;
  {
    ModuleInstance *mod = inst;
    while (mod->getParent() && mod->getDefinition() &&
           mod->getDefinition()->getName().find('.') != std::string_view::npos)
      mod = mod->getParent();
    if (DesignComponent *def = mod->getDefinition()) {
      int32_t i = 0;
      for (Signal *ps : def->getPorts()) {
        if (ps == port || ps->getName() == port->getName()) {
          portIndex = i;
          break;
        }
        ++i;
      }
    }
  }
  auto evalIndex = [&](const FileContent *fC, NodeId ix, ModuleInstance *scope,
                       int64_t &v) -> bool {
    if (scope == nullptr) return false;
    expr *e =
        (expr *)compileExpression(scope->getDefinition(), fC, ix, compileDesign,
                                  Reduce::Yes, nullptr, scope, true);
    if (e == nullptr || e->UhdmType() != uhdmconstant) return false;
    bool invalid = false;
    UHDM::ExprEval eval;
    v = eval.get_value(invalid, e);
    return !invalid;
  };
  ModuleInstance *iface =
      boundInterfaceInstance(inst, port->getName(), portIndex, evalIndex);
  if (iface == nullptr) return nullptr;
  DesignComponent *idef = iface->getDefinition();
  if (idef == nullptr) return nullptr;
  Signal *msig = nullptr;
  for (Signal *s : idef->getSignals()) {
    if (s->getName() == members[0]) {
      msig = s;
      break;
    }
  }
  if (msig == nullptr) return nullptr;
  const FileContent *mfC = msig->getFileContent();
  const typespec *result = nullptr;
  NodeId tid = msig->getTypeSpecId();
  // A member declared over a TYPE PARAMETER of the interface (`user_t
  // tuser;` with `axis_if #(.user_t(dpe_tuser_t)) b`): compileTypespec
  // resolves the name in the interface DEFINITION, where it is still the
  // declared default (`logic`, one bit).  Take the instance's binding: the
  // override is recorded on the interface instance and compiled in the scope
  // that wrote it, its parent.
  if (tid && mfC->Type(tid) == VObjectType::slStringConst) {
    const std::string_view tname = mfC->SymName(tid);
    for (Parameter *tp : iface->getTypeParams()) {
      if (tp->getName() != tname) continue;
      if (const type_parameter *utp =
              any_cast<const type_parameter *>(tp->getUhdmParam()))
        if (const UHDM::ref_typespec *rt = utp->Typespec())
          result = rt->Actual_typespec();
      if (result == nullptr && tp->getNodeType()) {
        ModuleInstance *scope = iface->getParent() ? iface->getParent() : iface;
        DesignComponent *sdef =
            scope->getDefinition() ? scope->getDefinition() : idef;
        result = compileTypespec(sdef, tp->getFileContent(), tp->getNodeType(),
                                 compileDesign, reduce, nullptr, scope, true);
      }
      break;
    }
  }
  if (result != nullptr) {
  } else if (tid) {
    result = compileTypespec(idef, mfC, tid, compileDesign, reduce, nullptr,
                             iface, true);
  } else if (NodeId pd = msig->getPackedDimension()) {
    if (mfC->Type(pd) != VObjectType::sl_INVALID_)
      result = compileTypespec(idef, mfC, mfC->Parent(pd), compileDesign,
                               reduce, nullptr, iface, false);
  }
  if (result == nullptr) return nullptr;
  // An unpacked member has no single packed width to report here.
  if (NodeId ud = msig->getUnpackedDimension())
    if (mfC->Type(ud) != VObjectType::sl_INVALID_) return nullptr;
  if (members.size() > 1) result = getMemberTypespec(result, members, 1);
  return result;
}

const typespec *CompileHelper::getTypespec(DesignComponent *component,
                                           const FileContent *fC, NodeId id,
                                           CompileDesign *compileDesign,
                                           Reduce reduce,
                                           ValuedComponentI *instance,
                                           bool muteErrors) {
  if (loopDetected(fC->getFileId(), fC->Line(id), compileDesign, instance)) {
    return nullptr;
  }
  UHDM::Serializer &s = compileDesign->getSerializer();
  const DataType *dtype = nullptr;
  const typespec *result = nullptr;
  std::string basename;
  std::vector<std::string> suffixnames;
  // The typespec a TYPE PARAMETER of the instance is bound to, or nullptr
  // when there is no instance binding by that name (the parameter keeps its
  // default, or this is a definition-time compile).  The instantiating
  // instance's binding lives in its getTypeParams() from design elaboration
  // on, while the netlist param_assigns are only built by the later netlist
  // elaboration.
  auto boundTypeParamTypespec = [&](std::string_view name) -> const typespec * {
    ModuleInstance *inst = valuedcomponenti_cast<ModuleInstance *>(instance);
    if (inst == nullptr) return nullptr;
    // A GENERATE scope's instance binds no parameters of its own: the type
    // parameter belongs to the enclosing module instance.  Step out of
    // generate scopes only (never across a module boundary).  common_cells
    // id_queue's `for (genvar j = 0; j < $bits(data_t); j++)` nested in
    // `gen_lookup[i]` otherwise elaborated ZERO iterations, leaving every
    // exists_match_bits undriven (cheshire axi_riscv_lrsc).
    bool leftGenScope = false;
    while (inst->getTypeParams().empty() && inst->getParent()) {
      const ModuleDefinition *md =
          valuedcomponenti_cast<const ModuleDefinition *>(
              inst->getDefinition());
      if (md == nullptr || !md->getGenBlockId()) break;
      inst = inst->getParent();
      leftGenScope = true;
    }
    // Out of a generate scope, an UNBOUND type parameter keeps the enclosing
    // module's declared default: the generate scope's own definition (the
    // `component` the caller resolves against) does not declare it.
    auto enclosingDefault = [&]() -> const typespec * {
      if (!leftGenScope) return nullptr;
      if (DesignComponent *dc = inst->getDefinition()) {
        if (Parameter *p = dc->getParameter(name)) {
          if (const type_parameter *utp =
                  any_cast<const type_parameter *>(p->getUhdmParam())) {
            if (const UHDM::ref_typespec *rt = utp->Typespec())
              return rt->Actual_typespec();
          }
        }
      }
      return nullptr;
    };
    for (Parameter *tp : inst->getTypeParams()) {
      if (tp->getName() != name) continue;
      const typespec *bound = nullptr;
      if (const type_parameter *utp =
              any_cast<const type_parameter *>(tp->getUhdmParam())) {
        if (const UHDM::ref_typespec *rt = utp->Typespec()) {
          bound = rt->Actual_typespec();
        }
      }
      if (bound == nullptr && tp->getNodeType() &&
          !loopDetected(fC->getFileId(), fC->Line(id), compileDesign,
                        instance)) {
        // A RELAYED binding (`.id_t(id_t)` through several instance
        // levels, axi_burst_splitter -> gran -> ax_chan -> counters):
        // the UHDM type_parameter is not materialized yet at this level.
        // Compile the parameter's own type node in the PARENT instance,
        // as elabTypeParameter_ does, which recurses up the relay.
        ModuleInstance *parent = inst;
        if (ModuleInstance *pinst = inst->getParent()) parent = pinst;
        bound =
            compileTypespec(component, tp->getFileContent(), tp->getNodeType(),
                            compileDesign, Reduce::Yes, nullptr, parent, true);
      }
      return bound;
    }
    return enclosingDefault();
  };
  switch (fC->Type(id)) {
    case VObjectType::paIntegerAtomType_Byte: {
      result = s.MakeByte_typespec();
      break;
    }
    case VObjectType::paIntegerAtomType_Int: {
      result = s.MakeInt_typespec();
      break;
    }
    case VObjectType::paIntegerAtomType_Integer: {
      result = s.MakeInteger_typespec();
      break;
    }
    case VObjectType::paIntegerAtomType_LongInt: {
      result = s.MakeLong_int_typespec();
      break;
    }
    case VObjectType::paIntegerAtomType_Shortint: {
      result = s.MakeShort_int_typespec();
      break;
    }
    case VObjectType::paIntegerAtomType_Time: {
      result = s.MakeTime_typespec();
      break;
    }
    case VObjectType::slStringConst: {
      basename = fC->SymName(id);
      NodeId suffix = fC->Sibling(id);
      while (suffix && (fC->Type(suffix) == VObjectType::slStringConst)) {
        suffixnames.emplace_back(fC->SymName(suffix));
        suffix = fC->Sibling(suffix);
      }
      break;
    }
    case VObjectType::paComplex_func_call: {
      UHDM::any *exp =
          compileExpression(component, fC, fC->Parent(id), compileDesign,
                            reduce, nullptr, instance, false);
      if (exp) {
        if (exp->UhdmType() == uhdmhier_path) {
          bool invalidValue = false;
          result = (typespec *)decodeHierPath(
              (hier_path *)exp, invalidValue, component, compileDesign, reduce,
              instance, fC->getFileId(), fC->Line(id), nullptr, muteErrors,
              true);
          if (result == nullptr) {
            // `apb_req_i.paddr` where `apb_req_i` is a signal declared over a
            // TYPE PARAMETER: the hier_path decode binds the base through the
            // definition, where the parameter is still at its DEFAULT, and
            // finds no such member.  A path of plain names is a signal plus
            // member names: hand them to the signal lookup below, which
            // sizes the signal through the instance's type-parameter binding
            // and then descends the members.
            hier_path *path = (hier_path *)exp;
            bool plain = path->Path_elems() && !path->Path_elems()->empty();
            if (plain)
              for (any *el : *path->Path_elems())
                if (el->UhdmType() != uhdmref_obj) plain = false;
            if (plain) {
              basename = path->Path_elems()->front()->VpiName();
              for (size_t k = 1; k < path->Path_elems()->size(); k++)
                suffixnames.emplace_back(path->Path_elems()->at(k)->VpiName());
            }
          }
        } else if (exp->UhdmType() == uhdmbit_select) {
          bit_select *select = (bit_select *)exp;
          basename = select->VpiName();
        } else if (exp->UhdmType() == uhdmref_obj) {
          basename = exp->VpiName();
          if (basename.find("::") != std::string::npos) {
            std::vector<std::string_view> res;
            StringUtils::tokenizeMulti(basename, "::", res);
            if (res.size() > 1) {
              const std::string_view packName = res[0];
              const std::string_view typeName = res[1];
              Package *p =
                  compileDesign->getCompiler()->getDesign()->getPackage(
                      packName);
              if (p) {
                dtype = p->getDataType(typeName);
              }
            }
          }
        } else if (exp->UhdmType() == uhdmvar_select) {
          var_select *select = (var_select *)exp;
          basename = select->VpiName();
        } else {
          basename = exp->VpiName();
        }
      }
      break;
    }
    case VObjectType::paIntVec_TypeLogic:
    case VObjectType::paIntVec_TypeBit:
    case VObjectType::paIntVec_TypeReg: {
      // A vector type keyword followed by packed dimensions -- the data-type
      // argument of `$bits(logic [31:0])` / `$bits(bit [3:0][7:0])` -- was a
      // bare 1-bit typespec here, so those folded to 1 (a typedef'd or named
      // argument went through compileTypespec and was right).  Let
      // compileTypespec build the ranged typespec when a dimension follows.
      NodeId Packed_dimension = fC->Sibling(id);
      if (Packed_dimension &&
          fC->Type(Packed_dimension) == VObjectType::paPacked_dimension) {
        result = compileTypespec(component, fC, id, compileDesign, reduce,
                                 nullptr, instance, /*isVariable=*/false);
        break;
      }
      result = (fC->Type(id) == VObjectType::paIntVec_TypeBit)
                   ? static_cast<typespec *>(s.MakeBit_typespec())
                   : static_cast<typespec *>(s.MakeLogic_typespec());
      break;
    }
    case VObjectType::paClass_scope: {
      NodeId Class_type = fC->Child(id);
      NodeId Class_type_name = fC->Child(Class_type);
      NodeId Class_scope_name = fC->Sibling(id);
      basename.assign(fC->SymName(Class_type_name))
          .append("::")
          .append(fC->SymName(Class_scope_name));
      Package *p = compileDesign->getCompiler()->getDesign()->getPackage(
          fC->SymName(Class_type_name));
      if (p) {
        dtype = p->getDataType(fC->SymName(Class_scope_name));
      } else {
      }
      break;
    }
    case VObjectType::paPackage_scope: {
      const std::string_view packageName = fC->SymName(fC->Child(id));
      const std::string_view n = fC->SymName(fC->Sibling(id));
      basename.assign(packageName).append("::").append(n);
      Package *p =
          compileDesign->getCompiler()->getDesign()->getPackage(packageName);
      if (p) {
        dtype = p->getDataType(n);
      }
      break;
    }
    default:
      break;
  }

  if (dtype == nullptr) {
    if (component) dtype = component->getDataType(basename);
  }
  if ((dtype == nullptr) && component) {
    Signal *sig = nullptr;
    for (auto s : component->getPorts()) {
      if (s->getName() == basename) {
        sig = s;
        break;
      }
    }
    if (sig == nullptr) {
      for (auto s : component->getSignals()) {
        if (s->getName() == basename) {
          sig = s;
          break;
        }
      }
    }
    // `$bits(port.member)` where `port` is an INTERFACE port
    // (wireguard-fpga axis_async_fifo_adapter:
    //   localparam int S_KEEP_WIDTH = $bits(s_axis.tkeep);
    // with `axis_if.s_axis s_axis` and `logic [KEEP_W-1:0] tkeep` in axis_if).
    // The member's width is the BOUND interface instance's: under an
    // elaborated instance, follow the port's actual in the parent's
    // instantiation to that interface instance and compile the member's type
    // with ITS parameters.  Unfolded, the call stayed in every parameter built
    // on it -- including the overrides of interface instances declared in the
    // same module -- and the reader, left to evaluate it in the wrong scope,
    // recursed without end (uhdm2rtlil #1921).
    if (sig && sig->isInterface() && !suffixnames.empty()) {
      if (const typespec *bt = boundInterfaceMemberTypespec_(
              sig, suffixnames, compileDesign, reduce, instance))
        return bt;
    }
    if (sig) {
      if (NodeId sigTypeId = sig->getTypeSpecId()) {
        // A signal declared over a TYPE PARAMETER (`input apb_req_t
        // apb_req_i` under `parameter type apb_req_t = logic`): compiling
        // the type NAME in the definition yields the parameter's DEFAULT, so
        // `$bits(apb_req_i)` folded to 1 and `$bits(apb_req_i.paddr)` found
        // no member at all -- and a module-level
        // `localparam cfg_t Cfg = pkg::default_cfg($bits(apb_req_i.paddr),
        // ...)` (cheshire apb_uart_wrap) stayed an unfolded function call,
        // leaving every width written over `Cfg.*` at one bit.  Under an
        // elaborated instance the binding is known: size that.
        if (fC->Type(sigTypeId) == VObjectType::slStringConst)
          result = boundTypeParamTypespec(fC->SymName(sigTypeId));
        if (result == nullptr)
          result = compileTypespec(component, fC, sigTypeId, compileDesign,
                                   reduce, nullptr, instance, true);
        NodeId Unpacked_dimension = sig->getUnpackedDimension();
        if (fC->Type(Unpacked_dimension) != VObjectType::sl_INVALID_) {
          array_typespec *array = s.MakeArray_typespec();
          int32_t size;
          if (VectorOfrange *ranges = compileRanges(
                  component, fC, Unpacked_dimension, compileDesign, reduce,
                  nullptr, instance, size, false)) {
            array->Ranges(ranges);
          }
          ref_typespec *rt = s.MakeRef_typespec();
          rt->VpiParent(array);
          rt->Actual_typespec(const_cast<UHDM::typespec *>(result));
          array->Elem_typespec(rt);
          fC->populateCoreMembers(
              sigTypeId, Unpacked_dimension ? Unpacked_dimension : sigTypeId,
              array);
          result = array;
        }
      } else {
        NodeId Packed_dimension = sig->getPackedDimension();
        if (fC->Type(Packed_dimension) != VObjectType::sl_INVALID_) {
          NodeId DataType = fC->Parent(Packed_dimension);
          result = compileTypespec(component, fC, DataType, compileDesign,
                                   reduce, nullptr, instance, false);
        }
        NodeId Unpacked_dimension = sig->getUnpackedDimension();
        if (fC->Type(Unpacked_dimension) != VObjectType::sl_INVALID_) {
          array_typespec *array = s.MakeArray_typespec();
          int32_t size;
          if (VectorOfrange *ranges = compileRanges(
                  component, fC, Unpacked_dimension, compileDesign, reduce,
                  nullptr, instance, size, false)) {
            array->Ranges(ranges);
          }
          if (result == nullptr) {
            result =
                compileBuiltinTypespec(component, fC, sig->getNodeId(),
                                       sig->getType(), compileDesign, nullptr);
          }
          ref_typespec *rt = s.MakeRef_typespec();
          rt->VpiParent(array);
          rt->Actual_typespec(const_cast<UHDM::typespec *>(result));
          array->Elem_typespec(rt);
          result = array;
        }
      }
    }
  }
  while (dtype) {
    const TypeDef *typed = datatype_cast<const TypeDef *>(dtype);
    if (typed) {
      const DataType *dt = typed->getDataType();
      if (const Enum *en = datatype_cast<const Enum *>(dt)) {
        result = en->getTypespec();
        break;
      }
      if (const Struct *st = datatype_cast<const Struct *>(dt)) {
        result = st->getTypespec();
        if (!suffixnames.empty()) {
          result = getMemberTypespec(result, suffixnames, 0);
        }
        break;
      }
      if (const Union *un = datatype_cast<const Union *>(dt)) {
        result = un->getTypespec();
        break;
      }
      if (const SimpleType *sit = datatype_cast<const SimpleType *>(dt)) {
        result = sit->getTypespec();
        break;
      }
    }
    dtype = dtype->getDefinition();
  }

  if (result == nullptr) {
    if (ModuleInstance *inst =
            valuedcomponenti_cast<ModuleInstance *>(instance)) {
      // A bare TYPE PARAMETER name (`$bits(id_t)` written as a child's
      // parameter override actual, PULP axi_burst_splitter ->
      // common_cells id_queue): the instantiating instance's binding lives
      // in its getTypeParams() from design elaboration on, while the
      // netlist param_assigns consulted below are only built by the later
      // netlist elaboration.  Evaluated at override time, the name resolved
      // to nothing, `$bits` stayed an unfolded call, the child's IdWidth
      // never became a constant and every generate loop bounded by it
      // elaborated zero iterations.
      if (const typespec *bound = boundTypeParamTypespec(basename)) {
        result = suffixnames.empty() ? bound
                                     : getMemberTypespec(bound, suffixnames, 0);
      }
      // A type parameter that keeps its DEFAULT, and whose default depends
      // on a value parameter of the same module (`parameter type id_t =
      // logic [IdWidth-1:0]` in axi_burst_splitter_gran_counters, IdWidth
      // overridden by the parent): no binding exists on the instance, and
      // the netlist param_assigns consulted below are not built yet when
      // an override actual such as `.IdWidth($bits(id_t))` is evaluated.
      // Compile the default type node against THIS instance.
      if (result == nullptr && component) {
        if (Parameter *dp = component->getParameter(basename)) {
          if (dp->isTypeParam() && dp->getNodeType() &&
              !loopDetected(fC->getFileId(), fC->Line(id), compileDesign,
                            instance)) {
            if (const typespec *def = compileTypespec(
                    component, dp->getFileContent(), dp->getNodeType(),
                    compileDesign, Reduce::Yes, nullptr, instance, true)) {
              result = suffixnames.empty()
                           ? def
                           : getMemberTypespec(def, suffixnames, 0);
            }
          }
        }
      }
    }
  }
  if (result == nullptr) {
    if (ModuleInstance *inst =
            valuedcomponenti_cast<ModuleInstance *>(instance)) {
      if (Netlist *netlist = inst->getNetlist()) {
        if (netlist->ports()) {
          for (port *p : *netlist->ports()) {
            if (p->VpiName() == basename) {
              const typespec *tps = nullptr;
              if (const UHDM::ref_typespec *rt = p->Typespec()) {
                tps = rt->Actual_typespec();
              }
              if (!suffixnames.empty()) {
                result = getMemberTypespec(tps, suffixnames, 0);
              }
            }
            if (result) break;
          }
        }
        if (netlist->param_assigns()) {
          for (param_assign *pass : *netlist->param_assigns()) {
            const any *param = pass->Lhs();
            if (param->VpiName() == basename) {
              if (param->UhdmType() == uhdmparameter) {
                parameter *p = (parameter *)param;
                if (const UHDM::ref_typespec *rt = p->Typespec()) {
                  result = rt->Actual_typespec();
                }
              } else {
                type_parameter *p = (type_parameter *)param;
                if (const UHDM::ref_typespec *rt = p->Typespec()) {
                  result = rt->Actual_typespec();
                }
              }
              break;
            }
          }
        }
      }
    }
  } else {
    if (!suffixnames.empty()) {
      result = getMemberTypespec(result, suffixnames, 0);
    }
  }
  return result;
}

UHDM::any *CompileHelper::compileBits(
    DesignComponent *component, const FileContent *fC, NodeId List_of_arguments,
    CompileDesign *compileDesign, Reduce reduce, UHDM::any *pexpr,
    ValuedComponentI *instance, bool sizeMode, bool muteErrors) {
  UHDM::Serializer &s = compileDesign->getSerializer();
  UHDM::any *result = nullptr;
  NodeId Expression = List_of_arguments;
  // `$bits(struct packed { int x; shortint y; })`: an ANONYMOUS struct /
  // union type argument.  Its children were walked as expressions, one
  // "Unsupported expression" per keyword and member (ivtest bits3).  Compile
  // the type and size it: it is fully specified, so the call folds.
  if (!sizeMode && fC->Type(Expression) == VObjectType::paData_type &&
      fC->Type(fC->Child(Expression)) == VObjectType::paStruct_union) {
    if (UHDM::typespec *sts =
            compileTypespec(component, fC, Expression, compileDesign,
                            Reduce::Yes, pexpr, instance, false)) {
      bool inv = false;
      uint64_t sbits =
          Bits(sts, inv, component, compileDesign, Reduce::Yes, instance,
               fC->getFileId(Expression), fC->Line(Expression), false);
      if (!inv) {
        UHDM::constant *c = s.MakeConstant();
        c->VpiValue("UINT:" + std::to_string(sbits));
        c->VpiDecompile(std::to_string(sbits));
        c->VpiConstType(vpiUIntConst);
        c->VpiSize(64);
        fC->populateCoreMembers(Expression, Expression, c);
        c->VpiParent(pexpr);
        return c;
      }
    }
  }
  if (fC->Type(Expression) == VObjectType::paList_of_arguments) {
    Expression = fC->Child(Expression);
  } else if (fC->Type(Expression) == VObjectType::paData_type) {
    Expression = fC->Child(Expression);
  }
  NodeId typeSpecId;
  uint64_t bits = 0;
  bool invalidValue = false;
  const typespec *tps = nullptr;
  const any *exp = nullptr;
  // `$bits(arr[idx].member)`, `$bits(s.f)`, `$bits(x[hi:lo])`: a SELECTED or
  // hierarchical primary.  Sizing the first identifier's typespec sizes the
  // wrong object (OpenTitan kmac_app's `$bits(app_i[app_id].strb)` folded to
  // the whole 140-bit app_req_t instead of the 8-bit strb member, so its
  // strb->byte-mask loop ran 140 times); size the compiled expression instead,
  // or leave the call symbolic when that cannot be evaluated.
  bool selectedPrimary = false;
  NodeId selPrimFirst;
  switch (fC->Type(Expression)) {
    case VObjectType::paIntegerAtomType_Byte:
    case VObjectType::paIntegerAtomType_Int:
    case VObjectType::paIntegerAtomType_Integer:
    case VObjectType::paIntegerAtomType_LongInt:
    case VObjectType::paIntegerAtomType_Shortint:
    case VObjectType::paIntegerAtomType_Time:
    case VObjectType::paIntVec_TypeLogic:
    case VObjectType::paIntVec_TypeBit:
    case VObjectType::paIntVec_TypeReg:
      typeSpecId = Expression;
      break;
    default: {
      NodeId Primary = fC->Child(Expression);
      NodeId Primary_literal = fC->Child(Primary);
      if (fC->Type(Primary_literal) == VObjectType::paConcatenation) {
        NodeId ConcatExpression = fC->Child(Primary_literal);
        while (ConcatExpression) {
          NodeId Primary = fC->Child(ConcatExpression);
          NodeId Primary_literal = fC->Child(Primary);
          NodeId StringConst = fC->Child(Primary_literal);
          typeSpecId = StringConst;
          tps = getTypespec(component, fC, typeSpecId, compileDesign, reduce,
                            instance);
          if (m_elabMode && (reduce == Reduce::No) && tps) {
            UHDM::ExprEval eval;
            if (eval.isFullySpecified(tps)) {
              reduce = Reduce::Yes;
            }
          }
          if ((reduce == Reduce::Yes) && tps)
            bits += Bits(tps, invalidValue, component, compileDesign, reduce,
                         instance, fC->getFileId(typeSpecId),
                         fC->Line(typeSpecId), sizeMode);
          ConcatExpression = fC->Sibling(ConcatExpression);
        }
      } else if (fC->Type(Primary_literal) ==
                 VObjectType::paComplex_func_call) {
        typeSpecId = Primary_literal;
        // A selected / hierarchical name (`arr[idx].member`, `s.f[7:4]`)
        // parses as a Complex_func_call whose children are the identifier
        // followed by index expressions, member names and Select nodes — a
        // real call carries a List_of_arguments instead.
        NodeId first = fC->Child(Primary_literal);
        bool has_args = false, has_select = false;
        for (NodeId sib = fC->Sibling(first); sib; sib = fC->Sibling(sib)) {
          VObjectType t = fC->Type(sib);
          if (t == VObjectType::paList_of_arguments) has_args = true;
          if (t == VObjectType::paSelect ||
              t == VObjectType::paConstant_select ||
              t == VObjectType::paBit_select ||
              t == VObjectType::paConstant_bit_select ||
              t == VObjectType::paConstant_expression ||
              t == VObjectType::slStringConst)
            has_select = true;
        }
        if (has_select && !has_args &&
            fC->Type(first) == VObjectType::slStringConst) {
          selectedPrimary = true;
          selPrimFirst = first;
        }
      } else {
        NodeId StringConst = fC->Child(Primary_literal);
        typeSpecId = StringConst;
        if (fC->Sibling(StringConst) ||
            fC->Type(StringConst) == VObjectType::paHierarchical_identifier) {
          selectedPrimary = true;
          selPrimFirst = StringConst;
          if (fC->Type(StringConst) == VObjectType::paHierarchical_identifier)
            selPrimFirst = fC->Child(StringConst);
        }
      }
    }
  }

  // `$bits(v)` where v's declared type is a TYPE PARAMETER must NOT be folded
  // here: at definition-compile time the parameter has no binding yet, so
  // getTypespec() returns its DEFAULT (`parameter type T = logic` -> 1 bit) and
  // the query freezes at 1 for every instantiation.  CVA6 cva6_rvfi_probes
  // gates its whole output on
  //     if ($bits(rvfi_probes_o.instr) == $bits(instr)) rvfi_probes_o.instr =
  //     instr;
  // which became `1204 == 1`, leaving the 6974-bit output stuck at '0.  Leaving
  // the sys_func_call unevaluated defers the query to elaboration, where the
  // type parameter is bound.
  bool unbound_type_param_arg = false;
  if (component && typeSpecId &&
      (fC->Type(typeSpecId) == VObjectType::slStringConst)) {
    const std::string_view argName = fC->SymName(typeSpecId);
    Signal *asig = nullptr;
    for (auto sg : component->getPorts())
      if (sg->getName() == argName) {
        asig = sg;
        break;
      }
    if (asig == nullptr)
      for (auto sg : component->getSignals())
        if (sg->getName() == argName) {
          asig = sg;
          break;
        }
    if (asig) {
      if (NodeId tid = asig->getTypeSpecId()) {
        if (fC->Type(tid) == VObjectType::slStringConst) {
          const std::string_view tname = fC->SymName(tid);
          if (UHDM::VectorOfany *params = component->getParameters()) {
            for (any *param : *params) {
              if ((param->UhdmType() == uhdmtype_parameter) &&
                  (param->VpiName() == tname)) {
                unbound_type_param_arg = true;
                break;
              }
            }
          }
          // Under an elaborated instance that BINDS the type parameter the
          // argument is sizable: getTypespec() resolves the signal's type
          // through that binding (module-level `localparam ... =
          // f($bits(port_of_type_param_type))`, cheshire apb_uart_wrap).
          if (unbound_type_param_arg) {
            if (ModuleInstance *mi =
                    valuedcomponenti_cast<ModuleInstance *>(instance)) {
              for (Parameter *tp : mi->getTypeParams()) {
                if (tp->getName() == tname) {
                  unbound_type_param_arg = false;
                  break;
                }
              }
            }
          }
        }
      }
    }
  }

  if (selectedPrimary) {
    // A selected primary.  getTypespec() on the whole selected name resolves
    // `x.member` chains, but (a) stops at the element struct when the base is
    // INDEX-selected (`app_i[app_id].strb` on a packed array of structs sized
    // as the whole 140-bit struct), (b) ignores a trailing part-select
    // (`s.data[7:4]`), (c) sizes a trailing element select of a multi-range
    // member as the whole member (`keymgr_key_i.key[0]`).  Correct those from
    // the PARSE TREE (no compileExpression() of the argument: the hier_path
    // it would leave in the model is bound at elaboration and reported as
    // unresolved).  Not sizable -> the symbolic $bits/$size call.
    if (m_elabMode || (reduce == Reduce::Yes)) {
      // Errors muted: an index-selected base (`rom_digest_i[k].data` with a
      // genvar `k`, OpenTitan keymgr_input_checks' `$bits(...)` parameter
      // override) does not decode as a whole hierarchical path, and the
      // parse-tree walk below sizes the member from the base typespec
      // instead.  Reporting the failed decode here was a spurious
      // UHDM_UNRESOLVED_HIER_PATH on a correctly sized `$bits`.
      const typespec *cur = getTypespec(component, fC, typeSpecId,
                                        compileDesign, reduce, instance,
                                        /*muteErrors=*/true);
      auto member_of = [](const typespec *t,
                          std::string_view n) -> const typespec * {
        if (const struct_typespec *st = any_cast<const struct_typespec *>(t))
          if (st->Members())
            for (typespec_member *m : *st->Members())
              if (m->VpiName() == n)
                return m->Typespec() ? m->Typespec()->Actual_typespec()
                                     : nullptr;
        return nullptr;
      };
      auto elem_of = [](const typespec *t) -> const typespec * {
        if (const packed_array_typespec *pa =
                any_cast<const packed_array_typespec *>(t))
          return pa->Elem_typespec() ? pa->Elem_typespec()->Actual_typespec()
                                     : nullptr;
        if (const array_typespec *at = any_cast<const array_typespec *>(t))
          return at->Elem_typespec() ? at->Elem_typespec()->Actual_typespec()
                                     : nullptr;
        return nullptr;
      };
      auto const_val = [&](NodeId n, int64_t &v) -> bool {
        UHDM::any *e = compileExpression(component, fC, n, compileDesign,
                                         Reduce::Yes, pexpr, instance, true);
        if (const constant *c = any_cast<const constant *>(e)) {
          bool inv = false;
          UHDM::ExprEval eval;
          v = eval.get_value(inv, c);
          return !inv;
        }
        return false;
      };
      // Bits of `t` with `strip` outer ranges removed, ONE dimension per
      // select, outermost first: the unpacked ranges of an array_typespec
      // (`arr_a[1][1]` on `bit [7:0][31:0] arr_a [1:5][1:10]` consumes [1:5]
      // then [1:10] and lands on the 256-bit element), then the element
      // type's own ranges.  An explicit element type is entered only once
      // every range of the enclosing type has been consumed -- stepping into
      // it at the first select skipped the remaining unpacked extents.
      auto range_extent = [&](range *r, uint64_t &outer) -> bool {
        bool inv = false;
        UHDM::ExprEval eval;
        int64_t l = eval.get_value(
            inv, reduceExpr(r->Left_expr(), inv, component, compileDesign,
                            instance, fC->getFileId(typeSpecId),
                            fC->Line(typeSpecId), pexpr, muteErrors));
        int64_t r2 = eval.get_value(
            inv, reduceExpr(r->Right_expr(), inv, component, compileDesign,
                            instance, fC->getFileId(typeSpecId),
                            fC->Line(typeSpecId), pexpr, muteErrors));
        outer = (uint64_t)((l > r2) ? (l - r2) : (r2 - l)) + 1;
        return !inv && outer != 0;
      };
      auto bits_stripped = [&](const typespec *t, int strip) -> uint64_t {
        uint64_t total =
            Bits(t, invalidValue, component, compileDesign, reduce, instance,
                 fC->getFileId(typeSpecId), fC->Line(typeSpecId), sizeMode);
        if (strip == 0 || invalidValue) return total;
        int ri = 0;  // next range of `t` to consume
        for (int i = 0; i < strip; i++) {
          VectorOfrange *ranges = nullptr;
          if (const array_typespec *at = any_cast<const array_typespec *>(t))
            ranges = at->Ranges();
          else if (const packed_array_typespec *pt =
                       any_cast<const packed_array_typespec *>(t))
            ranges = pt->Ranges();
          else if (const logic_typespec *lt =
                       any_cast<const logic_typespec *>(t))
            ranges = lt->Ranges();
          else if (const bit_typespec *bt = any_cast<const bit_typespec *>(t))
            ranges = bt->Ranges();
          if (ranges && ri < (int)ranges->size()) {
            range *rg = ranges->at(ri);
            // An UNSIZED dimension (`bit x[]`, a queue) has no bounds to
            // divide by: the select lands on the element type.
            if (!rg->Left_expr() || !rg->Right_expr()) {
              const typespec *el = elem_of(t);
              if (!el) return total;
              total = Bits(el, invalidValue, component, compileDesign, reduce,
                           instance, fC->getFileId(typeSpecId),
                           fC->Line(typeSpecId), sizeMode);
              if (invalidValue) return 0;
              t = el;
              ri = 0;
              continue;
            }
            uint64_t outer = 0;
            if (!range_extent(rg, outer) || total % outer) {
              // A range that does not divide the width is not part of it:
              // the dynamic dimension of `bit x[]` (Bits() already sizes the
              // element alone) -- the select lands on the element.
              const typespec *el = elem_of(t);
              if (!el) return total;
              total = Bits(el, invalidValue, component, compileDesign, reduce,
                           instance, fC->getFileId(typeSpecId),
                           fC->Line(typeSpecId), sizeMode);
              if (invalidValue) return 0;
              t = el;
              ri = 0;
              continue;
            }
            total /= outer;
            ri++;
            // every range of this type consumed: continue in its element type
            if (ri == (int)ranges->size()) {
              if (const typespec *el = elem_of(t)) {
                t = el;
                ri = 0;
              }
            }
            continue;
          }
          // No sized range left on this type but it has an element type: the
          // select consumes an UNSIZED dimension (a dynamic array `bit x[]`,
          // a queue) and lands on the element, whose width is the answer.
          if (const typespec *el = elem_of(t)) {
            total = Bits(el, invalidValue, component, compileDesign, reduce,
                         instance, fC->getFileId(typeSpecId),
                         fC->Line(typeSpecId), sizeMode);
            if (invalidValue) return 0;
            t = el;
            ri = 0;
            continue;
          }
          // Neither a range nor an element type left: the lookup had already
          // resolved to the element (a dynamic array `bit x[]` presents its
          // ELEMENT type, the unsized dimension lives elsewhere), so the
          // select has nothing to strip and the current width stands.
          return total;
        }
        return total;
      };
      // Parse-tree scan: member names / index selects after the base, the
      // element selects AFTER the last member name, a trailing part-select.
      std::vector<std::string_view> members;
      bool indexed_base = false;  // an index select before the last member
      int pendingElem = 0;        // element selects after the last member
      int baseIndex = 0;          // element selects on the bare base name
      NodeId partRange;           // trailing part-select range node
      auto note_index = [&]() {
        if (members.empty()) {
          indexed_base = true;
          baseIndex++;
        } else {
          pendingElem++;
        }
      };
      auto note_member = [&](std::string_view n) {
        if (!members.empty() && pendingElem) indexed_base = true;
        pendingElem = 0;
        members.push_back(n);
      };
      for (NodeId sib = fC->Sibling(selPrimFirst); sib;
           sib = fC->Sibling(sib)) {
        VObjectType t = fC->Type(sib);
        if (t == VObjectType::slStringConst) {
          note_member(fC->SymName(sib));
        } else if (t == VObjectType::paConstant_expression ||
                   t == VObjectType::paExpression) {
          note_index();
        } else if (t == VObjectType::paSelect ||
                   t == VObjectType::paConstant_select) {
          for (NodeId c = fC->Child(sib); c; c = fC->Sibling(c)) {
            VObjectType ct = fC->Type(c);
            if (ct == VObjectType::paBit_select ||
                ct == VObjectType::paConstant_bit_select) {
              for (NodeId ix = fC->Child(c); ix; ix = fC->Sibling(ix))
                note_index();
            } else if (ct == VObjectType::paPart_select_range ||
                       ct == VObjectType::paConstant_part_select_range) {
              partRange = fC->Child(c);
            } else if (ct == VObjectType::slStringConst) {
              note_member(fC->SymName(c));
            }
          }
        }
      }
      bool ok = (cur != nullptr);
      // (a) an index-selected base: the lookup stopped at the element struct —
      // descend the member names it skipped (as far as they resolve).
      if (ok && indexed_base) {
        for (std::string_view m : members) {
          if (const typespec *mt = member_of(cur, m)) cur = mt;
        }
      } else if (ok && !members.empty()) {
        // The lookup may still have stopped one level short.
        if (const typespec *mt = member_of(cur, members.back())) cur = mt;
      }
      if (ok && partRange) {
        // (b) a trailing part-select is its own range
        NodeId a = fC->Child(partRange);
        NodeId b = a ? fC->Sibling(a) : InvalidNodeId;
        int64_t l = 0, r = 0;
        VObjectType rt = fC->Type(partRange);
        if ((rt == VObjectType::paConstant_range ||
             rt == VObjectType::paRange_expression) &&
            a && b && const_val(a, l) && const_val(b, r))
          bits = (uint64_t)((l > r) ? (l - r) : (r - l)) + 1;
        else if ((rt == VObjectType::paConstant_indexed_range ||
                  rt == VObjectType::paIndexed_range) &&
                 b && const_val(b, r) && r > 0)
          bits = (uint64_t)r;
        else
          ok = false;
      } else if (ok && members.empty() && baseIndex > 0) {
        // Element selects on a bare array name (`arr[1]`, `arr_a[1][1]`): the
        // lookup sized the WHOLE declared array (`$bits(arr[1])` on
        // `bit [3:0][7:0] arr [1:10]` answered 320); strip one dimension per
        // select.  Not sizable -> fall through to the symbolic call.
        bits = bits_stripped(cur, baseIndex);
      } else if (ok) {
        // The whole-name lookup already applied trailing element selects
        // (`keymgr_key_i.key[0]` resolves to the 256-bit share); size as is.
        bits = bits_stripped(cur, 0);
      }
      if (invalidValue || !ok || bits == 0) {
        bits = 0;
        invalidValue = false;
        if (!(indexed_base && !members.empty()) && (reduce == Reduce::Yes)) {
          // The pre-existing fallback: size the compiled expression (an
          // interface member `a.data`, an unpacked struct element `e.d[17]`,
          // a plain element select `routing_matrix_p[0][i]`).  Skipped for an
          // index-selected base FOLLOWED BY A MEMBER (`app_i[app_id].strb`),
          // where Bits() sizes the whole element struct — that stays symbolic.
          exp = compileExpression(component, fC, Expression, compileDesign,
                                  Reduce::Yes, pexpr, instance, true);
          if (exp && typeSpecId)
            bits = Bits(exp, invalidValue, component, compileDesign, reduce,
                        instance, fC->getFileId(typeSpecId),
                        fC->Line(typeSpecId), sizeMode);
          if (invalidValue || bits == 0) {
            exp = nullptr;
            bits = 0;
            invalidValue = false;
          }
        }
        // else: the symbolic $bits/$size call
      } else {
        reduce = Reduce::Yes;
        tps = cur;  // folded below through the typespec branch
      }
    }
  } else if (bits == 0 && !unbound_type_param_arg) {
    tps =
        getTypespec(component, fC, typeSpecId, compileDesign, reduce, instance);
    if (m_elabMode && (reduce == Reduce::No) && tps) {
      UHDM::ExprEval eval;
      if (eval.isFullySpecified(tps)) {
        reduce = Reduce::Yes;
      }
    }
    if ((reduce == Reduce::Yes) && tps)
      bits = Bits(tps, invalidValue, component, compileDesign, reduce, instance,
                  fC->getFileId(typeSpecId), fC->Line(typeSpecId), sizeMode);

    if ((reduce == Reduce::Yes) && (!tps)) {
      exp = compileExpression(component, fC, Expression, compileDesign,
                              Reduce::Yes, pexpr, instance, true);
      if (exp && typeSpecId) {
        bits =
            Bits(exp, invalidValue, component, compileDesign, reduce, instance,
                 fC->getFileId(typeSpecId), fC->Line(typeSpecId), sizeMode);
      }
    }
  }

  // For `$size`, defer to the sys_func_call form so the elaboration
  // step's `reduceExpr` evaluates the dim-index argument correctly.
  // `Bits()`/`eval.size()` (called above) only inspects the FIRST
  // argument's typespec — it ignores the dim-index entirely and uses
  // the wrong range (`ranges->back()`) for multi-dim types.  For
  // `$bits` the folded value is still right (sum of all bits).
  if ((reduce == Reduce::Yes) && tps && (!invalidValue) && !sizeMode) {
    UHDM::constant *c = s.MakeConstant();
    c->VpiValue("UINT:" + std::to_string(bits));
    c->VpiDecompile(std::to_string(bits));
    c->VpiConstType(vpiUIntConst);
    c->VpiSize(64);
    result = c;
  } else if ((reduce == Reduce::Yes) && exp && (!invalidValue) && !sizeMode) {
    UHDM::constant *c = s.MakeConstant();
    c->VpiValue("UINT:" + std::to_string(bits));
    c->VpiDecompile(std::to_string(bits));
    c->VpiConstType(vpiUIntConst);
    c->VpiSize(64);
    result = c;
  } else if (sizeMode) {
    UHDM::sys_func_call *sys = s.MakeSys_func_call();
    sys->VpiName("$size");
    sys->VpiParent(pexpr);
    if (VectorOfany *arguments = compileTfCallArguments(
            component, fC, List_of_arguments, compileDesign, reduce, sys,
            instance, muteErrors)) {
      sys->Tf_call_args(arguments);
    }
    result = sys;
  } else {
    UHDM::sys_func_call *sys = s.MakeSys_func_call();
    sys->VpiName("$bits");
    sys->VpiParent(pexpr);
    if (VectorOfany *arguments = compileTfCallArguments(
            component, fC, List_of_arguments, compileDesign, reduce, sys,
            instance, muteErrors)) {
      sys->Tf_call_args(arguments);
    }
    result = sys;
  }

  return result;
}

UHDM::any *CompileHelper::compileTypename(DesignComponent *component,
                                          const FileContent *fC,
                                          NodeId Expression,
                                          CompileDesign *compileDesign,
                                          Reduce reduce, UHDM::any *pexpr,
                                          ValuedComponentI *instance) {
  UHDM::Serializer &s = compileDesign->getSerializer();
  UHDM::any *result = nullptr;
  UHDM::constant *c = s.MakeConstant();
  if (fC->Type(Expression) == VObjectType::paData_type) {
    Expression = fC->Child(Expression);
    if (fC->Type(Expression) == VObjectType::paVIRTUAL)
      Expression = fC->Sibling(Expression);
  }
  VObjectType type = fC->Type(Expression);
  switch (type) {
    case VObjectType::paIntVec_TypeLogic:
      c->VpiValue("STRING:logic");
      c->VpiDecompile("logic");
      c->VpiConstType(vpiStringConst);
      result = c;
      break;
    case VObjectType::paIntVec_TypeBit:
      c->VpiValue("STRING:bit");
      c->VpiDecompile("bit");
      c->VpiConstType(vpiStringConst);
      result = c;
      break;
    case VObjectType::paIntVec_TypeReg:
      c->VpiValue("STRING:reg");
      c->VpiDecompile("reg");
      c->VpiConstType(vpiStringConst);
      result = c;
      break;
    case VObjectType::paIntegerAtomType_Byte:
      c->VpiValue("STRING:byte");
      c->VpiDecompile("byte");
      c->VpiConstType(vpiStringConst);
      result = c;
      break;
    case VObjectType::paIntegerAtomType_Shortint:
      c->VpiValue("STRING:shortint");
      c->VpiDecompile("shortint");
      c->VpiConstType(vpiStringConst);
      result = c;
      break;
    case VObjectType::paIntegerAtomType_Int:
      c->VpiValue("STRING:int");
      c->VpiDecompile("int");
      c->VpiConstType(vpiStringConst);
      result = c;
      break;
    case VObjectType::paIntegerAtomType_Integer:
      c->VpiValue("STRING:integer");
      c->VpiDecompile("integer");
      c->VpiConstType(vpiStringConst);
      result = c;
      break;
    case VObjectType::paIntegerAtomType_LongInt:
      c->VpiValue("STRING:longint");
      c->VpiDecompile("longint");
      c->VpiConstType(vpiStringConst);
      result = c;
      break;
    case VObjectType::paIntegerAtomType_Time:
      c->VpiValue("STRING:time");
      c->VpiDecompile("time");
      c->VpiConstType(vpiStringConst);
      result = c;
      break;
    case VObjectType::paNonIntType_ShortReal:
      c->VpiValue("STRING:shortreal");
      c->VpiDecompile("shortreal");
      c->VpiConstType(vpiStringConst);
      result = c;
      break;
    case VObjectType::paNonIntType_Real:
      c->VpiValue("STRING:real");
      c->VpiDecompile("real");
      c->VpiConstType(vpiStringConst);
      result = c;
      break;
    case VObjectType::paNonIntType_RealTime:
      c->VpiValue("STRING:realtime");
      c->VpiDecompile("realtime");
      c->VpiConstType(vpiStringConst);
      result = c;
      break;
    default:
      UHDM::sys_func_call *sys = s.MakeSys_func_call();
      sys->VpiName("$typename");
      sys->VpiParent(pexpr);
      result = sys;
      const std::string_view arg = fC->SymName(Expression);
      c->VpiValue(StrCat("STRING:", arg));
      c->VpiDecompile(arg);
      c->VpiConstType(vpiStringConst);
      c->VpiParent(sys);
      break;
  }
  return result;
}

UHDM::any *CompileHelper::compileBound(
    DesignComponent *component, const FileContent *fC, NodeId List_of_arguments,
    CompileDesign *compileDesign, Reduce reduce, UHDM::any *pexpr,
    ValuedComponentI *instance, bool muteErrors, std::string_view name) {
  UHDM::Serializer &s = compileDesign->getSerializer();
  UHDM::any *result = nullptr;
  NodeId Expression = List_of_arguments;
  if (fC->Type(Expression) == VObjectType::paList_of_arguments) {
    Expression = fC->Child(Expression);
  }
  if (expr *operand =
          (expr *)compileExpression(component, fC, Expression, compileDesign,
                                    Reduce::No, pexpr, instance, muteErrors)) {
    const typespec *ts = nullptr;
    if (const UHDM::ref_typespec *rt = operand->Typespec()) {
      ts = rt->Actual_typespec();
    }
    VectorOfrange *ranges = nullptr;
    if (ts) {
      switch (ts->UhdmType()) {
        case uhdmbit_typespec: {
          bit_typespec *bts = (bit_typespec *)ts;
          ranges = bts->Ranges();
          break;
        }
        case uhdmint_typespec: {
          int_typespec *bts = (int_typespec *)ts;
          ranges = bts->Ranges();
          break;
        }
        case uhdmlogic_typespec: {
          logic_typespec *bts = (logic_typespec *)ts;
          ranges = bts->Ranges();
          break;
        }
        case uhdmarray_typespec: {
          array_typespec *bts = (array_typespec *)ts;
          ranges = bts->Ranges();
          break;
        }
        case uhdmpacked_array_typespec: {
          packed_array_typespec *bts = (packed_array_typespec *)ts;
          ranges = bts->Ranges();
          break;
        }
        default:
          break;
      }
    }
    if (ranges) {
      range *r = ranges->at(0);
      expr *lr = r->Left_expr();
      expr *rr = r->Right_expr();
      bool invalidValue = false;
      lr = reduceExpr(lr, invalidValue, component, compileDesign, instance,
                      BadPathId, 0, nullptr, true);
      UHDM::ExprEval eval;
      int64_t lrv = eval.get_value(invalidValue, lr);
      rr = reduceExpr(rr, invalidValue, component, compileDesign, instance,
                      BadPathId, 0, nullptr, true);
      int64_t rrv = eval.get_value(invalidValue, rr);
      if (name == "left") {
        return lr;
      } else if (name == "right") {
        return rr;
      } else if (name == "high") {
        if (lrv > rrv) {
          return lr;
        } else {
          return rr;
        }
      } else if (name == "low") {
        if (lrv > rrv) {
          return rr;
        } else {
          return lr;
        }
      }
    }
  }
  UHDM::sys_func_call *sys = s.MakeSys_func_call();
  sys->VpiName(StrCat("$", name));
  sys->VpiParent(pexpr);
  if (VectorOfany *arguments = compileTfCallArguments(
          component, fC, List_of_arguments, compileDesign, reduce, sys,
          instance, muteErrors)) {
    sys->Tf_call_args(arguments);
  }
  result = sys;
  return result;
}

UHDM::any *CompileHelper::compileClog2(
    DesignComponent *component, const FileContent *fC, NodeId List_of_arguments,
    CompileDesign *compileDesign, Reduce reduce, UHDM::any *pexpr,
    ValuedComponentI *instance, bool muteErrors) {
  UHDM::Serializer &s = compileDesign->getSerializer();
  UHDM::any *result = nullptr;
  NodeId Expression = List_of_arguments;
  if (fC->Type(Expression) == VObjectType::paList_of_arguments) {
    Expression = fC->Child(Expression);
  }

  bool invalidValue = false;
  int64_t val = 0;
  if (reduce == Reduce::Yes) {
    expr *operand =
        (expr *)compileExpression(component, fC, Expression, compileDesign,
                                  reduce, pexpr, instance, muteErrors);
    UHDM::ExprEval eval;
    val = eval.get_value(
        invalidValue,
        reduceExpr(operand, invalidValue, component, compileDesign, instance,
                   fC->getFileId(), fC->Line(Expression), pexpr, muteErrors));
  }
  if ((reduce == Reduce::Yes) && (invalidValue == false)) {
    val = val - 1;
    uint64_t clog2 = 0;
    for (; val > 0; clog2 = clog2 + 1) {
      val = val >> 1;
    }
    UHDM::constant *c = s.MakeConstant();
    c->VpiValue("UINT:" + std::to_string(clog2));
    c->VpiDecompile(std::to_string(clog2));
    c->VpiConstType(vpiUIntConst);
    c->VpiSize(64);
    result = c;
  } else {
    UHDM::sys_func_call *sys = s.MakeSys_func_call();
    sys->VpiName("$clog2");
    sys->VpiParent(pexpr);
    if (VectorOfany *arguments = compileTfCallArguments(
            component, fC, List_of_arguments, compileDesign, reduce, sys,
            instance, muteErrors)) {
      sys->Tf_call_args(arguments);
    }
    result = sys;
  }
  return result;
}

UHDM::any *CompileHelper::compileComplexFuncCall(
    DesignComponent *component, const FileContent *fC, NodeId name,
    CompileDesign *compileDesign, Reduce reduce, UHDM::any *pexpr,
    ValuedComponentI *instance, bool muteErrors) {
  UHDM::Serializer &s = compileDesign->getSerializer();
  UHDM::any *result = nullptr;
  NodeId dotedName = fC->Sibling(name);

  bool hierPath = false;
  NodeId tmp = dotedName;
  while (fC->Type(tmp) == VObjectType::paAttribute_instance) {
    tmp = fC->Sibling(tmp);
    dotedName = tmp;
  }
  NodeId List_of_arguments;
  while (tmp) {
    if (fC->Type(tmp) == VObjectType::slStringConst ||
        fC->Type(tmp) == VObjectType::paMethod_call_body ||
        fC->Type(tmp) == VObjectType::paSubroutine_call) {
      hierPath = true;
    } else if (fC->Type(tmp) == VObjectType::paList_of_arguments) {
      List_of_arguments = tmp;
    }
    tmp = fC->Sibling(tmp);
  }

  if (fC->Type(name) == VObjectType::paDollar_root_keyword) {
    hier_path *path = s.MakeHier_path();
    path->VpiParent(pexpr);
    VectorOfany *elems = s.MakeAnyVec();
    path->Path_elems(elems);
    NodeId Dollar_root_keyword = name;
    NodeId nameId = fC->Sibling(Dollar_root_keyword);
    ref_obj *ref = s.MakeRef_obj();
    elems->push_back(ref);
    ref->VpiName("$root");
    ref->VpiFullName("$root");
    ref->VpiParent(path);
    fC->populateCoreMembers(nameId, nameId, ref);

    std::string name = StrCat("$root.", fC->SymName(nameId));
    ref = s.MakeRef_obj();
    elems->push_back(ref);
    ref->VpiName(fC->SymName(nameId));
    ref->VpiFullName(fC->SymName(nameId));
    ref->VpiParent(path);
    fC->populateCoreMembers(nameId, nameId, ref);

    nameId = fC->Sibling(nameId);
    while (nameId) {
      if (fC->Type(nameId) == VObjectType::slStringConst) {
        name.append(".").append(fC->SymName(nameId));
        ref = s.MakeRef_obj();
        elems->push_back(ref);
        ref->VpiName(fC->SymName(nameId));
        ref->VpiFullName(fC->SymName(nameId));
        ref->VpiParent(path);
        fC->populateCoreMembers(nameId, nameId, ref);
      } else if (fC->Type(nameId) == VObjectType::paConstant_expression) {
        NodeId Constant_expresion = fC->Child(nameId);
        if (Constant_expresion) {
          bit_select *sel = s.MakeBit_select();
          sel->VpiParent(path);
          fC->populateCoreMembers(Constant_expresion, Constant_expresion, sel);
          if (expr *select = (expr *)compileExpression(
                  component, fC, Constant_expresion, compileDesign, reduce, sel,
                  instance, muteErrors)) {
            std::string bsname = decompileHelper(select);
            name += bsname;
            sel->VpiName(bsname);
            sel->VpiIndex(select);
          }
          elems->push_back(sel);
        }
      } else {
        break;
      }
      nameId = fC->Sibling(nameId);
    }
    path->VpiName(name);
    path->VpiParent(pexpr);
    result = path;
  } else if (fC->Type(name) == VObjectType::paDollar_keyword) {
    NodeId Dollar_keyword = name;
    NodeId nameId = fC->Sibling(Dollar_keyword);
    const std::string_view name = fC->SymName(nameId);
    if (name == "bits") {
      NodeId List_of_arguments = fC->Sibling(nameId);
      result = compileBits(component, fC, List_of_arguments, compileDesign,
                           reduce, pexpr, instance, false, muteErrors);
    } else if (name == "size") {
      NodeId List_of_arguments = fC->Sibling(nameId);
      result = compileBits(component, fC, List_of_arguments, compileDesign,
                           reduce, pexpr, instance, true, muteErrors);
    } else if (name == "clog2") {
      NodeId List_of_arguments = fC->Sibling(nameId);
      result = compileClog2(component, fC, List_of_arguments, compileDesign,
                            reduce, pexpr, instance, muteErrors);
    } else if (name == "high" || name == "low" || name == "left" ||
               name == "right") {
      result = compileBound(component, fC, List_of_arguments, compileDesign,
                            reduce, pexpr, instance, muteErrors, name);
    }
    if (result == nullptr) {
      NodeId List_of_arguments = fC->Sibling(nameId);
      UHDM::sys_func_call *sys = s.MakeSys_func_call();
      sys->VpiName(StrCat("$", name));
      sys->VpiParent(pexpr);
      if (VectorOfany *arguments = compileTfCallArguments(
              component, fC, List_of_arguments, compileDesign, reduce, sys,
              instance, muteErrors)) {
        sys->Tf_call_args(arguments);
      }
      result = sys;
    }
  } else if (fC->Type(name) == VObjectType::paImplicit_class_handle) {
    NodeId Handle = fC->Child(name);
    NodeId Method = fC->Sibling(name);
    if (!Method) {
      return compileExpression(component, fC, Handle, compileDesign, reduce,
                               pexpr, instance, muteErrors);
    }
    std::string_view rootName = fC->SymName(Method);
    if (fC->Type(Handle) == VObjectType::paThis_keyword) {
      rootName = "this";
    } else if (fC->Type(Handle) == VObjectType::paSuper_keyword) {
      rootName = "super";
    } else if (fC->Type(Handle) == VObjectType::paThis_dot_super) {
      rootName = "super";
    }
    NodeId List_of_arguments = fC->Sibling(Method);
    if (fC->Type(List_of_arguments) == VObjectType::paList_of_arguments) {
      method_func_call *fcall = s.MakeMethod_func_call();
      expr *object =
          (expr *)compileExpression(component, fC, Handle, compileDesign,
                                    reduce, fcall, instance, muteErrors);
      fcall->Prefix(object);
      fcall->VpiParent(pexpr);
      const std::string_view methodName = fC->SymName(Method);
      fcall->VpiName(methodName);
      fC->populateCoreMembers(Method, Method, fcall);
      if (VectorOfany *arguments = compileTfCallArguments(
              component, fC, List_of_arguments, compileDesign, reduce, fcall,
              instance, muteErrors)) {
        fcall->Tf_call_args(arguments);
      }
      result = fcall;
    } else if (fC->Type(List_of_arguments) ==
                   VObjectType::paConstant_expression ||
               fC->Type(List_of_arguments) == VObjectType::paSelect ||
               fC->Type(List_of_arguments) == VObjectType::paConstant_select) {
      // TODO: prefix the var_select with "this" class var
      // (this.fields[idx-1].get...)
      if (fC->Type(List_of_arguments) == VObjectType::paSelect)
        List_of_arguments = fC->Child(List_of_arguments);
      result = compileSelectExpression(component, fC, Method, rootName,
                                       compileDesign, reduce, pexpr, instance,
                                       muteErrors);
      if (result == nullptr) {
        hier_path *path = s.MakeHier_path();
        VectorOfany *elems = s.MakeAnyVec();
        path->Path_elems(elems);
        std::string fullName;
        ref_obj *r1 = s.MakeRef_obj();
        r1->VpiName(rootName);
        fullName = rootName;
        elems->push_back(r1);
        r1->VpiParent(path);
        fC->populateCoreMembers(Method, Method, r1);
        while (Method) {
          ref_obj *r = s.MakeRef_obj();
          NodeId nameId = Method;
          if (fC->Type(nameId) ==
              VObjectType::paPs_or_hierarchical_identifier) {
            nameId = fC->Child(Method);
          }
          r->VpiName(fC->SymName(nameId));
          r->VpiParent(path);
          fullName.append(".").append(fC->SymName(nameId));
          elems->push_back(r);
          fC->populateCoreMembers(nameId, nameId, r);

          Method = fC->Sibling(Method);
          if (fC->Type(Method) != VObjectType::slStringConst) {
            break;
          }
        }
        path->VpiName(fullName);
        result = path;
      }
    } else if (fC->Type(List_of_arguments) ==
               VObjectType::paConstant_bit_select) {
      // TODO: Fill this
      method_func_call *fcall = s.MakeMethod_func_call();
      if (expr *object =
              (expr *)compileExpression(component, fC, Handle, compileDesign,
                                        reduce, pexpr, instance, muteErrors)) {
        // TODO: make name part of the prefix, get vpiName from sibling
        fcall->Prefix(object);
      }
      if (VectorOfany *arguments = compileTfCallArguments(
              component, fC, fC->Sibling(fC->Sibling(List_of_arguments)),
              compileDesign, reduce, fcall, instance, muteErrors)) {
        fcall->Tf_call_args(arguments);
      }
      fcall->VpiName(rootName);
      fC->populateCoreMembers(Method, Method, fcall);
      result = fcall;
    } else if (fC->Type(List_of_arguments) == VObjectType::slStringConst) {
      // TODO: this is a mockup
      constant *cvar = s.MakeConstant();
      cvar->VpiDecompile("this");
      result = cvar;
    }
  } else if (fC->Type(name) == VObjectType::paClass_scope) {
    NodeId Class_type = fC->Child(name);
    NodeId Class_type_name = fC->Child(Class_type);
    NodeId Class_scope_name = fC->Sibling(name);
    NodeId List_of_arguments = fC->Sibling(Class_scope_name);
    NodeId Bit_Select;
    if (List_of_arguments) {
      if (fC->Type(List_of_arguments) == VObjectType::paSelect) {
        Bit_Select = fC->Child(List_of_arguments);
        if (!fC->Child(Bit_Select)) {
          List_of_arguments = InvalidNodeId;
        }
      }
    }

    const std::string_view packagename = fC->SymName(Class_type_name);
    const std::string_view functionname = fC->SymName(Class_scope_name);
    // `$unit::name` (IEEE 1800-2023 3.12.1 / 26.5) names the compilation-unit
    // declaration a bare `name` reaches.  It parses as a class scope, found
    // no class or package called `$unit`, and fell back to a ref_obj named
    // `$unit::name` -- for a call, with the arguments dropped.  A reference
    // without arguments compiles as the bare identifier; a call is looked up
    // by its bare name.
    const bool unitScope = packagename == "$unit";
    if (unitScope && !List_of_arguments) {
      return compileExpression(component, fC, Class_scope_name, compileDesign,
                               reduce, pexpr, instance, muteErrors);
    }
    std::string basename = unitScope ? std::string(functionname)
                                     : StrCat(packagename, "::", functionname);
    tf_call *call = nullptr;
    std::pair<task_func *, DesignComponent *> ret =
        getTaskFunc(basename, component, compileDesign, instance, pexpr);
    task_func *tf = ret.first;
    if (tf) {
      if (tf->UhdmType() == uhdmfunction) {
        func_call *fcall = s.MakeFunc_call();
        fcall->Function(any_cast<function *>(tf));
        call = fcall;
      } else {
        task_call *tcall = s.MakeTask_call();
        tcall->Task(any_cast<task *>(tf));
        call = tcall;
      }
      tf->VpiParent(call);
      call->VpiParent(pexpr);
      fC->populateCoreMembers(Class_type_name, Class_type_name, call);
    }
    Design *design = compileDesign->getCompiler()->getDesign();
    Package *pack = design->getPackage(packagename);
    // `Cls::f(...)` / `Cls#(...)::f(...)`: a static method of a CLASS.
    // Classes compile after modules, so the method does not exist yet: emit
    // the call with its arguments and bind it once the class is compiled
    // (CompileDesign::bindPendingClassMethodCalls).  It used to fall to a
    // bare ref_obj `Cls::f` with the arguments dropped (povik/sv-elab#308).
    // Only a CALL -- a name followed by an argument list; `C::E` / `C::T`
    // (a class localparam / type) and `C::E[6]` are not.
    if (call == nullptr && pack == nullptr && List_of_arguments &&
        fC->Type(List_of_arguments) == VObjectType::paList_of_arguments &&
        (design->getClassDefinition(packagename) ||
         design->getClassDefinition(StrCat("work@", packagename)))) {
      CompileDesign::PendingClassMethodCall pend;
      pend.className = std::string(packagename);
      pend.methodName = std::string(functionname);
      NodeId Pva = fC->Sibling(Class_type_name);
      if (Pva && fC->Type(Pva) == VObjectType::paParameter_value_assignment) {
        NodeId List = fC->Child(Pva);
        for (NodeId a = List ? fC->Child(List) : InvalidNodeId; a;
             a = fC->Sibling(a)) {
          if (fC->Type(a) == VObjectType::paOrdered_parameter_assignment) {
            pend.positional.push_back(
                compileExpression(component, fC, fC->Child(a), compileDesign,
                                  Reduce::Yes, nullptr, instance, true));
          } else if (fC->Type(a) == VObjectType::paNamed_parameter_assignment) {
            NodeId pn = fC->Child(a);
            NodeId pv = fC->Sibling(pn);
            if (pv)
              pend.named[std::string(fC->SymName(pn))] =
                  compileExpression(component, fC, pv, compileDesign,
                                    Reduce::Yes, nullptr, instance, true);
          }
        }
      }
      func_call *fcall = s.MakeFunc_call();
      fcall->VpiParent(pexpr);
      fC->populateCoreMembers(Class_type_name, Class_type_name, fcall);
      call = fcall;
      pend.call = fcall;
      compileDesign->addPendingClassMethodCall(std::move(pend));
    }
    if (call == nullptr) {
      if (pack && !List_of_arguments) {
        Value *val = pack->getValue(functionname);
        if (val && val->isValid()) {
          if (Bit_Select) {
            if (fC->Type(Bit_Select) == VObjectType::paConstant_select) {
              Bit_Select = fC->Child(Bit_Select);
            }
            if (any *tmpResult = compileSelectExpression(
                    component, fC, Bit_Select, basename, compileDesign, reduce,
                    pexpr, instance, muteErrors)) {
              return tmpResult;
            }
          }
          UHDM::constant *c = s.MakeConstant();
          c->VpiValue(val->uhdmValue());
          c->VpiDecompile(val->decompiledValue());
          c->VpiSize(val->getSize());
          c->VpiConstType(val->vpiValType());
          result = c;
          return result;
        }
      }
    }
    if (call == nullptr) {
      if (pack && pack->getParameters()) {
        for (UHDM::any *param : *pack->getParameters()) {
          if (param->VpiName() == functionname) {
            if ((fC->Type(List_of_arguments) == VObjectType::paSelect) &&
                (fC->Child(List_of_arguments))) {
              result = compileSelectExpression(
                  component, fC, fC->Child(List_of_arguments),
                  StrCat(packagename, "::", functionname), compileDesign,
                  reduce, pexpr, instance, muteErrors);
              if (result)
                result->VpiParent(param);
              else
                result = param;
            } else if ((fC->Type(List_of_arguments) ==
                        VObjectType::slStringConst)) {
              hier_path *path = s.MakeHier_path();
              VectorOfany *elems = s.MakeAnyVec();
              path->Path_elems(elems);
              ref_obj *ref = s.MakeRef_obj();
              ref->VpiName(StrCat(packagename, "::", functionname));
              ref->VpiFullName(StrCat(packagename, "::", functionname));
              ref->Actual_group(param);
              ref->VpiParent(path);
              fC->populateCoreMembers(name, name, ref);
              elems->push_back(ref);
              while (List_of_arguments) {
                if ((fC->Type(List_of_arguments) ==
                     VObjectType::slStringConst)) {
                  ref_obj *ref = s.MakeRef_obj();
                  ref->VpiName(fC->SymName(List_of_arguments));
                  ref->VpiParent(path);
                  fC->populateCoreMembers(List_of_arguments, List_of_arguments,
                                          ref);
                  elems->push_back(ref);
                }
                List_of_arguments = fC->Sibling(List_of_arguments);
              }
              result = path;
            } else {
              // `P::X(args)`: a parameter is not callable.
              if (!muteErrors && List_of_arguments &&
                  !fC->Sibling(Class_type_name) &&
                  fC->Type(List_of_arguments) ==
                      VObjectType::paList_of_arguments) {
                ErrorContainer *errors =
                    compileDesign->getCompiler()->getErrorContainer();
                SymbolTable *symbols =
                    compileDesign->getCompiler()->getSymbolTable();
                Location loc(fC->getFileId(Class_scope_name),
                             fC->Line(Class_scope_name),
                             fC->Column(Class_scope_name),
                             symbols->registerSymbol(basename));
                Error err(ErrorDefinition::COMP_UNDEFINED_USER_FUNCTION, loc);
                errors->addError(err);
              }
              ref_obj *ref = s.MakeRef_obj();
              ref->VpiName(StrCat(packagename, "::", functionname));
              ref->VpiFullName(StrCat(packagename, "::", functionname));
              ref->Actual_group(param);
              ref->VpiParent(pexpr);
              fC->populateCoreMembers(name, name, ref);
              result = ref;
            }
            break;
          }
        }
        if (result) return result;
      }
    }
    if (call != nullptr) {
      call->VpiName(basename);
      if (VectorOfany *arguments = compileTfCallArguments(
              component, fC, List_of_arguments, compileDesign, reduce, call,
              instance, muteErrors)) {
        call->Tf_call_args(arguments);
      }
      result = call;
    } else {
      // `P::f(args)` where package P declares no task or function `f` (LRM
      // 26.3): the fallback below compiles the bare `P::f` and drops the
      // arguments, so a call to a missing member or to a variable read as
      // a value.
      // Only a bare `P::f`: `P::C#()::type_id::create()` scopes further.
      if (pack != nullptr && !unitScope && !muteErrors && List_of_arguments &&
          !fC->Sibling(Class_type_name) &&
          fC->Type(List_of_arguments) == VObjectType::paList_of_arguments) {
        ErrorContainer *errors =
            compileDesign->getCompiler()->getErrorContainer();
        SymbolTable *symbols = compileDesign->getCompiler()->getSymbolTable();
        Location loc(fC->getFileId(Class_scope_name),
                     fC->Line(Class_scope_name), fC->Column(Class_scope_name),
                     symbols->registerSymbol(basename));
        Error err(ErrorDefinition::COMP_UNDEFINED_USER_FUNCTION, loc);
        errors->addError(err);
      }
      result = compileExpression(component, fC, name, compileDesign, reduce,
                                 pexpr, instance, muteErrors);
    }
  } else if (fC->Type(dotedName) == VObjectType::paSelect ||
             fC->Type(dotedName) == VObjectType::paConstant_select ||
             fC->Type(dotedName) == VObjectType::paConstant_expression ||
             fC->Type(dotedName) == VObjectType::slStringConst ||
             fC->Type(dotedName) == VObjectType::paConstant_bit_select ||
             fC->Type(dotedName) == VObjectType::paBit_select) {
    NodeId Bit_select = fC->Child(dotedName);
    const std::string_view sval = fC->SymName(name);
    NodeId selectName = fC->Sibling(dotedName);
    if (!selectName) {
      if (NodeId c = fC->Child(dotedName)) {
        if (NodeId s = fC->Sibling(c)) {
          selectName = s;
        }
      }
    }

    if (dotedName) {
      std::string the_name(fC->SymName(name));
      if (!hierPath) {
        VObjectType dtype = fC->Type(dotedName);
        VObjectType selectType = fC->Type(selectName);
        if (selectName &&
            (selectType == VObjectType::paConstant_part_select_range)) {
          result = compileSelectExpression(component, fC, dotedName, "",
                                           compileDesign, reduce, pexpr,
                                           instance, muteErrors);
          if (result && (result->UhdmType() == UHDM::uhdmvar_select)) {
            fC->populateCoreMembers(name, dotedName, result);
            ((var_select *)result)->VpiName(sval);
          }
          return result;
        } else if (Bit_select &&
                   (fC->Child(Bit_select) || fC->Sibling(Bit_select))) {
          result = compileSelectExpression(component, fC, Bit_select, sval,
                                           compileDesign, reduce, pexpr,
                                           instance, muteErrors);
          if (result && (result->UhdmType() == UHDM::uhdmpart_select)) {
            fC->populateCoreMembers(name, dotedName, result);
          }
          return result;
        } else if ((!selectName) &&
                   (dtype == VObjectType::paSelect ||
                    dtype == VObjectType::paConstant_bit_select ||
                    dtype == VObjectType::paBit_select ||
                    dtype == VObjectType::paConstant_select)) {
          std::string ind;
          expr *index = nullptr;
          if (NodeId Expression = fC->Child(Bit_select)) {
            index = (expr *)compileExpression(component, fC, Expression,
                                              compileDesign, Reduce::No, pexpr,
                                              instance);
          }
          if (index) {
            bit_select *select = s.MakeBit_select();
            index->VpiParent(select);
            select->VpiIndex(index);
            the_name += "[" + decompileHelper(index) + "]";
            select->VpiFullName(the_name);
            select->VpiName(fC->SymName(name));
            result = select;
          } else {
            ref_obj *ref = s.MakeRef_obj();
            ref->VpiName(the_name);
            ref->VpiFullName(the_name);
            result = ref;
            fC->populateCoreMembers(name, name, ref);
          }
          result->VpiParent(pexpr);
          fC->populateCoreMembers(name, name, result);
          return result;
        }
      }

      UHDM::hier_path *path = s.MakeHier_path();
      VectorOfany *elems = s.MakeAnyVec();
      if (instance && (reduce == Reduce::Yes)) {
        UHDM::any *rootValue =
            getObject(the_name, component, compileDesign, instance, pexpr);
        if (rootValue) {
          if (expr *expval = any_cast<expr *>(rootValue)) {
            path->Root_value(rootValue);
            if (ref_typespec *expval_rt = expval->Typespec()) {
              if (path->Typespec() == nullptr) {
                ref_typespec *path_rt = s.MakeRef_typespec();
                path_rt->VpiParent(path);
                path->Typespec(path_rt);
              }
              path->Typespec()->Actual_typespec(expval_rt->Actual_typespec());
            }
          } else if (UHDM::port *expval = any_cast<port *>(rootValue)) {
            path->Root_value(expval->Low_conn());
          } else if (UHDM::param_assign *passign =
                         any_cast<param_assign *>(rootValue)) {
            path->Root_value(passign->Rhs());
            const any *param = passign->Lhs();
            typespec *tps = nullptr;
            if (param->UhdmType() == uhdmparameter) {
              parameter *p = (parameter *)param;
              if (UHDM::ref_typespec *rt = p->Typespec()) {
                tps = rt->Actual_typespec();
              }
            } else {
              type_parameter *p = (type_parameter *)param;
              if (UHDM::ref_typespec *rt = p->Typespec()) {
                tps = rt->Actual_typespec();
              }
            }
            if (path->Typespec() == nullptr) {
              ref_typespec *rt = s.MakeRef_typespec();
              rt->VpiParent(path);
              path->Typespec(rt);
            }
            path->Typespec()->Actual_typespec(tps);
          }
        }
      }
      std::string tmpName = the_name;
      path->Path_elems(elems);
      bool is_hierarchical = false;
      while (dotedName) {
        VObjectType dtype = fC->Type(dotedName);
        NodeId BitSelect = fC->Child(dotedName);
        if (dtype == VObjectType::slStringConst) {
          the_name.append(".").append(fC->SymName(dotedName));
          if (!tmpName.empty()) {
            ref_obj *ref = s.MakeRef_obj();
            elems->push_back(ref);
            ref->VpiName(tmpName);
            ref->VpiFullName(tmpName);
            ref->VpiParent(path);
            fC->populateCoreMembers(name, name, ref);
            tmpName.clear();
            is_hierarchical = true;
          }
          tmpName = fC->SymName(dotedName);
        } else if (dtype == VObjectType::paSelect ||
                   dtype == VObjectType::paBit_select ||
                   dtype == VObjectType::paConstant_bit_select ||
                   dtype == VObjectType::paConstant_expression) {
          std::string ind;
          while (BitSelect) {
            is_hierarchical = true;
            NodeId Expression = fC->Child(BitSelect);
            if (!Expression) {
              if (BitSelect) {
                Expression = fC->Sibling(BitSelect);
                if (Expression) {
                  BitSelect = Expression;
                  Expression = fC->Child(BitSelect);
                }
              }
            }
            if (dtype == VObjectType::paConstant_expression) {
              Expression = dotedName;
            }
            if ((fC->Type(BitSelect) == VObjectType::paBit_select) &&
                fC->Child(BitSelect)) {
              if (expr *select = (expr *)compileSelectExpression(
                      component, fC, BitSelect, tmpName, compileDesign, reduce,
                      path, instance, muteErrors)) {
                if ((select->UhdmType() == UHDM::uhdmpart_select) ||
                    (select->UhdmType() == UHDM::uhdmvar_select)) {
                  fC->populateCoreMembers(name, dotedName, select);
                }
                elems->push_back(select);
                the_name += decompileHelper(select);
                tmpName.clear();
              }
              break;
            } else if (fC->Type(BitSelect) ==
                       VObjectType::paPart_select_range) {
              if (expr *select = (expr *)compilePartSelectRange(
                      component, fC, Expression, "CREATE_UNNAMED_PARENT",
                      compileDesign, reduce, path, instance, muteErrors)) {
                the_name += decompileHelper(select);
                // Fix start/end to include the name
                select->VpiColumnNo(fC->Column(name));
                if (ref_obj *ro = any_cast<ref_obj *>(select)) {
                  ro->VpiName(tmpName);
                  ro->VpiFullName(the_name);
                }
                elems->push_back(select);
              }
            } else if (Expression &&
                       (fC->Type(Expression) ==
                        VObjectType::paPart_select_range) &&
                       fC->Child(Expression)) {
              if (expr *select = (expr *)compilePartSelectRange(
                      component, fC, fC->Child(Expression),
                      "CREATE_UNNAMED_PARENT", compileDesign, reduce, path,
                      instance, muteErrors)) {
                the_name += decompileHelper(select);
                // Fix start/end to include the name
                select->VpiColumnNo(fC->Column(name));
                if (ref_obj *ro = any_cast<ref_obj *>(select)) {
                  ro->VpiName(tmpName);
                  ro->VpiFullName(the_name);
                }
                elems->push_back(select);
              }
            } else if (Expression) {
              if (expr *index = (expr *)compileExpression(
                      component, fC, Expression, compileDesign, reduce, path,
                      instance, muteErrors)) {
                the_name += "[" + decompileHelper(index) + "]";
                bit_select *select = s.MakeBit_select();
                select->VpiName(tmpName);
                select->VpiFullName(the_name);
                select->VpiIndex(index);
                select->VpiParent(path);
                fC->populateCoreMembers(name, name, select);
                elems->push_back(select);
              }
            } else {
              ref_obj *ref = s.MakeRef_obj();
              elems->push_back(ref);
              ref->VpiName(tmpName);
              ref->VpiParent(path);
              fC->populateCoreMembers(name, name, ref);
            }
            tmpName.clear();
            if (dtype == VObjectType::paSelect)
              BitSelect = fC->Sibling(BitSelect);
            else
              break;
          }
        }

        NodeId lookAhead = fC->Sibling(dotedName);

        if ((fC->Type(dotedName) == VObjectType::paMethod_call_body) ||
            (fC->Type(lookAhead) == VObjectType::paList_of_arguments)) {
          NodeId method_child = fC->Child(dotedName);
          method_func_call *fcall = nullptr;
          if (fC->Type(method_child) == VObjectType::paBuilt_in_method_call) {
            // vpiName: method name (Array_method_name above)
            NodeId method_name_node = fC->Child(method_child);
            if (method_name_node)
              method_name_node = fC->Child(method_name_node);
            if (method_name_node)
              method_name_node = fC->Child(method_name_node);

            std::string method_name;
            if (method_name_node) {
              method_name = fC->SymName(method_name_node);
              VObjectType calltype = fC->Type(method_name_node);
              if (calltype == VObjectType::paAnd_call) {
                method_name = "and";
              } else if (calltype == VObjectType::paOr_call) {
                method_name = "or";
              } else if (calltype == VObjectType::paXor_call) {
                method_name = "xor";
              } else if (calltype == VObjectType::paUnique_call) {
                method_name = "unique";
              }
            }

            NodeId randomize_call = fC->Child(method_child);

            if (fC->Type(randomize_call) == VObjectType::paRandomize_call) {
              fcall =
                  compileRandomizeCall(component, fC, fC->Child(randomize_call),
                                       compileDesign, pexpr);
            } else {
              fcall = s.MakeMethod_func_call();
              fcall->VpiName(method_name);
              fC->populateCoreMembers(method_name_node, method_name_node,
                                      fcall);
              NodeId list_of_arguments =
                  fC->Sibling(fC->Child(fC->Child(method_child)));
              NodeId with_conditions_node;
              if (fC->Type(list_of_arguments) ==
                  VObjectType::paList_of_arguments) {
                if (VectorOfany *arguments = compileTfCallArguments(
                        component, fC, list_of_arguments, compileDesign, reduce,
                        fcall, instance, muteErrors)) {
                  fcall->Tf_call_args(arguments);
                }
                with_conditions_node = fC->Sibling(list_of_arguments);
              } else {
                with_conditions_node = list_of_arguments;
              }
              // vpiWith: with conditions (expression in node u<62> above)
              // (not in every method, node id is 0 if missing)
              if (with_conditions_node) {
                if (expr *with_conditions = (expr *)compileExpression(
                        component, fC, with_conditions_node, compileDesign,
                        reduce, pexpr, instance, muteErrors)) {
                  fcall->With(with_conditions);
                }
              }
            }
            elems->push_back(fcall);
            tmpName.clear();
            dotedName = fC->Sibling(dotedName);
          } else {
            fcall = s.MakeMethod_func_call();
            const std::string_view methodName = fC->SymName(dotedName);
            fcall->VpiName(methodName);
            fC->populateCoreMembers(dotedName, dotedName, fcall);
            if (VectorOfany *arguments = compileTfCallArguments(
                    component, fC, List_of_arguments, compileDesign, reduce,
                    fcall, instance, muteErrors)) {
              fcall->Tf_call_args(arguments);
            }
            elems->push_back(fcall);
            tmpName.clear();
            dotedName = fC->Sibling(dotedName);
          }
          if (fcall != nullptr) fcall->VpiParent(path);
        }
        name = dotedName;
        if (dotedName) dotedName = fC->Sibling(dotedName);
      }
      if (is_hierarchical) {
        if (!tmpName.empty()) {
          ref_obj *ref = s.MakeRef_obj();
          elems->push_back(ref);
          ref->VpiName(tmpName);
          ref->VpiFullName(the_name);
          ref->VpiParent(path);
          fC->populateCoreMembers(name, name, ref);
          tmpName.clear();
        }
        path->VpiName(the_name);
        path->VpiFullName(the_name);
        path->VpiParent(pexpr);

        if (elems->size() == 1) {
          result = elems->at(0);
        } else {
          result = path;
        }
      } else {
        ref_obj *ref = s.MakeRef_obj();
        ref->VpiName(tmpName);
        ref->VpiParent(pexpr);
        fC->populateCoreMembers(name, name, ref);
        tmpName.clear();
        result = ref;
      }
    } else if (UHDM::any *st = getValue(
                   sval, component, compileDesign, reduce, instance,
                   fC->getFileId(), fC->Line(Bit_select), pexpr, muteErrors)) {
      UHDM_OBJECT_TYPE type = st->UhdmType();
      NodeId Select = dotedName;
      if (NodeId BitSelect = fC->Child(Select)) {
        NodeId Expression = fC->Child(BitSelect);
        while (Expression) {
          expr *index = (expr *)compileExpression(component, fC, Expression,
                                                  compileDesign, reduce, pexpr,
                                                  instance, muteErrors);
          if (index && index->UhdmType() == uhdmconstant) {
            bool invalidValue = false;
            UHDM::ExprEval eval;
            uint64_t ind = (uint64_t)eval.get_value(invalidValue, index);
            if (invalidValue == false && type == uhdmoperation) {
              operation *op = (operation *)st;
              int32_t opType = op->VpiOpType();
              // A struct / union pattern's operands are its MEMBERS, not
              // its bits (see ExprEval::reduceExpr's bit_select case).
              bool structPattern = false;
              if (const ref_typespec *sprt = op->Typespec()) {
                if (const typespec *spts = sprt->Actual_typespec()) {
                  structPattern = spts->UhdmType() == uhdmstruct_typespec ||
                                  spts->UhdmType() == uhdmunion_typespec;
                }
              }
              if (opType == vpiAssignmentPatternOp && structPattern) {
                if (constant *b = eval.reduceStructPatternBitSelect(
                        op, ind, nullptr, pexpr, muteErrors)) {
                  result = b;
                  st = result;
                }
              } else if (opType == vpiAssignmentPatternOp) {
                VectorOfany *operands = op->Operands();
                if (ind < operands->size()) {
                  result = operands->at(ind);
                  st = result;
                }
              } else if (opType == vpiConcatOp) {
                VectorOfany *operands = op->Operands();
                if (ind < operands->size()) {
                  result = operands->at(ind);
                  st = result;
                }
              }
            }
          }
          Expression = fC->Sibling(Expression);
        }
      }
      if (result == nullptr) {
        result = compileSelectExpression(component, fC, Bit_select, sval,
                                         compileDesign, reduce, pexpr, instance,
                                         muteErrors);
      }
    } else {
      result = compileSelectExpression(component, fC, Bit_select, sval,
                                       compileDesign, reduce, pexpr, instance,
                                       muteErrors);
    }
    if (result == nullptr) {
      const std::string_view n = fC->SymName(name);
      ref_obj *ref = s.MakeRef_obj();
      ref->VpiName(n);
      ref->VpiParent(pexpr);
      if (pexpr) {
        if (UHDM::any *var = bindVariable(component, pexpr, n, compileDesign))
          ref->Actual_group(var);
        else if (component)
          component->needLateBinding(ref);
      } else if (instance) {
        if (UHDM::any *var =
                bindVariable(component, instance, n, compileDesign))
          ref->Actual_group(var);
        else if (component)
          component->needLateBinding(ref);
      } else if (component) {
        component->needLateBinding(ref);
      }
      result = ref;
    }
  } else if (fC->Type(dotedName) == VObjectType::paList_of_arguments) {
    result =
        compileTfCall(component, fC, fC->Parent(name), compileDesign, pexpr);
  } else if (fC->Type(name) == VObjectType::slStringConst) {
    const std::string_view n = fC->SymName(name);
    ref_obj *ref = s.MakeRef_obj();
    ref->VpiName(n);
    ref->VpiParent(pexpr);
    if (pexpr) {
      if (UHDM::any *var = bindVariable(component, pexpr, n, compileDesign))
        ref->Actual_group(var);
      else if (component)
        component->needLateBinding(ref);
    } else if (instance) {
      if (UHDM::any *var = bindVariable(component, instance, n, compileDesign))
        ref->Actual_group(var);
      else if (component)
        component->needLateBinding(ref);
    } else if (component) {
      component->needLateBinding(ref);
    }
    result = ref;
  } else if (fC->Type(name) == VObjectType::paSubroutine_call) {
    result = compileExpression(component, fC, fC->Parent(name), compileDesign,
                               reduce, pexpr, instance, muteErrors);
  } else if (!dotedName) {
    const std::string_view the_name = fC->SymName(name);
    ref_obj *ref = s.MakeRef_obj();
    ref->VpiName(the_name);
    ref->VpiFullName(the_name);
    ref->VpiParent(pexpr);
    fC->populateCoreMembers(name, name, ref);
    result = ref;
  }
  return result;
}

bool CompileHelper::parseConstant(const UHDM::constant &constant,
                                  int64_t *value) {
  std::string_view v = constant.VpiValue();
  if (v.length() <= 4) return false;  // All prefices are at least this long.

  switch (constant.VpiConstType()) {
    case vpiBinaryConst: {
      v.remove_prefix(std::string_view("BIN:").length());
      return NumUtils::parseBinary(v, value) != nullptr;
    }
    case vpiDecConst: {
      v.remove_prefix(std::string_view("DEC:").length());
      return NumUtils::parseInt64(v, value) != nullptr;
    }
    case vpiHexConst: {
      v.remove_prefix(std::string_view("HEX:").length());
      return NumUtils::parseHex(v, value) != nullptr;
    }
    case vpiOctConst: {
      v.remove_prefix(std::string_view("OCT:").length());
      return NumUtils::parseOctal(v, value) != nullptr;
    }
    case vpiIntConst: {
      v.remove_prefix(std::string_view("INT:").length());
      return NumUtils::parseInt64(v, value) != nullptr;
    }
    case vpiUIntConst: {
      v.remove_prefix(std::string_view("UINT:").length());
      return NumUtils::parseIntLenient(v, value) != nullptr;
    }
    default: {
      if (v.find("UINT:") == 0) {
        v.remove_prefix(std::string_view("UINT:").length());
        return NumUtils::parseIntLenient(v, value) != nullptr;
      } else if (v.find("INT:") == 0) {
        v.remove_prefix(std::string_view("INT:").length());
        return NumUtils::parseInt64(v, value) != nullptr;
      }
      break;
    }
  }
  return false;
}

int64_t CompileHelper::getValue(bool &validValue, DesignComponent *component,
                                const FileContent *fC, NodeId nodeId,
                                CompileDesign *compileDesign, Reduce reduce,
                                UHDM::any *pexpr, ValuedComponentI *instance,
                                bool muteErrors) {
  int64_t result = 0;
  validValue = true;
  UHDM::any *expr = compileExpression(component, fC, nodeId, compileDesign,
                                      reduce, pexpr, instance, muteErrors);
  if (expr && expr->UhdmType() == UHDM::uhdmconstant) {
    validValue = parseConstant(*(const UHDM::constant *)expr, &result);
  } else {
    validValue = false;
  }
  return result;
}

void CompileHelper::reorderAssignmentPattern(
    DesignComponent *mod, const UHDM::any *lhs, UHDM::any *rhs,
    CompileDesign *compileDesign, ValuedComponentI *instance, uint32_t level) {
  if (rhs->UhdmType() != uhdmoperation) return;
  operation *op = (operation *)rhs;
  int32_t optype = op->VpiOpType();
  if (optype == vpiConditionOp) {
    bool invalidValue = false;
    expr *tmp = reduceExpr(op, invalidValue, mod, compileDesign, instance,
                           BadPathId, 0, nullptr, true);
    if (tmp && (tmp->UhdmType() == uhdmoperation) && (invalidValue == false)) {
      op = (operation *)tmp;
      optype = op->VpiOpType();
    }
  }
  if (op->VpiReordered()) return;
  if ((optype != vpiAssignmentPatternOp) && (optype != vpiConcatOp)) return;
  VectorOfany *operands = op->Operands();
  bool ordered = true;
  for (any *operand : *operands) {
    if (operand->UhdmType() == uhdmtagged_pattern) {
      ordered = false;
      break;
    }
  }
  if (ordered) {
    if (lhs->UhdmType() == uhdmparameter) {
      parameter *p = (parameter *)lhs;
      VectorOfrange *ranges = nullptr;
      if (p->Ranges()) {
        ranges = p->Ranges();
      } else if (const ref_typespec *rt = p->Typespec()) {
        if (const typespec *tps = rt->Actual_typespec()) {
          UHDM_OBJECT_TYPE ttype = tps->UhdmType();
          if (ttype == uhdmbit_typespec) {
            ranges = ((bit_typespec *)tps)->Ranges();
          } else if (ttype == uhdmlogic_typespec) {
            ranges = ((logic_typespec *)tps)->Ranges();
          } else if (ttype == uhdmarray_typespec) {
            ranges = ((array_typespec *)tps)->Ranges();
          } else if (ttype == uhdmpacked_array_typespec) {
            ranges = ((packed_array_typespec *)tps)->Ranges();
          }
        }
      }
      if (ranges) {
        if (level < ranges->size()) {
          range *r = ranges->at(level);
          expr *lr = r->Left_expr();
          expr *rr = r->Right_expr();
          bool invalidValue = false;
          UHDM::ExprEval eval;
          lr = reduceExpr(lr, invalidValue, mod, compileDesign, instance,
                          BadPathId, 0, nullptr, true);
          int64_t lrv = eval.get_value(invalidValue, lr);
          rr = reduceExpr(rr, invalidValue, mod, compileDesign, instance,
                          BadPathId, 0, nullptr, true);
          int64_t rrv = eval.get_value(invalidValue, rr);
          if (lrv > rrv) {
            op->VpiReordered(true);
            std::reverse(operands->begin(), operands->end());
            if (level == 0) {
              if (instance) {
                instance->setComplexValue(p->VpiName(), op);
              } else {
                mod->setComplexValue(p->VpiName(), op);
              }
            }
          }
        }
      }
    }
  }
  for (any *operand : *operands) {
    if (operand->UhdmType() == uhdmoperation) {
      reorderAssignmentPattern(mod, lhs, operand, compileDesign, instance,
                               level + 1);
    }
  }
}

// The operand of `type(...)` when `n` is an Expression / Constant_expression
// that is nothing but a type reference, else InvalidNodeId.
static NodeId typeReferenceLeaf(const FileContent *fC, NodeId n) {
  while (n && fC->Child(n) && !fC->Sibling(fC->Child(n)) &&
         (fC->Type(n) == VObjectType::paExpression ||
          fC->Type(n) == VObjectType::paConstant_expression ||
          fC->Type(n) == VObjectType::paPrimary ||
          fC->Type(n) == VObjectType::paConstant_primary))
    n = fC->Child(n);
  return (n && fC->Type(n) == VObjectType::paType_reference) ? n
                                                             : InvalidNodeId;
}

static bool typespecSigned(const UHDM::typespec *ts) {
  switch (ts->UhdmType()) {
    case UHDM::uhdmlogic_typespec:
      return ((const UHDM::logic_typespec *)ts)->VpiSigned();
    case UHDM::uhdmbit_typespec:
      return ((const UHDM::bit_typespec *)ts)->VpiSigned();
    case UHDM::uhdmint_typespec:
      return ((const UHDM::int_typespec *)ts)->VpiSigned();
    case UHDM::uhdminteger_typespec:
      return ((const UHDM::integer_typespec *)ts)->VpiSigned();
    case UHDM::uhdmbyte_typespec:
      return ((const UHDM::byte_typespec *)ts)->VpiSigned();
    case UHDM::uhdmshort_int_typespec:
      return ((const UHDM::short_int_typespec *)ts)->VpiSigned();
    case UHDM::uhdmlong_int_typespec:
      return ((const UHDM::long_int_typespec *)ts)->VpiSigned();
    default:
      return false;
  }
}

UHDM::any *CompileHelper::compileTypeOperator(DesignComponent *component,
                                              const FileContent *fC,
                                              NodeId typeRef,
                                              CompileDesign *compileDesign,
                                              UHDM::any *pexpr,
                                              ValuedComponentI *instance) {
  UHDM::Serializer &s = compileDesign->getSerializer();
  UHDM::operation *op = s.MakeOperation();
  op->VpiOpType(vpiTypeOp);
  op->VpiParent(pexpr);
  fC->populateCoreMembers(typeRef, typeRef, op);
  UHDM::VectorOfany *operands = s.MakeAnyVec();
  op->Operands(operands);
  if (UHDM::typespec *ts =
          compileTypespec(component, fC, typeRef, compileDesign, Reduce::No, op,
                          instance, false)) {
    UHDM::ref_typespec *rt = s.MakeRef_typespec();
    rt->VpiParent(op);
    rt->Actual_typespec(ts);
    fC->populateCoreMembers(typeRef, typeRef, rt);
    operands->push_back(rt);
  }
  return op;
}

UHDM::any *CompileHelper::foldTypeEquality(DesignComponent *component,
                                           const FileContent *fC, NodeId lhs,
                                           CompileDesign *compileDesign,
                                           UHDM::any *pexpr,
                                           ValuedComponentI *instance) {
  NodeId op = fC->Sibling(lhs);
  if (!op) return nullptr;
  NodeId rhs = fC->Sibling(op);
  if (!rhs || fC->Sibling(rhs)) return nullptr;
  const VObjectType opType = fC->Type(op);
  const bool eq = opType == VObjectType::paBinOp_Equiv ||
                  opType == VObjectType::paBinOp_FourStateLogicEqual;
  const bool neq = opType == VObjectType::paBinOp_Not ||
                   opType == VObjectType::paBinOp_FourStateLogicNotEqual;
  if (!eq && !neq) return nullptr;
  NodeId lt = typeReferenceLeaf(fC, lhs);
  NodeId rt = typeReferenceLeaf(fC, rhs);
  if (!lt || !rt) return nullptr;
  UHDM::Serializer &s = compileDesign->getSerializer();
  UHDM::typespec *lts = compileTypespec(component, fC, lt, compileDesign,
                                        Reduce::Yes, nullptr, instance, false);
  UHDM::typespec *rts = compileTypespec(component, fC, rt, compileDesign,
                                        Reduce::Yes, nullptr, instance, false);
  if (!lts || !rts) return nullptr;
  // Matching types (6.22.1), for the integral types a type operator can
  // name here: the same kind (4-state logic vs 2-state bit, and the same
  // integer atom), the same signing and the same number of bits.
  bool match = lts->UhdmType() == rts->UhdmType() &&
               typespecSigned(lts) == typespecSigned(rts);
  if (match) {
    bool invalidL = false, invalidR = false;
    uint64_t wl = Bits(lts, invalidL, component, compileDesign, Reduce::Yes,
                       instance, fC->getFileId(lt), fC->Line(lt), true);
    uint64_t wr = Bits(rts, invalidR, component, compileDesign, Reduce::Yes,
                       instance, fC->getFileId(rt), fC->Line(rt), true);
    if (invalidL || invalidR) return nullptr;
    match = wl == wr;
  }
  const bool value = eq ? match : !match;
  UHDM::constant *c = s.MakeConstant();
  fC->populateCoreMembers(lhs, rhs, c);
  c->VpiValue(value ? "UINT:1" : "UINT:0");
  c->VpiDecompile(value ? "1" : "0");
  c->VpiConstType(vpiUIntConst);
  c->VpiSize(1);
  c->VpiParent(pexpr);
  return c;
}

UHDM::any *CompileHelper::compilePortExpression(DesignComponent *component,
                                                const FileContent *fC,
                                                NodeId Port_expression,
                                                CompileDesign *compileDesign,
                                                UHDM::any *pexpr,
                                                ValuedComponentI *instance) {
  // `.y(out[3:0])` / `.bus({hi, lo[1:0]})` (IEEE 1800-2023 23.2.2.1): each
  // port_reference is a name with an optional constant select.  Compiling the
  // Port_expression as one expression kept only the first name, so
  // `.y(out[3:0])` connected all of `out` and `.bus({hi, lo})` only `hi`.
  UHDM::Serializer &s = compileDesign->getSerializer();
  std::vector<any *> refs;
  for (NodeId pref = fC->Child(Port_expression); pref;
       pref = fC->Sibling(pref)) {
    if (fC->Type(pref) != VObjectType::paPort_reference) continue;
    NodeId nameId = fC->Child(pref);
    NodeId sel = fC->Sibling(nameId);
    NodeId selItem = sel ? fC->Child(sel) : InvalidNodeId;
    const bool hasSelect =
        selItem && (fC->Child(selItem) || fC->Sibling(selItem));
    any *e = nullptr;
    if (hasSelect) {
      e = compileSelectExpression(component, fC, selItem, fC->SymName(nameId),
                                  compileDesign, Reduce::No, pexpr, instance,
                                  false);
    }
    if (e == nullptr) {
      e = compileExpression(component, fC, pref, compileDesign, Reduce::No,
                            pexpr, instance, false);
    }
    if (e) refs.push_back(e);
  }
  if (refs.empty()) return nullptr;
  if (refs.size() == 1) return refs[0];
  operation *op = s.MakeOperation();
  op->VpiOpType(vpiConcatOp);
  fC->populateCoreMembers(Port_expression, Port_expression, op);
  op->VpiParent(pexpr);
  VectorOfany *ops = s.MakeAnyVec();
  op->Operands(ops);
  for (any *r : refs) {
    r->VpiParent(op);
    ops->push_back(r);
  }
  return op;
}

}  // namespace SURELOG
