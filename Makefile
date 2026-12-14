CC ?= cc
CPPFLAGS += -D_POSIX_C_SOURCE=200809L
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Wpedantic
BUILD ?= build
COMMON = $(addprefix $(BUILD)/,net.o model.o config.o io.o)
HEADERS = src/net.h src/model.h src/config.h src/io.h
CLIENTS = $(addprefix $(BUILD)/,flower gardener observer)

.PHONY: all test clean
all: $(BUILD)/server $(CLIENTS)

$(BUILD)/%.o: src/%.c $(HEADERS)
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(BUILD)/server: src/server.c $(HEADERS) $(COMMON)
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(COMMON) $(LDFLAGS) -o $@

$(BUILD)/flower: ROLE = ROLE_FLOWER
$(BUILD)/gardener: ROLE = ROLE_GARDENER
$(BUILD)/observer: ROLE = ROLE_OBSERVER
$(CLIENTS): src/client.c $(HEADERS) $(COMMON)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DROLE=$(ROLE) $< $(COMMON) $(LDFLAGS) -o $@

test: all
	python3 tests/run.py $(BUILD)

clean:
	rm -rf $(BUILD)
