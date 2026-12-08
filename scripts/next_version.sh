#!/usr/bin/env bash
# Prints the version the next release will publish.
set -euo pipefail
cd "$(dirname "$0")/.."
current=$(sed -n 's/^SLOPPATV_VERSION_NAME=//p' gradle.properties)
IFS=. read -r major minor patch <<<"$current"
echo "$major.$minor.$((patch + 1))"
