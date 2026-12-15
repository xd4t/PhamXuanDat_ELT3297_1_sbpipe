CC      ?= gcc
CFLAGS  := -Wall -Wextra -O2 -pthread -std=gnu11
LDFLAGS := -pthread

TARGET  := test_sbpipe
SRCS    := test_sbpipe.c

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(SRCS)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f $(TARGET)
