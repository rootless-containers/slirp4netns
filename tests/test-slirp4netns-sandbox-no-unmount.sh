#!/bin/bash
set -xeuo pipefail

if [[ ! -v "CHILD" ]]; then
	# reexec in a new mount namespace
	export CHILD=1
	exec unshare -rm "$0" "$@"
fi

. $(dirname $0)/common.sh

mount -t tmpfs tmpfs /run
mkdir /run/foo
mount -t tmpfs tmpfs /run/foo
mount --make-rshared /run

unshare -n sleep infinity &
child=$!

wait_for_network_namespace $child

ready_file=$(mktemp)
slirp4netns --enable-sandbox --ready-fd=3 --netns-type=path /proc/$child/ns/net tap11 3>"$ready_file" &
slirp_pid=$!

function cleanup {
	kill -9 $child $slirp_pid
	rm -f "$ready_file"
}
trap cleanup EXIT

wait_for_network_device $child tap11
wait_for_file_content 1 "$ready_file"

findmnt /run/foo

# The recursive bind must not leave the nested mount writable in the sandbox.
test -d "/proc/$slirp_pid/root/run/foo"
awk '$5 == "/run/foo" && $6 ~ /^ro(,|$)/ { found = 1 } END { exit !found }' "/proc/$slirp_pid/mountinfo"
if touch "/proc/$slirp_pid/root/run/foo/readonly-probe"; then
	echo "sandbox nested mount is writable" >&2
	exit 1
fi
test ! -e /run/foo/readonly-probe
