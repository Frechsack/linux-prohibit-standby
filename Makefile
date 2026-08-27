CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -pedantic -std=c11
LDFLAGS ?=

LIBS    := -lvulkan -lsystemd -lm

PREFIX  ?= /usr/local
BINDIR  ?= $(PREFIX)/bin
SYSTEMD_SYSTEM_UNIT_DIR ?= /usr/lib/systemd/system

TARGET  := inhibit-standby
SRC     := src/main.c
OBJ     := $(SRC:.c=.o)

all: $(TARGET)

$(TARGET): $(OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(LIBS)

src/main.o: src/main.c
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(TARGET) $(OBJ)

install: $(TARGET)
	install -Dm755 $(TARGET) $(DESTDIR)$(BINDIR)/$(TARGET)
	install -Dm644 inhibit-standby.service $(DESTDIR)$(SYSTEMD_SYSTEM_UNIT_DIR)/inhibit-standby.service

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/$(TARGET)
	rm -f $(DESTDIR)$(SYSTEMD_SYSTEM_UNIT_DIR)/inhibit-standby.service

.PHONY: all clean install uninstall
