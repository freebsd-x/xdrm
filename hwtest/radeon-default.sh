#!/bin/sh
# Load xdrm_radeon at every boot, with the modules next to this script
# (radeon-prepare.sh puts them there).
#   sudo sh radeon-default.sh        turn it on
#   sudo sh radeon-default.sh off    undo everything this did
# It writes /boot/modules/xdrm.ko and xdrm_radeon.ko, the service
# /usr/local/etc/rc.d/xdrm_radeon and /etc/rc.conf.d/xdrm_radeon (its
# switch), and nothing else. How it keeps a boot from hanging twice is in the
# service (rc-xdrm_radeon).
set -eu
H=$(cd "$(dirname "$0")" && pwd)
R=${DESTDIR:-}			# elsewhere, to try this script
[ -n "$R" ] || [ "$(id -u)" = 0 ] || { echo "run as root"; exit 1; }
MOD=$R/boot/modules
RC=$R/usr/local/etc/rc.d/xdrm_radeon
CONF=$R/etc/rc.conf.d/xdrm_radeon
SUMS=$R/var/db/xdrm_radeon.sums		# of the modules put there
TRY=$R/var/db/xdrm_radeon.trying
ours() { grep -qs "hwtest/radeon-default.sh" "$1"; }
sum() { sha256 -q "$1"; }

case "${1:-}" in
off)
	if ours "$CONF"; then rm -f "$CONF"; fi
	if ours "$RC"; then rm -f "$RC"; fi
	for m in xdrm xdrm_radeon; do
		f=$MOD/$m.ko
		[ -f "$f" ] || continue
		if grep -qs "^$m $(sum "$f")\$" "$SUMS"; then
			rm -f "$f"
		else
			echo "$f is not the one put there: left alone"
		fi
	done
	rm -f "$SUMS" "$TRY"
	[ -n "$R" ] || kldxref "$MOD"
	sync
	echo "off: the next boot goes without the driver"
	exit 0 ;;
"") ;;
*) echo "usage: radeon-default.sh [off]"; exit 2 ;;
esac

for f in xdrm.ko xdrm_radeon.ko rc-xdrm_radeon; do
	[ -f "$H/$f" ] || { echo "no $H/$f: run radeon-prepare.sh first"; exit 1; }
done
for f in "$CONF" "$RC"; do
	if [ -e "$f" ] && ! ours "$f"; then
		echo "$f exists and is not ours; not touching it"; exit 1
	fi
done
for m in xdrm xdrm_radeon; do
	f=$MOD/$m.ko
	if [ -e "$f" ] && ! grep -qs "^$m $(sum "$f")\$" "$SUMS"; then
		echo "$f is there from elsewhere (a package?); not touching it"; exit 1
	fi
done

mkdir -p "$MOD" "$(dirname "$RC")" "$(dirname "$CONF")" "$(dirname "$SUMS")"
[ -n "$R" ] && own= || own="-o root -g wheel"
: > "$SUMS.new"
for m in xdrm xdrm_radeon; do
	echo "$m $(sum "$H/$m.ko")" >> "$SUMS.new"
done
mv "$SUMS.new" "$SUMS"
for m in xdrm xdrm_radeon; do
	install -S $own -m 555 "$H/$m.ko" "$MOD/$m.ko"
done
[ -n "$R" ] || kldxref "$MOD"
install -S $own -m 555 "$H/rc-xdrm_radeon" "$RC"
rm -f "$TRY"
printf '# by FreeBSD-X: kernel/xdrm/hwtest/radeon-default.sh\nxdrm_radeon_enable="YES"\n' > "$CONF"
chmod 644 "$CONF"
sync
echo "on: the driver loads from the next boot on"
echo "  (undo: sudo sh $H/radeon-default.sh off)"
