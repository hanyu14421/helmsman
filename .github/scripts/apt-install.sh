#!/usr/bin/env bash
# Install build dependencies without betting the job on third-party archives.
#
# `apt-get update` refreshes everything the runner image left in
# /etc/apt/sources.list.d, and not all of it is ours to depend on: on
# 2026-12-16 packages.microsoft.com answered 403 to the update, apt exited 100
# before fetching a single package, and the job failed with no code involved.
# Everything this project needs is in the distribution's own archive, so the
# foreign lists come out first: a build must not fail because somebody else's
# repository is having a bad day.
set -euo pipefail

if [ "$#" -eq 0 ]; then
  echo "usage: $0 <package>..." >&2
  exit 2
fi

shopt -s nullglob
for f in /etc/apt/sources.list.d/*.list /etc/apt/sources.list.d/*.sources; do
  case "$(basename "$f")" in
    *microsoft* | *azure-cli* | *vscode* | *packages.microsoft*)
      echo "dropping foreign apt source: $f"
      sudo rm -f "$f"
      ;;
  esac
done

sudo apt-get update
sudo apt-get install -y --no-install-recommends "$@"
