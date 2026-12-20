MOD ?= port_example
SRC ?= module_template.c
OUT_DIR ?= ../../modules/$(MOD).synapsdsp/bin/linux_x86_64
OUT := $(OUT_DIR)/lib$(MOD)_mod.so

CC ?= gcc
CFLAGS ?= -O3 -fPIC -shared -Wall -Wextra -I../../include -lm

all: $(OUT)

$(OUT): $(SRC)
	mkdir -p $(OUT_DIR)
	$(CC) $(CFLAGS) $(SRC) -o $(OUT)

clean:
	rm -f $(OUT)

.PHONY: all clean
