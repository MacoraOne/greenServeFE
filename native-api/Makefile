CC ?= cc
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Wpedantic
LDFLAGS ?=

MODULE := module_api.so
SOURCE := module-api.c
HEADER := module_api.h

.PHONY: all clean

all: $(MODULE)

$(MODULE): $(SOURCE) $(HEADER)
	$(CC) $(CFLAGS) -fPIC -shared -I. $(LDFLAGS) -o $@ $(SOURCE)

clean:
	rm -f $(MODULE)
