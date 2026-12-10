#!/bin/sh
# Make the next boot, and only that one, leave the GPU to xdrm_intel's test.
#   sudo sh arm.sh        arm it
#   sudo sh arm.sh off    undo everything this installed
set -eu
H=$(cd "$(dirname "$0")" && pwd)
[ "$(id -u)" = 0 ] || { echo "run as root"; exit 1; }
if [ "${1:-}" = off ]; then
	rm -f /etc/fbx-testboot
	if grep -qs hwtest/arm.sh /etc/rc.conf.d/kld; then rm -f /etc/rc.conf.d/kld; fi
	echo "off: boots are normal"
	exit 0
fi
if [ -e /etc/rc.conf.d/kld ] && ! grep -q hwtest/arm.sh /etc/rc.conf.d/kld; then
	echo "/etc/rc.conf.d/kld exists and is not ours; not touching it"
	exit 1
fi
install -m 644 "$H/rc-kld" /etc/rc.conf.d/kld
touch /etc/fbx-testboot
sync
echo "armed: the next boot is the test boot."
