#!/usr/bin/env bash
# Unprivileged user namespaces are the only way to exercise real early-boot
# syscalls (mount, umount, pivot_root) as an ordinary CI user.
#
# Ubuntu 23.10+ blocks them by default through AppArmor, and the sysctl knobs
# are root-only, so testing writability as the runner user is meaningless:
# always go through sudo, tolerate missing knobs, then prove it works.
set -euo pipefail

sudo sysctl -w kernel.apparmor_restrict_unprivileged_userns=0 2>/dev/null \
  || echo "note: no kernel.apparmor_restrict_unprivileged_userns knob"
sudo sysctl -w kernel.unprivileged_userns_clone=1 2>/dev/null \
  || echo "note: no kernel.unprivileged_userns_clone knob"

for knob in \
  /proc/sys/kernel/apparmor_restrict_unprivileged_userns \
  /proc/sys/kernel/unprivileged_userns_clone
do
  if [ -r "$knob" ]; then
    echo "$knob = $(cat "$knob")"
  fi
done

if unshare -Urm true 2>&1; then
  echo "unshare -Urm: ok"
  exit 0
fi

echo "::error::unprivileged user namespaces are still blocked; integration tests cannot run"
exit 1
