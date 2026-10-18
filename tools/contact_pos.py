#!/usr/bin/env python3
"""Where each team's champions stand in contact rounds (some own body within 5 of an enemy), per champion type:
mean distance to the nearest enemy, share of contact rounds as the frontmost own body, share within 3 of an enemy,
deaths per 100 contact rounds (STRATEGY 8o: our Cassi / Stellar frontmost 25-30% vs Fish's 16%).

  python3 tools/contact_pos.py - 32                       # our games of kBotVersion 32 (first 80)
  python3 tools/contact_pos.py "Intercontinental Fish"     # any team's pulled games
"""
import collections
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import platform_pull as pp  # noqa: E402
import replay_units as ru  # noqa: E402
X, Y, HP, ALIVE = 0, 1, 2, 3
def cheb(a, b): return max(abs(a[0]-b[0]), abs(a[1]-b[1]))
team = sys.argv[1] if len(sys.argv) > 1 and sys.argv[1] != '-' else None
ver = sys.argv[2] if len(sys.argv) > 2 else None
rows = [r for r in pp.load(team) if (r['dir'] / 'replay.repl26a').exists() and (not ver or r['ver'] == ver)]
rows = rows[:80]
dec = ru.decode_units([r['dir'] / 'replay.repl26a' for r in rows], 8)
agg = collections.defaultdict(lambda: collections.Counter())
for r in rows:
    u = dec[r['dir'] / 'replay.repl26a']
    if 'error' in u: continue
    t = 0 if r['side'] == 'a' else 1
    st, ch = u['state'], u['champs']
    mine = [k for k, c in enumerate(ch) if c['team'] == t]; foes = [k for k, c in enumerate(ch) if c['team'] != t]
    T = len(u['rounds'])
    for rr in range(T):
        pos = {k: (st[k][rr][X], st[k][rr][Y]) for k in range(len(ch)) if st[k][rr][ALIVE] and st[k][rr][X] >= 0}
        near = {}
        for k in mine:
            if k in pos:
                ds = [cheb(pos[k], pos[j]) for j in foes if j in pos]
                if ds: near[k] = min(ds)
        if not near or min(near.values()) > 5: continue
        front = min(near.values())
        for k, d in near.items():
            a = agg[ch[k]['type']]
            a['rounds'] += 1; a['dist'] += d; a['front'] += (d == front); a['in3'] += (d <= 3)
            if rr + 1 < T and st[k][rr + 1][ALIVE] == 0: a['deaths'] += 1
print(f"{len(rows)} games ({team or 'us'} {ver or ''})")
for typ, a in sorted(agg.items(), key=lambda x: -x[1]['rounds']):
    n = a['rounds']
    print(f"  {typ:12} contact rounds {n:6d}  mean dist {a['dist']/n:4.1f}  frontmost {a['front']/n:5.1%}  within3 {a['in3']/n:5.1%}  deaths/100 {100*a['deaths']/n:4.2f}")
