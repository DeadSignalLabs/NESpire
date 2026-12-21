#!/usr/bin/env bash
# Downloads Tom Harte's nes6502 SingleStepTests (MIT license, about 1.3 GB)
# into tests/data/nes6502/v1. Pass opcodes in hex to fetch only those,
# e.g. `tests/fetch_harte.sh a9 69 6d`.
set -euo pipefail

base="https://raw.githubusercontent.com/SingleStepTests/65x02/main/nes6502/v1"
dest="$(cd "$(dirname "$0")" && pwd)/data/nes6502/v1"
mkdir -p "$dest"

if [ "$#" -gt 0 ]; then
  ops=("$@")
else
  ops=()
  for i in $(seq 0 255); do ops+=("$(printf '%02x' "$i")"); done
fi

for op in "${ops[@]}"; do
  op="$(printf '%s' "$op" | tr 'A-F' 'a-f')"
  file="$dest/$op.json"
  if [ -s "$file" ]; then continue; fi
  echo "fetching $op.json"
  curl -fsSL --retry 3 -o "$file.part" "$base/$op.json"
  mv "$file.part" "$file"
done
echo "done: $dest"
