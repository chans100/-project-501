# Build the tracker and install the peer into peer1 to peer13.
#   make -f makefile
#   ./tracker
#   cd peer1 && ./peer

CC = gcc
CFLAGS = -std=gnu11 -Wall -Wextra -O2
EXE =
PEERS = 1 2 3 4 5 6 7 8 9 10 11 12 13

ifeq ($(OS),Windows_NT)
	LIBS = -lws2_32
	EXE = .exe
else
	CFLAGS += -pthread
	LIBS = -pthread
endif

.PHONY: all clean

all: tracker$(EXE) peer$(EXE)
	for i in $(PEERS); do mkdir -p peer$$i; cp peer$(EXE) peer$$i/peer$(EXE); done

tracker$(EXE): tracker.c netutil.h
	$(CC) $(CFLAGS) -o tracker$(EXE) tracker.c $(LIBS)

peer$(EXE): peer.c netutil.h
	$(CC) $(CFLAGS) -o peer$(EXE) peer.c $(LIBS)

clean:
	rm -f tracker$(EXE) peer$(EXE)
	for i in $(PEERS); do rm -f peer$$i/peer$(EXE); done
