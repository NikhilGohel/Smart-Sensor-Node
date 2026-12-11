CC ?= gcc
CFLAGS = -std=c11 -Wall -Wextra -Werror -I../../main/include

all: test_protocol
	./test_protocol

test_protocol: test_protocol.c ../../main/modbus_rtu.c
	$(CC) $(CFLAGS) -o $@ $^

clean:
	rm -f test_protocol
