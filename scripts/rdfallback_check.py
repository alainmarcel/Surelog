#!/usr/bin/env python3
"""Every file the RD parser declines in on mode must be one ANTLR rejects
too.  Matches the RDPARSE FALLBACK / DEEP lines of an on-mode corpus run
against the RDCHECK lines of a check-mode run, by test and file.

usage: rdfallback_check.py <check-mode out dir> <on-mode out dir>
"""
import collections
import os
import re
import sys


def path_of(field, out_dir):
  # "<path>:<line>"; a preprocessed file lives under the run's own output
  # directory, which differs between the two runs.
  p = re.sub(r':\d+$', '', field)
  return p.replace(os.path.abspath(out_dir), '<out>')


def main():
  check_dir, on_dir = sys.argv[1], sys.argv[2]
  counts = collections.Counter()
  bad = []
  for test in sorted(os.listdir(on_dir)):
    on_log = os.path.join(on_dir, test, 'rd.log')
    check_log = os.path.join(check_dir, test, 'rd.log')
    if not os.path.exists(on_log):
      continue
    status = collections.defaultdict(set)
    if os.path.exists(check_log):
      for line in open(check_log, errors='replace'):
        parts = line.split()
        if len(parts) >= 3 and parts[0] == 'RDCHECK':
          status[path_of(parts[2], check_dir)].add(parts[1])
    for line in open(on_log, errors='replace'):
      parts = line.split()
      if len(parts) < 3 or parts[0] != 'RDPARSE':
        continue
      if parts[1] not in ('FALLBACK', 'DEEP'):
        continue
      p = path_of(parts[2], on_dir)
      st = status.get(p, {'UNKNOWN'})
      rejected = st <= {'BOTH_REJECT', 'ANTLR_REJECT', 'DEEP'}
      counts['rejected by ANTLR too' if rejected else 'NOT rejected by ANTLR'] += 1
      if not rejected:
        bad.append(f'{test}: {p} {sorted(st)}')
  print(dict(counts))
  for b in bad[:50]:
    print('  ', b)
  return 1 if bad else 0


if __name__ == '__main__':
  sys.exit(main())
