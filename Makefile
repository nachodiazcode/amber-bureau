CC ?= cc
CFLAGS ?= -std=c11 -Wall -Wextra -O2
LDFLAGS ?= -lm

.PHONY: all clean
all: amber

amber: amber.c
	$(CC) $(CFLAGS) -o amber amber.c $(LDFLAGS)

clean:
	rm -f amber
