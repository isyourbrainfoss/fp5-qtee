#ifndef FP5_QUIESCE_BUS_H
#define FP5_QUIESCE_BUS_H

#include "fp5_quiesce.h"

/*
 * logind delay inhibitor on the system bus.
 *
 * The desk has libsystemd, but the arm64 cross sysroot used for the phone
 * binary does not. This client speaks just enough D-Bus over the system
 * bus socket (AF_UNIX, which the unit already allows) to take the
 * inhibitor and to follow PrepareForSleep. One implementation is what
 * the phone runs and what the integration test drives.
 */

struct fp5_qz_bus;

/* Blocks until the inhibitor is held, or logind cannot be used.
 * Returns 0 and sets *out on success. Returns -1 and sets *out NULL
 * after one log line; the gate is left open. */
int fp5_qz_bus_start(struct fp5_quiesce *q, void (*log)(const char *line),
		     struct fp5_qz_bus **out);

/* Wake the bus thread, drop the inhibitor, join. */
void fp5_qz_bus_stop(struct fp5_qz_bus *b);

#endif
