CC      = gcc
CFLAGS  = -std=c11 -Wall -Wextra -Werror -O2 -Iinclude -D_POSIX_C_SOURCE=200809L
LDFLAGS = -lm

all: sender emulator receiver

sender: src/sender.c src/utils.c src/crc32.c include/protocol.h include/utils.h
	mkdir -p logs
	$(CC) $(CFLAGS) src/sender.c src/utils.c src/crc32.c -o sender $(LDFLAGS)

emulator: src/emulator.c src/utils.c src/crc32.c include/protocol.h include/utils.h
	mkdir -p logs
	$(CC) $(CFLAGS) src/emulator.c src/utils.c src/crc32.c -o emulator $(LDFLAGS)

receiver: src/receiver.c src/utils.c src/crc32.c include/protocol.h include/utils.h
	mkdir -p logs
	$(CC) $(CFLAGS) src/receiver.c src/utils.c src/crc32.c -o receiver $(LDFLAGS)

tests: test_crc test_utils test_emulator test_receiver

test_crc: tests/test_crc.c src/crc32.c include/protocol.h
	$(CC) $(CFLAGS) tests/test_crc.c src/crc32.c -o test_crc

test_utils: tests/test_utils.c src/utils.c src/crc32.c include/utils.h include/protocol.h
	$(CC) $(CFLAGS) tests/test_utils.c src/utils.c src/crc32.c -o test_utils

test_emulator: tests/test_emulator.c src/utils.c src/crc32.c emulator
	$(CC) $(CFLAGS) tests/test_emulator.c src/utils.c src/crc32.c -o test_emulator

test_receiver: tests/test_receiver.c src/utils.c src/crc32.c receiver
	$(CC) $(CFLAGS) tests/test_receiver.c src/utils.c src/crc32.c -o test_receiver

clean:
	rm -f test_crc test_utils test_emulator test_receiver sender emulator receiver
