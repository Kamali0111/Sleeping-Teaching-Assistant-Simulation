# ---------------------------------------------------------------------
# Sleeping Teaching Assistant - C backend (Linux GCC, POSIX pthreads)
#
#   make          build ./sleeping-ta-server
#   make run      build and run on port 8081
#   make clean    remove objects and the binary
# ---------------------------------------------------------------------
CC       ?= gcc
CFLAGS   ?= -std=gnu11 -O2 -g -Wall -Wextra -pthread
CPPFLAGS += -MMD -MP
LDLIBS   += -pthread

TARGET := sleeping-ta-server
SRCS   := server.c simulation.c api.c
OBJS   := $(SRCS:.c=.o)
DEPS   := $(OBJS:.o=.d)

.PHONY: all run clean

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(LDLIBS)

%.o: %.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

run: $(TARGET)
	./$(TARGET) 8081

clean:
	rm -f $(OBJS) $(DEPS) $(TARGET)

-include $(DEPS)
