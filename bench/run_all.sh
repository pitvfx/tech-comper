#!/usr/bin/env bash
# Kompletter Benchmark: Daten erzeugen, bauen, alle Engines laufen lassen, Ergebnisse pruefen.
# Nutzung: ./run_all.sh [frame] [offset] [threads] [width] [height]
set -euo pipefail
cd "$(dirname "$0")"
FRAME=${1:-210}; OFFSET=${2:-10}; THREADS=${3:-$(nproc 2>/dev/null || sysctl -n hw.ncpu)}
CXX=${CXX:-g++}; W=${4:-1280}; H=${5:-720}
mkdir -p build out results
rm -f out/*.f32

# Neu erzeugen, wenn Aufloesung abweicht oder [frame-offset, frame+offset] nicht abgedeckt ist
need_gen() {
  [ -f data/meta.txt ] || return 0
  local mw mh mfirst mlast
  read -r mw mh mfirst mlast < data/meta.txt
  [ "$mw $mh" != "$W $H" ] || [ $((FRAME - OFFSET)) -lt "$mfirst" ] || [ $((FRAME + OFFSET)) -gt "$mlast" ]
}
if need_gen; then
  python3 gen/generate.py --width "$W" --height "$H" --frame "$FRAME" --offset "$OFFSET"
fi
python3 common/prep.py

CXXFLAGS="-O3 -march=native -fno-math-errno -fopenmp"
[ build/native -nt cpp/native.cpp ] && [ build/native -nt cpp/common.hpp ] || $CXX $CXXFLAGS -o build/native cpp/native.cpp
[ build/exprtk_host -nt cpp/exprtk_host.cpp ] && [ build/exprtk_host -nt cpp/common.hpp ] || \
  $CXX -O2 -march=native -fno-math-errno -fopenmp -Ithird_party/exprtk -o build/exprtk_host cpp/exprtk_host.cpp

R=results/results.jsonl; : > "$R"
run() { local variant=$1; shift; "$@" | sed "s/^{/{\"variant\":\"$variant\",/" | tee -a "$R"; }

for T in 1 "$THREADS"; do
  export OMP_NUM_THREADS=$T
  run native ./build/native data "$FRAME" "$OFFSET" literal 3 out/cpp_native_literal.f32
  run native ./build/native data "$FRAME" "$OFFSET" hoisted 3 out/cpp_native_hoisted.f32
  for V in "" _matrix; do
    run "trig${V:+→matrix}" ./build/exprtk_host data "$FRAME" "$OFFSET" expr/reproject$V.exprtk 1 out/cpp_exprtk$V.f32
    run "trig${V:+→matrix}" python3 python/host_lua.py "$FRAME" "$OFFSET" expr/reproject$V.lua 3 out/luajit$V.f32 "$T"
    run "trig${V:+→matrix}" python3 python/host_python.py numba "$FRAME" "$OFFSET" expr/reproject$V.py 3 out/python_numba$V.f32 "$T"
  done
done
run trig python3 python/host_python.py cpython "$FRAME" "$OFFSET" expr/reproject.py 1 out/python_cpython.f32 1 8
python3 common/compare.py "$FRAME" | tee results/validation.json
