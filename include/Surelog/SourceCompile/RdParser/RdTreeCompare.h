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
 * File:   RdTreeCompare.h
 *
 * The oracle of the recursive-descent parsers: a structural comparison of
 * two parse trees, and the log the -rdparser / -rdparser-check modes write.
 */

#ifndef SURELOG_RDTREECOMPARE_H
#define SURELOG_RDTREECOMPARE_H
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace antlr4 {
class Token;
namespace tree {
class ParseTree;
}
}  // namespace antlr4

namespace SURELOG::rd {

// Compares the trees in pre-order: for a rule node, its rule index and
// context class (labelled alternatives), its start and stop tokens and its
// child count; for a terminal, its token.  Returns "" when they are equal,
// else a description of the first difference, and its token in *where.
std::string compareParseTrees(antlr4::tree::ParseTree* expected,
                              antlr4::tree::ParseTree* actual,
                              const std::vector<std::string>& ruleNames,
                              antlr4::Token** where);

// Appends one line to the file named by $SURELOG_RDPARSER_LOG, or to stderr
// when it is not set.  Thread safe.
void rdLog(std::string_view line);

}  // namespace SURELOG::rd

#endif  // SURELOG_RDTREECOMPARE_H
