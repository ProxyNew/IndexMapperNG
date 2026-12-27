"""python -I test/graph.py <plain 1> <plain 2> <shared>...: compares all links between records (src/Graph.cpp). Only places that are the same in
both runs without sharing count: what differs there is the game's own chance."""
import sys, os
def read(run):
    out = {}
    for line in open(os.path.join(run, "IndexMapperNG-graph.txt"), encoding="utf-8", errors="replace"):
        if line.startswith("sum "):
            *_, kind, place, count, total = line.split(" ")
            out[kind, place] = int(count), total.strip()
    return out
one, two = read(sys.argv[1]), read(sys.argv[2])
fixed = {key: value for key, value in one.items() if two.get(key) == value}
print(f"{len(fixed)} of {len(one)} places are the same without sharing, with {sum(count for count, _ in fixed.values())} links")
for run in sys.argv[3:]:
    now = read(run)
    wrong = sorted(((key, value, now.get(key, (0, ""))) for key, value in fixed.items() if now.get(key) != value), key=lambda x: (x[0][1].count(">"), x[0]))
    new = [key for key in now if key not in one and key not in two]
    print(f"{run}: {len(fixed) - len(wrong)} places right, {len(wrong)} wrong; {len(new)} that no run without sharing has")
    for (kind, place), a, b in wrong[:40]: print(f"  {kind} {place}: {a[0]} links, now {b[0]}")
