/*
 Copyright 2020 Alain Dargelas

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
 * File:   Netlist.cpp
 * Author: alain
 *
 * Created on Mar 1, 2020, 8:03 PM
 */

#include "Surelog/Design/Netlist.h"

#include <uhdm/param_assign.h>
#include <uhdm/variables.h>

namespace SURELOG {

Netlist::~Netlist() {  // NOLINT(modernize-use-equals-default)
  // Why are these not deleted ?
  /*
  delete m_interfaces;
  delete m_interface_arrays;
  delete m_nets;
  delete m_ports;
  delete m_gen_scope_arrays;
  delete m_variables;
  delete m_array_vars;
  delete m_array_nets;
  delete m_delays;
  delete m_ranges;
  delete m_assign_stmts;
  delete m_param_assigns;
  */
}

template <typename T, typename NameOf>
const std::vector<uint32_t>* Netlist::lookupNamed(NameIndex& idx,
                                                  const std::vector<T*>* vec,
                                                  std::string_view name,
                                                  NameOf nameOf) {
  static const std::vector<uint32_t> kNone;
  if (vec == nullptr) return &kNone;
  // Rebuilt when the vector is replaced, shrinks, or no longer holds the
  // last element indexed where it was; otherwise only the appended tail is
  // indexed (the vectors grow one element at a time, interleaved with
  // lookups).
  if (idx.vec != vec || vec->size() < idx.size ||
      (idx.size > 0 && (*vec)[idx.size - 1] != idx.last)) {
    idx = NameIndex();
    idx.vec = vec;
  }
  for (size_t i = idx.size; i < vec->size(); i++) {
    const T* e = (*vec)[i];
    std::string_view n = e ? nameOf(e) : std::string_view();
    if (n.empty()) {
      idx.complete = false;
    } else {
      idx.pos[std::string(n)].push_back((uint32_t)i);
    }
  }
  idx.size = vec->size();
  idx.last = idx.size ? (*vec)[idx.size - 1] : nullptr;
  // An element with no name yet may get one later, anywhere in the order.
  if (!idx.complete) return nullptr;
  auto it = idx.pos.find(std::string(name));
  return it != idx.pos.end() ? &it->second : &kNone;
}

const std::vector<uint32_t>* Netlist::paramAssignsNamed(std::string_view name) {
  return lookupNamed(m_paramAssignIndex, m_param_assigns, name,
                     [](const UHDM::param_assign* pa) {
                       return pa->Lhs() ? pa->Lhs()->VpiName()
                                        : std::string_view();
                     });
}

const std::vector<uint32_t>* Netlist::variablesNamed(std::string_view name) {
  return lookupNamed(m_variableIndex, m_variables, name,
                     [](const UHDM::variables* v) { return v->VpiName(); });
}

}  // namespace SURELOG
