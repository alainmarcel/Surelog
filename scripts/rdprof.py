#!/usr/bin/env python3
"""Summarises a SURELOG_RDPROBE_PROF profile: self and inclusive samples
per function.  usage: rdprof.py <binary> <profile> [top]"""
import collections, subprocess, sys

binary, prof = sys.argv[1], sys.argv[2]
top = int(sys.argv[3]) if len(sys.argv) > 3 else 30
samples = [l.split() for l in open(prof) if l.strip()]
addrs = sorted({a for s in samples for a in s})
out = subprocess.run(['addr2line', '-f', '-C', '-e', binary] +
                     ['0x' + a for a in addrs], capture_output=True,
                     text=True).stdout.split('\n')
name = {}
for i, a in enumerate(addrs):
  f = out[2 * i]
  f = f.split('(')[0] if '(' in f and not f.startswith('(') else f
  name[a] = f
self_c = collections.Counter()
incl = collections.Counter()
for s in samples:
  if not s:
    continue
  self_c[name[s[0]]] += 1
  for f in {name[a] for a in s}:
    incl[f] += 1
n = len(samples)
print(f'{n} samples')
print('--- self')
for f, c in self_c.most_common(top):
  print(f'{100 * c / n:6.1f}% {f}')
print('--- inclusive')
for f, c in incl.most_common(top):
  print(f'{100 * c / n:6.1f}% {f}')
