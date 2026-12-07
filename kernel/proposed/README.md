# Proposed kernel guard for QSEE RPMB across suspend

This directory is a proposal. Nothing here is built, flashed, or applied
to a tree. Do not copy it onto the phone as a live patch without a
separate kernel build and review.

## What it changes

`0001-tee-qcomtee-make-qcomtee_wq-freezable-and-guard-QSEE-RPMB-across-suspend.patch`

- `drivers/tee/qcomtee/call.c`: `qcomtee_wq` is created with
  `WQ_FREEZABLE` instead of flags `0`.
- `drivers/firmware/qcom/qcom_qsee_rpmb.c` (BengalOS patch 0002): a PM
  notifier sets a flag at `PM_SUSPEND_PREPARE` and clears it at
  `PM_POST_SUSPEND`. `qsee_rpmb_serve()` returns false when that flag
  is set, before it takes the RPMB mutex and before any SCSI.

Returning false does not leave QTEE blocked. `qcom_scm_qtee_drain_listeners()`
still sends the listener-response SMC when the serve callback returns
false. The listener buffer is left as it was. The release that was in
flight can fail and queue itself again; the freezable workqueue holds
that retry until thaw.

## Why there is no flush

`PM_SUSPEND_PREPARE` runs before the freezer. A `flush_workqueue(qcomtee_wq)`
from that notifier can deadlock. Object `RELEASE` runs on this ordered
queue and, on any error other than `-ENODEV`, queues itself again
(`drivers/tee/qcomtee/core.c`, `qcomtee_do_release_qtee_object`). Flush
waits for the worker, the worker queues more work on the same queue, and
the flush never finishes. `qsee_rpmb_serve()` must not sleep until
resume either: a worker blocked there is what the freezer is waiting for.

`WQ_FREEZABLE` is the wait. The freezer runs after userspace is frozen
and before device suspend, so a SCSI command that already passed the
flag check finishes while the UFS RPMB LU is still resumed. New work
stays queued until `PM_POST_SUSPEND` has cleared the flag and the
workqueue is thawed.

## Base

`~/work/pshold-research/linux-7.2.8` does not contain `drivers/tee`.
The hunks match:

- `drivers/tee/qcomtee/call.c` around the `alloc_ordered_workqueue("qcomtee_wq", 0)`
  call (line 734 in `linux-sc7280-7.2` and in `linux-v7.2.9-sc7280-volte`).
- `drivers/firmware/qcom/qcom_qsee_rpmb.c` as in BengalOS
  `kernel/patches/0002-firmware-qcom-serve-the-legacy-QSEE-RPMB-listener-fo.patch`,
  same text as `linux-v7.2.9-sc7280-volte`.

`patch -p1` applies that pair. It was not compiled.
