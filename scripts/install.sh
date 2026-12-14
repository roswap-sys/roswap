#!/bin/sh
# Install the module, the two binaries, example config, and systemd units.
set -eu
root=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
prefix=${PREFIX:-/usr/local}
version=2.1.0

if [ "$(id -u)" -ne 0 ]; then
	echo "scripts/install.sh needs root" >&2
	exit 1
fi

make -C "$root/kernel"
if [ ! -x "$root/target/release/roswapd" ] || [ ! -x "$root/target/release/roswapctl" ]; then
	(cd "$root" && cargo build --release --bins)
fi

install -d "$prefix/bin" /etc/roswap /usr/lib/roswap /var/lib/roswap \
	/lib/systemd/system "/lib/modules/$(uname -r)/extra"
install -m 755 "$root/target/release/roswapd" "$root/target/release/roswapctl" "$prefix/bin/"
install -m 644 "$root/kernel/roswap.ko" "/lib/modules/$(uname -r)/extra/roswap.ko"
depmod -a
install -m 755 "$root/dist/load-module.sh" "$root/dist/swapon.sh" /usr/lib/roswap/
install -m 644 "$root/dist/"*.service /lib/systemd/system/

if [ ! -f /etc/roswap/module.conf ]; then
	install -m 644 "$root/dist/module.conf" /etc/roswap/module.conf
fi
if [ ! -f /etc/roswap/controller.toml ]; then
	install -m 644 "$root/dist/controller.toml.example" /etc/roswap/controller.toml
fi
if [ ! -f /etc/roswap/provider.toml ]; then
	install -m 644 "$root/dist/provider.toml.example" /etc/roswap/provider.toml
fi

if command -v dkms >/dev/null 2>&1; then
	src=/usr/src/roswap-$version
	rm -rf "$src"
	install -d "$src/kernel"
	cp -a "$root/kernel/"*.c "$root/kernel/"*.h "$root/kernel/Makefile" "$src/kernel/"
	install -m 644 "$root/dist/dkms.conf" "$src/dkms.conf"
	dkms add -m roswap -v "$version" || true
	if ! dkms install -m roswap -v "$version"; then
		echo "dkms install failed; the module under extra/ is already in place" >&2
	fi
fi

systemctl daemon-reload
echo "installed. Edit /etc/roswap, then enable roswap-module, roswap-controller, and roswap-swapon."
echo "Enable roswap-provider only on machines that lend memory."
