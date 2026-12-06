#pragma once
// Just enough of Arduino to compile src/crsf_rx.cpp on the host
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <vector>

#define IRAM_ATTR

extern uint32_t fake_millis;
inline uint32_t millis() { return fake_millis; }

// rx holds the bytes the receiver sends, tx collects what the tester writes
struct FakeSerial {
	std::vector<uint8_t> rx;
	size_t rx_pos = 0;
	std::vector<uint8_t> tx;
	void begin(unsigned long, uint32_t = 0, int = -1, int = -1) {}
	void setTimeout(int) {}
	int available() { return (int) (rx.size() - rx_pos); }
	int read() { return rx[rx_pos++]; }
	size_t write(const uint8_t * b, size_t n) { tx.insert(tx.end(), b, b + n); return n; }
	size_t write(uint8_t b) { tx.push_back(b); return 1; }
	int printf(const char * fmt, ...) {
		va_list ap;
		va_start(ap, fmt);
		int n = vprintf(fmt, ap);
		va_end(ap);
		return n;
	}
};

extern FakeSerial Serial;
extern FakeSerial Serial1;
