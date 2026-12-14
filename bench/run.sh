#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
#
# Swap benchmarks for roswap, a local NVMe swap device or file, and zswap.
# Results are appended to bench/results/<date>-<host>.md.
#
#   sudo bench/run.sh --swap roswap --ratio 50
#   sudo bench/run.sh --swap nvme --dev /mnt/nvme/swapfile --ratio 75
#   sudo bench/run.sh --swap zswap --dev /mnt/nvme/swapfile --ratio 50
#
# With --swap roswap and no /dev/roswap0, bench/stack.py starts a controller,
# one provider and roswap.ko on the local rxe device for the run.
#
# Optional workloads run only when their programs are found:
#   DaCapo     DACAPO_JAR=/path/dacapo.jar and java on PATH
#   Go         GO_BENCH=/path/to/binary (any GC-heavy Go program)
#   Memcached  memcached on PATH and YCSB_HOME=/path/to/ycsb

set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
TOOLS=$ROOT/tools
CG=/sys/fs/cgroup/roswap-bench

swap=roswap
ratio=50
size_mb=512
seconds=10
dev=""
out_dir=$ROOT/bench/results

usage() {
	sed -n '3,18p' "$0" | sed 's/^# \{0,1\}//'
	echo
	echo "usage: $0 [--swap roswap|nvme|zswap] [--ratio 100|75|50] [--size MB] [--seconds N] [--dev PATH] [--out DIR]"
	exit 2
}

orig_args=("$@")
while [ $# -gt 0 ]; do
	case $1 in
	--swap) swap=$2; shift 2 ;;
	--ratio) ratio=$2; shift 2 ;;
	--size) size_mb=$2; shift 2 ;;
	--seconds) seconds=$2; shift 2 ;;
	--dev) dev=$2; shift 2 ;;
	--out) out_dir=$2; shift 2 ;;
	-h|--help) usage ;;
	*) echo "unknown argument $1" >&2; usage ;;
	esac
done

case $swap in roswap|nvme|zswap) ;; *) usage ;; esac
case $ratio in 100|75|50) ;; *) usage ;; esac
[ "$(id -u)" -eq 0 ] || { echo "run as root" >&2; exit 1; }
[ -d /sys/fs/cgroup ] && [ -f /sys/fs/cgroup/cgroup.controllers ] ||
	{ echo "cgroup v2 is required" >&2; exit 1; }
make -s -C "$TOOLS" latread swapbench

if [ "$swap" = roswap ] && [ ! -b /dev/roswap0 ]; then
	[ -z "${ROSWAP_BENCH_STACK:-}" ] || { echo "stack came up without /dev/roswap0" >&2; exit 1; }
	export ROSWAP_BENCH_STACK=1
	exec python3 "$ROOT/bench/stack.py" --capacity-mb $((size_mb * 2)) \
		--remote-mb $((size_mb + 64)) -- "$0" "${orig_args[@]}"
fi

limit_mb=$((size_mb * ratio / 100))
host=$(hostname -s)
mkdir -p "$out_dir"
report=$out_dir/$(date +%F)-$host.md
swap_dev=""
made_file=""
zswap_was=""
hb_was=""

cleanup() {
	set +e
	[ -n "$swap_dev" ] && swapoff "$swap_dev" 2>/dev/null
	[ -n "$made_file" ] && rm -f "$made_file"
	[ -n "$zswap_was" ] && echo "$zswap_was" >/sys/module/zswap/parameters/enabled
	[ -n "$hb_was" ] && echo "$hb_was" >/sys/module/roswap/parameters/hb_interval_ms
	if [ -d "$CG" ]; then
		while read -r pid; do kill -9 "$pid" 2>/dev/null; done <"$CG/cgroup.procs"
		sleep 0.2
		rmdir "$CG" 2>/dev/null
	fi
}
trap cleanup EXIT

# A file that does not exist yet becomes a swap file; a block device must already hold a swap signature.
prepare_backing() {
	[ -n "$dev" ] || { echo "--swap $swap needs --dev" >&2; exit 1; }
	if [ -b "$dev" ]; then
		[ "$(blkid -o value -s TYPE "$dev" 2>/dev/null)" = swap ] ||
			{ echo "$dev is not formatted as swap; run mkswap on it first" >&2; exit 1; }
	elif [ ! -e "$dev" ]; then
		fallocate -l $((size_mb * 2))M "$dev" 2>/dev/null ||
			dd if=/dev/zero of="$dev" bs=1M count=$((size_mb * 2)) status=none
		chmod 600 "$dev"
		mkswap "$dev" >/dev/null
		made_file=$dev
	else
		echo "$dev exists and is not a block device; pass a new path" >&2
		exit 1
	fi
	swap_dev=$dev
}

row() {
	printf '| %s | %s | %s | %s | %s | %s |\n' "$@" >>"$report"
}

ns_us() {
	awk -v n="$1" 'BEGIN { printf "%.1f", n / 1000 }'
}

field() {
	awk -v k="$1" '{ for (i = 1; i < NF; i++) if ($i == k) { print $(i + 1); exit } }' <<<"$2"
}

in_cg() {
	bash -c 'echo $$ >'"$CG"'/cgroup.procs && exec "$@"' bash "$@"
}

latread_row() {
	local name=$1 line
	shift
	line=$("$TOOLS/latread" "$@")
	echo "$name: $line"
	row "$name" "$(ns_us "$(field p50 "$line")")" "$(ns_us "$(field p99 "$line")")" \
		"$(ns_us "$(field p999 "$line")")" "iops $(field iops "$line")" "-"
}

swapbench_row() {
	local name=$1 line extra peak
	shift
	line=$(in_cg "$TOOLS/swapbench" "$@")
	echo "$name: $line"
	extra="pswpin $(field pswpin "$line") pswpout $(field pswpout "$line")"
	[ "$(field scan_ms "$line")" = "" ] || extra="scan $(field scan_ms "$line") ms, $extra"
	peak=$(field peak_kb "$line")
	[ "$peak" -lt 0 ] && peak="-" || peak=$((peak >> 10))
	row "$name" "$(ns_us "$(field p50 "$line")")" "$(ns_us "$(field p99 "$line")")" \
		"$(ns_us "$(field p999 "$line")")" "$extra" "$peak"
}

peak_mb() {
	if [ -r "$CG/memory.peak" ]; then
		echo $(($(cat "$CG/memory.peak") >> 20))
	else
		echo "-"
	fi
}

case $swap in
roswap)
	# Raw device latency before mkswap: fill a slice, then read it back at random.
	lat_mb=$((size_mb < 256 ? size_mb : 256))
	echo "== latread on /dev/roswap0 (${lat_mb} MiB)"
	;;
nvme)
	prepare_backing
	;;
zswap)
	[ -w /sys/module/zswap/parameters/enabled ] || { echo "zswap is not available" >&2; exit 1; }
	prepare_backing
	zswap_was=$(cat /sys/module/zswap/parameters/enabled)
	echo Y >/sys/module/zswap/parameters/enabled
	;;
esac

{
	echo
	echo "## $(date '+%F %T') $swap, memory.max ${ratio}% of ${size_mb} MiB"
	echo
	echo "- kernel $(uname -r), $(nproc) CPUs, $(awk '/MemTotal/ { print int($2 / 1024) }' /proc/meminfo) MiB RAM"
	if [ "$swap" = roswap ]; then
		echo "- rdma $(rdma link show 2>/dev/null | awk '{ print $2, $NF }' | paste -sd ' ')"
		echo -n "- roswap"
		for p in protection post_batch hb_interval_ms read_hedge_us; do
			[ -r /sys/module/roswap/parameters/$p ] &&
				echo -n " $p=$(cat /sys/module/roswap/parameters/$p)"
		done
		echo
	fi
	echo
	echo "Latencies are in microseconds. Peak is the cgroup's peak memory in MiB."
	echo
	echo "| test | p50 | p99 | p999 | notes | peak |"
	echo "| --- | --- | --- | --- | --- | --- |"
} >>"$report"

if [ "$swap" = roswap ]; then
	lat_samples=$((lat_mb * 256))
	"$TOOLS/latread" -S -w -q 16 /dev/roswap0 "$lat_samples" >/dev/null
	hb_was=$(cat /sys/module/roswap/parameters/hb_interval_ms)
	latread_row "latread 4K rand, hb ${hb_was}ms" -q 1 /dev/roswap0 20000
	echo 1000 >/sys/module/roswap/parameters/hb_interval_ms
	latread_row "latread 4K rand, hb 1000ms" -q 1 /dev/roswap0 20000
	echo "$hb_was" >/sys/module/roswap/parameters/hb_interval_ms
	latread_row "latread 4K rand, 2x16 inflight" -t 2 -q 16 /dev/roswap0 50000
	latread_row "latread 4K seq write, 16 inflight" -S -w -q 16 /dev/roswap0 "$lat_samples"
	blkdiscard /dev/roswap0 2>/dev/null || true
	mkswap /dev/roswap0 >/dev/null
	swap_dev=/dev/roswap0
fi

swapoff -a
swapon --discard -p 100 "$swap_dev"
mkdir -p "$CG"
echo "${limit_mb}M" >"$CG/memory.max"
[ -f "$CG/memory.swap.max" ] && echo max >"$CG/memory.swap.max"

swapbench_row "swapbench random" -m "$size_mb" -M random -d "$seconds"
swapbench_row "swapbench seq" -m "$size_mb" -M seq -d "$seconds"
swapbench_row "swapbench forkscan" -m "$size_mb" -h $((size_mb / 4)) -M forkscan -d "$seconds"

if [ -n "${DACAPO_JAR:-}" ] && command -v java >/dev/null; then
	t0=$(date +%s%N)
	in_cg java -Xms$((size_mb * 3 / 4))m -Xmx$((size_mb * 3 / 4))m -jar "$DACAPO_JAR" h2 -n 3 >/dev/null 2>&1 &&
		row "DaCapo h2 x3" "-" "-" "-" "wall $((($(date +%s%N) - t0) / 1000000)) ms" "$(peak_mb)" ||
		row "DaCapo h2 x3" "-" "-" "-" "failed" "$(peak_mb)"
fi

if [ -n "${GO_BENCH:-}" ] && [ -x "$GO_BENCH" ]; then
	t0=$(date +%s%N)
	GOGC=${GOGC:-100} in_cg "$GO_BENCH" >/dev/null 2>&1 &&
		row "Go $(basename "$GO_BENCH")" "-" "-" "-" "wall $((($(date +%s%N) - t0) / 1000000)) ms" "$(peak_mb)" ||
		row "Go $(basename "$GO_BENCH")" "-" "-" "-" "failed" "$(peak_mb)"
fi

if command -v memcached >/dev/null && [ -n "${YCSB_HOME:-}" ] && [ -x "$YCSB_HOME/bin/ycsb" ]; then
	in_cg memcached -u nobody -p 21211 -m "$size_mb" &
	mc=$!
	sleep 1
	ycsb=("$YCSB_HOME/bin/ycsb")
	props=(-P "$YCSB_HOME/workloads/workloadc" -p memcached.hosts=127.0.0.1:21211
		-p requestdistribution=zipfian -p fieldlength=4000 -p fieldcount=1
		-p recordcount=$((size_mb * 200)) -p operationcount=$((size_mb * 400)))
	"${ycsb[@]}" load memcached -s "${props[@]}" >/dev/null 2>&1
	res=$("${ycsb[@]}" run memcached -s "${props[@]}" 2>/dev/null)
	kill "$mc" 2>/dev/null
	p99=$(awk -F', ' '/^\[READ\], 99thPercentileLatency/ { print $3 }' <<<"$res")
	p50=$(awk -F', ' '/^\[READ\], AverageLatency/ { print $3 }' <<<"$res")
	row "Memcached YCSB-C zipf" "${p50:--} (avg)" "${p99:--}" "-" "4KB values" "$(peak_mb)"
fi

if [ "$swap" = roswap ]; then
	echo >>"$report"
	echo '```' >>"$report"
	"$ROOT/target/release/roswapctl" status >>"$report" 2>&1 || true
	echo '```' >>"$report"
fi

echo "results appended to $report"
