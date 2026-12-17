// include/osc_calibration.h
// Calibration of the relaxation oscillator: measured period (s) to resistance (Ohm).
// Pure, no Arduino dependency, so the native tests run exactly this code.
//
// The table is measured, not modelled: test resistors through the crocodile-clip
// leads on the breadboard build, 2026-12-17, the same leads that go on the wood
// (thesis Experimentation/data/oscillator_bench_2026-12-17.csv, decision D12).
// References: ney's multimeter (Aneng Q1) up to 10 MOhm, the 1% marking above.
// A straight line with a fixed delay fitted 1 MOhm to 1 GOhm but read 100 kOhm 26%
// low, so the low range needs the measured curve.
//
// Between points: linear interpolation in log(T)-log(R). Below the first point: the
// first segment extended in log-log. Above the last (1 GOhm): linear in T with the
// last segment's slope, since the circuit is an RC timer there. Values outside the
// table are extrapolated, not measured.
//
// A new lead layout or a soldered build needs a new table.

#ifndef OSC_CALIBRATION_H
#define OSC_CALIBRATION_H

#include <math.h>

namespace osc_cal {

static const int kPoints = 14;
static const float kPeriodS[kPoints] = {
    5.360488131e-05f,
    7.162899110e-05f,
    9.616534125e-05f,
    1.395685312e-04f,
    1.916249110e-04f,
    2.814112611e-04f,
    3.825485015e-04f,
    4.567662315e-04f,
    5.561451261e-04f,
    6.607460163e-04f,
    7.916048813e-04f,
    7.618145312e-03f,
    7.635101364e-02f,
    7.800519913e-01f
};
static const float kOhms[kPoints] = {
    4.703000e+04f,
    6.893000e+04f,
    9.950000e+04f,
    1.541000e+05f,
    2.201000e+05f,
    3.356000e+05f,
    4.667000e+05f,
    5.625000e+05f,
    6.918000e+05f,
    8.270000e+05f,
    1.000000e+06f,
    1.003000e+07f,
    1.000000e+08f,
    1.000000e+09f
};

inline float period_to_ohms(float period_s) {
    if (!(period_s > 0.0f)) return 0.0f;
    if (period_s >= kPeriodS[kPoints - 1]) {
        const float slope = (kOhms[kPoints - 1] - kOhms[kPoints - 2]) /
                            (kPeriodS[kPoints - 1] - kPeriodS[kPoints - 2]);
        return kOhms[kPoints - 1] + slope * (period_s - kPeriodS[kPoints - 1]);
    }
    int i = 0;
    while (i < kPoints - 2 && period_s > kPeriodS[i + 1]) i++;
    const float f = (logf(period_s) - logf(kPeriodS[i])) /
                    (logf(kPeriodS[i + 1]) - logf(kPeriodS[i]));
    return expf(logf(kOhms[i]) + f * (logf(kOhms[i + 1]) - logf(kOhms[i])));
}

}  // namespace osc_cal

#endif  // OSC_CALIBRATION_H
