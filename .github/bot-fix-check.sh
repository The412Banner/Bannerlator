#!/bin/bash
# What the BannerBot fix branches (bot/...) may change: the app's own source and texts, nothing that decides how it is built or signed.
# check.sh BASE HEAD   stops with an error at the first file that is not allowed.
set -euo pipefail
base=$(git merge-base "$1" "$2"); n=0
while IFS=$'\t' read -r meta file; do
  read -r _ mode _ _ kind <<< "$meta"; n=$((n+1))
  [[ $kind = [AMD] && ( $mode = 100644 || $kind = D ) ]] || { echo "::error::$file: only plain files ($kind $mode)"; exit 1; }
  [[ $file =~ ^app/src/main/(java|res|cpp)/ ]] || { echo "::error::$file: not a file the bot may change"; exit 1; }
  [[ ! /$file =~ /(build\.rs|Cargo\.(toml|lock)|CMakeLists\.txt|Makefile|Android\.mk|\.git[^/]*)$ && ! $file =~ \.(gradle|kts|cmake|sh|bash|py|yml|yaml|mk|pro|jar|so|a|dll|exe|bin|zip|tzst|apk)$ ]] || { echo "::error::$file: part of the build"; exit 1; }
  echo "$kind $file"
done < <(git diff --raw --no-renames --abbrev=40 "$base" "$2" | sed 's/^://')
[ "$n" -ge 1 ] && [ "$n" -le 40 ] || { echo "::error::$n files"; exit 1; }
if git diff --numstat --no-renames "$base" "$2" | grep -P '^-\t-'; then echo "::error::binary file"; exit 1; fi
