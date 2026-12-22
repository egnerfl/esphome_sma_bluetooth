/*
 * Unit tests for sma_protocol.h — pure protocol helpers.
 * Run with: pio test -e native
 */

#include <unity.h>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <vector>

// Provide stubs for types used in the header but not needed for protocol tests
namespace esphome {
namespace sensor { class Sensor {}; }
namespace text_sensor { class TextSensor {}; }
namespace binary_sensor { class BinarySensor {}; }
}  // namespace esphome

#include "sma_protocol.h"
#include "sma_connection.h"

using namespace esphome::sma_bluetooth;

// ============================================================
//  FCS-16 checksum tests
// ============================================================

void test_fcs16_update_zero() {
    uint16_t fcs = 0xFFFF;
    fcs = fcs16_update(fcs, 0x00);
    // After one byte of 0x00: (0xFFFF >> 8) ^ FCS_TABLE[(0xFFFF ^ 0x00) & 0xFF]
    //   = 0x00FF ^ FCS_TABLE[0xFF] = 0x00FF ^ 0x0F78
    TEST_ASSERT_EQUAL_HEX16(0x00FF ^ 0x0F78, fcs);
}

void test_fcs16_known_sequence() {
    // Compute FCS over a known byte sequence
    uint16_t fcs = 0xFFFF;
    const uint8_t data[] = {0x7E, 0x00, 0x01, 0x02};
    for (int i = 0; i < 4; i++) {
        fcs = fcs16_update(fcs, data[i]);
    }
    fcs ^= 0xFFFF;
    // Just verify it produces a consistent result (not zero)
    TEST_ASSERT_NOT_EQUAL(0, fcs);
}

// ============================================================
//  get_u16 / get_u32 / get_u64 little-endian extraction
// ============================================================

void test_get_u16() {
    uint8_t buf[] = {0x34, 0x12};
    TEST_ASSERT_EQUAL_HEX16(0x1234, get_u16(buf));
}

void test_get_u32() {
    uint8_t buf[] = {0x78, 0x56, 0x34, 0x12};
    TEST_ASSERT_EQUAL_HEX32(0x12345678, get_u32(buf));
}

void test_get_u64() {
    uint8_t buf[] = {0xEF, 0xCD, 0xAB, 0x90, 0x78, 0x56, 0x34, 0x12};
    TEST_ASSERT_EQUAL_UINT64(0x1234567890ABCDEFULL, get_u64(buf));
}

void test_get_u16_zeros() {
    uint8_t buf[] = {0x00, 0x00};
    TEST_ASSERT_EQUAL_HEX16(0x0000, get_u16(buf));
}

void test_get_u32_max() {
    uint8_t buf[] = {0xFF, 0xFF, 0xFF, 0xFF};
    TEST_ASSERT_EQUAL_HEX32(0xFFFFFFFF, get_u32(buf));
}

// ============================================================
//  NaN detection
// ============================================================

void test_nan_s32() {
    TEST_ASSERT_TRUE(is_NaN((int32_t)0x80000000));
    TEST_ASSERT_FALSE(is_NaN((int32_t)0));
    TEST_ASSERT_FALSE(is_NaN((int32_t)42));
}

void test_nan_u32() {
    TEST_ASSERT_TRUE(is_NaN((uint32_t)0xFFFFFFFF));
    TEST_ASSERT_FALSE(is_NaN((uint32_t)0));
}

void test_nan_u64() {
    TEST_ASSERT_TRUE(is_NaN((uint64_t)0xFFFFFFFFFFFFFFFFULL));
    TEST_ASSERT_FALSE(is_NaN((uint64_t)0));
}

void test_nan_s16() {
    TEST_ASSERT_TRUE(is_NaN((int16_t)0x8000));
    TEST_ASSERT_FALSE(is_NaN((int16_t)0));
}

// ============================================================
//  Unit conversion macros
// ============================================================

void test_to_volt() {
    // 23050 raw = 230.50 V
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 230.50f, toVolt(23050));
}

void test_to_amp() {
    // 1500 raw = 1.500 A
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1.5f, toAmp(1500));
}

void test_to_hz() {
    // 5000 raw = 50.00 Hz
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 50.0f, toHz(5000));
}

void test_to_kwh() {
    // 1234567 Wh = 1234.567 kWh
    float result = (float)tokWh(1234567ULL);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 1234.567f, result);
}

void test_to_temp() {
    // 3520 raw = 35.20 C
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 35.20f, toTemp(3520));
}

void test_to_kw() {
    // 1500 W = 1.500 kW
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1.5f, tokW(1500));
}

// ============================================================
//  Status code lookup
// ============================================================

void test_lookup_known_code() {
    TEST_ASSERT_EQUAL_STRING("OK", lookup_status_code(307).c_str());
}

void test_lookup_closed() {
    TEST_ASSERT_EQUAL_STRING("Closed", lookup_status_code(51).c_str());
}

void test_lookup_unknown_code() {
    TEST_ASSERT_EQUAL_STRING("Code 9999", lookup_status_code(9999).c_str());
}

void test_lookup_device_type() {
    TEST_ASSERT_EQUAL_STRING("SB 1600TL-10", lookup_status_code(9109).c_str());
}

void test_lookup_device_class() {
    TEST_ASSERT_EQUAL_STRING("Solar Inverters", lookup_status_code(8001).c_str());
}

// ============================================================
//  get_version
// ============================================================

void test_get_version() {
    char buf[24];
    // Version 2.5.10.R  -> 0x02050A11 (R = 'A' + 17 = 0x11)
    // Actually: version = (major<<24)|(minor<<16)|(patch<<8)|release
    // release char = 'A' + release_byte
    uint32_t ver = (2 << 24) | (5 << 16) | (10 << 8) | 3;  // 'D' = 'A'+3
    get_version(ver, buf);
    TEST_ASSERT_EQUAL_STRING("2.5.10.D", buf);
}

// ============================================================
//  print_unix_time
// ============================================================

void test_print_unix_time() {
    char buf[24];
    // 2025-01-01 00:00:00 UTC = 1735689600
    print_unix_time(buf, 1735689600);
    TEST_ASSERT_EQUAL_STRING("2025-01-01 00:00:00", buf);
}

// ============================================================
//  Ignorable error types
// ============================================================

void test_ignorable_inverter_temp() {
    TEST_ASSERT_TRUE(is_ignorable_error(InverterTemp));
}

void test_ignorable_metering() {
    TEST_ASSERT_TRUE(is_ignorable_error(MeteringGridMsTotW));
}

void test_not_ignorable_dc_power() {
    TEST_ASSERT_FALSE(is_ignorable_error(SpotDCPower));
}

// ============================================================
//  FCS table sanity
// ============================================================

void test_fcs_table_size() {
    TEST_ASSERT_EQUAL(256, sizeof(FCS_TABLE) / sizeof(FCS_TABLE[0]));
}

void test_fcs_table_first() {
    TEST_ASSERT_EQUAL_HEX16(0x0000, FCS_TABLE[0]);
}

void test_fcs_table_last() {
    TEST_ASSERT_EQUAL_HEX16(0x0F78, FCS_TABLE[255]);
}

// ============================================================
//  L1Hdr struct layout
// ============================================================

void test_l1hdr_size() {
    TEST_ASSERT_EQUAL(18, sizeof(L1Hdr));
}

static void put_u32(uint8_t *out, uint32_t value) {
    for (int i = 0; i < 4; ++i) out[i] = value >> (8 * i);
}

static void put_u64(uint8_t *out, uint64_t value) {
    for (int i = 0; i < 8; ++i) out[i] = value >> (8 * i);
}

static std::vector<uint8_t> l1_frame(size_t length) {
    std::vector<uint8_t> frame(length);
    for (size_t i = 0; i < length; ++i) frame[i] = i * 37;
    frame[0] = 0x7E;
    frame[1] = length & 0xFF;
    frame[2] = length >> 8;
    frame[3] = frame[0] ^ frame[1] ^ frame[2];
    return frame;
}

static E_RC receive_frame(const std::vector<uint8_t> &input, uint8_t *output,
                          size_t capacity, size_t &length, size_t &consumed,
                          size_t cancel_after = SIZE_MAX) {
    consumed = 0;
    return read_l1_frame([&](uint8_t &byte) {
        if (consumed >= input.size() || consumed >= cancel_after) return false;
        byte = input[consumed++];
        return true;
    }, output, capacity, length);
}

void test_l1_large_frames_and_capacity_boundary() {
    for (size_t size : {18u, 255u, 256u, 257u, 1024u, 2048u}) {
        auto frame = l1_frame(size);
        uint8_t guarded[COMMBUFSIZE + 2];
        memset(guarded, 0xA5, sizeof(guarded));
        size_t length = 0, consumed = 0;
        TEST_ASSERT_EQUAL(E_OK, receive_frame(frame, guarded + 1, COMMBUFSIZE, length, consumed));
        TEST_ASSERT_EQUAL(size, length);
        TEST_ASSERT_EQUAL(size, consumed);
        TEST_ASSERT_EQUAL_HEX8_ARRAY(frame.data(), guarded + 1, size);
        TEST_ASSERT_EQUAL_HEX8(0xA5, guarded[0]);
        TEST_ASSERT_EQUAL_HEX8(0xA5, guarded[COMMBUFSIZE + 1]);
    }
}

void test_l1_requires_eighteenth_header_byte() {
    auto frame = l1_frame(18);
    frame[17] = 0xA1;
    uint8_t out[18]{};
    size_t length, consumed;
    TEST_ASSERT_EQUAL(E_OK, receive_frame(frame, out, sizeof(out), length, consumed));
    TEST_ASSERT_EQUAL_HEX16(0xA150, get_u16(out + 16));
    frame.pop_back();
    TEST_ASSERT_EQUAL(E_NODATA, receive_frame(frame, out, sizeof(out), length, consumed));
    TEST_ASSERT_EQUAL(0, length);
}

void test_l1_rejects_invalid_declared_lengths() {
    uint8_t out[COMMBUFSIZE]{};
    for (size_t declared : {0u, 17u, 2049u, 65535u}) {
        auto frame = l1_frame(18);
        frame[1] = declared & 0xFF;
        frame[2] = declared >> 8;
        frame[3] = frame[0] ^ frame[1] ^ frame[2];
        size_t length = 999, consumed;
        TEST_ASSERT_EQUAL(E_INVRESP, receive_frame(frame, out, sizeof(out), length, consumed));
        TEST_ASSERT_EQUAL(0, length);
        TEST_ASSERT_EQUAL(18, consumed);
    }
}

void test_l1_rejects_invalid_start_and_checksum() {
    auto frame = l1_frame(18);
    uint8_t out[18]{};
    size_t length, consumed;
    frame[0] = 0x00;
    TEST_ASSERT_EQUAL(E_INVRESP, receive_frame(frame, out, sizeof(out), length, consumed));
    frame = l1_frame(18);
    frame[3] ^= 1;
    TEST_ASSERT_EQUAL(E_CHKSUM, receive_frame(frame, out, sizeof(out), length, consumed));
}

void test_l1_truncation_and_cancellation() {
    auto frame = l1_frame(512);
    uint8_t out[512]{};
    for (size_t cutoff : {0u, 1u, 17u, 18u, 256u, 511u}) {
        size_t length = 999, consumed;
        TEST_ASSERT_EQUAL(E_NODATA, receive_frame(frame, out, sizeof(out), length, consumed, cutoff));
        TEST_ASSERT_EQUAL(cutoff, consumed);
        TEST_ASSERT_EQUAL(0, length);
        auto truncated = frame;
        truncated.resize(cutoff);
        TEST_ASSERT_EQUAL(E_NODATA, receive_frame(truncated, out, sizeof(out), length, consumed));
        TEST_ASSERT_EQUAL(0, length);
    }
}

void test_l1_small_destination_does_not_consume_or_write() {
    auto frame = l1_frame(18);
    uint8_t out[17];
    memset(out, 0xA5, sizeof(out));
    size_t length = 999, consumed;
    TEST_ASSERT_EQUAL(E_OVERFLOW, receive_frame(frame, out, sizeof(out), length, consumed));
    TEST_ASSERT_EQUAL(0, consumed);
    TEST_ASSERT_EQUAL(0, length);
    for (auto byte : out) TEST_ASSERT_EQUAL_HEX8(0xA5, byte);
}

void test_l2_escaping_across_fragment_boundaries() {
    const uint8_t wire[] = {0x7E, 0x7D, 0x5E, 0x7D, 0x5D, 0x7D, 0x31, 0x7D, 0x32, 0x7D, 0x33, 0x7E};
    const uint8_t expected[] = {0x7E, 0x7E, 0x7D, 0x11, 0x12, 0x13, 0x7E};
    for (size_t split = 0; split <= sizeof(wire); ++split) {
        uint8_t out[sizeof(expected)]{};
        size_t position = 0;
        bool escaped = false;
        TEST_ASSERT_EQUAL(E_OK, append_l2_payload(wire, split, out, sizeof(out), position, escaped));
        TEST_ASSERT_EQUAL(E_OK, append_l2_payload(wire + split, sizeof(wire) - split, out, sizeof(out), position, escaped));
        TEST_ASSERT_FALSE(escaped);
        TEST_ASSERT_EQUAL(sizeof(expected), position);
        TEST_ASSERT_EQUAL_HEX8_ARRAY(expected, out, sizeof(expected));
    }
}

void test_l2_overflow_preserves_guard() {
    const uint8_t wire[] = {0x01, 0x02, 0x7D, 0x5E};
    uint8_t out[] = {0xA5, 0xA5, 0xA5, 0xA5};
    size_t position = 0;
    bool escaped = false;
    TEST_ASSERT_EQUAL(E_OVERFLOW, append_l2_payload(wire, sizeof(wire), out + 1, 2, position, escaped));
    TEST_ASSERT_EQUAL(2, position);
    TEST_ASSERT_EQUAL_HEX8(0xA5, out[0]);
    TEST_ASSERT_EQUAL_HEX8(0xA5, out[3]);
}

void test_l2_dangling_escape_is_carried_to_next_fragment() {
    const uint8_t escape = 0x7D, escaped_value = 0x5E;
    uint8_t out[1]{};
    size_t position = 0;
    bool escaped = false;
    TEST_ASSERT_EQUAL(E_OK, append_l2_payload(&escape, 1, out, 1, position, escaped));
    TEST_ASSERT_TRUE(escaped);
    TEST_ASSERT_EQUAL(0, position);
    TEST_ASSERT_EQUAL(E_OK, append_l2_payload(&escaped_value, 1, out, 1, position, escaped));
    TEST_ASSERT_FALSE(escaped);
    TEST_ASSERT_EQUAL_HEX8(0x7E, out[0]);
}

static std::vector<uint8_t> energy_reply() {
    std::vector<uint8_t> packet(76, 0); // 41-byte header, two 16-byte records, 3-byte trailer
    packet[5] = 17;
    put_u32(packet.data() + 33, 0);
    put_u32(packet.data() + 37, 1);
    put_u32(packet.data() + 41, uint32_t(MeteringTotWhOut) << 8);
    put_u64(packet.data() + 49, 123456789);
    put_u32(packet.data() + 57, uint32_t(MeteringDyWhOut) << 8);
    put_u64(packet.data() + 65, 12345);
    return packet;
}

void test_energy_reply_includes_final_sixteen_byte_record() {
    const auto packet = energy_reply();
    const auto size = inverter_record_size(packet.data(), packet.size());
    TEST_ASSERT_EQUAL(16, size);
    InverterData data{};
    DisplayData display{};
    for (size_t offset : {41u, 57u}) {
        auto record = packet.data() + offset;
        TEST_ASSERT_TRUE(update_energy_record(data, display, (get_u32(record) >> 8) & 0xFFFF, record, size));
    }
    TEST_ASSERT_TRUE(data.has_energy_today);
    TEST_ASSERT_TRUE(data.has_total_energy);
    TEST_ASSERT_EQUAL_UINT64(12345, data.EToday);
    TEST_ASSERT_EQUAL_UINT64(123456789, data.ETotal);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 12.345f, display.EToday);
}

void test_record_layout_rejects_truncation_and_trailing_bytes() {
    const auto packet = energy_reply();
    for (size_t length = 0; length < packet.size(); ++length)
        TEST_ASSERT_EQUAL(0, inverter_record_size(packet.data(), length));
    auto extra = packet;
    extra.push_back(0);
    TEST_ASSERT_EQUAL(0, inverter_record_size(extra.data(), extra.size()));
    extra.resize(packet.size() + 16);
    TEST_ASSERT_EQUAL(0, inverter_record_size(extra.data(), extra.size()));
}

void test_record_layout_rejects_invalid_ranges_and_word_counts() {
    auto packet = energy_reply();
    packet[5] = 8;
    TEST_ASSERT_EQUAL(0, inverter_record_size(packet.data(), packet.size()));
    packet = energy_reply();
    put_u32(packet.data() + 33, 2);
    TEST_ASSERT_EQUAL(0, inverter_record_size(packet.data(), packet.size()));
    packet = energy_reply();
    put_u32(packet.data() + 37, UINT32_MAX);
    TEST_ASSERT_EQUAL(0, inverter_record_size(packet.data(), packet.size()));
    packet = energy_reply();
    put_u32(packet.data() + 37, 2); // 32 bytes cannot contain three equal records
    TEST_ASSERT_EQUAL(0, inverter_record_size(packet.data(), packet.size()));
}

void test_counter_nan_and_short_records_preserve_previous_value() {
    uint8_t record[16]{};
    uint64_t value = 4567;
    for (uint64_t missing : {uint64_t(NaN_S64), uint64_t(NaN_U64)}) {
        put_u64(record + 8, missing);
        TEST_ASSERT_FALSE(read_counter_record(record, sizeof(record), value));
        TEST_ASSERT_EQUAL_UINT64(4567, value);
    }
    for (size_t length = 0; length < sizeof(record); ++length) {
        TEST_ASSERT_FALSE(read_counter_record(record, length, value));
        TEST_ASSERT_EQUAL_UINT64(4567, value);
    }
    put_u64(record + 8, 0);
    TEST_ASSERT_TRUE(read_counter_record(record, sizeof(record), value));
    TEST_ASSERT_EQUAL_UINT64(0, value);
}

void test_energy_invalid_startup_then_valid_then_invalid_retains_reading() {
    InverterData data{};
    DisplayData display{};
    uint8_t record[16]{};
    put_u64(record + 8, NaN_U64);
    TEST_ASSERT_FALSE(update_energy_record(data, display, MeteringTotWhOut, record, sizeof(record)));
    TEST_ASSERT_FALSE(data.has_total_energy);
    TEST_ASSERT_FALSE(data.has_energy_today);
    TEST_ASSERT_EQUAL(0, data.data_received & InverterData::DATA_ENERGY);
    put_u64(record + 8, 7654321);
    TEST_ASSERT_TRUE(update_energy_record(data, display, MeteringTotWhOut, record, sizeof(record)));
    TEST_ASSERT_TRUE(data.has_total_energy);
    TEST_ASSERT_FALSE(data.has_energy_today);
    const auto previous_display = display.ETotal;
    for (uint64_t missing : {uint64_t(NaN_S64), uint64_t(NaN_U64)}) {
        put_u64(record + 8, missing);
        TEST_ASSERT_FALSE(update_energy_record(data, display, MeteringTotWhOut, record, sizeof(record)));
        TEST_ASSERT_TRUE(data.has_total_energy);
        TEST_ASSERT_EQUAL_UINT64(7654321, data.ETotal);
        TEST_ASSERT_EQUAL_FLOAT(previous_display, display.ETotal);
    }
}

void test_energy_daily_zero_is_valid_independently_of_total() {
    InverterData data{};
    DisplayData display{};
    uint8_t record[16]{};
    TEST_ASSERT_TRUE(update_energy_record(data, display, MeteringDyWhOut, record, sizeof(record)));
    TEST_ASSERT_TRUE(data.has_energy_today);
    TEST_ASSERT_FALSE(data.has_total_energy);
    TEST_ASSERT_EQUAL_UINT64(0, data.EToday);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, display.EToday);
    TEST_ASSERT_NOT_EQUAL(0, data.data_received & InverterData::DATA_ENERGY);
    TEST_ASSERT_FALSE(update_energy_record(data, display, 0xFFFF, record, sizeof(record)));
}

void test_mppt_channels_follow_record_ids_not_arrival_order() {
    TEST_ASSERT_EQUAL(1, mppt_index(0x00251E02));
    TEST_ASSERT_EQUAL(0, mppt_index(0x00251E01));
    TEST_ASSERT_EQUAL(1, mppt_index(0x00451F02));
    TEST_ASSERT_EQUAL(0, mppt_index(0x00452101));
    TEST_ASSERT_EQUAL(-1, mppt_index(0x00251E00));
    TEST_ASSERT_EQUAL(-1, mppt_index(0x00251E03));
    TEST_ASSERT_EQUAL(-1, mppt_index(0x00251EFF));
}

void test_status_attribute_selects_active_value_and_obeys_terminator() {
    uint8_t record[24]{};
    put_u32(record, uint32_t(DT_STATUS) << 24);
    put_u32(record + 8, 311);
    put_u32(record + 12, 0x01000033);
    TEST_ASSERT_EQUAL(51, get_attribute(record, sizeof(record)));
    TEST_ASSERT_EQUAL(0, get_attribute(record, 11));
    TEST_ASSERT_EQUAL(0, get_attribute(record, 15));
    put_u32(record + 8, 0x00FFFFFE);
    TEST_ASSERT_EQUAL(0, get_attribute(record, sizeof(record)));
}

static const uint8_t PEER_A[6] = {0, 0x80, 0x25, 1, 2, 3};
static const uint8_t PEER_B[6] = {0, 0x80, 0x25, 4, 5, 6};

static void start_open(SppSession &session, const uint8_t peer[6]) {
    TEST_ASSERT_TRUE(session.begin_discovery(peer));
    TEST_ASSERT_TRUE(session.finish_discovery());
    TEST_ASSERT_TRUE(session.begin_open());
}

void test_spp_success_and_failed_open_allow_next_peer() {
    SppSession session;
    TEST_ASSERT_FALSE(session.begin_open());
    start_open(session, PEER_A);
    TEST_ASSERT_FALSE(session.finish_open(false, PEER_A, false));
    start_open(session, PEER_B);
    TEST_ASSERT_TRUE(session.finish_open(true, PEER_B, false));
    TEST_ASSERT_FALSE(session.finish_open(true, PEER_B, false));
}

void test_spp_cancelled_discovery_waits_for_callback() {
    SppSession session;
    TEST_ASSERT_TRUE(session.begin_discovery(PEER_A));
    TEST_ASSERT_FALSE(session.begin_discovery(PEER_B));
    TEST_ASSERT_FALSE(session.begin_open());
    session.cancel();
    TEST_ASSERT_FALSE(session.begin_discovery(PEER_B));
    TEST_ASSERT_FALSE(session.finish_discovery());
    TEST_ASSERT_FALSE(session.begin_open());
    start_open(session, PEER_B);
    TEST_ASSERT_TRUE(session.finish_open(true, PEER_B, false));
}

void test_spp_cancelled_open_rejects_late_success() {
    SppSession session;
    start_open(session, PEER_A);
    TEST_ASSERT_FALSE(session.begin_discovery(PEER_B));
    TEST_ASSERT_FALSE(session.begin_open());
    session.cancel();
    TEST_ASSERT_FALSE(session.begin_discovery(PEER_B));
    TEST_ASSERT_FALSE(session.finish_open(true, PEER_A, false));
    start_open(session, PEER_B);
    TEST_ASSERT_TRUE(session.finish_open(true, PEER_B, false));
}

void test_spp_rejects_wrong_peer_and_stop_during_open() {
    SppSession session;
    start_open(session, PEER_A);
    TEST_ASSERT_FALSE(session.finish_open(true, PEER_B, false));
    start_open(session, PEER_A);
    TEST_ASSERT_FALSE(session.finish_open(true, PEER_A, true));
    start_open(session, PEER_B);
    TEST_ASSERT_TRUE(session.finish_open(true, PEER_B, false));
}

void test_spp_client_init_failure_releases_pending_open() {
    SppSession session;
    start_open(session, PEER_A);
    TEST_ASSERT_TRUE(session.client_initialized(false, 0));
    start_open(session, PEER_B);
    TEST_ASSERT_TRUE(session.finish_open(true, PEER_B, false));
}

void test_spp_close_without_open_releases_matching_pending_handle() {
    SppSession session;
    start_open(session, PEER_A);
    TEST_ASSERT_FALSE(session.client_initialized(true, 42));
    TEST_ASSERT_FALSE(session.close_pending(0));
    TEST_ASSERT_FALSE(session.close_pending(43));
    TEST_ASSERT_FALSE(session.begin_discovery(PEER_B));
    TEST_ASSERT_TRUE(session.close_pending(42));
    start_open(session, PEER_B);
    TEST_ASSERT_FALSE(session.client_initialized(true, 43));
    TEST_ASSERT_FALSE(session.close_pending(42));
    TEST_ASSERT_TRUE(session.finish_open(true, PEER_B, false));
}

void test_spp_cancel_before_pending_close_allows_later_retry() {
    SppSession session;
    start_open(session, PEER_A);
    TEST_ASSERT_FALSE(session.client_initialized(true, 42));
    session.cancel();
    TEST_ASSERT_FALSE(session.begin_discovery(PEER_B));
    TEST_ASSERT_TRUE(session.close_pending(42));
    start_open(session, PEER_B);
    TEST_ASSERT_TRUE(session.finish_open(true, PEER_B, false));
}

// ============================================================
//  Main
// ============================================================

void test_event_record_layout_matches_wire_format() {
    // 48-byte ArchiveEventData record: time, entry, SUSyID, serial, code, flags, ...
    uint8_t raw[48] = {};
    raw[0] = 0x78; raw[1] = 0x56; raw[2] = 0x34; raw[3] = 0x12;   // date_time
    raw[4] = 30;                                                   // entry_id
    raw[12] = 0x7D; raw[13] = 0x27;                                // event_code 10109
    raw[14] = 0x02; raw[15] = 0x80;                                // flags: category 2, type 2
    SmaEventData ev;
    memcpy(&ev, raw, sizeof(ev));
    TEST_ASSERT_EQUAL_INT32(0x12345678, ev.date_time);
    TEST_ASSERT_EQUAL_UINT16(30, ev.entry_id);
    TEST_ASSERT_EQUAL_UINT16(10109, ev.event_code);
    TEST_ASSERT_EQUAL_HEX16(0x8002, ev.event_flags);
}

void test_event_flags_classify_active_faults() {
    TEST_ASSERT_TRUE(event_is_active_fault(0x8000));    // error, incoming
    TEST_ASSERT_FALSE(event_is_active_fault(0x8001));   // error, outgoing
    TEST_ASSERT_FALSE(event_is_active_fault(0x4000));   // warning, incoming
    TEST_ASSERT_FALSE(event_is_active_fault(0x0002));   // info
    TEST_ASSERT_EQUAL_UINT8(1, event_category(0x4000));
    TEST_ASSERT_EQUAL_UINT8(2, event_type(0x0002));
}

void test_event_code_lookup_falls_back_to_category() {
    TEST_ASSERT_EQUAL_STRING("Time adjusted / new time", lookup_event_code(10109).c_str());
    TEST_ASSERT_EQUAL_STRING("Error 4711", lookup_event_code(4711, 2).c_str());
    TEST_ASSERT_EQUAL_STRING("Warning 4711", lookup_event_code(4711, 1).c_str());
    TEST_ASSERT_EQUAL_STRING("Info 4711", lookup_event_code(4711).c_str());
}

// ============================================================
//  Archive export (history_server)
// ============================================================


void test_archive_record_parse() {
    uint8_t rec[ARCHIVE_RECORD_SIZE];
    put_u32(rec, 1765000000);
    put_u64(rec + 4, 12345678ULL);
    ArchiveRecord r;
    TEST_ASSERT_TRUE(parse_archive_record(rec, r));
    TEST_ASSERT_EQUAL_INT64(1765000000, (int64_t) r.time);
    TEST_ASSERT_EQUAL_UINT64(12345678ULL, r.wh);

    put_u64(rec + 4, NaN_U64);  // empty slot
    TEST_ASSERT_FALSE(parse_archive_record(rec, r));
    put_u64(rec + 4, 1);
    put_u32(rec, 0);
    TEST_ASSERT_FALSE(parse_archive_record(rec, r));
}

void test_archive_average_power() {
    // 100 Wh in 5 minutes = 1200 W
    TEST_ASSERT_EQUAL_FLOAT(1200.0f, archive_average_power_w(1000, 1000, 1100, 1300));
    TEST_ASSERT_EQUAL_FLOAT(0.0f, archive_average_power_w(0, 0, 1100, 1300));        // no previous record
    TEST_ASSERT_EQUAL_FLOAT(0.0f, archive_average_power_w(1100, 1000, 1000, 1300));  // counter went back
    TEST_ASSERT_EQUAL_FLOAT(0.0f, archive_average_power_w(1000, 1000, 1100, 1000 + 3600));  // archive hole
    TEST_ASSERT_EQUAL_FLOAT(0.0f, archive_average_power_w(1000, 1000, 1100, 1030));  // too close
}

void test_history_query_param_matches_whole_keys() {
    const char *q = "photo=1&to=5&mac=00:80:25:AA:BB:01&empty=";
    char v[24];
    TEST_ASSERT_TRUE(history_query_param(q, strlen(q), "to", v, sizeof(v)));
    TEST_ASSERT_EQUAL_STRING("5", v);
    TEST_ASSERT_TRUE(history_query_param(q, strlen(q), "mac", v, sizeof(v)));
    TEST_ASSERT_EQUAL_STRING("00:80:25:AA:BB:01", v);
    TEST_ASSERT_FALSE(history_query_param(q, strlen(q), "pho", v, sizeof(v)));
    TEST_ASSERT_FALSE(history_query_param(q, strlen(q), "days", v, sizeof(v)));
    char small[4];
    TEST_ASSERT_FALSE(history_query_param(q, strlen(q), "mac", small, sizeof(small)));  // does not fit
    // Only the given length counts (the request line ends before the headers)
    TEST_ASSERT_FALSE(history_query_param(q, 7, "to", v, sizeof(v)));
}

static const time_t NOW = 1765000000;  // 2025-12-06 05:46:40 UTC

void test_history_request_spot() {
    setenv("TZ", "UTC0", 1);
    tzset();
    HistoryRequest r;
    TEST_ASSERT_TRUE(parse_history_request("GET /history HTTP/1.1\r\nX-Note: days=5\r\n\r\n", NOW, 2025, r));
    TEST_ASSERT_TRUE(r.kind == HistoryKind::SPOT_5MIN);
    TEST_ASSERT_EQUAL_INT64(1764892800, (int64_t) r.from);  // midnight one day back
    TEST_ASSERT_EQUAL_INT64(NOW, (int64_t) r.to);
    TEST_ASSERT_EQUAL_STRING("", r.mac);

    TEST_ASSERT_TRUE(parse_history_request("GET /history?days=3&mac=00:80:25:AA:BB:01 HTTP/1.1", NOW, 2025, r));
    TEST_ASSERT_EQUAL_INT64(1764720000, (int64_t) r.from);
    TEST_ASSERT_EQUAL_STRING("00:80:25:AA:BB:01", r.mac);

    TEST_ASSERT_TRUE(parse_history_request("GET /history?days=all HTTP/1.1", NOW, 2025, r));
    TEST_ASSERT_EQUAL_INT64(1764892800 - (int64_t) (HISTORY_ALL_DAYS - 1) * 86400, (int64_t) r.from);
    TEST_ASSERT_TRUE(parse_history_request("GET /history?days=999 HTTP/1.1", NOW, 2025, r));
    TEST_ASSERT_EQUAL_INT64(1764892800 - (int64_t) (HISTORY_MAX_DAYS - 1) * 86400, (int64_t) r.from);

    // Explicit window in the inverter clock is taken as is
    TEST_ASSERT_TRUE(parse_history_request("GET /history?from=978300000&days=2 HTTP/1.1", NOW, 2025, r));
    TEST_ASSERT_EQUAL_INT64(978300000, (int64_t) r.from);
    TEST_ASSERT_EQUAL_INT64(978300000 + 2 * 86400, (int64_t) r.to);
    TEST_ASSERT_TRUE(parse_history_request("GET /history?from=1000&to=2000 HTTP/1.1", NOW, 2025, r));
    TEST_ASSERT_EQUAL_INT64(2000, (int64_t) r.to);
}

void test_history_request_daily() {
    HistoryRequest r;
    TEST_ASSERT_TRUE(parse_history_request("GET /history?type=daily HTTP/1.1", NOW, 2025, r));
    TEST_ASSERT_TRUE(r.kind == HistoryKind::DAILY_TOTALS);
    TEST_ASSERT_EQUAL_INT(2021, r.start_year);
    TEST_ASSERT_EQUAL_INT(2025, r.end_year);
    TEST_ASSERT_TRUE(parse_history_request("GET /history?type=daily&years=2 HTTP/1.1", NOW, 2025, r));
    TEST_ASSERT_EQUAL_INT(2023, r.start_year);
    TEST_ASSERT_TRUE(parse_history_request("GET /history?type=daily&years=all HTTP/1.1", NOW, 2025, r));
    TEST_ASSERT_EQUAL_INT(HISTORY_MIN_YEAR, r.start_year);
    TEST_ASSERT_TRUE(parse_history_request("GET /history?type=daily&start_year=1990 HTTP/1.1", NOW, 2025, r));
    TEST_ASSERT_EQUAL_INT(HISTORY_MIN_YEAR, r.start_year);
    TEST_ASSERT_TRUE(parse_history_request("GET /history?type=daily&start_year=2100 HTTP/1.1", NOW, 2025, r));
    TEST_ASSERT_EQUAL_INT(2025, r.start_year);
}

void test_history_request_events() {
    HistoryRequest r;
    TEST_ASSERT_TRUE(parse_history_request("GET /history?type=events HTTP/1.1", NOW, 2025, r));
    TEST_ASSERT_TRUE(r.kind == HistoryKind::EVENTS);
    TEST_ASSERT_EQUAL_INT64(NOW + 86400, (int64_t) r.to);
    TEST_ASSERT_EQUAL_INT64(NOW + 86400 - HISTORY_EVENT_DEFAULT_SPAN, (int64_t) r.from);
    TEST_ASSERT_TRUE(parse_history_request("GET /history?type=events&from=100&to=200 HTTP/1.1", NOW, 2025, r));
    TEST_ASSERT_EQUAL_INT64(100, (int64_t) r.from);
    TEST_ASSERT_FALSE(parse_history_request("GET /history?type=events&from=200&to=100 HTTP/1.1", NOW, 2025, r));
}

void test_history_request_rejects_other_requests() {
    HistoryRequest r;
    TEST_ASSERT_FALSE(parse_history_request("GET / HTTP/1.1", NOW, 2025, r));
    TEST_ASSERT_FALSE(parse_history_request("GET /historyx HTTP/1.1", NOW, 2025, r));
    TEST_ASSERT_FALSE(parse_history_request("POST /history HTTP/1.1", NOW, 2025, r));
    TEST_ASSERT_FALSE(parse_history_request("GET /history?type=hourly HTTP/1.1", NOW, 2025, r));
    TEST_ASSERT_FALSE(parse_history_request("GET /history?days=0 HTTP/1.1", NOW, 2025, r));
    TEST_ASSERT_FALSE(parse_history_request("GET /history?days=3x HTTP/1.1", NOW, 2025, r));
    TEST_ASSERT_FALSE(parse_history_request("GET /history?from=-5 HTTP/1.1", NOW, 2025, r));
    TEST_ASSERT_FALSE(parse_history_request("GET /history?mac=00:80 HTTP/1.1", NOW, 2025, r));
    TEST_ASSERT_TRUE(r.kind == HistoryKind::NONE);
}

void test_conversion_efficiency_needs_enough_dc_power() {
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 95.0f, conversion_efficiency(950.0f, 1000.0f));
    TEST_ASSERT_EQUAL_FLOAT(0.0f, conversion_efficiency(0.0f, 500.0f));     // not feeding
    TEST_ASSERT_TRUE(conversion_efficiency(40.0f, 60.0f) < 0.0f);          // too little DC to be meaningful
    TEST_ASSERT_EQUAL_FLOAT(100.0f, conversion_efficiency(1050.0f, 1000.0f));  // clamped (unsynchronised samples)
}

void test_grid_standard_codes_are_named() {
    TEST_ASSERT_EQUAL_STRING("[DE] VDE-AR-N4105", lookup_status_code(7510).c_str());
}

int main(int argc, char **argv) {
    UNITY_BEGIN();

    // FCS
    RUN_TEST(test_fcs16_update_zero);
    RUN_TEST(test_fcs16_known_sequence);
    RUN_TEST(test_fcs_table_size);
    RUN_TEST(test_fcs_table_first);
    RUN_TEST(test_fcs_table_last);

    // Byte extraction
    RUN_TEST(test_get_u16);
    RUN_TEST(test_get_u32);
    RUN_TEST(test_get_u64);
    RUN_TEST(test_get_u16_zeros);
    RUN_TEST(test_get_u32_max);

    // NaN
    RUN_TEST(test_nan_s32);
    RUN_TEST(test_nan_u32);
    RUN_TEST(test_nan_u64);
    RUN_TEST(test_nan_s16);

    // Conversions
    RUN_TEST(test_to_volt);
    RUN_TEST(test_to_amp);
    RUN_TEST(test_to_hz);
    RUN_TEST(test_to_kwh);
    RUN_TEST(test_to_temp);
    RUN_TEST(test_to_kw);

    // Status codes
    RUN_TEST(test_lookup_known_code);
    RUN_TEST(test_lookup_closed);
    RUN_TEST(test_lookup_unknown_code);
    RUN_TEST(test_lookup_device_type);
    RUN_TEST(test_lookup_device_class);

    // Version
    RUN_TEST(test_get_version);
    RUN_TEST(test_print_unix_time);

    // Ignorable errors
    RUN_TEST(test_ignorable_inverter_temp);
    RUN_TEST(test_ignorable_metering);
    RUN_TEST(test_not_ignorable_dc_power);

    // Struct layout
    RUN_TEST(test_l1hdr_size);
    RUN_TEST(test_l1_large_frames_and_capacity_boundary);
    RUN_TEST(test_l1_requires_eighteenth_header_byte);
    RUN_TEST(test_l1_rejects_invalid_declared_lengths);
    RUN_TEST(test_l1_rejects_invalid_start_and_checksum);
    RUN_TEST(test_l1_truncation_and_cancellation);
    RUN_TEST(test_l1_small_destination_does_not_consume_or_write);
    RUN_TEST(test_l2_escaping_across_fragment_boundaries);
    RUN_TEST(test_l2_overflow_preserves_guard);
    RUN_TEST(test_l2_dangling_escape_is_carried_to_next_fragment);
    RUN_TEST(test_energy_reply_includes_final_sixteen_byte_record);
    RUN_TEST(test_record_layout_rejects_truncation_and_trailing_bytes);
    RUN_TEST(test_record_layout_rejects_invalid_ranges_and_word_counts);
    RUN_TEST(test_counter_nan_and_short_records_preserve_previous_value);
    RUN_TEST(test_energy_invalid_startup_then_valid_then_invalid_retains_reading);
    RUN_TEST(test_energy_daily_zero_is_valid_independently_of_total);
    RUN_TEST(test_mppt_channels_follow_record_ids_not_arrival_order);
    RUN_TEST(test_status_attribute_selects_active_value_and_obeys_terminator);
    RUN_TEST(test_event_record_layout_matches_wire_format);
    RUN_TEST(test_event_flags_classify_active_faults);
    RUN_TEST(test_event_code_lookup_falls_back_to_category);
    RUN_TEST(test_conversion_efficiency_needs_enough_dc_power);
    RUN_TEST(test_grid_standard_codes_are_named);
    RUN_TEST(test_spp_success_and_failed_open_allow_next_peer);
    RUN_TEST(test_spp_cancelled_discovery_waits_for_callback);
    RUN_TEST(test_spp_cancelled_open_rejects_late_success);
    RUN_TEST(test_spp_rejects_wrong_peer_and_stop_during_open);
    RUN_TEST(test_spp_client_init_failure_releases_pending_open);
    RUN_TEST(test_spp_close_without_open_releases_matching_pending_handle);
    RUN_TEST(test_spp_cancel_before_pending_close_allows_later_retry);

    // Archive export
    RUN_TEST(test_archive_record_parse);
    RUN_TEST(test_archive_average_power);
    RUN_TEST(test_history_query_param_matches_whole_keys);
    RUN_TEST(test_history_request_spot);
    RUN_TEST(test_history_request_daily);
    RUN_TEST(test_history_request_events);
    RUN_TEST(test_history_request_rejects_other_requests);

    return UNITY_END();
}
