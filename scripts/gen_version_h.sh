#!/bin/sh
version="$1"
out="$2"

commit="${GIT_COMMIT:-$(git rev-parse --short HEAD 2>/dev/null || echo unknown)}"

printf '#define VERSION "%s"\n#define GIT_COMMIT "%s"\n' "$version" "$commit" > "$out"
