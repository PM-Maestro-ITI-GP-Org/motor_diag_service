# motor_diag_service links nothing but libc and libsocket: no CommonAPI, no
# vsomeip, no boost. That is not a simplification, it is the contract -- the
# AAOS head unit has no Boost either, so its client is a self-contained SOME/IP
# implementation and the two meet at the wire rather than at an IDL.
#
# CC/CFLAGS/LDFLAGS are ?= so Yocto can replace them:
#     make CC="$CC" CFLAGS="$CFLAGS" LDFLAGS="$LDFLAGS"
#
# MOTOR_HEADERS is the one path left to the caller: motor_wire.h and motor_shm.h
# describe the producer's shared memory and are staged by motor-data-producer.
CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -std=gnu11
LDFLAGS ?=
LDLIBS  ?= -lsocket
MOTOR_HEADERS ?= /usr/include

SRCS := service/src/motor_diag_service.c \
        service/src/someip_wire.c \
        service/src/someip_sd.c \
        service/src/capture_ring.c

BIN   := motor_diag_service
PROBE := diag_probe

.PHONY: all probe clean

all: $(BIN)

$(BIN): $(SRCS)
	$(CC) $(CFLAGS) -Iservice/src -I$(MOTOR_HEADERS) $(LDFLAGS) -o $@ $(SRCS) $(LDLIBS)

# A stand-in for the head unit: discovers, subscribes, receives events and pulls
# a capture, using the service's own wire code -- so a disagreement is with the
# contract, not with a second implementation of it.
probe: $(PROBE)

$(PROBE): test/diag_probe.c service/src/someip_wire.c service/src/someip_sd.c
	$(CC) $(CFLAGS) -Iservice/src $(LDFLAGS) -o $@ $^ $(LDLIBS)

clean:
	rm -f $(BIN) $(PROBE)
