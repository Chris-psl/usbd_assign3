CC      := gcc
CFLAGS  := -Wall -Wextra -g -std=gnu11 -I./include -MMD -MP
LDFLAGS := -L./lib -Wl,-rpath,'$$ORIGIN/../lib'
LDLIBS  := -lbf

TARGET  := bin/dbsh
SRCS    := $(filter-out src/main.c,$(wildcard src/*.c))
OBJS    := $(patsubst src/%.c,build/%.o,$(SRCS))
DEPS    := $(OBJS:.o=.d)

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(OBJS) | bin
	$(CC) $(CFLAGS) $(OBJS) -o $@ $(LDFLAGS) $(LDLIBS)

build/%.o: src/%.c | build
	$(CC) $(CFLAGS) -c $< -o $@

bin build:
	mkdir -p $@

clean:
	rm -rf build bin

-include $(DEPS)
