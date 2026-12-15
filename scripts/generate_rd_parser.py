#!/usr/bin/env python3
# Copyright 2026 Alain Dargelas
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""Generate a recursive-descent parser from an ANTLR4 parser grammar.

The generated parser builds the SAME parse tree as the ANTLR-generated one:
instances of the generated `<Grammar>::<Rule>Context` classes, with the same
children, start/stop tokens and parent links, so every listener runs
unchanged.  It does not use ANTLR's prediction (ALL(*)): each decision is
resolved by

  * LL(1), from FIRST sets and (for an empty path) FOLLOW sets, when the
    alternatives' lookahead sets are disjoint;
  * otherwise by bounded speculation: the candidate alternatives (those whose
    LL(1) set holds the next token) are tried IN ORDER in a recognise-only
    mode, and the first one that parses AND is followed by a token that can
    follow the decision is taken.  Rule invocations are memoised during
    speculation (packrat), so a parse is linear in the input size.

Left-recursive rules are rewritten the way ANTLR rewrites them (primary
alternatives, then a precedence-climbing loop over the binary and suffix
alternatives), which yields ANTLR's tree shape.

The parsers are generated at build time (CMakeLists.txt, target
GenerateRdParsers) into <build>/generated/src/SourceCompile/RdParser/, from
the parser grammar alone; a change to the grammar or to this script reruns
it.  By hand:

  scripts/generate_rd_parser.py --grammar grammar/SV3_1aParser.g4 \
      --parser SV3_1aParser --class SvRdParser --start top_level_rule \
      --token-capacity 512 --out-cpp SvRdParser.cpp --out-h SvRdParser.h \
      --header-include SvRdParser.h
"""

import argparse
import os
import re
import sys

# --------------------------------------------------------------------------
# .g4 reading


def lex_g4(text):
  toks = []
  i, n = 0, len(text)
  while i < n:
    c = text[i]
    if c.isspace():
      i += 1
      continue
    if text.startswith('//', i):
      j = text.find('\n', i)
      i = n if j < 0 else j
      continue
    if text.startswith('/*', i):
      i = text.find('*/', i) + 2
      continue
    if c == '{':
      depth, j = 0, i
      while True:
        if text[j] == '{':
          depth += 1
        elif text[j] == '}':
          depth -= 1
          if depth == 0:
            break
        j += 1
      body = text[i + 1:j]
      j += 1
      if j < n and text[j] == '?':
        toks.append(('PRED', body.strip()))
        j += 1
      else:
        toks.append(('ACTION', body))
      i = j
      continue
    if c == '<':
      j = text.find('>', i)
      toks.append(('OPT', text[i + 1:j].replace(' ', '')))
      i = j + 1
      continue
    if c.isalpha() or c == '_':
      j = i
      while j < n and (text[j].isalnum() or text[j] == '_'):
        j += 1
      toks.append(('ID', text[i:j]))
      i = j
      continue
    if text.startswith('::', i):
      toks.append(('P', '::'))
      i += 2
      continue
    if c in ':|;()?*+#@=,.':
      toks.append(('P', c))
      i += 1
      continue
    raise SystemExit(f'g4: unexpected character {c!r} at offset {i}')
  return toks


class Tok:
  def __init__(self, name):
    self.name = name


class Ref:
  def __init__(self, name):
    self.name = name
    self.prec = None  # precedence argument of a left-recursive call


class Pred:
  def __init__(self, code):
    self.code = code


class Block:
  def __init__(self, alts, kind=''):
    self.alts = alts
    self.kind = kind  # '', '?', '*', '+'
    # `*?`, `+?`, `??`: when leaving the block and staying in it both
    # parse, ANTLR leaves (its exit branch comes first in the decision).
    self.greedy = True


class Alt:
  def __init__(self, elems, label=None, assoc_right=False):
    self.elems = elems
    self.label = label
    self.assoc_right = assoc_right


class Rule:
  def __init__(self, name, alts):
    self.name = name
    self.alts = alts
    self.index = 0
    self.lr = None  # (primary_alts, [(prec, alt)]) for a left-recursive rule


class G4Parser:
  def __init__(self, toks):
    self.t = toks
    self.i = 0

  def peek(self, k=0):
    return self.t[self.i + k] if self.i + k < len(self.t) else ('EOF', '')

  def take(self, kind=None, val=None):
    tok = self.peek()
    if (kind and tok[0] != kind) or (val and tok[1] != val):
      raise SystemExit(f'g4: expected {kind} {val}, got {tok}')
    self.i += 1
    return tok

  def grammar(self):
    rules = []
    while self.peek()[0] != 'EOF':
      tok = self.peek()
      if tok == ('ID', 'parser') and self.peek(1) == ('ID', 'grammar'):
        self.i += 2
        self.take('ID')
        self.take('P', ';')
      elif tok == ('ID', 'options'):
        self.i += 1
        self.take('ACTION')
      elif tok == ('P', '@'):
        self.i += 1
        self.take('ID')
        if self.peek() == ('P', '::'):
          self.i += 1
          self.take('ID')
        self.take('ACTION')
      else:
        name = self.take('ID')[1]
        self.take('P', ':')
        alts = self.alts()
        self.take('P', ';')
        rules.append(Rule(name, alts))
    return rules

  def alts(self):
    alts = [self.alt()]
    while self.peek() == ('P', '|'):
      self.i += 1
      alts.append(self.alt())
    return alts

  def alt(self):
    assoc_right = False
    if self.peek()[0] == 'OPT':
      opt = self.take('OPT')[1]
      if opt != 'assoc=right':
        raise SystemExit(f'g4: unsupported option <{opt}>')
      assoc_right = True
    elems = []
    while True:
      tok = self.peek()
      if tok[0] == 'ID':
        self.i += 1
        atom = Tok(tok[1]) if tok[1][0].isupper() else Ref(tok[1])
      elif tok == ('P', '('):
        self.i += 1
        atom = Block(self.alts())
        self.take('P', ')')
      elif tok[0] == 'PRED':
        self.i += 1
        elems.append(Pred(tok[1]))
        continue
      else:
        break
      suffix = self.peek()
      if suffix[0] == 'P' and suffix[1] in '?*+':
        self.i += 1
        if isinstance(atom, Block) and atom.kind == '':
          atom.kind = suffix[1]
        else:
          atom = Block([Alt([atom])], suffix[1])
        if self.peek() == ('P', '?'):
          self.i += 1
          atom.greedy = False
      elems.append(atom)
    label = None
    if self.peek() == ('P', '#'):
      self.i += 1
      label = self.take('ID')[1]
    return Alt(elems, label, assoc_right)


# --------------------------------------------------------------------------
# Left recursion (ANTLR's LeftRecursiveRuleAnalyzer)


def is_self(e, name):
  return isinstance(e, Ref) and e.name == name


def set_inner_prec(elems, name):
  for e in elems:
    if isinstance(e, Ref) and e.name == name and e.prec is None:
      e.prec = 0
    elif isinstance(e, Block):
      for a in e.alts:
        set_inner_prec(a.elems, name)


def rewrite_left_recursion(rule):
  if not any(a.elems and is_self(a.elems[0], rule.name) for a in rule.alts):
    return
  n = len(rule.alts)
  primary, binary, suffix = [], [], []
  for i, alt in enumerate(rule.alts, 1):
    if alt.label:
      raise SystemExit(f'{rule.name}: labels on left-recursive rules')
    prec = n - i + 1
    elems = alt.elems
    starts = is_self(elems[0], rule.name)
    ends = len(elems) > 1 and is_self(elems[-1], rule.name)
    if starts and ends:
      body = elems[1:]
      body[-1].prec = prec if alt.assoc_right else prec + 1
      set_inner_prec(body, rule.name)
      binary.append((prec, Alt(body)))
    elif starts:
      body = elems[1:]
      set_inner_prec(body, rule.name)
      suffix.append((prec, Alt(body)))
    else:
      if is_self(elems[-1], rule.name):
        elems[-1].prec = prec
      set_inner_prec(elems, rule.name)
      primary.append(alt)
  # ANTLR's loop: the binary alternatives, then the suffix ones
  rule.lr = (primary, binary + suffix)


# --------------------------------------------------------------------------
# FIRST / nullable / FOLLOW


def g_and(a, b):
  if a is None:
    return b
  if b is None:
    return a
  return f'({a}) && ({b})'


def merge_first(dst, src, guard=None):
  changed = False
  for tok, g in src.items():
    g = g_and(guard, g)
    if tok not in dst:
      dst[tok] = g
      changed = True
    else:
      old = dst[tok]
      if old is None:
        continue
      new = None if g is None else (old if old == g else f'({old}) || ({g})')
      if new != old:
        dst[tok] = new
        changed = True
  return changed


class Analysis:
  def __init__(self, rules):
    self.rules = {r.name: r for r in rules}
    self.first = {r.name: {} for r in rules}
    self.nullable = {r.name: False for r in rules}
    self.nullguard = {r.name: None for r in rules}
    changed = True
    while changed:
      changed = False
      for r in rules:
        f, nl, ng = self.alts_info(rule_alts(r))
        if merge_first(self.first[r.name], f):
          changed = True
        if nl and not self.nullable[r.name]:
          self.nullable[r.name] = True
          self.nullguard[r.name] = ng
          changed = True

  def elem_info(self, e):
    """(first: {tok: guard}, nullable, nullguard)"""
    if isinstance(e, Tok):
      return {e.name: None}, False, None
    if isinstance(e, Ref):
      return self.first[e.name], self.nullable[e.name], self.nullguard[e.name]
    if isinstance(e, Pred):
      return {}, True, e.code
    f, nl, ng = self.alts_info(e.alts)
    if e.kind in ('?', '*'):
      return f, True, None
    return f, nl, ng

  def alts_info(self, alts):
    first, nullable, nullguard = {}, False, None
    for a in alts:
      f, nl, ng = self.seq_info(a.elems)
      merge_first(first, f)
      if nl:
        if not nullable:
          nullguard = ng
        elif nullguard is not None:
          nullguard = None if ng is None else f'({nullguard}) || ({ng})'
        nullable = True
    return first, nullable, nullguard

  def seq_info(self, elems):
    first, guard = {}, None
    for e in elems:
      if isinstance(e, Pred):
        guard = g_and(guard, e.code)
        continue
      f, nl, ng = self.elem_info(e)
      merge_first(first, f, guard)
      if not nl:
        return first, False, None
      guard = g_and(guard, ng)
    return first, True, guard


class First2:
  """Two-token lookahead, ignoring predicates (a superset, which is safe:
  an alternative is ruled out only when no string of it can start with the
  two next tokens).  A set of strings is (nullable, singles, pairs): the
  strings of one token, and for each first token the possible second ones;
  token sets are int bitsets over self.index."""

  def __init__(self, rules):
    self.index = {}
    self.names = []
    self.info = {r.name: (False, 0, {}) for r in rules}
    changed = True
    while changed:
      changed = False
      for r in rules:
        new = self.alts(rule_alts(r))
        if self.grow(r.name, new):
          changed = True

  def bit(self, name):
    if name not in self.index:
      self.index[name] = len(self.names)
      self.names.append(name)
    return 1 << self.index[name]

  def grow(self, name, new):
    nl0, s0, p0 = self.info[name]
    nl, s1, p1 = new
    changed = (nl and not nl0) or (s1 | s0) != s0
    pairs = dict(p0)
    for t, b in p1.items():
      old = pairs.get(t, 0)
      if (old | b) != old:
        pairs[t] = old | b
        changed = True
    if changed:
      self.info[name] = (nl0 or nl, s0 | s1, pairs)
    return changed

  @staticmethod
  def first1(x):
    nl, singles, pairs = x
    f = singles
    for t in pairs:
      f |= t
    return f

  @staticmethod
  def union(a, b):
    pairs = dict(a[2])
    for t, v in b[2].items():
      pairs[t] = pairs.get(t, 0) | v
    return (a[0] or b[0], a[1] | b[1], pairs)

  def concat(self, a, b):
    if not a[0] and not a[1] and not a[2]:
      return a  # the empty language
    nl = a[0] and b[0]
    singles = (a[1] if b[0] else 0) | (b[1] if a[0] else 0)
    pairs = dict(a[2])
    fb = self.first1(b)
    if fb:
      s = a[1]
      while s:
        low = s & -s
        pairs[low] = pairs.get(low, 0) | fb
        s ^= low
    if a[0]:
      for t, v in b[2].items():
        pairs[t] = pairs.get(t, 0) | v
    return (nl, singles, pairs)

  def elem(self, e):
    if isinstance(e, Tok):
      return (False, self.bit(e.name), {})
    if isinstance(e, Ref):
      return self.info[e.name]
    if isinstance(e, Pred):
      return (True, 0, {})
    x = self.alts(e.alts)
    if e.kind in ('*', '+'):
      x = self.union(x, self.concat(x, x))
    if e.kind in ('?', '*'):
      x = (True, x[1], x[2])
    return x

  def alts(self, alts):
    x = (False, 0, {})
    for a in alts:
      x = self.union(x, self.seq(a.elems))
    return x

  def seq(self, elems):
    x = (True, 0, {})
    for e in elems:
      x = self.concat(x, self.elem(e))
    return x


def has_ref(alts):
  for a in alts:
    for e in a.elems:
      if isinstance(e, Ref):
        return True
      if isinstance(e, Block) and has_ref(e.alts):
        return True
  return False


def rule_alts(r):
  """The alternatives of a rule as a single sequence for the analysis."""
  if r.lr:
    primary, loop = r.lr
    return [Alt([Block(primary), Block([a for _, a in loop], '*')])]
  return r.alts


# --------------------------------------------------------------------------
# Code generation


def ctx_class(name):
  return name[0].upper() + name[1:] + 'Context'


def rule_const(name):
  return 'Rule' + name[0].upper() + name[1:]


class Gen:
  def __init__(self, rules, parser, cls, start, ana):
    self.rules = rules
    self.rmap = {r.name: r for r in rules}
    self.P = parser
    self.C = cls
    self.start = start
    self.A = ana
    self.sets = {}      # frozenset -> id
    self.set_list = []
    self.sites = []     # (follow set id, reaches_end)
    self.decisions = []  # generated predictor code
    self.alt_fns = []   # generated alternative functions
    self.guards = {}    # predicate code -> guard function name
    self.ndec = 0
    self.global_follow = {r.name: set() for r in rules}
    self.F2 = First2(rules)
    self.nonstatic_rules = set()  # rules with a decision that speculates
    self.l2fns = []     # (name, code) of the two-token filters
    self.nl2 = 0
    self.compute_global_follow()

  # ---- sets
  def set_id(self, toks):
    key = frozenset(toks)
    if key not in self.sets:
      self.sets[key] = len(self.set_list)
      self.set_list.append(sorted(key))
    return self.sets[key]

  # ---- local follow: walk a rule's structure with the continuation set
  def seq_follow(self, elems, after, visit):
    """after = (tokens, reaches_end).  Calls visit(elem, follow) for each
    element (follow = what may come after it within the rule)."""
    follows = [None] * len(elems)
    cur = (set(after[0]), after[1])
    for k in range(len(elems) - 1, -1, -1):
      follows[k] = cur
      e = elems[k]
      f, nl, _ = self.A.elem_info(e)
      if isinstance(e, Pred):
        continue
      if nl:
        cur = (cur[0] | set(f), cur[1])
      else:
        cur = (set(f), False)
    for e, fo in zip(elems, follows):
      visit(e, fo)
      if isinstance(e, Block):
        inner = fo
        if e.kind in ('*', '+'):
          f, _, _ = self.A.elem_info(e)
          inner = (fo[0] | set(f), fo[1])
        for a in e.alts:
          self.seq_follow(a.elems, inner, visit)

  def rule_walk(self, r, visit):
    if r.lr:
      primary, loop = r.lr
      lf, _, _ = self.A.alts_info([a for _, a in loop])
      after = (set(lf), True)
      for a in primary:
        self.seq_follow(a.elems, after, visit)
      for _, a in loop:
        self.seq_follow(a.elems, after, visit)
    else:
      for a in r.alts:
        self.seq_follow(a.elems, (set(), True), visit)

  def compute_global_follow(self):
    calls = []  # (callee, caller, follow tokens, reaches_end)
    for r in self.rules:
      def visit(e, fo, r=r):
        if isinstance(e, Ref):
          calls.append((e.name, r.name, fo[0], fo[1]))
      self.rule_walk(r, visit)
    changed = True
    while changed:
      changed = False
      for callee, caller, toks, end in calls:
        s = self.global_follow[callee]
        before = len(s)
        s |= toks
        if end:
          s |= self.global_follow[caller]
        if len(s) != before:
          changed = True

  # ---- guards
  def guard_expr(self, code):
    code = re.sub(r'_input->LA\(', 'LA(', code)
    code = re.sub(r'\b([A-Z][A-Za-z0-9_]*)\b(?!\s*\()',
                  lambda m: f'{self.P}::{m.group(1)}', code)
    return code

  def cand_test(self, first, extra=None):
    """C++ condition: the next token `la` can start this path."""
    plain = [t for t, g in first.items() if g is None]
    guarded = [(t, g) for t, g in first.items() if g is not None]
    parts = []
    if plain:
      parts.append(f'inSet({self.set_id(plain)}, la)')
    for t, g in sorted(guarded):
      parts.append(f'(la == {self.tok(t)} && ({self.guard_expr(g)}))')
    if extra:
      parts.append(extra)
    return ' || '.join(parts) if parts else 'false'

  def tok(self, name):
    if name == 'EOF':
      return 'antlr4::Token::EOF'
    return f'{self.P}::{name}'

  # ---- structure: element follows, alternative containers
  def prepare(self):
    """Follow sets of every element and the container of every alternative
    (what comes after it): ('end',), ('block', alt, j), ('loop', alt, j, B)
    or ('lrloop', rule)."""
    self.follow_of = {}
    self.container = {}
    self.rule_of_alt = {}

    def visit(e, fo):
      self.follow_of[id(e)] = fo

    def walk(alt, rule):
      self.rule_of_alt[id(alt)] = rule
      for j, e in enumerate(alt.elems):
        if isinstance(e, Block):
          for a in e.alts:
            if e.kind in ('', '?'):
              self.container[id(a)] = ('block', alt, j)
            else:
              self.container[id(a)] = ('loop', alt, j, e)
            walk(a, rule)

    for r in self.rules:
      self.rule_walk(r, visit)
      if r.lr:
        primary, loop = r.lr
        r.pblock = Block(primary)
        lf, _, _ = self.A.alts_info([a for _, a in loop])
        self.follow_of[id(r.pblock)] = (set(lf), True)
        for a in primary + [a for _, a in loop]:
          self.container[id(a)] = ('lrloop', r)
          walk(a, r)
      else:
        for a in r.alts:
          self.container[id(a)] = ('end',)
          walk(a, r)

  # ---- continuations: parse the rest of a rule from a position
  def kname(self, alt, i):
    key = ('k', id(alt), i)
    if key not in self.kfns:
      name = f'k{len(self.kfns)}'
      self.kfns[key] = name
      self.kwork.append((name, 'seq', alt, i))
    return self.kfns[key]

  def kloop_name(self, block, palt, j):
    key = ('loop', id(block))
    if key not in self.kfns:
      name = f'k{len(self.kfns)}'
      self.kfns[key] = name
      self.kwork.append((name, 'loop', block, (palt, j)))
    return self.kfns[key]

  def klr_name(self, r):
    key = ('lr', r.name)
    if key not in self.kfns:
      name = f'k{len(self.kfns)}'
      self.kfns[key] = name
      self.kwork.append((name, 'lr', r, None))
    return self.kfns[key]

  def cont_of(self, alt):
    """The continuation after the end of `alt`."""
    c = self.container[id(alt)]
    if c[0] == 'end':
      return 'kEnd'
    if c[0] == 'block':
      return self.kname(c[1], c[2] + 1)
    if c[0] == 'loop':
      return self.kloop_name(c[3], c[1], c[2])
    return self.klr_name(c[1])

  def gen_k(self, name, kind, obj, extra):
    C = self.C
    body = []
    if kind == 'seq':
      alt, i = obj, extra
      rule = self.rule_of_alt[id(alt)]
      for j in range(i, len(alt.elems)):
        body += self.gen_elem(alt.elems[j], rule, 2, alt, j)
      tail = self.cont_of(alt)
    elif kind == 'loop':
      block, (palt, j) = obj, extra
      info = self.block_info[id(block)]
      body += self.loop_code(info['dloop'], info['fns'], '  ')
      tail = self.kname(palt, j + 1)
    else:
      r = obj
      fns, d = r.lr_info
      n = len(fns)
      body.append('  for (;;) {')
      body.append(f'    const int alt = {d}(prec);')
      body.append(f'    if (alt == {n + 1}) break;')
      body.append('    if (alt == 0) return fail();')
      body.append('    switch (alt) {')
      for k, fn in enumerate(fns):
        body.append(f'      case {k + 1}: if (!{fn}(c)) return false; break;')
      body.append('    }')
      body.append('  }')
      tail = 'kEnd'
    code = [f'bool {C}::{name}(int prec) {{',
            '  (void)prec;',
            '  antlr4::ParserRuleContext* c = nullptr;',
            '  (void)c;'] + body + [f'  return {tail}(prec);', '}', '']
    self.kcode.append((name, code))

  # ---- code for a sequence
  def gen_seq(self, alt, rule, ind):
    out = []
    for j, e in enumerate(alt.elems):
      out += self.gen_elem(e, rule, ind, alt, j)
    return out

  def loop_code(self, d, fns, sp):
    n = len(fns)
    lines = [f'{sp}for (;;) {{',
             f'{sp}  const int alt = {d}();',
             f'{sp}  if (alt == {n + 1}) break;',
             f'{sp}  switch (alt) {{']
    lines += [f'{sp}    case {k + 1}: if (!{fn}(c)) return false; break;'
              for k, fn in enumerate(fns)]
    lines += [f'{sp}    default: return fail();', f'{sp}  }}', f'{sp}}}']
    return lines

  def site_of(self, e, rule, owner, j):
    if id(e) not in self.site_ids:
      fo = self.follow_of[id(e)]
      self.site_ids[id(e)] = len(self.sites)
      self.sites.append((self.set_id(fo[0]), fo[1], e.name, rule.name,
                         self.kname(owner, j + 1)))
    return self.site_ids[id(e)]

  def block_decisions(self, e, rule, owner, j):
    """The alternative functions and decisions of a block, made once."""
    if id(e) in self.block_info:
      return self.block_info[id(e)]
    info = {}
    self.block_info[id(e)] = info
    fo = self.follow_of[id(e)]
    after_block = self.kname(owner, j + 1)
    # ANTLR matches a block of single tokens as a SET, with consume() and not
    # match(): EOF matched there does not set its matched-EOF flag, and the
    # rules exited after it keep their last real token as their stop.
    is_set = len(e.alts) > 1 and all(
        len(a.elems) == 1 and isinstance(a.elems[0], Tok) for a in e.alts)
    info['fns'] = [self.gen_alt_fn(a, rule, eof_in_set=is_set)
                   for a in e.alts]
    fns = info['fns']
    if e.kind == '':
      info['d'] = self.gen_decision(rule, e.alts, fns, fo, False, False,
                                    after_block, None)
    elif e.kind == '?':
      info['d'] = self.gen_decision(rule, e.alts, fns, fo, True, False,
                                    after_block, after_block,
                                    greedy=e.greedy)
    else:
      f, _, _ = self.A.elem_info(e)
      inner = (fo[0] | set(f), fo[1])
      kl = self.kloop_name(e, owner, j)
      if e.kind == '+':
        info['d0'] = self.gen_decision(rule, e.alts, fns, inner, False, False,
                                       kl, None)
      info['dloop'] = self.gen_decision(rule, e.alts, fns, fo, True, True,
                                        kl, after_block, greedy=e.greedy)
    return info

  def gen_elem(self, e, rule, ind, owner, j):
    sp = ' ' * ind
    if isinstance(e, Tok):
      return [f'{sp}if (!match({self.tok(e.name)}, c)) return false;']
    if isinstance(e, Pred):
      return [f'{sp}if (!({self.guard_expr(e.code)})) return fail();']
    if isinstance(e, Ref):
      site = self.site_of(e, rule, owner, j)
      callee = self.rmap[e.name]
      if callee.lr:
        prec = e.prec if e.prec is not None else 0
        return [f'{sp}if (!r_{e.name}(c, {site}, {prec})) return false;']
      return [f'{sp}if (!r_{e.name}(c, {site})) return false;']
    # Block
    if e.kind == '' and len(e.alts) == 1:
      return self.gen_seq(e.alts[0], rule, ind)
    info = self.block_decisions(e, rule, owner, j)
    fns = info['fns']
    n = len(fns)
    lines = []
    calls = [f'{sp}    case {k + 1}: if (!{fn}(c)) return false; break;'
             for k, fn in enumerate(fns)]
    if e.kind == '':
      lines.append(f'{sp}switch ({info["d"]}()) {{')
      lines += calls
      lines.append(f'{sp}    default: return fail();')
      lines.append(f'{sp}}}')
    elif e.kind == '?':
      lines.append(f'{sp}switch ({info["d"]}()) {{')
      lines += calls
      lines.append(f'{sp}    case {n + 1}: break;')
      lines.append(f'{sp}    default: return fail();')
      lines.append(f'{sp}}}')
    else:
      if e.kind == '+':
        lines.append(f'{sp}switch ({info["d0"]}()) {{')
        lines += calls
        lines.append(f'{sp}    default: return fail();')
        lines.append(f'{sp}}}')
      lines += self.loop_code(info['dloop'], fns, sp)
    return lines

  def gen_alt_fn(self, alt, rule, eof_in_set=False):
    name = f'a{len(self.alt_fns)}'
    self.alt_fns.append(None)
    idx = len(self.alt_fns) - 1
    if eof_in_set and alt.elems[0].name == 'EOF':
      body = ['  if (!matchEofInSet(c)) return false;']
    else:
      body = self.gen_seq(alt, rule, 2)
    code = [f'bool {self.C}::{name}(antlr4::ParserRuleContext* c) {{',
            '  (void)c;'] + body + ['  return true;', '}', '']
    self.alt_fns[idx] = (name, code)
    return name

  def gen_decision(self, rule, alts, fns, fo, exit_opt, loop, alt_cont,
                   exit_cont, precs=None, greedy=True):
    """A predictor: returns 1..len(alts) for an alternative, len(alts)+1 for
    the exit (when exit_opt), 0 when no alternative fits.  `alt_cont` /
    `exit_cont` parse what comes after an alternative / the exit, for the
    ambiguous cases."""
    d = f'd{self.ndec}'
    self.ndec += 1
    infos = [self.A.seq_info(a.elems) for a in alts]
    # what may follow the decision block (the exit option) and what may
    # follow one alternative (for a loop: another iteration or the exit)
    if loop:
      f_all, _, _ = self.A.alts_info(alts)
      after = (fo[0] | set(f_all), fo[1])
    else:
      after = fo
    gfollow = self.global_follow[rule.name]
    # static LL(1) check
    la_sets = []
    static = precs is None
    for f, nl, ng in infos:
      if any(g is not None for g in f.values()) or (nl and ng is not None):
        static = False
      s = set(f)
      if nl:
        s |= after[0]
        if after[1]:
          s |= gfollow
      la_sets.append(s)
    if exit_opt:
      s = set(fo[0])
      if fo[1]:
        s |= gfollow
      la_sets.append(s)
    if static:
      seen = set()
      for s in la_sets:
        if s & seen:
          static = False
          break
        seen |= s
    n = len(alts)
    after_id = self.set_id(after[0])
    fo_id = self.set_id(fo[0])
    lines = [f'int {self.C}::{d}({"int prec" if precs else ""}) {{',
             '  const size_t la = LA(1);']
    if not static:
      self.nonstatic_rules.add(rule.name)
    if static:
      nullable_alt = None
      for k, (f, nl, ng) in enumerate(infos):
        if nl:
          nullable_alt = k + 1
      for k, (f, nl, ng) in enumerate(infos):
        if f:
          lines.append(f'  if (inSet({self.set_id(f)}, la)) return {k + 1};')
      if exit_opt:
        default = n + 1
      elif nullable_alt:
        default = nullable_alt
      else:
        default = 0
      lines.append(f'  return {default};')
    else:
      lines.append(f'  int cand[{n + 1}];')
      lines.append('  int nc = 0;')
      exit_test = (f'  if (followOk(la, {fo_id}, {str(fo[1]).lower()})) '
                   f'cand[nc++] = {n + 1};')
      if exit_opt and not greedy:
        # Non-greedy: the exit is the first candidate, so it wins when both
        # it and an alternative parse (the first viable one is taken).
        lines.append(exit_test)
      for k, (f, nl, ng) in enumerate(infos):
        extra = None
        if nl:
          extra = f'followOk(la, {after_id}, {str(after[1]).lower()})'
          if ng is not None:
            extra = f'(({self.guard_expr(ng)}) && {extra})'
        cond = self.cand_test(f, extra)
        if precs:
          cond = f'{precs[k]} >= prec && ({cond})'
        lines.append(f'  if ({cond}) cand[nc++] = {k + 1};')
      if exit_opt and greedy:
        lines.append(exit_test)
      fn_table = ', '.join(f'&{self.C}::{fn}' for fn in fns)
      conts = [alt_cont] * n + ([exit_cont] if exit_opt else [])
      k_table = ', '.join(f'&{self.C}::{k}' for k in conts)
      lines.append(f'  static constexpr AltFn kAlts[] = {{{fn_table}}};')
      lines.append(f'  static constexpr KFn kConts[] = {{{k_table}}};')
      lines += self.gen_ll2_filter(alts, after, gfollow)
      lines.append(f'  return resolve(cand, nc, kAlts, kConts, {n}, {after_id}, '
                   f'{str(after[1]).lower()});')
    lines += ['}', '']
    self.decisions.append((d, bool(precs), lines))
    return d

  def gen_ll2_filter(self, alts, after, gfollow):
    """Drops the candidates that cannot start with the next two tokens."""
    F2 = self.F2
    checks = []
    for k, a in enumerate(alts):
      nl, singles, pairs = F2.seq(a.elems)
      if nl:
        continue  # its second token may be anything after the decision
      # (second tokens, whether the alternative may end after the first)
      table = {t1: (t2, False) for t1, t2 in pairs.items()}
      t = singles
      while t:
        low = t & -t
        table[low] = (table.get(low, (0, False))[0], True)
        t ^= low
      name = f'l{self.nl2}'
      self.nl2 += 1
      by_set = {}
      for t1, v in table.items():
        by_set.setdefault(v, []).append(F2.names[t1.bit_length() - 1])
      after_id = self.set_id(after[0])
      code = [f'bool {self.C}::{name}(size_t la, size_t la2) {{',
              '  switch (la) {']
      for (t2, single), t1s in sorted(by_set.items(), key=lambda x: sorted(x[1])):
        for t1 in sorted(t1s):
          code.append(f'    case {self.tok(t1)}:')
        names = []
        b = t2
        while b:
          low = b & -b
          names.append(F2.names[low.bit_length() - 1])
          b ^= low
        conds = []
        if names:
          conds.append(f'inSet({self.set_id(names)}, la2)')
        if single:
          # what follows the decision, exactly (the invocation stack's)
          conds.append(f'followOk(la2, {after_id}, {str(after[1]).lower()})')
        code.append(f'      return {" || ".join(conds) if conds else "false"};')
      code += ['    default:', '      return false;', '  }', '}', '']
      self.l2fns.append((name, code))
      checks.append((k + 1, name))
    if not checks:
      return []
    lines = ['  if (nc > 1 && m_ll2) {',
             '    const size_t la2 = LA(2);',
             '    int kept = 0;',
             '    int last = 0;',
             '    for (int i = 0; i < nc; ++i) {',
             '      bool ok = true;',
             '      switch (cand[i]) {']
    for alt, name in checks:
      lines.append(f'        case {alt}: ok = {name}(la, la2); break;')
    lines += ['        default: break;',
              '      }',
              '      if (ok) {',
              '        last = cand[i];',
              '        cand[kept++] = last;',
              '      }',
              '    }',
              '    nc = kept;',
              '    // Every candidate starts with `la`: the input fails at la2.',
              '    if (kept == 0) {',
              '      failAt(m_pos + 1);',
              '      return 0;',
              '    }',
              '    if (kept == 1) return last;',
              '  }']
    return lines

  # ---- rules
  def gen_rule(self, r):
    P, C = self.P, self.C
    cls = f'{P}::{ctx_class(r.name)}'
    lines = []
    lr = r.lr is not None
    labeled = any(a.label for a in r.alts)
    sig_extra = ', int prec' if lr else ''
    # the body
    body = []
    if lr:
      primary, loop = r.lr
      pblock = r.pblock
      kl = self.klr_name(r)
      pfns = [self.gen_alt_fn(a, r) for a in primary]
      pd = self.gen_decision(r, primary, pfns, self.follow_of[id(pblock)],
                             False, False, kl, None)
      fns = [self.gen_alt_fn(a, r) for _, a in loop]
      d = self.gen_decision(r, [a for _, a in loop], fns, (set(), True),
                            True, True, kl, 'kEnd', precs=[p for p, _ in loop])
      r.lr_info = (fns, d)
      n = len(loop)
      body.append(f'  switch ({pd}()) {{')
      for k, fn in enumerate(pfns):
        body.append(f'    case {k + 1}: if (!{fn}(c)) return false; break;')
      body.append('    default: return fail();')
      body.append('  }')
      body.append('  for (;;) {')
      body.append(f'    const int alt = {d}(prec);')
      body.append(f'    if (alt == {n + 1}) break;')
      body.append('    if (alt == 0) return fail();')
      body.append(f'    if (m_build) c = pushRecursion(c, newCtx<{cls}>(p, site));')
      body.append('    switch (alt) {')
      for k, fn in enumerate(fns):
        body.append(f'      case {k + 1}: if (!{fn}(c)) return false; break;')
      body.append('    }')
      body.append('  }')
    elif len(r.alts) == 1:
      body += self.gen_seq(r.alts[0], r, 2)
    else:
      fns = [self.gen_alt_fn(a, r) for a in r.alts]
      d = self.gen_decision(r, r.alts, fns, (set(), True), False, False,
                            'kEnd', None)
      body.append(f'  switch ({d}()) {{')
      for k, (a, fn) in enumerate(zip(r.alts, fns)):
        if labeled:
          body.append(f'    case {k + 1}:')
          body.append(f'      if (m_build) c = relabel<{P}::{ctx_class(a.label)}>'
                      f'(static_cast<{cls}*>(c), p);')
          body.append(f'      if (!{fn}(c)) return false;')
          body.append('      break;')
        else:
          body.append(f'    case {k + 1}: if (!{fn}(c)) return false; break;')
      body.append('    default: return fail();')
      body.append('  }')
    lines.append(f'bool {C}::b_{r.name}(antlr4::ParserRuleContext*& c, '
                 f'antlr4::ParserRuleContext* p, uint32_t site{sig_extra}) {{')
    lines.append('  (void)p; (void)site;')
    lines += body
    lines.append('  return true;')
    lines.append('}')
    lines.append('')
    # the wrapper
    prec_arg = 'prec' if lr else '0'
    lines.append(f'bool {C}::r_{r.name}(antlr4::ParserRuleContext* p, '
                 f'uint32_t site{sig_extra}) {{')
    if not lr and r.name not in self.nonstatic_rules and not has_ref(r.alts):
      # A leaf (tokens only, LL(1) decisions): cheaper to parse again than
      # to memoise, and with no decision that looks at its follow, it needs
      # no frame while speculating.
      lines.append(f'  if (!m_build) return !m_abort && !m_stop && '
                   f'b_{r.name}(p, p, site);')
    lines.append(f'  RuleFrame frame(this, {P}::{rule_const(r.name)}, '
                 f'{prec_arg}, site);')
    lines.append('  if (frame.done()) return frame.result();')
    lines.append('  antlr4::ParserRuleContext* c = nullptr;')
    if lr:
      lines.append(f'  if (m_build) c = startRecursion(newCtx<{cls}>(p, site));')
    else:
      lines.append(f'  if (m_build) c = startRule(newCtx<{cls}>(p, site), p);')
    lines.append(f'  const bool ok = b_{r.name}(c, p, site{", prec" if lr else ""});')
    if lr:
      lines.append('  if (ok && m_build) endRecursion(c, p);')
    else:
      lines.append('  if (ok && m_build) endRule(c);')
    lines.append('  return frame.finish(ok);')
    lines.append('}')
    lines.append('')
    return lines

  def generate(self, out_cpp, out_h, header_rel):
    self.kfns = {}
    self.kwork = []
    self.kcode = []
    self.block_info = {}
    self.site_ids = {}
    self.prepare()
    rule_code = []
    for r in self.rules:
      rule_code += self.gen_rule(r)
    while self.kwork:
      name, kind, obj, extra = self.kwork.pop(0)
      self.gen_k(name, kind, obj, extra)
    P, C = self.P, self.C
    # ---- header
    h = []
    guard = f'SURELOG_{C.upper()}_H'
    h.append(f'// Generated by scripts/generate_rd_parser.py from {P}.g4: '
             'DO NOT EDIT.')
    h.append(f'#ifndef {guard}')
    h.append(f'#define {guard}')
    h.append('#pragma once')
    h.append('')
    h.append('#include <Surelog/SourceCompile/RdParser/RdParserBase.h>')
    h.append('')
    h.append(f'#include <parser/{P}.h>')
    h.append('')
    h.append('namespace SURELOG::rd {')
    h.append('')
    h.append(f'class {C} final : public RdParserBase {{')
    h.append(' public:')
    h.append(f'  explicit {C}(antlr4::TokenStream* tokens);')
    h.append(f'  ~{C}() override = default;')
    h.append('')
    h.append(f'  // Parses `{self.start}`; nullptr when the input is not '
             'valid (or too deep).')
    h.append(f'  {P}::{ctx_class(self.start)}* parse();')
    h.append('  // The tree of an empty input, over the EOF token of the stream: what')
    h.append('  // stands for the file when tooDeep() stopped the parse.')
    h.append(f'  {P}::{ctx_class(self.start)}* parseEmpty();')
    h.append('  // Parses with error recovery: at each syntax error, the failing')
    h.append('  // statement is deleted (setRecoveryTokens()) and the input parsed')
    h.append('  // again.  The failure tokens are in syntaxErrors(); nullptr when no')
    h.append('  // deletion makes the input valid, or it is too deep.')
    h.append(f'  {P}::{ctx_class(self.start)}* parseRecovering();')
    h.append('')
    h.append(' private:')
    h.append(f'  using AltFn = bool ({C}::*)(antlr4::ParserRuleContext*);')
    h.append(f'  using KFn = bool ({C}::*)(int);')
    h.append('  // A decision of the parse being built that a horizon hit went into')
    h.append('  // is counted: only then can a longer horizon change the outcome.')
    h.append('  int resolve(const int* cand, int nc, const AltFn* fns,')
    h.append('              const KFn* conts, int nalts, uint32_t afterSet,')
    h.append('              bool afterEnd) {')
    h.append('    if (nc < 2) return nc == 1 ? cand[0] : 0;')
    h.append('    const Frame& top = m_frames.back();')
    h.append('    uint64_t fbits[2] = {0, 0};')
    h.append('    std::memcpy(fbits, &fns, sizeof(fns));')
    h.append('    uint64_t key = fbits[0] * 0x9E3779B97F4A7C15ULL ^')
    h.append('                   (uint64_t{top.follow} << 8 | uint64_t(top.prec & 0xff)) * 0xC2B2AE3D27D4EB4FULL ^')
    h.append('                   (uint64_t{afterSet} << 1 | (afterEnd ? 1 : 0)) * 0x94D049BB133111EBULL;')
    h.append('    for (int i = 0; i < nc; ++i) key = (key ^ uint64_t(cand[i])) * 0xBF58476D1CE4E5B9ULL;')
    h.append('    int cached = 0;')
    h.append('    if (m_predOn && predFind(key, &cached)) return cached;')
    h.append('    const LookMark lm = beginLook();')
    h.append('    const uint64_t hits = m_horizonHits;')
    h.append('    const uint64_t truncations = m_truncations;')
    h.append('    const size_t savedLow = m_lowWater;')
    h.append('    m_lowWater = ~size_t{0};')
    h.append('    const int r = resolveInner(cand, nc, fns, conts, nalts, afterSet, afterEnd);')
    h.append('    if (m_horizonHits != hits && m_build) ++m_buildHits;')
    h.append('    // Cached when it read token types only, within the invocation: no')
    h.append('    // horizon, no text predicate, no continuation past this rule.')
    h.append('    if (m_predOn && !m_abort && !m_stop && m_horizonHits == hits &&')
    h.append('        m_truncations == truncations && m_lowWater >= m_frames.size() &&')
    h.append('        m_textPreds == lm.textPreds && m_look + 1 < m_types.size())')
    h.append('      predStore(key, m_look - m_pos + 1, r);')
    h.append('    if (savedLow < m_lowWater) m_lowWater = savedLow;')
    h.append('    endLook(lm);')
    h.append('    return r;')
    h.append('  }')
    h.append('  int resolveInner(const int* cand, int nc, const AltFn* fns,')
    h.append('                   const KFn* conts, int nalts, uint32_t afterSet,')
    h.append('                   bool afterEnd);')
    h.append('  bool continuationOk(KFn k, size_t from, size_t tokens = 0);')
    h.append('  bool quickFails(KFn k, size_t from);')
    h.append('  int probe(AltFn fn, KFn cont, size_t window, uint32_t afterSet, bool afterEnd,')
    h.append('            size_t* end, bool* exact);')
    h.append('  bool kEnd(int prec) { (void)prec; return true; }')
    for r in self.rules:
      extra = ', int prec' if r.lr else ''
      h.append(f'  bool r_{r.name}(antlr4::ParserRuleContext* p, uint32_t site{extra});')
      h.append(f'  bool b_{r.name}(antlr4::ParserRuleContext*& c, '
               f'antlr4::ParserRuleContext* p, uint32_t site{extra});')
    for name, _ in self.alt_fns:
      h.append(f'  bool {name}(antlr4::ParserRuleContext* c);')
    for d, has_prec, _ in self.decisions:
      h.append(f'  int {d}({"int prec" if has_prec else ""});')
    for name, _ in self.l2fns:
      h.append(f'  bool {name}(size_t la, size_t la2);')
    for name, _ in self.kcode:
      h.append(f'  bool {name}(int prec);')
    h.append('};')
    h.append('')
    h.append('}  // namespace SURELOG::rd')
    h.append('')
    h.append(f'#endif  // {guard}')
    # ---- source
    s = []
    s.append(f'// Generated by scripts/generate_rd_parser.py from {P}.g4: '
             'DO NOT EDIT.')
    s.append('// NOLINTBEGIN')
    s.append(f'#include "{header_rel}"')
    s.append('')
    s.append('#include <cstdlib>')
    s.append('#include <cstring>')
    s.append('#include <utility>')
    s.append('')
    s.append('namespace SURELOG::rd {')
    s.append('')
    s.append('namespace {')
    s.append(f'using T = {P};')
    s.append('const std::vector<std::vector<size_t>>& setTable() {')
    s.append('  static const std::vector<std::vector<size_t>> sets = {')
    for toks in self.set_list:
      s.append('      {' + ', '.join(
          ('antlr4::Token::EOF' if t == 'EOF' else f'T::{t}') for t in toks) + '},')
    s.append('  };')
    s.append('  return sets;')
    s.append('}')
    s.append('const std::vector<RdSite>& siteTable() {')
    s.append('  static const std::vector<RdSite> sites = {')
    for set_id, end, callee, caller, _ in self.sites:
      s.append(f'      {{{set_id}, {str(end).lower()}}},  // {caller} -> {callee}')
    s.append('  };')
    s.append('  return sites;')
    s.append('}')
    s.append('}  // namespace')
    s.append('')
    s.append(f'{C}::{C}(antlr4::TokenStream* tokens)')
    s.append(f'    : RdParserBase(tokens, setTable(), siteTable(), {self.token_cap}) {{}}')
    s.append('')
    s.append(f'{P}::{ctx_class(self.start)}* {C}::parse() {{')
    s.append('  // A continuation check cut short by its horizon succeeds; when that')
    s.append('  // optimism leads the parse astray, it can be redone with a horizon')
    s.append('  // four times as long, SURELOG_RDPARSER_RETRIES times (default none:')
    s.append('  // the caller falls back to ANTLR, which costs what a retry would,')
    s.append('  // and no file of the regression corpus needs one).')
    s.append('  int attempts = 1;')
    s.append('  if (const char* r = std::getenv("SURELOG_RDPARSER_RETRIES"))')
    s.append('    attempts += static_cast<int>(std::strtol(r, nullptr, 10));')
    s.append('  for (int attempt = 0; attempt < attempts; ++attempt) {')
    s.append('    if (!beginParse(attempt > 0)) return nullptr;')
    s.append('    for (int k = 0; k < attempt; ++k) m_horizonTokens *= 4;')
    s.append(f'    const bool ok = r_{self.start}(nullptr, kNoSite);')
    s.append('    if (ok && m_root != nullptr)')
    s.append(f'      return static_cast<{P}::{ctx_class(self.start)}*>(m_root);')
    s.append('    if (m_tooDeep || m_buildHits == 0) return nullptr;')
    s.append('    ++m_retries;')
    s.append('  }')
    s.append('  return nullptr;')
    s.append('}')
    s.append('')
    s.append(f'{P}::{ctx_class(self.start)}* {C}::parseRecovering() {{')
    s.append('  m_syntaxErrors.clear();')
    s.append('  m_deleted.clear();')
    s.append('  m_resumeIndex = ~size_t{0};')
    s.append('  m_noPredCache = false;')
    s.append(f'  {P}::{ctx_class(self.start)}* tree = parse();')
    s.append('  if (tree != nullptr || m_tooDeep) return tree;')
    s.append('  // Invalid: the failure points are taken from parses without the')
    s.append('  // prediction cache (see m_noPredCache), the first one included.')
    s.append('  m_noPredCache = true;')
    s.append('  // Every round deletes at least one token; past 100 errors the')
    s.append('  // input is not worth recovering.')
    s.append('  for (int round = 0; round < 100; ++round) {')
    s.append('    tree = parse();')
    s.append('    if (tree != nullptr || m_tooDeep) break;')
    s.append('    // A cascade (debris of the previous error) is not reported.')
    s.append('    const bool cascade = cascadeFailure();')
    s.append('    if (failureToken() == nullptr) break;')
    s.append('    if (!cascade) recordSyntaxError();')
    s.append('    if (!deleteAroundFailure(cascade)) break;')
    s.append('  }')
    s.append('  m_noPredCache = false;')
    s.append('  sortSyntaxErrors();')
    s.append('  return tree;')
    s.append('}')
    s.append('')
    s.append(f'{P}::{ctx_class(self.start)}* {C}::parseEmpty() {{')
    s.append('  if (!beginParse()) return nullptr;')
    s.append('  keepOnlyEof();')
    s.append(f'  const bool ok = r_{self.start}(nullptr, kNoSite);')
    s.append('  if (!ok || m_root == nullptr) return nullptr;')
    s.append(f'  return static_cast<{P}::{ctx_class(self.start)}*>(m_root);')
    s.append('}')
    s.append('')
    s.append(f'int {C}::resolveInner(const int* cand, int nc, const AltFn* fns,')
    s.append('                   const KFn* conts, int nalts, uint32_t afterSet,')
    s.append('                   bool afterEnd) {')
    s.append('  if (nc == 0) return 0;')
    s.append('  if (nc == 1) return cand[0];')
    s.append('  // Prediction, as ANTLR does it: look k tokens ahead (k = 8, 16, 32;')
    s.append('  // the two-token filter has run already, and a shorter window costs')
    s.append('  // more probes than it saves) and drop the candidates that fail')
    s.append('  // within them; one left is the choice, with no full parse of any')
    s.append('  // alternative.')
    s.append('  int alive[64];')
    s.append('  int na = 0;')
    s.append('  for (int k = 0; k < nc && k < 64; ++k) alive[na++] = cand[k];')
    s.append('  bool open = false;')
    s.append('  bool capped = false;')
    s.append('  // Per alive candidate, from its last probe: where it ended (when it')
    s.append('  // parsed) and whether nothing inside was cut short by the window.')
    s.append('  size_t pend[64];')
    s.append('  bool pdone[64];')
    s.append('  for (size_t window = 8; na > 1 && window <= 32; window *= 2) {')
    s.append('    int nn = 0;')
    s.append('    open = false;')
    s.append('    // An enclosing horizon limits the window: a longer one sees no more.')
    s.append('    capped = m_horizon <= m_pos + window;')
    s.append('    for (int k = 0; k < na; ++k) {')
    s.append('      const int alt = alive[k];')
    s.append('      if (alt > nalts) {')
    s.append('        // The exit consumes nothing: what may follow it is the rest of')
    s.append('        // the rule, probed like an alternative (to the end of the rule,')
    s.append('        // then the follow of the invocation).')
    s.append(f'        if (conts[alt - 1] != &{C}::kEnd) {{')
    s.append('          size_t end = 0;')
    s.append('          bool exact = false;')
    s.append('          const int r = probe(nullptr, conts[alt - 1], window, afterSet, afterEnd, &end, &exact);')
    s.append('          if (m_abort || m_stop) return 0;')
    s.append('          if (r == 0) continue;')
    s.append('          if (r == 2) open = true;')
    s.append('        }')
    s.append('        pend[nn] = m_pos;')
    s.append('        pdone[nn] = true;')
    s.append('        alive[nn++] = alt;')
    s.append('        continue;')
    s.append('      }')
    s.append('      size_t end = 0;')
    s.append('      bool exact = false;')
    s.append('      const int r = probe(fns[alt - 1], nullptr, window, afterSet, afterEnd, &end, &exact);')
    s.append('      if (m_abort || m_stop) return 0;')
    s.append('      if (r != 0) {')
    s.append('        pend[nn] = end;')
    s.append('        pdone[nn] = r == 1 && exact;')
    s.append('        alive[nn++] = alt;')
    s.append('      }')
    s.append('      if (r == 2) open = true;')
    s.append('    }')
    s.append('    na = nn;')
    s.append('    if (!open || capped) break;')
    s.append('  }')
    s.append('  if (na == 1) return alive[0];')
    s.append('  if (na == 0) return 0;')
    s.append('  // Undecided up to the enclosing horizon: so is what encloses it.')
    s.append('  if (open && capped) {')
    s.append('    m_stop = true;')
    s.append('    return 0;')
    s.append('  }')
    s.append('  cand = alive;')
    s.append('  nc = na;')
    s.append('  // The candidates that parse and can be followed by the next token on')
    s.append('  // the real invocation stack.  The exit, last, consumes nothing (its')
    s.append('  // follow was checked).')
    s.append('  int viable[64];')
    s.append('  size_t ends[64];')
    s.append('  int nv = 0;')
    s.append('  // When every probe ran its alternative to the end, untouched by its')
    s.append('  // window, the probes said all a full speculation would.')
    s.append('  bool known = !open;')
    s.append('  for (int k = 0; k < nc && known; ++k) known = pdone[k];')
    s.append('  if (known) {')
    s.append('    for (int k = 0; k < nc; ++k) {')
    s.append('      viable[nv] = cand[k];')
    s.append('      ends[nv++] = pend[k];')
    s.append('    }')
    s.append('  }')
    s.append('  for (int k = 0; k < nc && nv < 64 && !known; ++k) {')
    s.append('    const int alt = cand[k];')
    s.append('    if (alt > nalts) {')
    s.append('      viable[nv] = alt;')
    s.append('      ends[nv++] = m_pos;')
    s.append('      continue;')
    s.append('    }')
    s.append('    // The last candidate when all the others failed: the choice, without')
    s.append('    // parsing it twice (it may be the whole module).  Were it to fail too,')
    s.append('    // so would the parse with no alternative.')
    s.append('    if (nv == 0 && k == nc - 1) return alt;')
    s.append('    const size_t mark = m_pos;')
    s.append('    const bool build = m_build;')
    s.append('    m_build = false;')
    s.append('    ++m_speculations;')
    s.append('    const bool ok = (this->*fns[alt - 1])(nullptr);')
    s.append('    m_build = build;')
    s.append('    const size_t end = m_pos;')
    s.append('    m_pos = mark;')
    s.append('    if (m_abort || m_stop) return 0;')
    s.append('    if (ok && followOk(typeAt(end), afterSet, afterEnd)) {')
    s.append('      viable[nv] = alt;')
    s.append('      ends[nv++] = end;')
    s.append('    }')
    s.append('  }')
    s.append('  if (nv == 0) return 0;')
    s.append('  if (nv == 1) return viable[0];')
    s.append('  // Still ambiguous: the first one whose continuation -- the rest of')
    s.append('  // the rule, then of each caller on the invocation stack -- parses up')
    s.append('  // to the horizon (ANTLR resolves a true ambiguity to the minimum')
    s.append('  // alternative).')
    s.append('  // A candidate after the first whose continuation fails within a few')
    s.append('  // tokens is out, when nothing that short check did was cut by its')
    s.append('  // horizon: the full check would have done the same and failed.  With')
    s.append('  // all the others out, the first is the choice -- were its own check')
    s.append('  // to fail, every choice would.  (A list of selects, `{a[0], a[1],')
    s.append('  // ...}`, otherwise checks each element 32 tokens ahead, and every')
    s.append('  // element inside that check again.)')
    s.append('  {')
    s.append('    bool same = true;')
    s.append('    for (int j = 1; j < nv && same; ++j)')
    s.append('      same = ends[j] == ends[0] && conts[viable[j] - 1] == conts[viable[0] - 1];')
    s.append('    if (same) return viable[0];')
    s.append('    int nk = 1;')
    s.append('    for (int k = 1; k < nv; ++k) {')
    s.append('      if (!quickFails(conts[viable[k] - 1], ends[k])) {')
    s.append('        viable[nk] = viable[k];')
    s.append('        ends[nk++] = ends[k];')
    s.append('      }')
    s.append('      if (m_abort) return 0;')
    s.append('    }')
    s.append('    nv = nk;')
    s.append('    if (nv == 1) return viable[0];')
    s.append('  }')
    s.append('  // Candidates that end at the same token with the same continuation')
    s.append('  // (all the alternatives of a block share theirs) are a true')
    s.append('  // ambiguity: the first one, without looking further.')
    s.append('  for (int k = 0; k + 1 < nv; ++k) {')
    s.append('    bool same = true;')
    s.append('    for (int j = k + 1; j < nv && same; ++j) {')
    s.append('      same = ends[j] == ends[k] &&')
    s.append('             conts[viable[j] - 1] == conts[viable[k] - 1];')
    s.append('    }')
    s.append('    if (same) return viable[k];')
    s.append('    ++m_continuations;')
    s.append('    const bool cok = continuationOk(conts[viable[k] - 1], ends[k]);')
    s.append('    if (m_trace) trace(m_pos, nv, viable, ends, k, cok);')
    s.append('    if (cok) return viable[k];')
    s.append('    if (m_abort || m_stop) return 0;')
    s.append('  }')
    s.append('  return viable[nv - 1];')
    s.append('}')
    s.append('')
    s.append(f'int {C}::probe(AltFn fn, KFn cont, size_t window, uint32_t afterSet,')
    s.append('                 bool afterEnd, size_t* end, bool* exact) {')
    s.append('  // 0: fails within the window; 1: parses and is followed by a token of')
    s.append('  // the follow set; 2: still parsing at the end of the window.')
    s.append('  const size_t savedPos = m_pos;')
    s.append('  const bool savedBuild = m_build;')
    s.append('  const size_t savedHorizon = m_horizon;')
    s.append('  if (m_pos + window < m_horizon) m_horizon = m_pos + window;')
    s.append('  // Memoised by (alternative, position, horizon) and the follow set and')
    s.append('  // precedence of the rule invocation -- all it depends on, unless a')
    s.append('  // continuation check inside went past the rule: then by the context.')
    s.append('  // An exit is probed through its continuation `cont` (fn is null).')
    s.append('  uint64_t fbits[2] = {0, 0};')
    s.append('  if (fn != nullptr)')
    s.append('    std::memcpy(fbits, &fn, sizeof(fn) < sizeof(fbits) ? sizeof(fn) : sizeof(fbits));')
    s.append('  else')
    s.append('    std::memcpy(fbits, &cont, sizeof(cont) < sizeof(fbits) ? sizeof(cont) : sizeof(fbits));')
    s.append('  if (fn == nullptr) fbits[1] ^= 0x2545F4914F6CDD1DULL;')
    s.append('  const uint64_t base =')
    s.append('      (fbits[0] * 0x9E3779B97F4A7C15ULL) ^ (fbits[1] * 0xC2B2AE3D27D4EB4FULL) ^')
    s.append('      (m_horizon * 0xD6E8FEB86659FD93ULL) ^ 0x5851F42D4C957F2DULL ^')
    s.append('      ((uint64_t{afterSet} << 1 | (afterEnd ? 1 : 0)) * 0xA0761D6478BD642FULL);')
    s.append('  const Frame& top = m_frames.back();')
    s.append('  const std::pair<uint64_t, uint64_t> fkey{')
    s.append('      base ^ ((uint64_t{top.follow} << 8 | uint64_t(top.prec & 0xff)) * 0x94D049BB133111EBULL),')
    s.append('      m_pos | (uint64_t{1} << 60)};')
    s.append('  const std::pair<uint64_t, uint64_t> ckey{')
    s.append('      base ^ (top.ctx * 0xBF58476D1CE4E5B9ULL), m_pos | (uint64_t{1} << 59)};')
    s.append('  // An entry that went below the rule: by the frames it went down to.')
    s.append('  size_t lk = ~size_t{0};')
    s.append('  if (int64_t v = 0; memoFind(fkey, &v) ||')
    s.append('                     memoFindLocal(base, savedPos | (uint64_t{1} << 59), &v, &lk) ||')
    s.append('                     memoFind(ckey, &v)) {')
    s.append('    m_horizon = savedHorizon;')
    s.append('    if (lk != ~size_t{0}) {')
    s.append('      const size_t low = m_frames.size() - lk;')
    s.append('      if (low < m_lowWater) m_lowWater = low;')
    s.append('    } else if (v & 4) {')
    s.append('      m_lowWater = 0;')
    s.append('    }')
    s.append('    if ((v & 8) && savedHorizon < savedPos + window) ++m_truncations;')
    s.append('    if (v & 16) ++m_horizonHits;')
    s.append('    *end = static_cast<size_t>(static_cast<uint64_t>(v) >> 8);')
    s.append('    *exact = (v & 40) == 0;')
    s.append('    return static_cast<int>(v & 3);')
    s.append('  }')
    s.append('  const uint64_t savedTruncations = m_truncations;')
    s.append('  const uint64_t savedHits = m_horizonHits;')
    s.append('  const size_t savedLow = m_lowWater;')
    s.append('  m_lowWater = ~size_t{0};')
    s.append('  m_build = false;')
    s.append('  ++m_probes;')
    s.append('  const LookMark lm = beginLook();')
    s.append('  int r = 0;')
    s.append('  const bool ok = fn != nullptr ? (this->*fn)(nullptr)')
    s.append('                                : (this->*cont)(m_frames.back().prec);')
    s.append('  if (m_stop) {')
    s.append('    m_stop = false;')
    s.append('    r = 2;')
    s.append('  } else if (ok) {')
    s.append('    r = (fn != nullptr ? followOk(typeAt(m_pos), afterSet, afterEnd)')
    s.append('                       : inDynSet(m_frames.back().follow, typeAt(m_pos))) ? 1 : 0;')
    s.append('  }')
    s.append('  // Cut short by the window of this probe, not by an enclosing horizon:')
    s.append('  // the decision is made with the window in mind, which taints nothing')
    s.append('  // outside.')
    s.append('  const bool cut = m_truncations != savedTruncations;')
    s.append('  if (savedHorizon >= savedPos + window) m_truncations = savedTruncations;')
    s.append('  *end = m_pos;')
    s.append('  *exact = !cut;')
    s.append('  if (!m_abort) {')
    s.append('    const int64_t flags = (m_truncations != savedTruncations ? 8 : 0) |')
    s.append('                          (m_horizonHits != savedHits ? 16 : 0) |')
    s.append('                          (cut ? 32 : 0) |')
    s.append('                          static_cast<int64_t>(uint64_t{m_pos} << 8);')
    s.append('    if (m_lowWater >= m_frames.size()) {')
    s.append('      memoStore(fkey, r | flags, regionLook(lm));')
    s.append('    } else if (!memoStoreLocal(base, savedPos | (uint64_t{1} << 59),')
    s.append('                               m_frames.size() - m_lowWater, r | 4 | flags,')
    s.append('                               regionLook(lm))) {')
    s.append('      memoStore(ckey, r | 4 | flags, regionLook(lm));')
    s.append('    }')
    s.append('  }')
    s.append('  endLook(lm);')
    s.append('  if (savedLow < m_lowWater) m_lowWater = savedLow;')
    s.append('  m_pos = savedPos;')
    s.append('  m_build = savedBuild;')
    s.append('  m_horizon = savedHorizon;')
    s.append('  return r;')
    s.append('}')
    s.append('')
    s.append(f'bool {C}::quickFails(KFn k, size_t from) {{')
    s.append('  // Whether the continuation `k` from `from` fails, as the full check')
    s.append('  // would say, from a check with a short horizon; false when unsure.')
    s.append('  constexpr size_t kQuick = 8;')
    s.append('  // Not inside many checks: a chain of them (the exits of nested')
    s.append('  // expressions, each checking its caller\'s) would only deepen the stack.')
    s.append('  if (m_horizonTokens <= kQuick || m_checkDepth > 8) return false;')
    s.append('  const uint64_t savedTruncations = m_truncations;')
    s.append('  const uint64_t savedHits = m_horizonHits;')
    s.append('  const size_t limit = std::min(m_horizon, from + kQuick);')
    s.append('  const LookMark lm = beginLook();')
    s.append('  const bool ok = continuationOk(k, from, kQuick);')
    s.append('  const size_t look = static_cast<size_t>(regionLook(lm) & ~(uint64_t{1} << 63));')
    s.append('  endLook(lm);')
    s.append('  // Nothing reached the short horizon: the check ran as the full one.')
    s.append('  if (!ok && look + 1 < limit) return true;')
    s.append('  m_truncations = savedTruncations;')
    s.append('  m_horizonHits = savedHits;')
    s.append('  return false;')
    s.append('}')
    s.append('')
    s.append(f'bool {C}::continuationOk(KFn k, size_t from, size_t tokens) {{')
    s.append('  if (tokens == 0) tokens = m_horizonTokens;')
    s.append('  static const KFn kSiteConts[] = {')
    for _, _, _, _, kn in self.sites:
      s.append(f'      &{C}::{kn},')
    s.append('  };')
    s.append('  const size_t savedPos = m_pos;')
    s.append('  const bool savedBuild = m_build;')
    s.append('  const size_t savedHorizon = m_horizon;')
    s.append('  m_build = false;')
    s.append('  m_pos = from;')
    s.append('  if (from + tokens < m_horizon) m_horizon = from + tokens;')
    s.append('  // The check is cut short by an enclosing check\'s horizon, not its own.')
    s.append('  const bool inherited = savedHorizon < from + tokens;')
    s.append('  // Memoised by (continuation, position, context, horizon): a check')
    s.append('  // runs decisions that check their own continuations, which would')
    s.append('  // otherwise be exponential in the horizon.')
    s.append('  uint64_t kbits[2] = {0, 0};')
    s.append('  std::memcpy(kbits, &k, sizeof(k) < sizeof(kbits) ? sizeof(k) : sizeof(kbits));')
    s.append('  const uint64_t cbase =')
    s.append('      (kbits[0] * 0x9E3779B97F4A7C15ULL) ^ (kbits[1] * 0xC2B2AE3D27D4EB4FULL) ^')
    s.append('      (m_horizon * 0xD6E8FEB86659FD93ULL);')
    s.append('  const std::pair<uint64_t, uint64_t> key{')
    s.append('      cbase ^ (m_frames.back().ctx * 0xBF58476D1CE4E5B9ULL),')
    s.append('      from | (uint64_t{1} << 61)};')
    s.append('  // Keyed by the frames it popped (see localContext()), else by the')
    s.append('  // whole stack.')
    s.append('  size_t lk = ~size_t{0};')
    s.append('  if (int64_t v = 0; memoFindLocal(cbase, from | (uint64_t{1} << 61), &v, &lk) ||')
    s.append('                     memoFind(key, &v)) {')
    s.append('    if ((v & 2) && inherited) ++m_truncations;')
    s.append('    if (v & 4) ++m_horizonHits;')
    s.append('    const size_t low = lk == ~size_t{0} ? static_cast<size_t>(v >> 3)')
    s.append('                       : lk == 0       ? (size_t{1} << 40)')
    s.append('                                       : m_frames.size() - lk;')
    s.append('    if (low < m_lowWater) m_lowWater = low;')
    s.append('    m_pos = savedPos;')
    s.append('    m_build = savedBuild;')
    s.append('    m_horizon = savedHorizon;')
    s.append('    return (v & 1) != 0;')
    s.append('  }')
    s.append('  const uint64_t savedTruncations = m_truncations;')
    s.append('  const uint64_t savedHits = m_horizonHits;')
    s.append('  ++m_checkDepth;')
    s.append('  const size_t savedLow = m_lowWater;')
    s.append('  m_lowWater = ~size_t{0};')
    s.append('  std::vector<Frame> popped;')
    s.append('  const LookMark lm = beginLook();')
    s.append('  bool ok = false;')
    s.append('  ok = (this->*k)(m_frames.back().prec);')
    s.append('  while (ok && m_frames.back().site != kNoSite) {')
    s.append('    const uint32_t site = m_frames.back().site;')
    s.append('    popped.push_back(popFrameForContinuation());')
    s.append('    ok = (this->*kSiteConts[site])(m_frames.back().prec);')
    s.append('  }')
    s.append('  if (m_stop) {')
    s.append('    m_stop = false;')
    s.append('    ok = true;')
    s.append('    ++m_horizonHits;')
    s.append('    // Cut short by an enclosing check\'s horizon: not what this check')
    s.append('    // would say on its own, so what contains it is not memoised.')
    s.append('    if (inherited) ++m_truncations;')
    s.append('  }')
    s.append('  // With its own horizon, the check is a function of its context,')
    s.append('  // whatever was cut short inside it: that taints nothing outside.')
    s.append('  --m_checkDepth;')
    s.append('  if (!inherited) m_truncations = savedTruncations;')
    s.append('  const size_t low = m_lowWater < (size_t{1} << 40) ? m_lowWater : (size_t{1} << 40);')
    s.append('  while (!popped.empty()) {')
    s.append('    m_frames.push_back(popped.back());')
    s.append('    popped.pop_back();')
    s.append('  }')
    s.append('  if (!m_abort) {')
    s.append('    const int64_t value = static_cast<int64_t>(')
    s.append('        (ok ? 1 : 0) | (m_truncations != savedTruncations ? 2 : 0) |')
    s.append('        (m_horizonHits != savedHits ? 4 : 0) | (low << 3));')
    s.append('    // The region it depends on: the top (size - low) frames, none when')
    s.append('    // it popped none.')
    s.append('    const size_t depth = m_frames.size();')
    s.append('    const size_t k = low >= depth ? 0 : depth - low;')
    s.append('    if (!memoStoreLocal(cbase, from | (uint64_t{1} << 61), k, value, regionLook(lm)))')
    s.append('      memoStore(key, value, regionLook(lm));')
    s.append('  }')
    s.append('  endLook(lm);')
    s.append('  if (savedLow < m_lowWater) m_lowWater = savedLow;')
    s.append('  m_pos = savedPos;')
    s.append('  m_build = savedBuild;')
    s.append('  m_horizon = savedHorizon;')
    s.append('  return ok;')
    s.append('}')
    s.append('')
    s += rule_code
    for _, code in self.alt_fns:
      s += code
    for _, _, code in self.decisions:
      s += code
    for _, code in self.l2fns:
      s += code
    for _, code in self.kcode:
      s += code
    s.append('}  // namespace SURELOG::rd')
    s.append('// NOLINTEND')
    s.append('')
    with open(out_h, 'w') as f:
      f.write('\n'.join(h))
    with open(out_cpp, 'w') as f:
      f.write('\n'.join(s))


def main():
  ap = argparse.ArgumentParser()
  ap.add_argument('--grammar', required=True)
  ap.add_argument('--parser', required=True)
  ap.add_argument('--class', dest='cls', required=True)
  ap.add_argument('--start', required=True)
  ap.add_argument('--token-capacity', type=int, required=True)
  ap.add_argument('--out-cpp', required=True)
  ap.add_argument('--out-h', required=True)
  ap.add_argument('--header-include', required=True)
  args = ap.parse_args()
  rules = G4Parser(lex_g4(open(args.grammar).read())).grammar()
  for k, r in enumerate(rules):
    r.index = k
    rewrite_left_recursion(r)
  ana = Analysis(rules)
  gen = Gen(rules, args.parser, args.cls, args.start, ana)
  gen.token_cap = args.token_capacity
  gen.generate(args.out_cpp, args.out_h, args.header_include)
  print(f'{len(rules)} rules, {gen.ndec} decisions, {len(gen.alt_fns)} '
        f'alternative functions, {len(gen.kcode)} continuations, '
        f'{len(gen.set_list)} token sets, {len(gen.sites)} call sites')


if __name__ == '__main__':
  main()
