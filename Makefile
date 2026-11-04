CXX ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra
PKG_CONFIG ?= pkg-config

GLIB_CFLAGS = $(shell $(PKG_CONFIG) --cflags gio-2.0 glib-2.0)
GLIB_LIBS   = $(shell $(PKG_CONFIG) --libs gio-2.0 glib-2.0)

TARGET = bin/wayland-bluetooth-lock
SRC = src/main.cpp

.PHONY: all clean test

all: $(TARGET)

$(TARGET): $(SRC)
	@mkdir -p bin
	$(CXX) $(CXXFLAGS) $(GLIB_CFLAGS) $< $(GLIB_LIBS) -o $@
	@echo "Build successful: $(TARGET)"

clean:
	rm -rf bin/
