#!/bin/sh
# Suspend-quiesce fp5-qtee-session for BengalOS.
# Run as root (run0) from this directory. The sysext copy under /usr is
# read-only and is not written. fp5-qtee@.service is pointed at
# /var/lib/fp5-qtee/fp5-qtee-session via FP5_QTEE_SESSION. fprintd keeps
# its own binary. No reboot, no sysext refresh.
# Undo: rollback.sh in this directory.
set -eu
trap 'rm -f /tmp/fp5-qtee-restart.list' EXIT
HERE=$(cd "$(dirname "$0")" && pwd)
cd "$HERE"
if [ "$(id -u)" -ne 0 ]; then
	echo "run as root: run0 --no-ask-password $HERE/install.sh" >&2
	exit 1
fi
BIN=fp5-qtee-session
sha256sum -c SHA256SUMS
# e_machine of an AArch64 ELF is 0xB7 at header offset 18.
mach=$(od -An -t x1 -j 18 -N 2 "$BIN" | tr -d ' \n')
if [ "$mach" != "b700" ]; then
	echo "$BIN is not an aarch64 ELF (e_machine bytes $mach)" >&2
	exit 1
fi

DESTDIR=/var/lib/fp5-qtee
DEST=$DESTDIR/$BIN
DROPDIR=/etc/systemd/system/fp5-qtee@.service.d
DROP=$DROPDIR/qtee-suspend-quiesce.conf
STOCK=/usr/libexec/fp5-qtee/fp5-qtee-session

# Once-only record of what rollback restores. /usr is not modified.
if [ ! -f backup-kind ]; then
	if [ -f "$DEST" ]; then
		cp -a "$DEST" "$BIN.varlib.orig"
		echo varlib > backup-kind
	elif [ -f "$STOCK" ]; then
		echo stock > backup-kind
	else
		echo absent > backup-kind
	fi
	if [ -f "$DROP" ]; then
		cp -a "$DROP" qtee-suspend-quiesce.conf.orig
	else
		: > dropin.absent
	fi
fi

install -d -m 0755 -o root -g root "$DESTDIR"
install -m 0755 -o root -g root "$BIN" "$DEST.new"
got=$(sha256sum "$DEST.new" | awk '{print $1}')
want=$(awk '{print $1; exit}' SHA256SUMS)
if [ "$got" != "$want" ]; then
	echo "hash mismatch after copy ($got)" >&2
	rm -f "$DEST.new"
	exit 1
fi
mv -f "$DEST.new" "$DEST"
got=$(sha256sum "$DEST" | awk '{print $1}')
if [ "$got" != "$want" ]; then
	echo "hash mismatch at $DEST ($got)" >&2
	exit 1
fi

install -d -m 0755 -o root -g root "$DROPDIR"
cat > "$DROP.new" << EOF
# Installed by deploy/qtee-suspend-quiesce. /usr/libexec stays the sysext copy.
[Service]
Environment=FP5_QTEE_SESSION=$DEST
EOF
install -m 0644 -o root -g root "$DROP.new" "$DROP"
rm -f "$DROP.new"

systemctl daemon-reload
# Accepted connections are fp5-qtee@*.service. Restart those so they exec
# the new binary. Leave fp5-qtee.socket listening. Do not restart
# fp5-fprintd or the user unit fp5-qtee-unlock.
found=0
systemctl list-units --type=service --state=active --no-legend 'fp5-qtee@*' |
	awk '{print $1}' > /tmp/fp5-qtee-restart.list
while read -r unit; do
	[ -n "$unit" ] || continue
	found=1
	systemctl restart "$unit"
	systemctl is-active "$unit"
done < /tmp/fp5-qtee-restart.list
rm -f /tmp/fp5-qtee-restart.list
if [ "$found" -eq 0 ]; then
	echo "no running fp5-qtee@ instance; the next connection uses $DEST"
fi
sha256sum "$DEST"
echo "installed $DEST"
