#!/usr/bin/env bash
# One sealed game launch: bash test/run.sh <verify|release|none> <steps.jsonl> <tag> <MaxFullPlugins,MaxLightPlugins> <Plugins.txt> <plugin folder>...
# Needs a runtime prepared as test-output/runtime-pluginlimit in the tools repository beside this one (or CKMCP_REPO), with
# the plugins it came with listed in its own-plugins.txt.
# WITH=<folder> adds that folder's files (another mod's) to the game's for this launch.
# THEN=<steps> TIMES=<n> sends those steps so many times after the first ones, in the same launch.
# SAVE=<files, with commas, below the game's folder> moves those that mods wrote to the output.
# FRESH=1 removes the runtime's saves first: their co-saves have a map too.
# OWN=<plugins, with commas> are the setting Keep.
# ALWAYS=0: plugins share only above the limits.
# RUNTIME=<folder below the tools repository's test-output> is another prepared runtime, for another game version.
# KEEP=1 keeps IndexMapperNG.map from the run before, as a playthrough does; MAP=<file> puts that one there.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd); build=$1; steps=$HERE/$2; out=$HERE/test-output/runs/$3; max=$4; list=$HERE/$5; shift 5
cd "${CKMCP_REPO:-$HERE/../CreationKitMcp}" || exit 5
rt=test-output/${RUNTIME:-runtime-pluginlimit}; data=$rt/game/Data; plug=$data/SKSE/Plugins; docs="$rt/profile/Documents/My Games/Skyrim Special Edition"; map="$docs/Saves/IndexMapperNG.map"
[ -e "$out" ] && { echo "refused: $out exists"; exit 2; }
[ "$build" = none ] || [ -f "$HERE/build/$build/IndexMapperNG.dll" ] || { echo "refused: no $build build"; exit 2; }
bash test-output/lead/game_lock.sh acquire pluginlimit "${LOCK_WAIT:-7200}" || exit 1
added=
finish() {
  for made in $(tr , " " <<< "${SAVE:-}"); do mv "$rt/game/$made" "$out/" 2>/dev/null; done
  if [ -n "$added" ]; then (cd "$rt/game" && xargs -d '\n' rm -f -- < "$added"); fi
  bash test-output/lead/game_lock.sh release pluginlimit
}
trap finish EXIT
trap 'exit 130' INT TERM HUP
for try in $(seq 20); do bash test-output/lead/mem_gate.sh && break; [ $try = 20 ] && exit 3; sleep 15; done  # the last game's memory comes back slowly
for _ in $(seq 24); do tasklist | grep -qi SkyrimSE || break; sleep 5; done  # a crashed game takes a while to go
tasklist | grep -qiE 'SkyrimSE|ModOrganizer' && { echo "refused: the game or MO2 is open"; exit 4; }
for _ in $(seq 24); do [ ! -f "$rt/seal.jsonl" ] || powershell.exe -NoProfile -Command "try { [void][IO.File]::ReadAllText('$rt/seal.jsonl'.Insert(0, (Get-Location).Path + '/')) } catch { exit 1 }" && break; sleep 5; done  # the last game can hold it a while
mkdir -p "$out" "$docs/Saves"
rm -f "$plug/IndexMapperNG.dll" "$plug/IndexMapperNG.ini" "$plug/IndexMapperNGProbe.dll" "$plug/IndexMapperNGAware.dll"; [ "${KEEP:-0}" = 1 ] || rm -f "$map"
[ "${FRESH:-0}" = 0 ] || rm -f "${docs:?}/Saves"/*.ess "${docs:?}/Saves"/*.skse
[ -z "${MAP:-}" ] || cp "$HERE/$MAP" "$map"
[ "$build" = none ] || { cp "$HERE/build/$build/IndexMapperNG.dll" "$plug/"; cp "$HERE/build/$build/"IndexMapperNG{Probe,Aware}.dll "$plug/" 2>/dev/null; printf '[Limit]\r\nMaxFullPlugins=%s\r\nMaxLightPlugins=%s\r\nAlways=%s\r\nKeep=%s\r\nTrustDlls=IndexMapperNGProbe.dll\r\n' "${max%,*}" "${max#*,}" "${ALWAYS:-1}" "${OWN:-}" > "$plug/IndexMapperNG.ini"; }
# Only the runtime's own plugins stay from the launch before
[ -f "$rt/own-plugins.txt" ] || { echo "refused: list the runtime's own plugins in $rt/own-plugins.txt"; exit 2; }
ls "$data" | grep -iE '\.es[lmp]$' | awk 'NR == FNR { own[tolower($0)]; next } !(tolower($0) in own)' "$rt/own-plugins.txt" - > "$out/removed.txt"
(cd "$data" && xargs -r -d '\n' rm -f -- < "$out/removed.txt")
for folder in "$@"; do cp -n "$HERE/$folder"/*.[eE][sS][lmpLMP] "$data/"; done
if [ -n "${WITH:-}" ]; then  # a file the runtime already has stays
  # CRDW.ini, copied from a real setup, had its DLL write its caches there
  grep -rlE "[Mm]od ?[Oo]rganizer" "$HERE/$WITH" --include=*.ini --include=*.json --include=*.toml --include=*.cfg --include=*.yaml && { echo "refused: these settings point into Mod Organizer"; exit 2; }
  (cd "$HERE/$WITH" && find . -type f | sort) > "$out/with.txt"
  (cd "$rt/game" && find . -type f) | awk 'NR == FNR { own[tolower($0)]; next } !(tolower($0) in own)' - "$out/with.txt" > "$out/added.txt"
  added=$out/added.txt; tar -C "$HERE/$WITH" -cf - -T "$added" | tar -C "$rt/game" -xf - || exit 2
fi
cp "$list" "$rt/profile/LocalAppData/Skyrim Special Edition/Plugins.txt"
start=$(date +%s)
(python -I test-output/lead/window_back.py "$rt" "$out/window.log" 200 &)
real=$(powershell.exe -NoProfile -Command '[Environment]::GetFolderPath("MyDocuments")' | tr -d '\r')
# Index Mapper NG's refusal and errors of other DLLs wait behind a message box: this runtime's game is closed then
(while sleep 5; do
  box=$(python -I "$HERE/test/box.py" "${rt##*/}" | tr -d '\r')
  if [ -n "$box" ]; then
    echo "$box" > "$out/box.txt"; echo "refused: a message box of $box"
    powershell.exe -NoProfile -Command "Get-Process SkyrimSE -ErrorAction SilentlyContinue | Where-Object { \$_.Path -like '*${rt##*/}*' } | Stop-Process -Force -Confirm:\$false"; exit
  fi
  for log in "$(cygpath "$real")/My Games/Skyrim Special Edition/SKSE/IndexMapperNG.log" "$docs/SKSE/IndexMapperNG.log"; do
    [ "$(stat -c %Y "$log" 2>/dev/null || echo 0)" -ge "$start" ] || continue
    grep -q "\[C\]" "$log" 2>/dev/null || continue
    sleep 5; powershell.exe -NoProfile -Command "Get-Process SkyrimSE -ErrorAction SilentlyContinue | Where-Object { \$_.Path -like '*${rt##*/}*' } | Stop-Process -Force -Confirm:\$false"; exit
  done
done) & watch=$!
for try in 1 2 3; do  # another program can still have the seal's list open
  if [ -z "${THEN:-}" ]; then
    python -I tools/game_cycle.py cycle "$rt" "$steps" --timeout "${TIMEOUT:-600}" > "$out/cycle.txt" 2>&1; code=$?
  else
    python -I tools/game_cycle.py session start "$rt" "$steps" --timeout "${TIMEOUT:-600}" > "$out/cycle.txt" 2>&1 & session=$!  # until it is stopped
    code=1
    while kill -0 $session 2>/dev/null; do  # its first steps
      python -I tools/game_cycle.py session result "$rt" 0 --timeout 300 > "$out/first.txt" 2>&1; code=$?
      grep -q session_not_running "$out/first.txt" || break
      sleep 3
    done
    for ((n = 0; n < ${TIMES:-1} && code == 0; ++n)); do
      python -I tools/game_cycle.py session send "$rt" "$HERE/$THEN" --timeout 1500 >> "$out/cycle.txt" 2>&1 & sent=$!
      while kill -0 $sent 2>/dev/null; do
        kill -0 $session 2>/dev/null || { kill $sent; echo "the game ended by itself" >> "$out/cycle.txt"; break; }
        sleep 3
      done
      wait $sent; code=$?
      # An area that loads for longer than a console command may take ends the steps, not the game: once more
      if [ $code != 0 ] && [ "${slow:=0}" -lt 3 ] && grep -q '"result":"timeout"' "$rt/trace.jsonl" 2>/dev/null && kill -0 $session 2>/dev/null; then
        slow=$((slow + 1)); echo "a step took too long: the steps start again" >> "$out/cycle.txt"; code=0; n=$((n - 1)); sleep 30
      fi
    done
    if kill -0 $session 2>/dev/null; then python -I tools/game_cycle.py session stop "$rt" >> "$out/cycle.txt" 2>&1 || code=1; fi
    wait $session || code=1
    rm -rf "${rt:?}/inbox"  # a send the game did not live to read leaves one, and it refuses the next session
    if [ -f "$rt/seal.jsonl" ]; then  # Windows still had a crashed game's files open when the session wanted to put them away
      for _ in $(seq 24); do tasklist | grep -qi SkyrimSE || break; sleep 5; done
      mv "$rt/seal.jsonl" "$rt/hang.jsonl" "$rt/cycles/$(ls "$rt/cycles" | sort -n | tail -n 1)/" 2>/dev/null; code=1
    fi
  fi
  grep -q "seal.jsonl.* because it is being used\|because it is being used by" "$out/cycle.txt" || break; sleep 20
done
n=$(ls "$rt/cycles" | sort -n | tail -n 1); cp -r "$rt/cycles/$n"/{trace.jsonl,crash,hang.jsonl,harness.log} "$out/" 2>/dev/null; cp "$map" "$out/" 2>/dev/null
kill $watch 2>/dev/null
mkdir -p "$out/logs"  # every DLL's log of this launch
find "$(cygpath "$real")/My Games/Skyrim Special Edition/SKSE" "$docs/SKSE" -maxdepth 1 -name '*.log' -newermt "@$start" -exec cp {} "$out/logs/" \; 2>/dev/null
for log in IndexMapperNG EngineFixes; do [ -f "$out/logs/$log.log" ] && mv "$out/logs/$log.log" "$out/"; done
echo "$(basename "$out"): exit $code, cycle $n, $(($(date +%s) - start)) s"; grep -vE "^.*(forms |  Li(mit|ght))" "$out/IndexMapperNG.log" 2>/dev/null | cut -c1-330 | tail -n 60
exit $code
