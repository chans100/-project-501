# Build the tracker and install the peer into peer1 to peer13.
#   make -f makefile
#   ./tracker
#   cd peer1 && ./peer

CC = gcc
# -Wno-*: netutil.h uses static helpers shared by tracker/peer; only some
# are used in each file. snprintf into fixed buffers is intentional.
CFLAGS = -std=gnu11 -Wall -Wextra -O2 -Wno-unused-function -Wno-format-truncation
EXE =
PEERS = 1 2 3 4 5 6 7 8 9 10 11 12 13

ifeq ($(OS),Windows_NT)
SHELL = cmd.exe
.SHELLFLAGS = /c
LIBS = -lws2_32
EXE = .exe
INSTALL_PEERS = powershell -NoProfile -Command "foreach ($$n in 1,2,3,4,5,6,7,8,9,10,11,12,13) { New-Item -ItemType Directory -Force -Path ('peer'+$$n) | Out-Null; Copy-Item -Force peer.exe ('peer'+$$n+'\peer.exe') }"
CLEAN_PEERS = powershell -NoProfile -Command "foreach ($$n in 1,2,3,4,5,6,7,8,9,10,11,12,13) { Remove-Item -Force -ErrorAction SilentlyContinue ('peer'+$$n+'\peer.exe') }"
else
	CFLAGS += -pthread
	LIBS = -pthread
	INSTALL_PEERS = for i in $(PEERS); do mkdir -p peer$$i; cp peer$(EXE) peer$$i/peer$(EXE); done
	CLEAN_PEERS = for i in $(PEERS); do rm -f peer$$i/peer$(EXE); done
endif

.PHONY: all clean

all: tracker$(EXE) peer$(EXE)
	$(INSTALL_PEERS)

tracker$(EXE): tracker.c netutil.h
	$(CC) $(CFLAGS) -o tracker$(EXE) tracker.c $(LIBS)

peer$(EXE): peer.c netutil.h
	$(CC) $(CFLAGS) -o peer$(EXE) peer.c $(LIBS)

clean:
ifeq ($(OS),Windows_NT)
	powershell -NoProfile -Command "Remove-Item -Force -ErrorAction SilentlyContinue tracker.exe, peer.exe"
	$(CLEAN_PEERS)
else
	rm -f tracker$(EXE) peer$(EXE)
	$(CLEAN_PEERS)
endif
