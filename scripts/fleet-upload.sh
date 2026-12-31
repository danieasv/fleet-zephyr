#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
#
# Uploads a build to fleet-server as a firmware release:
#   - zephyr.signed.bin: the image devices download;
#   - log_dictionary.json: lets the server read the logs this build sends;
#   - zephyr.elf: turns this build's crash dumps into backtraces.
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

commit=$(git -C "$(dirname "$0")/.." rev-parse HEAD 2>/dev/null || echo unknown)

status=$(curl -sS -o /dev/stderr -w '%{http_code}' \
  -H "Authorization: Bearer $FLEET_API_KEY" \
  --form-string "version=$version" \
  --form-string "commit_hash=$commit" \
  -F "file=@$z/zephyr.signed.bin;type=application/octet-stream" \
  -F "log_dictionary=@$z/log_dictionary.json;type=application/json" \
  -F "elf=@$z/zephyr.elf;type=application/octet-stream" \
  "$FLEET_URL/api/v1/projects/$FLEET_PROJECT_ID/firmware")
echo
echo "fleet-server answered $status"
[ "$status" = 201 ]
