#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
#
# Uploads a build to fleet-server as a firmware release:
#   - zephyr.signed.bin: the image devices download;
#   - log_dictionary.json: lets the server read the logs this build sends;
#   - zephyr.elf: turns this build's crash dumps into backtraces;
#   - with git and jq: the commit, and the commits since the previous "v*" tag
#     of the application's repository (shown with the firmware on the server).
#
# Usage:
#   FLEET_URL=https://fleet.example.com FLEET_PROJECT_ID=<uuid> \
#   FLEET_API_KEY=flk_... scripts/fleet-upload.sh <app build dir> [version]
#
# <app build dir> is the application's own folder in a sysbuild build, for
# example samples/hello_fleet/build/hello_fleet. The version defaults to the
# one the build was made with (zephyr/include/generated/zephyr/app_version.h).
# The API key comes from Settings > API keys and needs firmware upload rights.
# Releasing the image to devices (a campaign) is a separate step in the web UI.
set -euo pipefail

dir=${1:?usage: $0 <app build dir> [version]}
: "${FLEET_URL:?set FLEET_URL}" "${FLEET_PROJECT_ID:?set FLEET_PROJECT_ID}"
: "${FLEET_API_KEY:?set FLEET_API_KEY}"

z=$dir/zephyr
for f in zephyr.signed.bin log_dictionary.json zephyr.elf; do
  [ -f "$z/$f" ] || { echo "missing $z/$f" >&2; exit 1; }
done

version=${2:-}
if [ -z "$version" ]; then
  version=$(sed -n 's/^#define APP_VERSION_STRING *"\(.*\)"/\1/p' \
    "$z/include/generated/zephyr/app_version.h" 2>/dev/null || true)
fi
[ -n "$version" ] || { echo "no version: pass one as the second argument" >&2; exit 1; }

# The application's source folder, from the build.
src=$(sed -n 's/^APPLICATION_SOURCE_DIR:PATH=//p' "$dir/CMakeCache.txt" 2>/dev/null || true)
src=${src:-.}
commit=$(git -C "$src" rev-parse HEAD 2>/dev/null || echo unknown)

# The commits since the previous release tag: {"changelog_from": "1.0.0",
# "changelog": [{"hash": "...", "subject": "..."}], "repo": "https://..."}.
metadata='{}'
if command -v jq >/dev/null && [ "$commit" != unknown ]; then
  prev=$(git -C "$src" describe --tags --abbrev=0 --match 'v[0-9]*' HEAD^ 2>/dev/null || true)
  repo=$(git -C "$src" remote get-url origin 2>/dev/null |
    sed -e 's#^git@github.com:#https://github.com/#' -e 's#\.git$##' || true)
  metadata=$(git -C "$src" log --no-merges --max-count=200 --format='%h%x1f%s' \
      ${prev:+"$prev..HEAD"} -- . |
    jq -R -s -c --arg from "${prev#v}" --arg repo "$repo" '{
      changelog_from: (if $from == "" then null else $from end),
      changelog: (split("\n") | map(select(length > 0) | split("\u001f")
                   | {hash: .[0], subject: .[1]})),
      repo: (if ($repo | startswith("https://")) then $repo else null end)
    }')
fi

status=$(curl -sS -o /dev/stderr -w '%{http_code}' \
  -H "Authorization: Bearer $FLEET_API_KEY" \
  --form-string "version=$version" \
  --form-string "commit_hash=$commit" \
  --form-string "metadata=$metadata" \
  -F "file=@$z/zephyr.signed.bin;type=application/octet-stream" \
  -F "log_dictionary=@$z/log_dictionary.json;type=application/json" \
  -F "elf=@$z/zephyr.elf;type=application/octet-stream" \
  "$FLEET_URL/api/v1/projects/$FLEET_PROJECT_ID/firmware")
echo
echo "fleet-server answered $status"
[ "$status" = 201 ]
