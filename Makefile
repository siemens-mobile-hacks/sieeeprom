# SPDX-License-Identifier: MIT
# Host build: the library, the NOR simulator, the tests and the tool.
#   make test           the tests (address and UB sanitizers), and the freestanding check
#   make build/sieeeprom   the tool
#   make lib/libsieeeprom.a
#   make test-dumps     the user's fullflashes: SIEEEPROM_DUMPS="file@offset@size@lite|full,..."
#                       (hex offset and size), read only, never copied into the repository
CC ?= cc
CFLAGS ?= -std=c17 -O2 -g -Wall -Wextra -Werror -Wshadow -Iinclude
SAN := -fsanitize=address,undefined -fno-omit-frame-pointer
ARM_CC ?= arm-none-eabi-gcc

SRC := src/sieeeprom.c src/sieeeprom_check.c src/sieeeprom_write.c
HDR := include/sieeeprom.h src/sieeeprom_internal.h
TEST_SRC := tests/test_sieeeprom.c tests/nor_sim.c

.PHONY: test test-dumps freestanding clean
test: build/test_sieeeprom build/sieeeprom freestanding
	build/test_sieeeprom

build/test_sieeeprom: $(SRC) $(HDR) $(TEST_SRC) tests/nor_sim.h
	@mkdir -p build
	$(CC) $(CFLAGS) -D_DEFAULT_SOURCE $(SAN) -Itests $(SRC) $(TEST_SRC) -o $@

build/sieeeprom: $(SRC) $(HDR) tools/sieeeprom.c
	@mkdir -p build
	$(CC) $(CFLAGS) -D_DEFAULT_SOURCE $(SRC) tools/sieeeprom.c -o $@

# The fullflash checks rewrite a block until reclaims happen: built without the sanitizers.
test-dumps: build/test_dumps
	SIEEEPROM_DUMPS_ONLY=1 build/test_dumps

build/test_dumps: $(SRC) $(HDR) $(TEST_SRC) tests/nor_sim.h
	@mkdir -p build
	$(CC) $(CFLAGS) -D_DEFAULT_SOURCE -Itests $(SRC) $(TEST_SRC) -o $@

lib/libsieeeprom.a: $(SRC) $(HDR)
	@mkdir -p build lib
	for s in $(SRC); do $(CC) $(CFLAGS) -c $$s -o build/$$(basename $$s .c).o || exit 1; done
	$(AR) rcs $@ $(patsubst src/%.c,build/%.o,$(SRC))

# The read path calls nothing outside itself (FW89 runs it in the bootcore's service hook): its
# object, for the host and for the ARM926 when the cross compiler is there, has no undefined
# symbol.
FREE_FLAGS := -std=c17 -Os -Wall -Wextra -Werror -ffreestanding -fno-tree-loop-distribute-patterns -Iinclude
freestanding:
	@mkdir -p build
	$(CC) $(FREE_FLAGS) -c src/sieeeprom.c -o build/free-host.o
	@test -z "$$(nm -u build/free-host.o)" || { nm -u build/free-host.o; echo "read path calls out"; exit 1; }
	@if command -v $(ARM_CC) >/dev/null; then \
		$(ARM_CC) $(FREE_FLAGS) -mcpu=arm926ej-s -marm -c src/sieeeprom.c -o build/free-arm.o && \
		{ test -z "$$(arm-none-eabi-nm -u build/free-arm.o)" || { arm-none-eabi-nm -u build/free-arm.o; echo "read path calls out"; exit 1; }; } && \
		arm-none-eabi-size build/free-arm.o; \
		$(ARM_CC) -std=c17 -Os -Wall -Wextra -Werror -mcpu=arm926ej-s -marm -Iinclude -c src/sieeeprom_check.c -o build/check-arm.o && \
		$(ARM_CC) -std=c17 -Os -Wall -Wextra -Werror -mcpu=arm926ej-s -marm -Iinclude -c src/sieeeprom_write.c -o build/write-arm.o && \
		arm-none-eabi-size build/check-arm.o build/write-arm.o; \
	else echo "$(ARM_CC) not found: the ARM build skipped"; fi

clean:
	rm -rf build lib
