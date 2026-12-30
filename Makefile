CC ?= gcc
CFLAGS := -O2 -fPIC -shared -Wall -Wextra -std=c11
CLI_CFLAGS := -O2 -Wall -Wextra -std=c11
LDFLAGS := -ldl -lpthread
CLI_LDFLAGS := -ldl -lm

PREFIX ?= $(HOME)/.local
LIBDIR := $(PREFIX)/lib/ql-fps-tuner
BINDIR := $(PREFIX)/bin
UNITDIR ?= $(HOME)/.config/systemd/user

.PHONY: all clean distclean install selftest test

all: build/lib32/libql_frametime.so build/lib64/libql_frametime.so build/ql-frametime-tool

build/lib32/libql_frametime.so: src/ql_frametime.c src/ql_frametime.h
	@mkdir -p build/lib32
	$(CC) -m32 $(CFLAGS) -o $@ $< $(LDFLAGS)

build/lib64/libql_frametime.so: src/ql_frametime.c src/ql_frametime.h
	@mkdir -p build/lib64
	$(CC) -m64 $(CFLAGS) -o $@ $< $(LDFLAGS)

build/ql-frametime-tool: src/ql_frametime_cli.c src/ql_frametime.h
	@mkdir -p build
	$(CC) $(CLI_CFLAGS) -o $@ $< $(CLI_LDFLAGS)

selftest: build/ql-frametime-tool build/lib64/libql_frametime.so
	./build/ql-frametime-tool --self-test --so ./build/lib64/libql_frametime.so

test: selftest
	python3 -m unittest discover -s tests -v

install: all
	install -Dm755 build/lib32/libql_frametime.so $(LIBDIR)/lib32/libql_frametime.so
	install -Dm755 build/lib64/libql_frametime.so $(LIBDIR)/lib64/libql_frametime.so
	install -Dm755 build/ql-frametime-tool $(BINDIR)/ql-frametime-tool
	install -Dm755 ql-fps-launch $(BINDIR)/ql-fps-launch
	install -Dm755 ql-fps-tuner $(BINDIR)/ql-fps-tuner
	install -Dm644 systemd/ql-fps-tuner.service $(UNITDIR)/ql-fps-tuner.service

clean:
	rm -rf build __pycache__

distclean: clean
	rm -rf dist
