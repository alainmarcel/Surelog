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
"""Runs the regression corpus through the parser only (-parseonly) with the
recursive-descent parser in check mode (both parsers, trees compared) and
summarises the RDCHECK lines: SAME / DIFF / DECLINE / BOTH_REJECT /
ANTLR_REJECT / DEEP, grouped by difference.

  scripts/rdcheck_corpus.py --binary build/bin/surelog --jobs 12 \
      --out build/rdcheck [--filters REGEX ...]
"""

import argparse
import collections
import concurrent.futures
import os
import re
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import regression  # noqa: E402


def run_one(name, filepath, binary, out_dir, mode, timeout, extra=()):
  dirpath = os.path.dirname(filepath)
  ws = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
  uvm = os.path.relpath(os.path.join(ws, 'third_party', 'UVM'), dirpath)
  test_out = os.path.join(out_dir, name)
  os.makedirs(test_out, exist_ok=True)
  args, _ = regression._get_run_args(name, filepath, dirpath, binary, uvm,
                                     None, None, None, test_out)
  if args[0] == 'sh':
    return name, 'SKIP(sh)'
  args += ['-parseonly', '-nocache'] + list(extra)
  log = os.path.join(test_out, 'rd.log')
  if os.path.exists(log):
    os.remove(log)
  env = dict(os.environ, SURELOG_RDPARSER=mode, SURELOG_RDPARSER_LOG=log)
  try:
    proc = subprocess.run(args, cwd=dirpath, env=env,
                          stdout=subprocess.DEVNULL,
                          stderr=subprocess.DEVNULL, timeout=timeout)
  except subprocess.TimeoutExpired:
    return name, 'TIMEOUT'
  # Killed by a signal (an abort on bad_alloc, a segfault): its files may
  # never have been logged, so it must not pass for a clean run.
  if proc.returncode < 0:
    return name, f'CRASH({-proc.returncode})'
  return name, 'RAN'


def main():
  ap = argparse.ArgumentParser()
  ap.add_argument('--binary', required=True)
  ap.add_argument('--jobs', type=int, default=12)
  ap.add_argument('--out', required=True)
  ap.add_argument('--mode', default='check')
  ap.add_argument('--timeout', type=int, default=1800)
  ap.add_argument('--filters', nargs='*', default=[])
  ap.add_argument('--exclude', nargs='*', default=[])
  ap.add_argument('--extra', nargs='*', default=[],
                  help='more surelog options, e.g. -writepp')
  args = ap.parse_args()
  ws = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
  binary = os.path.abspath(args.binary)
  out_dir = os.path.abspath(args.out)
  filters = [re.compile(f, re.IGNORECASE) for f in args.filters]
  _, tests, _ = regression._scan(
      [os.path.join(ws, 'tests'), os.path.join(ws, 'third_party', 'tests')],
      filters, 0, 1)
  excl = [re.compile(f, re.IGNORECASE) for f in args.exclude]
  tests = {n: p for n, p in tests.items()
           if not any(e.search(n) for e in excl)}
  results = {}
  with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
    futs = [pool.submit(run_one, n, p, binary, out_dir, args.mode,
                        args.timeout, args.extra) for n, p in tests.items()]
    for f in concurrent.futures.as_completed(futs):
      name, status = f.result()
      results[name] = status
  counts = collections.Counter()
  details = collections.Counter()
  examples = {}
  for name in tests:
    log = os.path.join(out_dir, name, 'rd.log')
    if not os.path.exists(log):
      continue
    for line in open(log, errors='replace'):
      parts = line.split()
      if len(parts) < 2 or parts[0] not in ('RDCHECK', 'RDPARSE'):
        continue
      counts[parts[1]] += 1
      if parts[1] in ('DIFF', 'DECLINE', 'DEEP', 'FALLBACK'):
        detail = line.split(' : ', 1)[1].strip() if ' : ' in line else ''
        detail = re.sub(r'#\d+@\d+:\d+', 'T', detail)
        detail = re.sub(r'\(N7SURELOG\w+\)', '', detail)[:110]
        key = parts[1] + ' ' + detail
        details[key] += 1
        examples.setdefault(key, f'{name}: {parts[2]} {parts[3] if len(parts) > 3 else ""}')
  print('tests:', len(tests), dict(collections.Counter(results.values())))
  for name in sorted(n for n, r in results.items() if r != 'RAN' and r != 'SKIP(sh)'):
    print(f'  {results[name]} {name}')
  print('files:', dict(counts))
  for key, n in details.most_common(60):
    print(f'{n:6d} {key}\n         e.g. {examples[key]}')


if __name__ == '__main__':
  main()
