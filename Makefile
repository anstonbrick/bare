CXX      ?= g++
CXXFLAGS ?= -std=c++20 -Os -Wall -Wextra -pthread -ffunction-sections -fdata-sections -fno-plt -fno-exceptions -fno-rtti -fvisibility=hidden -fvisibility-inlines-hidden
LDFLAGS  ?= -Wl,--gc-sections -Wl,--as-needed -Wl,-z,noseparate-code -Wl,--build-id=none -Wl,--hash-style=gnu -Wl,-O1
CURL_CFLAGS ?= $(shell pkg-config --cflags libcurl 2>/dev/null)
CURL_LIBS   ?= $(shell pkg-config --libs libcurl 2>/dev/null || echo -lcurl)
PREFIX   ?= /usr/local

bare: bare.cpp
	$(CXX) $(CXXFLAGS) $(CURL_CFLAGS) -o $@ $< $(CURL_LIBS) $(LDFLAGS)
	strip $@

install: bare
	install -Dm755 bare $(DESTDIR)$(PREFIX)/bin/bare

clean:
	rm -f bare

.PHONY: install clean
