CC ?= gcc
CFLAGS ?= -O2 -Wall

SESSION_SRC = fp5-qtee-session.c fp5_cmd.c fp5_finger.c fp5_fw.c fp5_image.c fp5_tee.c fp5_wire.c fp5_quiesce.c
BUS_SRC = fp5_quiesce_bus.c

.PHONY: all test clean install

PREFIX ?= /usr
LIBEXECDIR ?= $(PREFIX)/libexec/fp5-qtee

all: fp5-qtee-session fp5-qtee-load

fp5-qtee-load: fp5-qtee-load.c fp5_fw.c fp5_image.c fp5_tee.c fp5_fw.h fp5_image.h fp5_tee.h
	$(CC) $(CFLAGS) -o $@ fp5-qtee-load.c fp5_fw.c fp5_image.c fp5_tee.c

test_fp5_fw: test_fp5_fw.c fp5_fw.c fp5_image.c fp5_fw.h fp5_image.h
	$(CC) $(CFLAGS) -o $@ test_fp5_fw.c fp5_fw.c fp5_image.c

install: all
	install -Dm755 fp5-qtee-session $(DESTDIR)$(LIBEXECDIR)/fp5-qtee-session
	install -Dm755 fp5-qtee-load $(DESTDIR)$(LIBEXECDIR)/fp5-qtee-load

fp5-qtee-session: $(SESSION_SRC) $(BUS_SRC) fp5_cmd.h fp5_finger.h fp5_fw.h fp5_image.h fp5_tee.h fp5_wire.h fp5_quiesce.h fp5_quiesce_bus.h
	$(CC) $(CFLAGS) -o $@ $(SESSION_SRC) $(BUS_SRC) -pthread

test_fp5_wire: test_fp5_wire.c fp5_wire.c fp5_wire.h
	$(CC) $(CFLAGS) -o $@ test_fp5_wire.c fp5_wire.c

test_fp5_image: test_fp5_image.c fp5_image.c fp5_image.h
	$(CC) $(CFLAGS) -o $@ test_fp5_image.c fp5_image.c

test_fp5_cmd: test_fp5_cmd.c fp5_cmd.c fp5_cmd.h
	$(CC) $(CFLAGS) -o $@ test_fp5_cmd.c fp5_cmd.c

test_fp5_share: test_fp5_share.c $(SESSION_SRC) $(BUS_SRC) fp5_cmd.h fp5_finger.h fp5_fw.h fp5_image.h fp5_tee.h fp5_wire.h fp5_quiesce.h fp5_quiesce_bus.h
	$(CC) $(CFLAGS) -Wno-builtin-declaration-mismatch -o $@ test_fp5_share.c $(filter-out fp5-qtee-session.c,$(SESSION_SRC)) $(BUS_SRC) -lpthread

test_fp5_finger: test_fp5_finger.c fp5_finger.c fp5_finger.h
	$(CC) $(CFLAGS) -o $@ test_fp5_finger.c fp5_finger.c

test_fp5_quiesce: test_fp5_quiesce.c fp5_quiesce.c fp5_quiesce.h
	$(CC) $(CFLAGS) -o $@ test_fp5_quiesce.c fp5_quiesce.c -pthread

test_fp5_quiesce_bus: test_fp5_quiesce_bus.c fp5_quiesce.c fp5_quiesce_bus.c fp5_quiesce.h fp5_quiesce_bus.h
	$(CC) $(CFLAGS) -o $@ test_fp5_quiesce_bus.c fp5_quiesce.c fp5_quiesce_bus.c -pthread

test: test_fp5_wire test_fp5_image test_fp5_cmd test_fp5_finger test_fp5_fw test_fp5_share test_fp5_quiesce test_fp5_quiesce_bus
	./test_fp5_fw
	./test_fp5_wire
	./test_fp5_image
	./test_fp5_cmd
	./test_fp5_finger
	./test_fp5_quiesce
	python3 test_fp5_share.py
	python3 test_fp5_quiesce_bus.py

clean:
	rm -f fp5-qtee-session fp5-qtee-load test_fp5_fw test_fp5_wire test_fp5_image test_fp5_cmd test_fp5_finger test_fp5_share test_fp5_quiesce test_fp5_quiesce_bus
