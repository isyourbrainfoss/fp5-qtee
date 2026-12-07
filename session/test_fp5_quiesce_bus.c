/* Drives fp5_qz_bus against a private dbus-daemon. Refuses to touch the
 * real system bus: DBUS_SYSTEM_BUS_ADDRESS must be set by the test. */
#include "fp5_quiesce.h"
#include "fp5_quiesce_bus.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static struct fp5_quiesce *q;
static volatile int ran;
static volatile int queued;
static volatile int rc;

static void log_line(const char *s)
{
	printf("LOG %s\n", s);
	fflush(stdout);
}

static void *waiter(void *arg)
{
	int qed = 0;

	(void)arg;
	while (!fp5_quiesce_closed(q))
		usleep(1000);
	rc = fp5_quiesce_enter_invoke(q, &qed);
	queued = qed;
	if (rc == 0)
		fp5_quiesce_leave_invoke(q);
	ran = 1;
	return NULL;
}

int main(void)
{
	struct fp5_qz_bus *bus = NULL;
	pthread_t t;
	const char *addr = getenv("DBUS_SYSTEM_BUS_ADDRESS");

	if (!addr || !addr[0]) {
		printf("SKIP no DBUS_SYSTEM_BUS_ADDRESS\n");
		return 0;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	q = fp5_quiesce_create();
	if (!q || fp5_qz_bus_start(q, log_line, &bus)) {
		printf("NOBUS\n");
		fflush(stdout);
		fp5_quiesce_destroy(q);
		return 1;
	}
	printf("HELD\n");
	fflush(stdout);
	if (pthread_create(&t, NULL, waiter, NULL))
		return 1;
	while (!fp5_quiesce_waiters(q))
		usleep(1000);
	printf("QUEUED\n");
	fflush(stdout);
	while (!ran)
		usleep(1000);
	printf("RAN queued=%d rc=%d\n", queued, rc);
	fflush(stdout);
	pthread_join(t, NULL);
	fp5_qz_bus_stop(bus);
	fp5_quiesce_destroy(q);
	printf("DONE\n");
	fflush(stdout);
	return queued == 1 && rc == 0 ? 0 : 1;
}
