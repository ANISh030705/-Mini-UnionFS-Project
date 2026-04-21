CC ?= gcc
CFLAGS ?= -Wall -Wextra -Wpedantic -std=c11 -g
PKG_CFLAGS := $(shell pkg-config --cflags fuse3)
PKG_LIBS := $(shell pkg-config --libs fuse3)

TARGET := mini_unionfs
SRC := mini_unionfs.c

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) $(PKG_CFLAGS) -o $@ $(SRC) $(PKG_LIBS)

clean:
	rm -f $(TARGET)

.PHONY: all clean
