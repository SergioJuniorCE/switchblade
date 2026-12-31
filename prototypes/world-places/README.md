# World places prototype

Measures how small a worldwide `time in <place>` table can be, for
[anomalyco/switchblade#1562](https://github.com/anomalyco/switchblade/issues/1562).
It is a throwaway kept for reference: nothing in the app uses it. The issue was solved by #1584 with a smaller curated list (977 cities, about 40 KB).

`./run.sh` downloads the data, builds the tables, checks them and runs the benchmark. It needs Node, curl, unzip and, for the benchmark, clang on Windows. Results change slightly as GeoNames updates daily.

| File | Purpose |
|---|---|
| `extract-names.mjs` | Keeps the language-tagged names for the places we need |
| `generate.mjs` | Packs the table, then decodes it with a separate reader and compares every key, place and zone rule |
| `bench.c` | Lookup speed on already normalized names |
| `world-places.bin` | The 310 KB table measured on 2026-12-30: 5,959 cities, 31 languages, tzdata 2026f |

## Table format

- **Keys:** a 34-bit hash of the normalized name. 15 bits pick a bucket, and each 4-byte record holds the other 19 bits plus a 13-bit place id. The Latin-only table uses 13 bucket bits.
- **Places:** sorted by time zone and country, so those are stored once per group. Names are front-coded in blocks of 16.
- **Clock rules:** each zone's current offset and its daylight saving rules from IANA tzdata.

An unknown name can match a wrong place, because the table stores hashes instead of text: 9 of 3 million made-up names did.

## Data

Place names come from [GeoNames](https://www.geonames.org/), licensed under [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/), and are filtered and repacked here. Clock rules come from the public domain [IANA time zone database](https://www.iana.org/time-zones).
