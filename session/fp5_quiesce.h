#ifndef FP5_QUIESCE_H
#define FP5_QUIESCE_H

/*
 * Gate for TA commands around system suspend.
 *
 * The gate closes at PrepareForSleep(true). A new trustlet command waits
 * until the gate opens again. A listener request never waits: it belongs
 * to a command that has already started, and refusing it would leave QTEE
 * blocked. Drain waits until those in-flight commands and listener calls
 * finish, or until the timeout.
 */

#define FP5_QZ_TIMEOUT_DEFAULT_MS 2000u
#define FP5_QZ_TIMEOUT_MAX_MS 10000u

struct fp5_quiesce;

struct fp5_qz_report {
	int timed_out;		/* still in flight when the bound elapsed */
	int aborted;		/* shutdown woke the wait */
	long waited_ms;
	unsigned invoke_at_start;
	unsigned listen_at_start;
	unsigned listen_during;	/* listeners begun while the gate was closed */
	unsigned still_invoke;
	unsigned still_listen;
	unsigned waiters;	/* threads blocked in enter_invoke */
	unsigned gp_fsynced;
	unsigned gp_errors;
};

struct fp5_quiesce *fp5_quiesce_create(void);
void fp5_quiesce_destroy(struct fp5_quiesce *q);

/* FP5_QTEE_QUIESCE_MS. Empty or junk -> default. Above the max -> max.
 * 0 is kept, so a wait can be turned off without opening the gate. */
unsigned fp5_quiesce_timeout_ms(void);

/* Block while the gate is closed. Then count one in-flight TA command.
 * *queued is 1 if the call waited. Returns 0, or -1 if shut down
 * (the command is not counted and must not be blocked). */
int fp5_quiesce_enter_invoke(struct fp5_quiesce *q, int *queued);
void fp5_quiesce_leave_invoke(struct fp5_quiesce *q);

/* Never blocks. *during is 1 if the gate is closed. */
void fp5_quiesce_enter_listen(struct fp5_quiesce *q, int *during);
void fp5_quiesce_leave_listen(struct fp5_quiesce *q);

/* Close the gate and wait up to timeout_ms. The gate stays closed. */
void fp5_quiesce_drain(struct fp5_quiesce *q, unsigned timeout_ms,
		       struct fp5_qz_report *out);

/* Remember a GP path written or unlinked since the last fsync. */
void fp5_quiesce_note_gp(struct fp5_quiesce *q, const char *path);

/* fsync noted files and their parent directories, then drop the list. */
void fp5_quiesce_fsync_gp(struct fp5_quiesce *q, struct fp5_qz_report *out);

/* Open the gate and wake commands waiting in enter_invoke.
 * Returns how many were waiting. */
unsigned fp5_quiesce_resume(struct fp5_quiesce *q);

/* Open the gate, wake drain, and make enter_invoke return -1. */
void fp5_quiesce_shutdown(struct fp5_quiesce *q);

int fp5_quiesce_closed(struct fp5_quiesce *q);
unsigned fp5_quiesce_waiters(struct fp5_quiesce *q);
unsigned fp5_quiesce_inflight_invoke(struct fp5_quiesce *q);
unsigned fp5_quiesce_inflight_listen(struct fp5_quiesce *q);
unsigned fp5_quiesce_listen_during(struct fp5_quiesce *q);

#endif
