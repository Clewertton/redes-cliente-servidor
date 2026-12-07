# Makefile - Linux e macOS (no Windows use build.bat)
#   make        compila server/server e client/client
#   make clean  remove os executaveis
CC      ?= cc
CFLAGS  ?= -Wall -Wextra -O2
CFLAGS  += -Icommon -Wno-format-truncation
LDLIBS  += -lpthread

all: server/server client/client

server/server: server/server.c common/protocol.c common/protocol.h common/platform.h
	$(CC) $(CFLAGS) -o $@ server/server.c common/protocol.c $(LDLIBS)

client/client: client/client.c common/protocol.c common/protocol.h common/platform.h
	$(CC) $(CFLAGS) -o $@ client/client.c common/protocol.c $(LDLIBS)

clean:
	rm -f server/server client/client

.PHONY: all clean
