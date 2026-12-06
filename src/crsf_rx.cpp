#include "crsf_rx.h"
#include "crsf_crc.h"
#include "crsf_tx.h"

#include <Arduino.h>

#if !defined(PIN_RX) || !defined(PIN_TX)
	#error "PIN_RX and PIN_TX must be defined in build flags (platformio.ini)"
#endif

static const uint8_t LINKSTAT_FRAME_START_SEQ [] = {CRSF_ADDRESS_FLIGHT_CONTROLLER, 10+2, CRSF_FRAMETYPE_LINK_STATISTICS}; // 0xC8, 0x0C, 0x14
static const uint8_t CHANNEL_DATA_FRAME_START_SEQ [] = {CRSF_ADDRESS_FLIGHT_CONTROLLER, 22+2, CRSF_FRAMETYPE_RC_CHANNELS_PACKED};

// See: https://github.com/ExpressLRS/ExpressLRS/blob/1c4d376318997efc8f460c21ab233f63d2f79f6c/src/lib/CrsfProtocol/crsf_protocol.h#L373
// Some ELRS setups may also report index 7 for 250mW.
static const int tx_power_to_milliwats [] = {0, 10, 25, 100, 500, 1000, 2000, 250};

// ELRS receivers send their expresslrs_RFrates_e value as rf_Mode, and that enum differs per major version:
// 3.3.0 - 3.6.4 only appended to it: https://github.com/ExpressLRS/ExpressLRS/blob/3.6.4/src/include/common.h#L80
// 4.0.0 - 4.1.0 renumbered it by band: https://github.com/ExpressLRS/ExpressLRS/blob/4.1.0/src/include/common.h#L81
// The version comes from the receiver's device info frame, the answer to the device ping sent below.
// ELRS 2.x numbered the modes differently again and is not handled.
// Rate is RC frames per second out of the receiver: DVDA modes send each packet 2-4 times but output it once.
// Sensitivity is -dBm, from the ELRS rate tables.
typedef struct {
	uint8_t rf_mode;
	int rate_hz;
	int sensitivity_dbm;
} rf_mode_info_t;

static const rf_mode_info_t rf_modes_elrs_v3 [] = {
	{ 0,    4, 125}, // 4Hz
	{ 1,   25, 123}, // 25Hz
	{ 2,   50, 120}, // 50Hz (-115 dBm on 2.4 GHz, 3.x uses one value for both bands)
	{ 3,  100, 117}, // 100Hz
	{ 4,  100, 112}, // 100Hz Full
	{ 5,  150, 112}, // 150Hz
	{ 6,  200, 112}, // 200Hz
	{ 7,  250, 108}, // 250Hz
	{ 8,  333, 105}, // 333Hz Full
	{ 9,  500, 105}, // 500Hz
	{10,  250, 104}, // D250
	{11,  500, 104}, // D500
	{12,  500, 104}, // F500
	{13, 1000, 104}, // F1000
	{14,   50, 112}, // D50
	{15,  200, 112}, // 200Hz Full
	{16,  500, 103}, // DK500
	{17, 1000, 103}, // K1000
	{18, 1000, 101}, // K1000 900 MHz
	{19, 1000, 101}, // K1000 Full
};
// * = in the enum but not in any 4.1.0 rate table, sensitivity copied from the same rate on the other band
static const rf_mode_info_t rf_modes_elrs_v4 [] = {
	{  0,   25, 123}, // 25Hz 900 MHz
	{  1,   50, 120}, // 50Hz 900 MHz
	{  2,  100, 117}, // 100Hz 900 MHz
	{  3,  100, 112}, // 100Hz Full 900 MHz
	{  4,  150, 112}, // 150Hz 900 MHz *
	{  5,  200, 112}, // 200Hz 900 MHz
	{  6,  200, 111}, // 200Hz Full 900 MHz
	{  7,  250, 111}, // 250Hz 900 MHz
	{  8,  333, 105}, // 333Hz Full 900 MHz *
	{  9,  500, 105}, // 500Hz 900 MHz *
	{ 10,   50, 112}, // D50 900 MHz
	{ 11, 1000, 101}, // K1000 Full 900 MHz
	{ 20,   25, 123}, // 25Hz 2.4 GHz *
	{ 21,   50, 115}, // 50Hz 2.4 GHz
	{ 22,  100, 117}, // 100Hz 2.4 GHz *
	{ 23,  100, 112}, // 100Hz Full 2.4 GHz
	{ 24,  150, 112}, // 150Hz 2.4 GHz
	{ 25,  200, 112}, // 200Hz 2.4 GHz *
	{ 26,  200, 111}, // 200Hz Full 2.4 GHz *
	{ 27,  250, 108}, // 250Hz 2.4 GHz
	{ 28,  333, 105}, // 333Hz Full 2.4 GHz
	{ 29,  500, 105}, // 500Hz 2.4 GHz
	{ 30,  250, 104}, // D250
	{ 31,  500, 104}, // D500
	{ 32,  500, 104}, // F500
	{ 33, 1000, 104}, // F1000
	{ 34,  250, 103}, // DK250
	{ 35,  500, 103}, // DK500
	{ 36, 1000, 103}, // K1000
	{100,  100, 112}, // 100Hz Full dual band
	{101,  150, 112}, // 150Hz dual band
};
static const rf_mode_info_t rf_modes_tbs [] = { // sensitivities are placeholders, not from TBS
	{0,   4, 125}, // 4Hz
	{1,  50, 123}, // 50Hz
	{2, 150, 120}, // 150Hz
};
#define RF_MODE_COUNT(table) (sizeof(table) / sizeof(table[0]))
// highest 3.x rf_Mode, anything above can only come from 4.x
static const uint8_t ELRS_V3_MAX_RF_MODE = 19;

static crsf_rx_variant_e current_rx_variant = CRSF_RX_VARIANT_ELRS;

// Device ping until the receiver answers, again after it has been silent (unplugged, rebooted, reflashed)
static const uint32_t DEVICE_PING_INTERVAL_MS = 1000;
static const uint32_t RX_SILENCE_RESET_MS = 2000;
static const uint32_t ELRS_SERIAL_NUMBER = 0x454C5253; // 'ELRS'
static uint32_t last_ping_ms = 0;
static uint32_t last_frame_ms = 0;
// written by the CRSF task, read by the UI task through the rf mode lookups
static volatile bool device_info_received = false;
static volatile uint32_t elrs_version = 0; // 0x00MMmmpp, 0 when unknown or not ELRS

static uint8_t crsf_frame_buffer [CRSF_FRAME_SIZE_MAX*2];
static int crsf_frame_buffer_pos = 0;

static crsf_payload_link_statistics_t crsf_link_stats;
static crsf_channels_t crsf_channels_data;


static void (*link_statistics_callback)(crsf_payload_link_statistics_t * link_info) = nullptr;
static void (*channel_data_callback)(crsf_channels_t * channels) = nullptr;
static void (*invalid_frame_callback)() = nullptr;


void CRSF_RX_begin(crsf_rx_variant_e rx_variant) {
	current_rx_variant = rx_variant;
	Serial1.begin(CRSF_BAUDRATE, 134217756U, PIN_RX, PIN_TX);
	Serial1.setTimeout(0);
	CRC8_createLut(0xD5);
}

void CRSF_RX_onReceiveLinkStatistics(void (*callback)(crsf_payload_link_statistics_t * link_info)) {
	link_statistics_callback = callback;
}

void CRSF_RX_onReceiveChannelData(void (*callback)(crsf_channels_t * channels)) {
	channel_data_callback = callback;
}

void CRSF_RX_onReceiveInvalidFrame(void (*callback)()) {
	invalid_frame_callback = callback;
}

static uint32_t readBe32(const uint8_t * p) {
	return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) | ((uint32_t) p[2] << 8) | p[3];
}

// Device info: destination, origin, NUL terminated name, then serial number, hardware ID
// and software ID (big-endian u32 each), parameter count and parameter protocol version.
// ELRS puts 'ELRS' in the serial number and the firmware version 0x00MMmmpp in the software ID.
static void processDeviceInfo(int length) {
	const uint8_t * f = crsf_frame_buffer;
	const int crc_index = length + 1;
	if (f[4] != CRSF_ADDRESS_CRSF_RECEIVER) {
		return;
	}
	int name_end = 5;
	while (name_end < crc_index && f[name_end] != 0) {
		name_end++;
	}
	const int ids = name_end + 1;
	if (ids + 14 > crc_index) {
		return; // name not terminated, or the fields after it are missing
	}
	const uint32_t serial_number = readBe32(&f[ids]);
	const uint32_t software_id = readBe32(&f[ids + 8]);
	elrs_version = (serial_number == ELRS_SERIAL_NUMBER) ? software_id : 0;
	device_info_received = true;
	#if !defined(SERIAL_OUTPUT_ENABLED)
		Serial.printf("Receiver: %s, serial %08X, firmware %u.%u.%u\n", (const char *) &f[5], (unsigned) serial_number,
			(unsigned) (software_id >> 16) & 0xFF, (unsigned) (software_id >> 8) & 0xFF, (unsigned) software_id & 0xFF);
	#endif
}

bool processFrame() {
	// check for CRC
	int address = crsf_frame_buffer[0];
	int length = crsf_frame_buffer[1];
	int frame_type = crsf_frame_buffer[2];
	int expected_crc = crsf_frame_buffer[length + 1];
	if (CRC8_calculate(&crsf_frame_buffer[2], length - 1) == expected_crc) { // expected crc
		last_frame_ms = millis();
		if (address == CRSF_ADDRESS_FLIGHT_CONTROLLER) {
			if (frame_type == CRSF_FRAMETYPE_LINK_STATISTICS && length == CRSF_FRAME_LINK_STATISTICS_PAYLOAD_SIZE + 2) {
				memcpy(&crsf_link_stats, &crsf_frame_buffer[3], sizeof(crsf_payload_link_statistics_t));
				if (link_statistics_callback != nullptr)
					link_statistics_callback(&crsf_link_stats);
			}
			// Serial.printf("len: %02X %02X %02X\n", crsf_frame_buffer[0], crsf_frame_buffer[1], crsf_frame_buffer[2]);
			else if (frame_type == CRSF_FRAMETYPE_RC_CHANNELS_PACKED && length == CRSF_FRAME_RC_CHANNELS_PAYLOAD_SIZE + 2) {
				memcpy(&crsf_channels_data, &crsf_frame_buffer[3], sizeof(crsf_channels_t));
				if (channel_data_callback != nullptr)
					channel_data_callback(&crsf_channels_data);
			}
			else if (frame_type == CRSF_FRAMETYPE_DEVICE_INFO && length >= 4) {
				processDeviceInfo(length);
			}
			#if !defined(SERIAL_OUTPUT_ENABLED)
				else {
					Serial.printf("len: %d : %02X %02X %02X\n", length, crsf_frame_buffer[0], crsf_frame_buffer[1], crsf_frame_buffer[2]);
				}
			#endif
		}
		return true;
	}
	return false;
}

static void gotFrameError() {
	crsf_frame_buffer_pos = 0; // flush buffer
	if (invalid_frame_callback != nullptr) {
		invalid_frame_callback();
	}
}

// Asks an ELRS receiver for its device info, which carries the firmware version needed to decode rf_Mode
static void pingReceiver() {
	if (current_rx_variant != CRSF_RX_VARIANT_ELRS) {
		return;
	}
	const uint32_t now = millis();
	if (device_info_received && now - last_frame_ms > RX_SILENCE_RESET_MS) {
		device_info_received = false; // the receiver may have been swapped or reflashed, ask again
		elrs_version = 0;
	}
	if (!device_info_received && now - last_ping_ms >= DEVICE_PING_INTERVAL_MS) {
		last_ping_ms = now;
		// 3.x only answers pings addressed to the receiver, not broadcast ones
		const crsf_tx_frame_t ping = CRSF_TX_encodeDevicePing(CRSF_ADDRESS_CRSF_RECEIVER);
		Serial1.write(ping.bytes, ping.size);
	}
}

IRAM_ATTR void CRSF_RX_loop() {
	pingReceiver();
	while (Serial1.available() && crsf_frame_buffer_pos < CRSF_FRAME_SIZE_MAX + 2) {
		crsf_frame_buffer[crsf_frame_buffer_pos++] = Serial1.read();
	}

	if (crsf_frame_buffer_pos > 3) {
		int expected_frame_len = crsf_frame_buffer[CRSF_FRAME_LENGTH_ADDRESS];
		int full_frame_length = expected_frame_len + 2;
		if (full_frame_length > CRSF_FRAME_SIZE_MAX) {
			#if !defined(SERIAL_OUTPUT_ENABLED)
				Serial.printf("Frame error: size if too large = %d\n", full_frame_length);
			#endif
			gotFrameError();
		}
		else if (crsf_frame_buffer_pos >= full_frame_length) {
			if (processFrame()) {
				#if defined(SERIAL_OUTPUT_ENABLED)
					Serial.write(crsf_frame_buffer, full_frame_length);
				#endif
				crsf_frame_buffer_pos -= full_frame_length; // subtract frame size from write pointer
				memcpy(crsf_frame_buffer, &crsf_frame_buffer[full_frame_length], crsf_frame_buffer_pos); // put the remaining bytes into beginning
			}
			else {
				#if !defined(SERIAL_OUTPUT_ENABLED)
					Serial.printf("Frame error: wrong CRC\n");
				#endif
				gotFrameError();
			}
		}
	}
}

int CRSF_txPowerToMilliwatts(uint8_t n) {
	const uint8_t count = sizeof(tx_power_to_milliwats) / sizeof(tx_power_to_milliwats[0]);
	if (n < count)
		return tx_power_to_milliwats[n];
	return -1 * n;
}

static const rf_mode_info_t * findRfMode(uint8_t n) {
	const rf_mode_info_t * table = rf_modes_elrs_v3;
	size_t count = RF_MODE_COUNT(rf_modes_elrs_v3);
	const uint8_t elrs_major = (elrs_version >> 16) & 0xFF;
	if (current_rx_variant == CRSF_RX_VARIANT_TBS) {
		table = rf_modes_tbs;
		count = RF_MODE_COUNT(rf_modes_tbs);
	}
	// without a version (no answer to the ping yet, or RX input not wired) only modes above 3.x's range are known to be 4.x
	else if (elrs_major >= 4 || (elrs_major == 0 && n > ELRS_V3_MAX_RF_MODE)) {
		table = rf_modes_elrs_v4;
		count = RF_MODE_COUNT(rf_modes_elrs_v4);
	}
	for (size_t i = 0; i < count; i++) {
		if (table[i].rf_mode == n) {
			return &table[i];
		}
	}
	return nullptr;
}

// Unknown modes return -n so the screen shows the raw index ("PR -20"), callers must not divide by it
int CRSF_rfmdToLinkRateHz(uint8_t n) {
	const rf_mode_info_t * mode = findRfMode(n);
	if (mode != nullptr)
		return mode->rate_hz;
	return -1 * n;
}

int CRSF_rfmdToRxSensitivity(uint8_t n) {
	const rf_mode_info_t * mode = findRfMode(n);
	if (mode != nullptr)
		return mode->sensitivity_dbm;
	return 120;
}
