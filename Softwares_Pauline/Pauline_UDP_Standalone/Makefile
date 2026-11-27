CC      = arm-linux-gnueabi-gcc
CFLAGS  = -O2 -Wall -Wextra -pthread
LDFLAGS = -pthread

TARGET  := pauline_udp
SRCS    := main_udp.c lz4.c

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(SRCS) lz4.h
	$(CC) $(CFLAGS) -o $@ $(SRCS) $(LDFLAGS)

clean:
	rm -f $(TARGET)
