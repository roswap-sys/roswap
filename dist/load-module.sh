#!/bin/sh
# Load roswap.ko with the options in /etc/roswap/module.conf.
set -eu
conf=/etc/roswap/module.conf
opts=
if [ -f "$conf" ]; then
	opts=$(sed -e 's/#.*//' -e '/^[[:space:]]*$/d' "$conf" | tr '\n' ' ')
fi
# The options are one assignment per line, split on purpose.
# shellcheck disable=SC2086
if modprobe roswap $opts 2>/dev/null; then
	exit 0
fi
ko=/lib/modules/$(uname -r)/extra/roswap.ko
if [ ! -f "$ko" ]; then
	echo "roswap.ko is not installed for $(uname -r)" >&2
	exit 1
fi
# shellcheck disable=SC2086
exec insmod "$ko" $opts
