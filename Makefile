CC ?= cc
CFLAGS ?= -D_POSIX_C_SOURCE=200809L -std=c11 -O2 -Wall -Wextra -Wpedantic
LDFLAGS ?= -Wl,--export-dynamic
LDLIBS ?= -lm -ldl

TARGET := greenServeFE

OBJS := \
	main.o \
	profiler.o \
	lexer.o \
	parser.o \
	value.o \
	memory_tracker.o \
	bytecode.o \
	compiler.o \
	vm.o

.PHONY: all clean test test-asan test-ubsan test-valgrind

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

main.o: main.c lexer.h parser.h compiler.h vm.h profiler.h memory_tracker.h memory_api.h
	$(CC) $(CFLAGS) -c $< -o $@

profiler.o: profiler.c profiler.h bytecode.h memory_tracker.h memory_api.h
	$(CC) $(CFLAGS) -c $< -o $@

lexer.o: lexer.c lexer.h memory_tracker.h memory_api.h
	$(CC) $(CFLAGS) -c $< -o $@

parser.o: parser.c parser.h lexer.h memory_tracker.h memory_api.h
	$(CC) $(CFLAGS) -c $< -o $@

value.o: value.c value.h bytecode.h memory_tracker.h memory_api.h
	$(CC) $(CFLAGS) -c $< -o $@

memory_tracker.o: memory_tracker.c memory_api.h value.h
	$(CC) $(CFLAGS) -c $< -o $@

bytecode.o: bytecode.c bytecode.h value.h memory_tracker.h
	$(CC) $(CFLAGS) -c $< -o $@

compiler.o: compiler.c compiler.h parser.h bytecode.h memory_tracker.h memory_api.h
	$(CC) $(CFLAGS) -c $< -o $@

vm.o: vm.c vm.h bytecode.h value.h lexer.h parser.h compiler.h module.h memory_api.h memory_tracker.h
	$(CC) $(CFLAGS) -c $< -o $@

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

test: all
	./greenServeFE tests/memory.gsve | grep -q 'PASS'

# Sanitizer targets rebuild from clean objects so flags are applied everywhere.
test-asan:
	$(MAKE) clean
	$(MAKE) CFLAGS="-D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Wpedantic -fsanitize=address -fno-omit-frame-pointer" LDFLAGS="-fsanitize=address -Wl,--export-dynamic" test

test-ubsan:
	$(MAKE) clean
	$(MAKE) CFLAGS="-D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Wpedantic -fsanitize=undefined -fno-omit-frame-pointer" LDFLAGS="-fsanitize=undefined -Wl,--export-dynamic" test

test-valgrind: all
	valgrind --error-exitcode=1 --leak-check=full --show-leak-kinds=all ./greenServeFE tests/memory.gsve

clean:
	rm -f $(TARGET) $(OBJS)
