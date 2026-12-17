// test/test_osc_calibration/test_main.cpp
// Off-target tests for the oscillator calibration table (include/osc_calibration.h).
// Run on the host: pio test -e native

#include <unity.h>
#include "osc_calibration.h"

void setUp(void) {}
void tearDown(void) {}

static void test_reproduces_every_table_point(void) {
    for (int i = 0; i < osc_cal::kPoints; i++) {
        float r = osc_cal::period_to_ohms(osc_cal::kPeriodS[i]);
        TEST_ASSERT_FLOAT_WITHIN(osc_cal::kOhms[i] * 1e-4f, osc_cal::kOhms[i], r);
    }
}

static void test_table_is_strictly_increasing(void) {
    for (int i = 1; i < osc_cal::kPoints; i++) {
        TEST_ASSERT_TRUE(osc_cal::kPeriodS[i] > osc_cal::kPeriodS[i - 1]);
        TEST_ASSERT_TRUE(osc_cal::kOhms[i] > osc_cal::kOhms[i - 1]);
    }
}

static void test_monotonic_across_the_range(void) {
    float prev = 0.0f;
    for (float t = 20e-6f; t < 30.0f; t *= 1.05f) {
        float r = osc_cal::period_to_ohms(t);
        TEST_ASSERT_TRUE(r > prev);
        prev = r;
    }
}

static void test_rejects_nonpositive_period(void) {
    TEST_ASSERT_EQUAL_FLOAT(0.0f, osc_cal::period_to_ohms(0.0f));
    TEST_ASSERT_EQUAL_FLOAT(0.0f, osc_cal::period_to_ohms(-1.0f));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_reproduces_every_table_point);
    RUN_TEST(test_table_is_strictly_increasing);
    RUN_TEST(test_monotonic_across_the_range);
    RUN_TEST(test_rejects_nonpositive_period);
    return UNITY_END();
}
