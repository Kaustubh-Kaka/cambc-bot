#!/bin/sh
# Progress of long background jobs: per-map search shards and the platform pull.
#   sh tools/status.sh            (watch -n 60 sh tools/status.sh for a live view)
cd "$(dirname "$0")/.." || exit 1
# forge_tune (ML idea 1): every search tag under search/forge_tune/
for t in $(ls search/forge_tune 2>/dev/null); do python3 tools/forge_tune.py status --tags "$t"; done
for f in matches/mt5a.out matches/mt5b.out; do
    [ -f "$f" ] || continue
    echo "== $f  (* = map stopped; numbers = best train score per map)"
    grep -E "^(defaults|gen )" "$f" | tail -2
    grep -E "verdict|ACCEPT|reject|all maps stopped" "$f" | tail -20
done
echo "== platform pull: $(ls replays/real/platform/*/summary.json.gz 2>/dev/null | wc -l | tr -d ' ') summaries, $(ls replays/real/platform/*/meta.json 2>/dev/null | wc -l | tr -d ' ') matches listed"
tail -1 matches/pull1.out 2>/dev/null
# Pool evaluations: games finished per candidate under matches/pool/<bot>/ (374 = full pool v3 on 17 maps).
if pgrep -f pool_eval.py >/dev/null; then
    echo "== pool_eval running: games finished per bot (of 374)"
    for b in $(ps -eo args | grep -v "^/bin/.*sh " | grep " tools/pool_eval.py" | grep -v grep | head -1 | sed 's/.*pool_eval.py //; s/ --.*//'); do
        echo "  $b $(find matches/pool/$b -name 'stats.json*' -newer matches/pool 2>/dev/null | wc -l | tr -d ' ')"
    done
fi
