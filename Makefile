CFLAGS = -std=gnu11 -Wall -Wextra -Wpedantic -Werror -O2
CXXFLAGS = -std=c++17 -Wall -Wextra -Wpedantic -Werror -O2 -pthread

.PHONY: all clean

all: lab1_monitor lab2_server

lab1_monitor: lab1_monitor.cpp
	$(CXX) $(CXXFLAGS) -o $@ $<

lab2_server: lab2_server.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f lab1_monitor lab2_server
