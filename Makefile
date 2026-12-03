# Online Shopping System - build with:  make
CC      = gcc
CFLAGS  = -Wall -Wextra -O2 -std=gnu11 -pthread
LDLIBS_SERVER = -lsqlite3 -lcrypt

all: server client stress_test

server: server.o handlers.o database.o common.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS_SERVER)

client: client.o common.o
	$(CC) $(CFLAGS) -o $@ $^

stress_test: stress_test.o common.o
	$(CC) $(CFLAGS) -o $@ $^

%.o: %.c common.h database.h server.h client.h
	$(CC) $(CFLAGS) -c $< -o $@

# delete the database (a fresh one with the default admin is created at next start)
reset-db:
	rm -f products.db products.db-wal products.db-shm

clean:
	rm -f *.o server client stress_test

.PHONY: all clean reset-db
