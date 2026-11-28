#!/usr/bin/env python3
"""For each queue_step the pad sent: how long before its first step was due.

  klipper-proto.py decode DICT.json < tap.log | step-margin.py /dev/stdin

Negative: sent after it was due (the mainboard then prints "Timer too close").  Also lists the
late ones with how long the pad had been silent, and the pad's longest silences.
"""
import sys, re, bisect
F = 120e6
ct, cc = [], []          # tap time, unwrapped mcu clock
last = {}                # oid -> last step clock (32 bit)
rows = []; timers = []; sends = []
def now_clock(t):
    i = bisect.bisect(ct, t)
    if i == 0: return None
    if i >= len(ct): i = len(ct) - 1
    a, b = max(i - 1, 0), i
    if a == b: return cc[a]
    return cc[a] + (cc[b] - cc[a]) * (t - ct[a]) / (ct[b] - ct[a])
lines = open(sys.argv[1], encoding='latin1').read().splitlines()
for l in lines:                                   # first pass: the clock
    p = l.split()
    if len(p) >= 3 and p[1] == 'mcu>' and p[2] == 'clock':
        c = int(p[3].split('=')[1]); t = float(p[0])
        if cc:
            est = cc[-1] + (t - ct[-1]) * F
            c += round((est - c) / 2**32) * 2**32
        ct.append(t); cc.append(c)
for l in lines:
    p = l.split()
    if len(p) < 3: continue
    t = float(p[0]); kv = dict(x.split('=') for x in p[3:] if '=' in x)
    if p[1] == 'pad>': sends.append(t)
    if p[2] == 'Timer': timers.append(t)
    elif p[2] == 'reset_step_clock': last[kv['oid']] = int(kv['clock']) & 0xffffffff
    elif p[2] == 'queue_step':
        o = kv['oid']; iv, n, add = int(kv['interval']), int(kv['count']), int(kv['add'])
        first = (last.get(o, 0) + iv) & 0xffffffff
        nc = now_clock(t)
        if nc is not None:
            due = first + round((nc - first) / 2**32) * 2**32
            rows.append((t, o, (due - nc) / F * 1000, n))
        last[o] = (last.get(o, 0) + n * iv + add * n * (n - 1) // 2) & 0xffffffff
m = sorted(r[2] for r in rows)
q = lambda f: m[int(len(m) * f)]
print("queue_step messages: %d; margin ms: min %.1f  1%% %.1f  10%% %.1f  median %.1f  90%% %.1f" % (len(m), m[0], q(.01), q(.1), q(.5), q(.9)))
print("late or under 5 ms: %d;  'Timer too close' from the mainboard: %d" % (sum(x < 5 for x in m), len(timers)))
print("\ntime     oid margin(ms)  pad silent before (ms)")
for t, o, mg, n in rows:
    if mg < 5:
        i = bisect.bisect_left(sends, t)
        gap = (t - sends[i - 1]) * 1000 if i > 0 else 0
        print("%8.3f %3s %8.1f %10.1f" % (t, o, mg, gap))
print("\nTimer too close at:", ' '.join('%.3f' % t for t in timers))
# the pad's longest silences while moves are being sent
gaps = sorted(((sends[i] - sends[i - 1]) * 1000, sends[i]) for i in range(1, len(sends)) if rows and rows[0][0] < sends[i] < rows[-1][0])
print("longest gaps between messages from the pad (ms @ time):", ', '.join('%.0f@%.1f' % g for g in gaps[-12:]))
