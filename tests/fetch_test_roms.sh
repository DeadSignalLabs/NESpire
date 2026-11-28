#!/usr/bin/env bash
# Downloads the test ROMs that tests/run_test_roms.sh runs, from
# christopherpow/nes-test-roms (blargg's and others' NES test ROMs, each
# folder with its own readme and licence terms), into
# tests/data/nes-test-roms. Only the files listed in run_test_roms.sh.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
base="https://raw.githubusercontent.com/christopherpow/nes-test-roms/master"
dest="$here/data/nes-test-roms"

while read -r rom; do
  [ -z "$rom" ] && continue
  file="$dest/$rom"
  if [ -s "$file" ]; then continue; fi
  mkdir -p "$(dirname "$file")"
  echo "fetching $rom"
  curl -fsSL --retry 3 -o "$file.part" "$base/$rom"
  mv "$file.part" "$file"
done < <("$here/run_test_roms.sh" --list)
echo "done: $dest"
