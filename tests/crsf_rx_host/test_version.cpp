// ELRS version detection and rf_Mode decoding in src/crsf_rx.cpp, see README.md
#include <Arduino.h>
#include "crsf_rx.h"

uint32_t fake_millis = 0;
FakeSerial Serial;
FakeSerial Serial1;

static int failures = 0;
#define CHECK_EQ(actual, expected) do { \
	long long a_ = (long long) (actual), e_ = (long long) (expected); \
	if (a_ != e_) { printf("FAIL %s:%d  %s = %lld, expected %lld\n", __FILE__, __LINE__, #actual, a_, e_); failures++; } \
} while (0)

// Independent bitwise CRC8, poly 0xD5 (DVB-S2), not the LUT under test
static uint8_t crc8(const uint8_t * p, size_t n) {
	uint8_t crc = 0;
	for (size_t i = 0; i < n; i++) {
		crc ^= p[i];
		for (int b = 0; b < 8; b++) crc = (crc & 0x80) ? (uint8_t) ((crc << 1) ^ 0xD5) : (uint8_t) (crc << 1);
	}
	return crc;
}

static void finish(std::vector<uint8_t> & f) {
	f[1] = (uint8_t) (f.size() - 1); // type + payload + CRC
	f.push_back(crc8(&f[2], f.size() - 2));
}

static void put32(std::vector<uint8_t> & f, uint32_t v) {
	f.push_back(v >> 24); f.push_back(v >> 16); f.push_back(v >> 8); f.push_back(v);
}

// Same layout as CRSF::GetDeviceInformation (ELRS 3.x) and CRSFEndpoint::sendDeviceInformationPacket (4.x)
static std::vector<uint8_t> deviceInfo(const char * name, uint32_t serial, uint32_t sw, uint8_t orig = 0xEC) {
	std::vector<uint8_t> f = {0xC8, 0, 0x29, 0xC8, orig};
	for (const char * c = name; *c; c++) f.push_back(*c);
	f.push_back(0);
	put32(f, serial);
	put32(f, 0); // hardware ID
	put32(f, sw);
	f.push_back(0); // parameter count
	f.push_back(0); // parameter protocol version
	finish(f);
	return f;
}

static std::vector<uint8_t> linkStats(uint8_t rf_mode) {
	std::vector<uint8_t> f = {0xC8, 0, 0x14, 20, 20, 100, 10, 0, rf_mode, 3, 30, 100, 8};
	finish(f);
	return f;
}

static int last_stats_rf_mode = -1;

static void feed(const std::vector<uint8_t> & f) {
	Serial1.rx.insert(Serial1.rx.end(), f.begin(), f.end());
	for (int i = 0; i < 4; i++) CRSF_RX_loop();
}

// Counts C8 04 28 EC C8 <crc> (device ping to the receiver) in what the tester wrote
static int pingsSent() {
	const uint8_t ping[] = {0xC8, 0x04, 0x28, 0xEC, 0xC8};
	int n = 0;
	for (size_t i = 0; i + 6 <= Serial1.tx.size(); i++) {
		if (memcmp(&Serial1.tx[i], ping, 5) == 0 && Serial1.tx[i + 5] == crc8(&Serial1.tx[i + 2], 3)) n++;
	}
	return n;
}

int main() {
	CRSF_RX_begin(CRSF_RX_VARIANT_ELRS);
	CRSF_RX_onReceiveLinkStatistics([](crsf_payload_link_statistics_t * s) { last_stats_rf_mode = s->rf_Mode; });

	printf("-- ping goes out, byte exact, once a second\n");
	fake_millis = 5000;
	CRSF_RX_loop();
	CHECK_EQ(Serial1.tx.size(), 6);
	CHECK_EQ(pingsSent(), 1);
	CRSF_RX_loop();
	CHECK_EQ(pingsSent(), 1);
	fake_millis = 5999;
	CRSF_RX_loop();
	CHECK_EQ(pingsSent(), 1);
	fake_millis = 6000;
	CRSF_RX_loop();
	CHECK_EQ(pingsSent(), 2);

	printf("-- no version yet: 0..19 decode as 3.x, 20+ as 4.x\n");
	CHECK_EQ(CRSF_rfmdToLinkRateHz(8), 333);   // 3.x 333Hz Full
	CHECK_EQ(CRSF_rfmdToLinkRateHz(12), 500);  // 3.x F500
	CHECK_EQ(CRSF_rfmdToLinkRateHz(28), 333);  // 4.x 333Hz Full 2.4 GHz
	CHECK_EQ(CRSF_rfmdToLinkRateHz(33), 1000); // 4.x F1000
	CHECK_EQ(CRSF_rfmdToLinkRateHz(101), 150); // 4.x 150Hz dual band
	CHECK_EQ(CRSF_rfmdToLinkRateHz(50), -50);  // unknown in both

	printf("-- link stats still parsed\n");
	feed(linkStats(8));
	CHECK_EQ(last_stats_rf_mode, 8);

	printf("-- 3.5.6 receiver answers (iFlight GRX on the bench)\n");
	feed(deviceInfo("iF 2G4 250mW GRX", 0x454C5253, 0x00030506));
	CHECK_EQ(CRSF_rfmdToLinkRateHz(8), 333);
	CHECK_EQ(CRSF_rfmdToLinkRateHz(9), 500);
	CHECK_EQ(CRSF_rfmdToLinkRateHz(13), 1000);
	CHECK_EQ(CRSF_rfmdToLinkRateHz(14), 50);   // D50
	CHECK_EQ(CRSF_rfmdToLinkRateHz(19), 1000);
	CHECK_EQ(CRSF_rfmdToLinkRateHz(28), -28);  // 3.x cannot send 28
	CHECK_EQ(CRSF_rfmdToRxSensitivity(8), 105);
	int pings = pingsSent();
	for (int t = 0; t < 10; t++) { fake_millis += 500; feed(linkStats(8)); }
	CHECK_EQ(pingsSent(), pings); // answered and frames keep coming: no more pings

	printf("-- receiver silent > 2 s: version forgotten, pinging again\n");
	fake_millis += 2001;
	CRSF_RX_loop();
	CHECK_EQ(pingsSent(), pings + 1);
	CHECK_EQ(CRSF_rfmdToLinkRateHz(28), 333);

	printf("-- 4.1.0 receiver answers\n");
	feed(deviceInfo("SuperD 900MHz RX", 0x454C5253, 0x00040100));
	CHECK_EQ(CRSF_rfmdToLinkRateHz(0), 25);    // 25Hz 900 MHz
	CHECK_EQ(CRSF_rfmdToLinkRateHz(1), 50);    // 50Hz 900 MHz
	CHECK_EQ(CRSF_rfmdToLinkRateHz(3), 100);   // 100Hz Full 900 MHz
	CHECK_EQ(CRSF_rfmdToLinkRateHz(8), 333);   // 333Hz Full 900 MHz
	CHECK_EQ(CRSF_rfmdToLinkRateHz(10), 50);   // D50
	CHECK_EQ(CRSF_rfmdToLinkRateHz(11), 1000); // K1000 Full
	CHECK_EQ(CRSF_rfmdToLinkRateHz(12), -12);  // gap in the 4.x enum
	CHECK_EQ(CRSF_rfmdToLinkRateHz(19), -19);
	CHECK_EQ(CRSF_rfmdToLinkRateHz(21), 50);
	CHECK_EQ(CRSF_rfmdToLinkRateHz(30), 250);  // D250
	CHECK_EQ(CRSF_rfmdToLinkRateHz(35), 500);  // DK500
	CHECK_EQ(CRSF_rfmdToLinkRateHz(36), 1000); // K1000
	CHECK_EQ(CRSF_rfmdToLinkRateHz(100), 100);
	CHECK_EQ(CRSF_rfmdToRxSensitivity(1), 120);
	CHECK_EQ(CRSF_rfmdToRxSensitivity(21), 115);
	CHECK_EQ(CRSF_rfmdToRxSensitivity(11), 101);

	printf("-- dev builds with an unparseable version report OTA_VERSION_ID << 16\n");
	fake_millis += 2001; CRSF_RX_loop();
	feed(deviceInfo("dev", 0x454C5253, 4u << 16));
	CHECK_EQ(CRSF_rfmdToLinkRateHz(8), 333);
	CHECK_EQ(CRSF_rfmdToLinkRateHz(4), 150);   // 4.x 150Hz 900 MHz, 3.x would say 100
	fake_millis += 2001; CRSF_RX_loop();
	feed(deviceInfo("dev", 0x454C5253, 3u << 16));
	CHECK_EQ(CRSF_rfmdToLinkRateHz(4), 100);   // 3.x 100Hz Full

	printf("-- non-ELRS serial: answered, no version, fallback decoding, no more pings\n");
	fake_millis += 2001; CRSF_RX_loop();
	feed(deviceInfo("Crossfire", 0x12345678, 0x00040100));
	pings = pingsSent();
	CHECK_EQ(CRSF_rfmdToLinkRateHz(4), 100);
	CHECK_EQ(CRSF_rfmdToLinkRateHz(28), 333);
	fake_millis += 1000; feed(linkStats(4));
	CHECK_EQ(pingsSent(), pings);

	printf("-- device info from another device is ignored\n");
	fake_millis += 2001; CRSF_RX_loop();
	feed(deviceInfo("TX module", 0x454C5253, 0x00040100, 0xEE));
	CHECK_EQ(CRSF_rfmdToLinkRateHz(4), 100);
	pings = pingsSent();
	fake_millis += 1000; CRSF_RX_loop();
	CHECK_EQ(pingsSent(), pings + 1);

	printf("-- truncated device info is ignored\n");
	{
		// name not terminated
		std::vector<uint8_t> f = {0xC8, 0, 0x29, 0xC8, 0xEC, 'A', 'B', 'C', 'D'};
		finish(f);
		feed(f);
		CHECK_EQ(CRSF_rfmdToLinkRateHz(4), 100);
		pings = pingsSent();
		fake_millis += 1000; CRSF_RX_loop();
		CHECK_EQ(pingsSent(), pings + 1);
	}
	{
		// name terminated, fields after it cut short
		std::vector<uint8_t> f = {0xC8, 0, 0x29, 0xC8, 0xEC, 'A', 0, 0x45, 0x4C, 0x52, 0x53, 0, 0, 0, 0, 0, 4, 1};
		finish(f);
		feed(f);
		CHECK_EQ(CRSF_rfmdToLinkRateHz(4), 100);
	}

	printf("-- TBS variant: no pings, own table\n");
	CRSF_RX_begin(CRSF_RX_VARIANT_TBS);
	Serial1.tx.clear();
	for (int i = 0; i < 3; i++) { fake_millis += 1000; CRSF_RX_loop(); }
	CHECK_EQ(Serial1.tx.size(), 0);
	CHECK_EQ(CRSF_rfmdToLinkRateHz(2), 150);
	CHECK_EQ(CRSF_rfmdToLinkRateHz(3), -3);
	CHECK_EQ(CRSF_rfmdToRxSensitivity(1), 123);

	printf(failures ? "\n%d FAILED\n" : "\nALL PASSED\n", failures);
	return failures ? 1 : 0;
}
