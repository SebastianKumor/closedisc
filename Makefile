VERSION  = 0.1.0
PREFIX   ?= /usr/local
CXXFLAGS ?= -O2

closedisc: closedisc.cpp Makefile
	$(CXX) -std=c++11 -Wall -Wextra $(CXXFLAGS) -DCLOSEDISC_VERSION='"$(VERSION)"' $< -framework CoreFoundation -framework IOKit $(LDFLAGS) -o $@

test: test.cpp closedisc.cpp
	$(CXX) -std=c++11 -Wall -Wextra -Wno-unused-function $(CXXFLAGS) test.cpp -framework CoreFoundation -framework IOKit $(LDFLAGS) -o closedisc-test
	./closedisc-test

install: closedisc
	install -d "$(DESTDIR)$(PREFIX)/bin"
	install -m 755 closedisc "$(DESTDIR)$(PREFIX)/bin/closedisc"

clean:
	rm -f closedisc closedisc-test

.PHONY: test install clean
