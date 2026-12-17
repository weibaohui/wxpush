CC = clang
CFLAGS = -std=c99 -Wall -Wextra -O2 -Isrc
LDLIBS = -lcurl

UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
LDLIBS += -framework CoreFoundation -framework ImageIO -framework CoreGraphics
endif

SRC = \
	src/main.c \
	src/conf.c \
	src/http.c \
	src/ilink.c \
	src/login.c \
	src/send.c \
	src/qr.c \
	src/util.c \
	src/third_party/yyjson/yyjson.c \
	src/third_party/qrcodegen/qrcodegen.c

BIN = wxpush

.PHONY: all build test clean

all: build

build: $(BIN)

$(BIN): $(SRC)
	$(CC) $(CFLAGS) -o $@ $(SRC) $(LDLIBS)

test: $(BIN)
	./tests/selftest.sh

clean:
	rm -f $(BIN)
	rm -rf tests/__pycache__
