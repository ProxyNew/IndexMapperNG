"""python -I test/graph.py <plain 1> <plain 2> <shared>...: compares the links between records (src/Graph.cpp). Only links that both runs
without sharing have count: what differs there is the game's own chance. For each place it shows how many of these links a run lacks, and how
many it has that no run without sharing has, at places where both of those agree. Needs numpy."""
import sys, os, collections
import numpy as np
ends, places = {}, {}
def read(run):
    form, place = {}, {}
    for line in open(os.path.join(run, "IndexMapperNG-graph.txt"), encoding="utf-8", errors="replace"):
        kind, number, name = line.rstrip("\n").split(" ", 2)
        (form if kind == "form" else place)[int(number)] = (ends if kind == "form" else places).setdefault(name, len(ends if kind == "form" else places))
    links = np.fromfile(os.path.join(run, "IndexMapperNG-graph.bin"), dtype="<u4").reshape(-1, 3)
    table = lambda d: np.array([d.get(i, 0) for i in range(max(d) + 1)], dtype=np.uint64)
    f, p = table(form), table(place)
    return np.unique(p[links[:, 0]] << 44 | f[links[:, 1]] << 22 | f[links[:, 2]])
one, two = read(sys.argv[1]), read(sys.argv[2])
both, either = np.intersect1d(one, two, assume_unique=True), np.union1d(one, two)
print(f"{len(one)} and {len(two)} links without sharing, {len(both)} in both")
for run in sys.argv[3:]:
    now = read(run)
    gone, new = np.setdiff1d(both, now, assume_unique=True), np.setdiff1d(now, either, assume_unique=True)
    name, end = {n: k for k, n in places.items()}, {n: k for k, n in ends.items()}
    chance = collections.Counter((np.setxor1d(one, two, assume_unique=True) >> np.uint64(44)).tolist())
    count = lambda links: collections.Counter((links >> np.uint64(44)).tolist())
    has, lost, more = count(both), count(gone), count(new)
    print(f"{run}: {len(both) - len(gone)} links right, {len(gone)} gone, {len(new)} new")
    # The verdict is about pointers in a record itself, in its arrays, and the lists that Graph.cpp knows. 18: some links there are chance
    sure = np.array([p for p in has.keys() | more.keys() if not set(name[p]) & set(">#") and name[p].split(" ")[1] not in ("18", "18[]", "88")
                     and chance[p] <= has[p] // 500], dtype=np.uint64)
    of = lambda links: int(np.isin(links >> np.uint64(44), sure).sum())
    known = lambda links: int(np.isin(links >> np.uint64(44), [p for p in sure.tolist() if " =" in name[p]]).sum())
    print(f"  VERDICT: of {of(both)} sure links, {known(both)} of them in known lists, {of(gone)} gone, {of(new)} new, {of(np.setxor1d(one, two, assume_unique=True))} differ without sharing")
    say = lambda link: f"{end[link >> 22 & 0x3FFFFF]} -> {end[link & 0x3FFFFF]}"
    order = sorted(set(lost) | set(more), key=lambda p: (p not in sure, name[p].count(">") + 9 * name[p].count("#"), chance[p], name[p]))
    for p in order[:int(os.environ.get("ROWS", 60))]:
        some = [say(x) for x in gone[gone >> np.uint64(44) == p][:2].tolist()], [say(x) for x in new[new >> np.uint64(44) == p][:2].tolist()]
        print(f"  {name[p]}: {has[p]} links, {lost[p]} gone, {more[p]} new, {chance[p]} differ without sharing | gone {some[0]} | new {some[1]}")
