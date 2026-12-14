#!/bin/sh
# swapon waits until the controller has restored the slot map.
set -eu
i=0
while [ ! -f /run/roswap/map.ready ]; do
	i=$((i + 1))
	if [ "$i" -ge 150 ]; then
		echo "timed out waiting for /run/roswap/map.ready" >&2
		exit 1
	fi
	sleep 0.2
done
exec swapon /dev/roswap0
