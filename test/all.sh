#!/usr/bin/env bash
# The series of launches: bash test/all.sh [tags, none: all]. Plugins: make_plugins.py test-output/plugins 320, and
# test-output/lights 4400 light; test-output/both.txt is both lists. A tag's folder in test-output/runs must not exist.
cd "$(dirname "$0")/.." || exit 5
only=" $* "; full=test-output/plugins; light=test-output/lights; runs=test-output/runs
one() { [ "$only" = "  " ] || [[ "$only" == *" $1 "* ]] || return 0; local tag=$1; shift; env $1 bash test/run.sh "$2" "test/steps-$3.jsonl" "$tag" "${@:4}" > "$runs/$tag.txt" 2>&1; }
# Launches with other mods' DLLs that do not support shared indexes (WITH=) stop at the start since 1.2.0, but for those with ALWAYS=0.
# environment, build, steps, limits, list, plugin folders. varied: record numbers of their own, as real mods have
varied=test-output/varied; real=test-output/real; mods="WITH=test-output/mods"
one s-first "FRESH=1" verify first 254,4096 $varied/Plugins.txt $varied
one s-again MAP=$runs/s-first/IndexMapperNG.map verify again 9,4096 $varied/Plugins.txt $varied
# A playthrough below the limit without Index Mapper NG, that gets it: its plugins share from then on
one s-none "FRESH=1" verify few 0,4096 test-output/varied/Plugins-180.txt $varied
one s-none-again A=1 verify again 254,4096 test-output/varied/Plugins-180.txt $varied
# All plugins with the same record numbers: most of them have to move
one s-wide "FRESH=1" verify first 254,4096 $full/Plugins.txt $full
# In 13 indexes from the start, as few as the launches after it have
one s-same "FRESH=1" verify first 13,4096 $full/Plugins.txt $full
one s-same-again MAP=$runs/s-same/IndexMapperNG.map verify again 13,4096 $full/Plugins.txt $full
# An older map than the saves beside it need, a damaged one and none: restored from them
one s-older MAP=$runs/s-same/IndexMapperNG.map verify older 13,4096 $full/Plugins.txt $full
one s-damaged MAP=test-output/damaged.map verify again 13,4096 $full/Plugins.txt $full
one s-lost A=1 verify again 13,4096 $full/Plugins.txt $full
# Two of the sharing plugins need an index of their own from now on
one s-keep "MAP=$runs/s-same-again/IndexMapperNG.map OWN=limit100.esp,limit200.esp" verify again 15,4096 $full/Plugins.txt $full
# Removed and added plugins; then updates of the mods in the opposite order, some light now, with new records that clash
one s-moved MAP=$runs/s-same-again/IndexMapperNG.map verify moved 16,4096 test-output/moved/Plugins.txt $full test-output/moved
one s-updated MAP=$runs/s-same-again/IndexMapperNG.map verify moved 16,4096 test-output/updated/Plugins.txt test-output/updated
one s-big "FRESH=1 TIMEOUT=1500" verify first 254,4096 test-output/big.txt test-output/full1000 test-output/light6000
one s-big-again "MAP=$runs/s-big/IndexMapperNG.map TIMEOUT=1500" verify again 200,4000 test-output/big.txt test-output/full1000 test-output/light6000
one s-lights "FRESH=1" verify lights 254,100 $light/Plugins.txt $light
one s-below "ALWAYS=0 FRESH=1" verify lights 254,4096 test-output/below.txt $full $light
one s-outside "FRESH=1" verify outside 9,4096 $varied/Plugins.txt $varied
one s-real-plain "ALWAYS=0 FRESH=1 TIMEOUT=900 $mods" verify real-inside 254,4096 $real/Plugins.txt $real
one s-real "FRESH=1 TIMEOUT=900 $mods" verify real-inside 40,3000 $real/Plugins.txt $real
one s-real-all "FRESH=1 TIMEOUT=900 $mods" verify real-inside 160,8 $real/Plugins.txt $real
one s-real-plain-2 "ALWAYS=0 FRESH=1 TIMEOUT=900 $mods" verify real-inside 254,4096 $real/Plugins.txt $real
# The next day: mods left files that name many records, the map and the saves are there; then those files at a first start
one s-day "FRESH=1 TIMEOUT=900 $mods" verify real-inside 160,8 $real/Plugins.txt $real
one s-day-next "KEEP=1 TIMEOUT=900 $mods" verify nextday 160,8 $real/Plugins.txt $real
one s-day-cache "FRESH=1 TIMEOUT=900 $mods SAVE=Data/SKSE/Plugins/SmartTalk_QuestCache.json" verify real-inside 160,8 $real/Plugins.txt $real
# Other mods' script functions with records of sharing plugins, over a save
made="SAVE=Data/SKSE/Plugins/SmartTalk_QuestCache.json,Data/SKSE/Plugins/CharGen/Presets/IndexMapperNGTest.jslot,Data/SKSE/Plugins/CharGen/Presets/IndexMapperNGTest2.jslot"
one s-mods "FRESH=1 TIMEOUT=900 $mods $made" verify mods 160,8 $real/Plugins.txt $real
one s-mods-plain "ALWAYS=0 FRESH=1 TIMEOUT=900 $mods $made" verify mods 254,4096 $real/Plugins.txt $real
# Big plugins that all use the same numbers, with add-ons and start quests: shared, and without
one s-lands "FRESH=1 TIMEOUT=1200 WITH=test-output/lands-data" verify real-inside 24,4096 test-output/lands/Plugins.txt test-output/lands
one s-lands-plain "ALWAYS=0 FRESH=1 TIMEOUT=1200 WITH=test-output/lands-data" verify real-inside 254,4096 test-output/lands/Plugins.txt test-output/lands
one s-fixes "FRESH=1 WITH=test-output/fixes" verify first 13,4096 $full/Plugins.txt $full
# Half an hour across Skyrim with saves and loads: crashes, frame times, memory
one s-travel "FRESH=1 TIMEOUT=4500 $mods $made THEN=test/steps-travel.jsonl TIMES=4" verify travel-start 160,8 $real/Plugins.txt $real
one s-travel-plain "ALWAYS=0 FRESH=1 TIMEOUT=4500 $mods $made THEN=test/steps-travel.jsonl TIMES=4" verify travel-start 254,4096 $real/Plugins.txt $real
# OpenPapyrus, which replaces the script engine: built from its source, https://github.com/Nightfallstorm/OpenPapyrus
# A save made without OpenPapyrus, loaded with it
one s-open-before "FRESH=1" verify first 13,4096 $full/Plugins.txt $full
one s-open-late "MAP=$runs/s-open-before/IndexMapperNG.map WITH=test-output/openpapyrus/data" verify again 13,4096 $full/Plugins.txt $full
one s-open "FRESH=1 WITH=test-output/openpapyrus/data" verify first 13,4096 $full/Plugins.txt $full
one s-open-again "MAP=$runs/s-open/IndexMapperNG.map WITH=test-output/openpapyrus/data" verify again 13,4096 $full/Plugins.txt $full
one s-open-mods "FRESH=1 TIMEOUT=900 WITH=test-output/openpapyrus/mods $made" verify mods 160,8 $real/Plugins.txt $real
# Smart Harvest and Soaking Wet, with a collection for four of the plugins: its log names what is in each
one s-harvest "FRESH=1 WITH=test-output/harvest" verify harvest 13,4096 test-output/harvest/Plugins.txt $full
one s-harvest-again "MAP=$runs/s-harvest/IndexMapperNG.map WITH=test-output/harvest" verify harvest-2 13,4096 test-output/harvest/Plugins.txt $full
one s-harvest-moved "MAP=$runs/s-harvest-again/IndexMapperNG.map WITH=test-output/harvest" verify harvest-3 16,4096 test-output/harvest/Plugins-moved.txt $full test-output/moved
# Things moved to another cell, with plugins that are masters: not in memory until their cell is loaded
masters=test-output/masters
one s-masters "FRESH=1" verify first 13,4096 $masters/Plugins.txt $masters
one s-masters-again MAP=$runs/s-masters/IndexMapperNG.map verify masters 13,4096 $masters/Plugins.txt $masters
# Dialogue branches, people of a location, cells outside, links to records that are missing: without sharing the game never gets to its menu with these
one s-stories "FRESH=1" verify stories 12,4096 test-output/stories/Plugins.txt test-output/stories
# Every link between records, twice without sharing and once with: python -I test/graph.py <the three folders in test-output/runs>
graph="FRESH=1 TIMEOUT=900 WITH=test-output/graphon SAVE=Data/SKSE/Plugins/IndexMapperNG-graph.txt,Data/SKSE/Plugins/IndexMapperNG-graph.bin"
one s-graph-plain "ALWAYS=0 $graph" verify real-inside 254,4096 $real/Plugins.txt $real
one s-graph-plain-2 "ALWAYS=0 $graph" verify real-inside 254,4096 $real/Plugins.txt $real
one s-graph "$graph" verify real-inside 160,8 $real/Plugins.txt $real
# What a playthrough keeps (src/Kept.cpp): saved without sharing, loaded without, with, and after an update that has some of the records no more
kept=test-output/kept
one s-kept "ALWAYS=0 FRESH=1" verify kept 254,4096 $kept/Plugins.txt $kept
one s-kept-plain "ALWAYS=0" verify kept-again 254,4096 $kept/Plugins.txt $kept
one s-kept-again A=1 verify kept-again 8,4096 $kept/Plugins.txt $kept
one s-kept-dropped A=1 verify kept-again 8,4096 test-output/dropped/Plugins.txt test-output/dropped
# The way out: saved with sharing, loaded and saved again with the file that takes the mod out, then the game without it (0 indexes)
one s-leave "FRESH=1" verify kept 8,4096 $kept/Plugins.txt $kept
# That save again, after two of the plugins moved to an index of their own and one was taken out of the load order
grep -v Keep10 $kept/Plugins.txt > test-output/kept-less.txt 2>/dev/null
one s-kept-moved "MAP=$runs/s-leave/IndexMapperNG.map OWN=keep01.esp,keep07.esp" verify kept-again 10,4096 test-output/kept-less.txt $kept
one s-leave-now "MAP=$runs/s-leave/IndexMapperNG.map WITH=test/leave" verify leave 254,4096 $kept/Plugins.txt $kept
one s-left A=1 verify left 0,4096 $kept/Plugins.txt $kept
for tag in $(ls $runs | grep "\.txt$" | sed 's/\.txt$//'); do
  [ "$only" = "  " ] || [[ "$only" == *" $tag "* ]] || continue
  echo "##### $tag"; grep -E "exit|refused|lock acq|as usual|within|verify|off:" "$runs/$tag.txt" | cut -c1-330
  grep -H "Unhandled" "$runs/$tag"/crash/crash-*.log 2>/dev/null | cut -c1-200
done; exit 0
