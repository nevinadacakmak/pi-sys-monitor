CC = gcc
CFLAGS = -Wall -Wextra -std=c99
CPPFLAGS = -I.
LDFLAGS =
LDLIBS = -lm

TARGETS = sysmon

.PHONY: all clean

all: $(TARGETS)

sysmon: main.o metrics.o
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS)

# rebuild when the header changes (a stale .o with an old signature is how
# the int/double mismatch bug happened)
main.o metrics.o: metrics.h

%.o: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

clean:
	rm -f *.o $(TARGETS)
