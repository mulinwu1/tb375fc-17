#!/usr/bin/env bash
# Reconstruct the framework tree the device patches were generated against:
# UniXNU dc8e5de + the author's 319 local commits, fetched from the public handoff repo.
set -euo pipefail
BASE=dc8e5deba57889e38b63fd2f87ea5c13cadb04fc
cd "$GITHUB_WORKSPACE"
git config user.email "ci@tb375fc.invalid"
git config user.name "tb375fc-ci"
git fetch --depth=1 origin "$BASE"
git reset --hard "$BASE"
SRC="$RUNNER_TEMP/otti-framework"
rm -rf "$SRC"
git clone --filter=blob:none --sparse --depth 1 https://github.com/otti83/hackiOS-TB375FC-pub.git "$SRC"
git -C "$SRC" sparse-checkout set src/UniXNU-hakios
n=0
skipped=0
for p in "$SRC"/src/UniXNU-hakios/patches/*.patch; do
  ok=0
  for extra in "" "-C1" "--3way"; do
    if git apply $extra "$p" 2>/dev/null; then ok=1; break; fi
  done
  if [ "$ok" = 1 ]; then
    n=$((n+1))
  else
    skipped=$((skipped+1))
    echo "author framework patch skipped: $(basename "$p")"
  fi
done
echo "author framework patches applied: $n skipped: $skipped"
if [ -s "$SRC/src/UniXNU-hakios/uncommitted.diff" ]; then
  git apply "$SRC/src/UniXNU-hakios/uncommitted.diff"
fi
echo "author framework reconstructed: $n commits on $BASE"