# Suspend quiesce session binary

Installs the arm64 `fp5-qtee-session` from this directory onto the
phone without writing the sysext `/usr` tree.

`/usr/libexec/fp5-qtee/fp5-qtee-session` stays the image copy.
`install.sh` puts the new binary at `/var/lib/fp5-qtee/fp5-qtee-session`
and adds a drop-in so `fp5-qtee@.service` sets
`FP5_QTEE_SESSION` to that path. The broker execs it.
`fp5-fprintd.service` keeps `FP5_FPRINTD_SESSION` and is not restarted.
The user unit `fp5-qtee-unlock.service` is not restarted. The socket
stays up. Active `fp5-qtee@*` instances are restarted so they load the
new binary. No reboot and no `systemd-sysext refresh`.

The binary is not in git. `SHA256SUMS` is. Copy the arm64
`fp5-qtee-session` next to these scripts before running install. It
must be the file whose hash is in `SHA256SUMS` (aarch64, glibc symbols
through 2.38, `libc.so.6` only).

As user `fp5`, from this directory on the phone:

```sh
run0 --no-ask-password ./install.sh
run0 --no-ask-password ./rollback.sh
```

`install.sh` records a one-time backup in this directory (`backup-kind`,
and `fp5-qtee-session.varlib.orig` when `/var/lib` already had a
binary). `rollback.sh` puts that back. A stock phone has no
`/var/lib` copy; rollback removes the drop-in and the installed binary
so the broker uses `/usr/libexec` again. Rollback does not write `/usr`.
