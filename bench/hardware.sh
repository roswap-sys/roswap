#!/bin/sh
# Exit 0 only when a Mellanox device and MLNX_OFED headers are both present.
# This host check does not run a benchmark and does not invent results.
set -eu
if ! command -v lspci >/dev/null 2>&1; then
	echo "hardware bench: lspci is not installed" >&2
	exit 2
fi
if ! lspci -d 15b3: | grep -q .; then
	echo "hardware bench: no Mellanox device (lspci -d 15b3:)" >&2
	exit 2
fi
if [ ! -d /usr/src/ofa_kernel/default ]; then
	echo "hardware bench: MLNX_OFED headers are not at /usr/src/ofa_kernel/default" >&2
	exit 2
fi
echo "ConnectX device and MLNX_OFED headers are present"
exit 0
