#!/usr/bin/env bash
# Download the source data (about 210 MB), then build, verify and benchmark the tables into out/.
set -euo pipefail
cd "$(dirname "$0")"
mkdir -p data/tz out
get() { [ -f "data/$2" ] || { curl -sSfL -o "data/$2.part" "$1" && mv "data/$2.part" "data/$2"; }; }
G=https://download.geonames.org/export/dump
pids=()
get $G/cities15000.zip cities15000.zip & pids+=($!)
get $G/countryInfo.txt countryInfo.txt & pids+=($!)
get $G/admin1CodesASCII.txt admin1.txt & pids+=($!)
get $G/alternateNamesV2.zip alternateNamesV2.zip & pids+=($!)
get https://data.iana.org/time-zones/tzdata-latest.tar.gz tzdata.tar.gz & pids+=($!)
for p in "${pids[@]}"; do wait "$p"; done
unzip -oq data/cities15000.zip -d data
tar -xzf data/tzdata.tar.gz -C data/tz
unzip -p data/alternateNamesV2.zip alternateNamesV2.txt | node extract-names.mjs data out/alt.tsv
# The list the app had when this was measured; dev has since replaced it (#1584).
git show f4fb562:src/calc/datetime_zones.blood > out/old-zones.blood
node generate.mjs data data/tz out out/old-zones.blood
# bench.c uses Windows timers.
case "$(uname -s)" in
  MINGW*|MSYS*)
    clang -O2 -D_CRT_SECURE_NO_WARNINGS bench.c -o out/bench.exe
    out/bench.exe out/c_all.bin out/q_all.txt 15
    out/bench.exe out/c_latin.bin out/q_latin.txt 13 ;;
esac
