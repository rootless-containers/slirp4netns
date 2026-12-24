#!/bin/bash
set -xeuo pipefail

. $(dirname $0)/common.sh

unshare -r -n sleep infinity &
child=$!

wait_for_network_namespace $child

# A pipe for the ready fd.
exec 10<> <(:)

# On failure slirp4netns prints errors in a busy loop, so do not log them.
slirp4netns -c -r 10 $child tap11 2>/dev/null &
slirp_pid=$!

function cleanup {
	set +xeuo pipefail
	kill -9 $child $slirp_pid
}
trap cleanup EXIT

# Do not remove the device while it is still being configured.
read -r -n 1 -t 20 -u 10
kill -0 $slirp_pid

nsenter $(nsenter_flags $child) ip link del tap11

wait_process_exits $slirp_pid

# The loss of the device is an error, not a regular exit.
if wait $slirp_pid; then
	exit 1
fi

exit 0
