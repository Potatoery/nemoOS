#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
"""Plain calls into transformed code from C (ADR 024).

  tools/check_c_calls_into_cps.py <disassembly of the image>   (llvm-objdump -d)

Transformed functions are preserve_none when the pass runs with slots: they
keep nothing of x19-x28 for a caller. A C function may still enter a chain
by a tail call, since C restores x19-x28 before one, and the registers pass
through the chain as its slots. A plain call (bl) of a function that enters
a chain by a tail call is a caller that continues once the chain comes
back, with its own x19-x28 gone. It must go through nemo_cps_call, which
keeps them.

The script finds the functions that reach transformed code by tail calls
(a branch to a function carrying the pass's stamp, or an indirect branch
that is not a jump table), closes the set over tail calls, and prints every
bl of one. It exits 1 if there is any, outside the boot code before the
first chain.
"""
import re,sys,collections
lines=open(sys.argv[1]).read().split('\n')
stamped=set(); fn=None; body=collections.defaultdict(list)
for i,l in enumerate(lines):
    m=re.match(r'^([0-9a-f]+) <(.*)>:$',l)
    if m:
        j=i-1
        while j>0 and not lines[j].strip(): j-=1
        if '0x4e435053' in lines[j]: stamped.add(m.group(2))
        fn=m.group(2); continue
    if fn: body[fn].append(l)
tails=collections.defaultdict(set); entry=set(); bls=collections.defaultdict(list)
for f,ls in body.items():
    for k,l in enumerate(ls):
        m=re.search(r'\t(b|bl)\t0x[0-9a-f]+ <([^+>]+)>$',l)
        if m:
            (tails[f].add(m.group(2)) if m.group(1)=='b' else bls[f].append(m.group(2))); continue
        m=re.search(r'\tbr\t(x\d+)',l)
        if m:
            prev=' '.join(ls[max(0,k-3):k])
            if re.search(r'\badd\tx\d+, x\d+, x\d+, (lsl|sxtw)|\bldr(sw|b|h)?\tw?x?\d+, \[x\d+, x\d+',prev):
                continue   # a jump table
            entry.add(f)
reach=set(f for f in body if f not in stamped and (tails[f]&stamped or f in entry))
changed=True
while changed:
    changed=False
    for f in body:
        if f in stamped or f in reach: continue
        if tails[f]&reach: reach.add(f); changed=True
allowed={"nemo_cps_call", "nemo_dispatch_cps_frame"}
# Boot code before any chain exists: _stext runs before Linux, and the
# EFI stub is not run at all.
boot={"_stext", "__efistub_efi_icache_sync"}
bad=collections.Counter()
for f,ts in bls.items():
    if f in stamped or f in allowed or f in boot: continue
    for t in ts:
        if t in reach and t not in allowed: bad[(f,t)]+=1
for (f,t),c in sorted(bad.items()): print(c,f,"bl",t)
print(len(reach),"functions enter a chain by a tail call;",sum(bad.values()),"plain calls of them", file=sys.stderr)
sys.exit(1 if bad else 0)
