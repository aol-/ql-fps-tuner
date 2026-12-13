CC ?= gcc
CFLAGS := -O2 -fPIC -shared -Wall -Wextra -std=c11
LDFLAGS := -ldl -lpthread

PREFIX ?= $(HOME)/.local
LIBDIR := $(PREFIX)/lib/ql-fps-tuner
BINDIR := $(PREFIX)/bin
UNITDIR ?= $(HOME)/.config/systemd/user

.PHONY: all clean install

all: build/lib32/libql_frametime.so build/lib64/libql_frametime.so

build/lib32/libql_frametime.so: src/ql_frametime.c
	@mkdir -p build/lib32
	$(CC) -m32 $(CFLAGS) -o $@ $< $(LDFLAGS)

build/lib64/libql_frametime.so: src/ql_frametime.c
	@mkdir -p build/lib64
	$(CC) -m64 $(CFLAGS) -o $@ $< $(LDFLAGS)

install: all
	install -Dm755 build/lib32/libql_frametime.so $(LIBDIR)/lib32/libql_frametime.so
	install -Dm755 build/lib64/libql_frametime.so $(LIBDIR)/lib64/libql_frametime.so
	install -Dm755 ql-fps-launch $(BINDIR)/ql-fps-launch
	install -Dm755 ql-fps-tuner $(BINDIR)/ql-fps-tuner
	install -Dm644 systemd/ql-fps-tuner.service $(UNITDIR)/ql-fps-tuner.service

clean:
	rm -rf build dist __pycache__
