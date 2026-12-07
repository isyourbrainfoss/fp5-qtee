#!/bin/sh
# Undo deploy/qtee-suspend-quiesce/install.sh. Run as root (run0) from
# this directory. Does not write /usr. Restarts only active fp5-qtee@
# instances. No reboot, no sysext refresh.
set -eu
trap 'rm -f /tmp/fp5-qtee-restart.list' EXIT
HERE=$(cd "$(dirname "$0")" && pwd)
cd "$HERE"
if [ "$(id -u)" -ne 0 ]; then
	echo "run as root: run0 --no-ask-password $HERE/rollback.sh" >&2
	exit 1
fi
if [ ! -f backup-kind ]; then
	echo "no backup-kind in $HERE; install.sh has not recorded a backup" >&2
	exit 1
fi

BIN=fp5-qtee-session
DESTDIR=/var/lib/fp5-qtee
DEST=$DESTDIR/$BIN
DROPDIR=/etc/systemd/system/fp5-qtee@.service.d
DROP=$DROPDIR/qtee-suspend-quiesce.conf
kind=$(cat backup-kind)

case "$kind" in
varlib)
	if [ ! -f "$BIN.varlib.orig" ]; then
		echo "missing $BIN.varlib.orig" >&2
		exit 1
	fi
	install -m 0755 -o root -g root "$BIN.varlib.orig" "$DEST.new"
	mv -f "$DEST.new" "$DEST"
	;;
stock|absent)
	rm -f "$DEST"
	;;
*)
	echo "unknown backup-kind '$kind'" >&2
	exit 1
	;;
esac

if [ -f dropin.absent ]; then
	rm -f "$DROP"
elif [ -f qtee-suspend-quiesce.conf.orig ]; then
	install -m 0644 -o root -g root qtee-suspend-quiesce.conf.orig "$DROP"
else
	echo "drop-in backup missing (dropin.absent or .conf.orig)" >&2
	exit 1
fi
rmdir "$DROPDIR" 2>/dev/null || true

systemctl daemon-reload
systemctl list-units --type=service --state=active --no-legend 'fp5-qtee@*' |
	awk '{print $1}' > /tmp/fp5-qtee-restart.list
while read -r unit; do
	[ -n "$unit" ] || continue
	systemctl restart "$unit"
	systemctl is-active "$unit"
done < /tmp/fp5-qtee-restart.list
rm -f /tmp/fp5-qtee-restart.list
echo "rolled back ($kind)"
if [ -f "$DEST" ]; then
	sha256sum "$DEST"
else
	echo "no $DEST; fp5-qtee@.service uses the broker default"
fi
