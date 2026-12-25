CC = clang
CFLAGS = -std=c99 -Wall -Wextra -O2 -Isrc
LDLIBS = -lcurl

UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
LDLIBS += -framework CoreFoundation -framework ImageIO -framework CoreGraphics
endif

SRC = \
	src/main.c \
	src/cli.c \
	src/conf.c \
	src/crypto.c \
	src/http.c \
	src/ilink.c \
	src/wait.c \
	src/daemon.c \
	src/login.c \
	src/send.c \
	src/media.c \
	src/qr.c \
	src/util.c \
	src/third_party/yyjson/yyjson.c \
	src/third_party/qrcodegen/qrcodegen.c

BIN = wxpush

# 默认装到 PATH 里 wxpush 所在的目录；PATH 里没有则回退 /usr/local/bin。
# 可用 make install INSTALL_DIR=/path 覆盖。
WXPUSH_PATH := $(shell command -v wxpush 2>/dev/null)
INSTALL_DIR ?= $(patsubst %/,%,$(dir $(WXPUSH_PATH)))
ifeq ($(strip $(INSTALL_DIR)),)
INSTALL_DIR := /usr/local/bin
endif
ifeq ($(strip $(INSTALL_DIR)),.)
INSTALL_DIR := /usr/local/bin
endif

.PHONY: all build test clean install

all: build

build: $(BIN)

$(BIN): $(SRC)
	$(CC) $(CFLAGS) -o $@ $(SRC) $(LDLIBS)

test: $(BIN)
	./tests/selftest.sh

install: build
	@mkdir -p "$(INSTALL_DIR)"; \
	src=$$(cd "$(CURDIR)" && pwd -P)/$(BIN); \
	dst=$$(cd "$(INSTALL_DIR)" && pwd -P)/$(BIN); \
	if [ "$$src" = "$$dst" ]; then \
		echo "源与目标相同，跳过安装：$(INSTALL_DIR)/$(BIN)"; \
	else \
		install -m 755 "$(CURDIR)/$(BIN)" "$(INSTALL_DIR)/$(BIN)" && \
			echo "已安装：$(INSTALL_DIR)/$(BIN)"; \
	fi

clean:
	rm -f $(BIN)
	rm -rf tests/__pycache__
