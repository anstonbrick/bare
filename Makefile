CXX      ?= g++
CXXFLAGS ?= -std=c++20 -O3 -Wall -Wextra
CURL_CFLAGS ?= $(shell pkg-config --cflags libcurl 2>/dev/null)
CURL_LIBS   ?= $(shell pkg-config --libs libcurl 2>/dev/null || echo -lcurl)
PREFIX   ?= /usr/local

bare: bare.cpp
	$(CXX) $(CXXFLAGS) $(CURL_CFLAGS) -o $@ $< $(CURL_LIBS)
	strip $@

install: bare
	install -Dm755 bare $(DESTDIR)$(PREFIX)/bin/bare

clean:
	rm -f bare

.PHONY: install clean
