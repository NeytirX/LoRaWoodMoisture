// test/test_uplink_batch/test_main.cpp
// Off-target tests for include/uplink_batch.h (packed payload, airtime,
// ledger, uplink schedule). Run on the host: pio test -e native
// The byte vectors here are shared with tools/ttn_uplink_formatter.js; change
// both together.

#include <unity.h>
#include "uplink_batch.h"

using namespace ub;

void setUp(void) {}
void tearDown(void) {}

static Rec rec(float r, float mc, float t, uint8_t fe = 1) {
    return make_rec(r, mc, true, t, false, false, fe);
}

// ---------------------------------------------------------------------------
// Field codes
// ---------------------------------------------------------------------------

static void test_r_round_trip_relative_error(void) {
    const float rs[] = {1.0e3f, 4.7e4f, 1.0e6f, 1.9e9f, 2.9e10f, 1.0e11f};
    for (float r : rs) {
        float back = decode_r(encode_r(r));
        TEST_ASSERT_FLOAT_WITHIN(r * 3.0e-4f, r, back);
    }
}

static void test_r_sentinels(void) {
    TEST_ASSERT_EQUAL_UINT16(UB_R_NONE, encode_r(0.0f));
    TEST_ASSERT_EQUAL_UINT16(UB_R_NONE, encode_r(-5.0f));
    TEST_ASSERT_EQUAL_UINT16(UB_R_NONE, encode_r(NAN));
    TEST_ASSERT_EQUAL_UINT16(UB_R_OPEN, encode_r(1.0e12f));
    TEST_ASSERT_EQUAL_UINT16(UB_R_OPEN, encode_r(INFINITY));
    TEST_ASSERT_EQUAL_UINT16(1, encode_r(10.0f));          // below 100 ohm clamps
}

static void test_mc_t_battery_codes(void) {
    TEST_ASSERT_EQUAL_UINT16(123, encode_mc(12.3f));
    TEST_ASSERT_EQUAL_UINT16(UB_MC_INVALID, encode_mc(-1.0f));
    TEST_ASSERT_EQUAL_UINT16(UB_MC_INVALID, encode_mc(250.0f));
    TEST_ASSERT_EQUAL_INT8(41, encode_t(true, 20.5f));
    TEST_ASSERT_EQUAL_INT8(-10, encode_t(true, -5.0f));
    TEST_ASSERT_EQUAL_INT8(UB_T_NONE, encode_t(false, 20.0f));
    TEST_ASSERT_EQUAL_UINT8(163, encode_battery(4.13f));
    TEST_ASSERT_EQUAL_UINT8(255, encode_battery(0.0f));
}

static void test_flags_keep_front_end_and_nonlinear(void) {
    uint8_t f = make_flags(true, true, 2);
    TEST_ASSERT_EQUAL_UINT8(0x0B, f);
    TEST_ASSERT_EQUAL_UINT8(2, (f >> 2) & 3);
    TEST_ASSERT_TRUE(f & 2);
}

// ---------------------------------------------------------------------------
// Encoding
// ---------------------------------------------------------------------------

static void test_delta_used_for_small_steps(void) {
    Rec a = rec(2.0e9f, 12.0f, 10.0f), b = rec(2.1e9f, 12.1f, 10.5f);
    TEST_ASSERT_TRUE(delta_fits(a, b));
    Rec recs[2] = {a, b};
    TEST_ASSERT_EQUAL(UB_HEADER + UB_FULL + UB_DELTA, encoded_size(recs, 2));
}

static void test_full_record_after_flag_change_or_jump(void) {
    Rec a = rec(2.0e9f, 12.0f, 10.0f, 1);
    TEST_ASSERT_FALSE(delta_fits(a, rec(2.0e9f, 12.0f, 10.0f, 0)));   // front end changed
    TEST_ASSERT_FALSE(delta_fits(a, rec(4.0e9f, 12.0f, 10.0f)));      // R +30 %
    TEST_ASSERT_FALSE(delta_fits(a, rec(2.0e9f, 19.0f, 10.0f)));      // MC +7 %
    TEST_ASSERT_FALSE(delta_fits(a, rec(2.0e9f, 12.0f, 30.0f)));      // T +20 C
    TEST_ASSERT_FALSE(delta_fits(a, rec(0.0f, 12.0f, 10.0f)));        // no reading
}

// Golden bytes, computed independently in Python and shared with the
// formatter test.
static void test_golden_payload(void) {
    Rec recs[2] = {rec(2.0e9f, 12.0f, 10.0f), rec(2.1e9f, 12.1f, 10.5f)};
    uint8_t out[16];
    size_t n = encode(recs, 2, encode_battery(4.13f), 30, 7, out, sizeof(out));
    TEST_ASSERT_EQUAL(11, n);
    // r(2e9) = round((9.30103 - 2) * 6553.4) = 47847 = 0xBAE7
    TEST_ASSERT_EQUAL_UINT16(47847, recs[0].r);
    const uint8_t expected[11] = {
        163, 30, 7,
        0xDD, 0x73, 0x8F, 0x02, 0x88,      // 1|BAE7|MC 120|T 20|flags 0100|0
        0x11, 0x40, 0x41                   // 0|dR 138|dMC 1|dT 1
    };
    TEST_ASSERT_EQUAL(138, recs[1].r - recs[0].r);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expected, out, 11);
}

static void test_negative_deltas_wrap_twos_complement(void) {
    Rec recs[2] = {rec(2.0e9f, 12.0f, 10.0f), rec(1.9e9f, 11.9f, 9.5f)};
    uint8_t out[16];
    TEST_ASSERT_EQUAL(11, encode(recs, 2, 0, 30, 0, out, sizeof(out)));
    uint32_t v = ((uint32_t)out[8] << 16) | ((uint32_t)out[9] << 8) | out[10];
    int dr = (v >> 13) & 0x3FF; if (dr & 0x200) dr -= 0x400;
    int dmc = (v >> 6) & 0x7F; if (dmc & 0x40) dmc -= 0x80;
    int dt = v & 0x3F; if (dt & 0x20) dt -= 0x40;
    TEST_ASSERT_EQUAL(recs[1].r - recs[0].r, dr);
    TEST_ASSERT_EQUAL(-1, dmc);
    TEST_ASSERT_EQUAL(-1, dt);
}

static void test_encode_refuses_overflow_and_trims_oldest(void) {
    Rec recs[20];
    for (int i = 0; i < 20; i++) recs[i] = rec(2.0e9f + i * 1.0e7f, 12.0f, 10.0f);
    uint8_t out[64];
    TEST_ASSERT_EQUAL(0, encode(recs, 20, 0, 30, 0, out, 48));
    size_t k = newest_that_fit(recs, 20, 48);       // 3 + 5 + 3*(k-1) <= 48
    TEST_ASSERT_EQUAL(14, k);
    TEST_ASSERT_EQUAL(47, encode(recs + 20 - k, k, 0, 30, 0, out, 48));
}

// ---------------------------------------------------------------------------
// Airtime and ledger
// ---------------------------------------------------------------------------

static void test_airtime_matches_known_values(void) {
    TEST_ASSERT_UINT32_WITHIN(2, 1483, airtime_ms(8 + 13, 12));
    TEST_ASSERT_UINT32_WITHIN(2, 2138, airtime_ms(28 + 13, 12));
    TEST_ASSERT_UINT32_WITHIN(2, 288, airtime_ms(28 + 13, 9));
}

static void test_ledger_window_and_budget(void) {
    Ledger l = {};
    ledger_add(l, 1000, 2000);
    ledger_add(l, 5000, 2000);
    TEST_ASSERT_EQUAL_UINT32(4000, ledger_used_ms(l, 6000));
    TEST_ASSERT_TRUE(ledger_allows(l, 6000, 21000, 25000));
    TEST_ASSERT_FALSE(ledger_allows(l, 6000, 21001, 25000));
    TEST_ASSERT_EQUAL_UINT32(2000, ledger_used_ms(l, 1000 + 86400));   // first entry aged out
    ledger_shift(l, 100000);
    TEST_ASSERT_EQUAL_UINT32(4000, ledger_used_ms(l, 106000));
}

static void test_ledger_ring_overwrites_oldest(void) {
    Ledger l = {};
    for (uint32_t i = 0; i < UB_LEDGER + 2; i++) ledger_add(l, 100 + i, 100);
    TEST_ASSERT_EQUAL_UINT32(UB_LEDGER * 100, ledger_used_ms(l, 200));
}

// ---------------------------------------------------------------------------
// Schedule: 30 min readings, 120 min day uplinks, day 07-20, capacity 14
// ---------------------------------------------------------------------------

static void test_due_day_every_two_hours(void) {
    TEST_ASSERT_FALSE(uplink_due(true, 10, 7, 20, false, 3, 30, 120, 14));
    TEST_ASSERT_TRUE(uplink_due(true, 10, 7, 20, false, 4, 30, 120, 14));
}

static void test_due_first_day_wake_flushes_night(void) {
    TEST_ASSERT_TRUE(uplink_due(true, 7, 7, 20, true, 9, 30, 120, 14));
    TEST_ASSERT_FALSE(uplink_due(true, 7, 7, 20, true, 0, 30, 120, 14));
}

static void test_due_night_only_when_full(void) {
    TEST_ASSERT_FALSE(uplink_due(true, 23, 7, 20, false, 13, 30, 120, 14));
    TEST_ASSERT_TRUE(uplink_due(true, 3, 7, 20, false, 14, 30, 120, 14));
    TEST_ASSERT_FALSE(uplink_due(true, 20, 7, 20, false, 4, 30, 120, 14));   // 20:00 is night
}

static void test_due_without_clock_uses_day_rule(void) {
    TEST_ASSERT_TRUE(uplink_due(false, 0, 7, 20, false, 4, 30, 120, 14));
    TEST_ASSERT_FALSE(uplink_due(false, 0, 7, 20, false, 3, 30, 120, 14));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_r_round_trip_relative_error);
    RUN_TEST(test_r_sentinels);
    RUN_TEST(test_mc_t_battery_codes);
    RUN_TEST(test_flags_keep_front_end_and_nonlinear);
    RUN_TEST(test_delta_used_for_small_steps);
    RUN_TEST(test_full_record_after_flag_change_or_jump);
    RUN_TEST(test_golden_payload);
    RUN_TEST(test_negative_deltas_wrap_twos_complement);
    RUN_TEST(test_encode_refuses_overflow_and_trims_oldest);
    RUN_TEST(test_airtime_matches_known_values);
    RUN_TEST(test_ledger_window_and_budget);
    RUN_TEST(test_ledger_ring_overwrites_oldest);
    RUN_TEST(test_due_day_every_two_hours);
    RUN_TEST(test_due_first_day_wake_flushes_night);
    RUN_TEST(test_due_night_only_when_full);
    RUN_TEST(test_due_without_clock_uses_day_rule);
    return UNITY_END();
}
