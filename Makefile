CC = gcc
CFLAGS = -Wall -Wextra -g

mts: mts.c
	$(CC) $(CFLAGS) -o mts mts.c -lpthread

.PHONY: clean
clean:
	rm -f mts output.txt *.o
