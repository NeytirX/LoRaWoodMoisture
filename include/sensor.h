// include/sensor.h — Sensor Abstraction Layer (Wood Moisture + Temperature)
//
// SINGLE-TU ONLY: defines static driver objects at header scope. Include from
// src/main.cpp only — a second includer causes duplicate-symbol / split-state bugs.
//
// Manages:
//   - DS18B20 temperature sensor (1-Wire), with fallback to a configured default
//     temp (DEFAULT_WOOD_TEMP_CELSIUS, flagged in payload); ESP32 die temp is
//     diagnostic-only
//   - Resistive wood moisture probe (voltage divider), read via an ADS1115
//     external I2C ADC (default, USE_EXTERNAL_ADC true) or the internal ESP32
//     ADC (fallback, USE_EXTERNAL_ADC false)
//   - ADC attenuation configuration (internal-ADC path only)
//   - Resistance range validation

#ifndef SENSOR_H
#define SENSOR_H

#include <Arduino.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <esp_task_wdt.h>
#include "config.h"

#if USE_EXTERNAL_ADC
#include <Wire.h>
#include <Adafruit_ADS1X15.h>
#endif

// ESP32 internal temperature sensor (undocumented but available)
// Pins us to the current espressif32 platform - see the platform note in
// platformio.ini before upgrading (replacement: IDF temperature sensor driver).
#ifdef __cplusplus
extern "C" {
#endif
uint8_t temprature_sens_read(); // Returns Fahrenheit (integer)
#ifdef __cplusplus
}
#endif

// --- Module-level state ---
static OneWire oneWire(ONEWIRE_PIN);
static DallasTemperature ds18b20(&oneWire);
static bool ds18b20_available = false;

#if USE_EXTERNAL_ADC
static Adafruit_ADS1115 ads;
static bool ads_available = false;
#endif

// =============================================================================
// Initialization
// =============================================================================

/**
 * Initialize the ADC and DS18B20 sensor.
 * Call once during setup().
 */
inline void sensor_init() {
#if USE_EXTERNAL_ADC
    // --- ADS1115 external ADC ---
    Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN); // Idempotent on ESP32; the AXP PMIC may already have opened the bus.
    ads.setGain(GAIN_ONE); // FS +/-4.096 V covers the 0-3.3 V divider node.
    ads_available = ads.begin(ADS1115_I2C_ADDRESS, &Wire);
    if (ads_available) {
        Serial.print(F("[Sensor] ADS1115 found (external ADC, A0). Addr: 0x"));
        Serial.println(ADS1115_I2C_ADDRESS, HEX);
    } else {
        Serial.println(F("[Sensor] ADS1115 NOT found! Moisture readings will be invalid (flagged open-circuit)."));
    }
#else
    // --- ADC Attenuation ---
    analogSetAttenuation(ADC_ATTENUATION);
    analogSetPinAttenuation(MOISTURE_PROBE_ADC_PIN, ADC_ATTENUATION);
    Serial.print(F("[Sensor] ADC attenuation set. Pin: "));
    Serial.println(MOISTURE_PROBE_ADC_PIN);
#endif

    // --- DS18B20 Detection ---
    ds18b20.begin();
    int deviceCount = ds18b20.getDeviceCount();
    if (deviceCount > 0) {
        ds18b20_available = true;
        ds18b20.setResolution(DS18B20_RESOLUTION_BITS);
        ds18b20.setWaitForConversion(true); // Blocking read for simplicity
        Serial.print(F("[Sensor] DS18B20 found! Devices: "));
        Serial.print(deviceCount);
        Serial.print(F(", Resolution: "));
        Serial.print(DS18B20_RESOLUTION_BITS);
        Serial.println(F(" bits"));
    } else {
        ds18b20_available = false;
        Serial.println(F("[Sensor] DS18B20 NOT found. MC correction will use default temp (flagged in payload)."));
    }
}

/**
 * Returns true if a DS18B20 was detected during init.
 */
inline bool sensor_has_ds18b20() {
    return ds18b20_available;
}

#if USE_EXTERNAL_ADC
/**
 * Returns true if the ADS1115 external ADC was detected during init.
 */
inline bool sensor_has_ads1115() {
    return ads_available;
}
#endif

// =============================================================================
// Temperature Reading
// =============================================================================

/**
 * Read the ESP32 internal die temperature (inaccurate, ~40-60 C typical).
 * Only useful as a last-resort fallback.
 */
inline float read_esp_temperature_celsius() {
    float temp_f = (float)temprature_sens_read();
    return (temp_f - 32.0f) * 5.0f / 9.0f;
}

/**
 * Read wood temperature from DS18B20 if available.
 *
 * Without a valid DS18B20 reading, falls back to DEFAULT_WOOD_TEMP_CELSIUS
 * (~21 C, the FPL-GTR-6 calibration reference where the correction is ~zero)
 * and sets is_fallback so
 * the payload can flag the reading. The ESP32 die temperature is NOT used
 * for the correction: it reads tens of degrees above ambient and would
 * silently skew the corrected MC.
 *
 * For accurate temperature correction, mount the DS18B20 in the same probe
 * assembly as the moisture electrodes so it measures wood temperature directly.
 */
inline float read_wood_temperature(bool &is_fallback) {
    if (ds18b20_available) {
        ds18b20.requestTemperatures();
        float temp_c = ds18b20.getTempCByIndex(0);

        // Sanity check — DS18B20 returns DEVICE_DISCONNECTED_C (-127) on error
        if (temp_c != DEVICE_DISCONNECTED_C && temp_c >= -55.0f && temp_c <= 125.0f) {
            is_fallback = false;
            Serial.print(F("[Sensor] DS18B20 temp: "));
            Serial.print(temp_c);
            Serial.println(F(" C"));
            return temp_c;
        }
        Serial.println(F("[Sensor] DS18B20 read error! Using default wood temp."));
    }

    // Fallback: assume the default wood temperature instead of the die temp
    is_fallback = true;
    Serial.print(F("[Sensor] No valid wood temp. Using default: "));
    Serial.print(DEFAULT_WOOD_TEMP_CELSIUS);
    Serial.println(F(" C (fallback flagged in payload)"));
    return DEFAULT_WOOD_TEMP_CELSIUS;
}

// =============================================================================
// Resistance & Moisture Measurement
// =============================================================================

/**
 * Read the wood resistance in Ohms using the voltage divider circuit.
 *
 * Circuit: V_top (probe power pin, ~VCC_PROBE_VOLTAGE) -> R_pullup -> ADC_PIN
 *          -> R_wood -> GND
 *   V_node = V_top * R_wood / (R_wood + R_pullup)
 *   R_wood = R_pullup * V_node / (V_top - V_node)
 *
 * Two deliberate choices here (see docs/data_interpretation.md):
 *   - The divider math runs on analogReadMilliVolts(), which applies the ESP32
 *     eFuse ADC calibration (linearity + offset). The old raw-count form assumed
 *     ADC full-scale == V_top, which is not true on the ESP32 at 11 dB.
 *   - The open-circuit (very-dry) gate stays on the RAW count, because the raw
 *     ADC saturates cleanly at full scale whereas the calibrated mV compresses
 *     near the top rail and cannot reliably reach V_top.
 *
 * V_top defaults to VCC_PROBE_VOLTAGE (3.3 V nominal). For best accuracy, measure
 * the probe power pin's HIGH voltage under load once and set VCC_PROBE_VOLTAGE.
 *
 * Sets adc_nonlinear = true when the divider node sits past the ESP32 ADC's
 * linearity knee (or saturates), i.e. the returned R is in the "silent
 * compression zone" and the MC is low-confidence. This is flagged on the ADC
 * voltage, NOT the computed resistance: in that zone the R value is itself
 * corrupted, so a value-based bound would miss it (see the front-end plan in
 * docs/ai/2026-06-05-001-feat-measurement-front-end-plan.md).
 *
 * NOTE: The probe power pin must already be HIGH before calling this function.
 */
#if USE_EXTERNAL_ADC
inline float read_wood_resistance_ohms(bool &adc_nonlinear) {
    adc_nonlinear = false;

    if (!ads_available) {
        adc_nonlinear = true;
        Serial.println(F("[Sensor] ADS1115 not available — cannot read moisture divider (flagged open-circuit)"));
        return 1.0e12f; // Effectively infinite resistance; never fall back to GPIO 35.
    }

    // Wait for the divider node to settle after the probe power pin goes HIGH.
    delay(ADC_READ_STABILIZATION_MS);

    // ADS1115 sampling. No raw-count open-circuit pregate here: the 16-bit
    // converter has no linearity knee to dodge, and the near-V_top guard below
    // already catches the open-circuit case.
    float samples[ADC_SAMPLES_TO_AVERAGE];
    for (int i = 0; i < ADC_SAMPLES_TO_AVERAGE; i++) {
        int16_t raw = ads.readADC_SingleEnded(0);
        if (raw < 0) raw = 0; // Single-ended noise can read slightly negative.
        float mv = ads.computeVolts(raw) * 1000.0f;
        if (mv < 0.0f) mv = 0.0f;
        samples[i] = mv;
        delay(5);
    }

    // Trimmed mean: drop the lowest and highest sample, average the rest. Keeps
    // the noise reduction of oversampling while rejecting a single EMI/RFI spike
    // (a documented artifact for this resistive probe).
    float v_min = samples[0], v_max = samples[0], v_sum = 0.0f;
    for (int i = 0; i < ADC_SAMPLES_TO_AVERAGE; i++) {
        v_sum += samples[i];
        if (samples[i] < v_min) v_min = samples[i];
        if (samples[i] > v_max) v_max = samples[i];
    }
    float v_node_mv = (ADC_SAMPLES_TO_AVERAGE > 2)
        ? (v_sum - v_min - v_max) / (ADC_SAMPLES_TO_AVERAGE - 2)
        : v_sum / ADC_SAMPLES_TO_AVERAGE;

    Serial.print(F("[Sensor] Node voltage (trimmed mean): "));
    Serial.print(v_node_mv);
    Serial.println(F(" mV"));

    const float v_top_mv = VCC_PROBE_VOLTAGE * 1000.0f;

    // Short circuit / extremely wet: node pulled near 0 V.
    if (v_node_mv < ADC_SHORT_CIRCUIT_MV) {
        Serial.println(F("[Sensor] Node near 0 V — short circuit / extremely wet"));
        return 1.0e-3f; // Near-zero resistance
    }
    // Safety guard for the divider denominator, and the open-circuit case: the
    // node cannot reach V_top with finite R_wood, so sitting at/near V_top
    // means an open circuit.
    if (v_node_mv >= (v_top_mv - 1.0f)) {
        adc_nonlinear = true;
        Serial.println(F("[Sensor] Node at V_top — treating as open circuit"));
        return 1.0e12f;
    }
    // Past this limit the 100 kOhm divider itself is losing sensitivity as the
    // node approaches V_top (not a converter nonlinearity - the ADS1115 has
    // none). The returned R is still computed but flagged low-confidence.
    if (v_node_mv > EXT_ADC_COMPRESSION_LIMIT_MV) {
        adc_nonlinear = true;
        Serial.println(F("[Sensor] Divider compressed near V_top — reading low-confidence (flagged)"));
    }

    // The divider sees the wood in parallel with the ADS1115 input; take the
    // input back out. At or above the input impedance the wood is out of reach.
    float R_parallel = R_PULLUP_OHMS * (v_node_mv / (v_top_mv - v_node_mv));
    if (R_parallel >= EXT_ADC_INPUT_IMPEDANCE_OHMS) {
        adc_nonlinear = true;
        return 1.0e12f;
    }
    float R_wood = 1.0f / (1.0f / R_parallel - 1.0f / EXT_ADC_INPUT_IMPEDANCE_OHMS);
    return R_wood;
}
#else
inline float read_wood_resistance_ohms(bool &adc_nonlinear) {
    adc_nonlinear = false;

    // Wait for the divider node to settle after the probe power pin goes HIGH.
    delay(ADC_READ_STABILIZATION_MS);

    // Open-circuit / very-dry gate on the raw count (calibration-independent).
    int raw_gate = analogRead(MOISTURE_PROBE_ADC_PIN);
    if (raw_gate >= (int)(ADC_MAX_READING - 2.0f)) {
        adc_nonlinear = true;
        Serial.println(F("[Sensor] ADC saturated high — open circuit / very dry wood (out of range)"));
        return 1.0e12f; // Effectively infinite resistance
    }

    // Calibrated-millivolt sampling.
    uint32_t samples[ADC_SAMPLES_TO_AVERAGE];
    for (int i = 0; i < ADC_SAMPLES_TO_AVERAGE; i++) {
        samples[i] = analogReadMilliVolts(MOISTURE_PROBE_ADC_PIN);
        delay(5);
    }

    // Trimmed mean: drop the lowest and highest sample, average the rest. Keeps
    // the noise reduction of oversampling while rejecting a single EMI/RFI spike
    // (a documented artifact for this resistive probe).
    uint32_t v_min = samples[0], v_max = samples[0], v_sum = 0;
    for (int i = 0; i < ADC_SAMPLES_TO_AVERAGE; i++) {
        v_sum += samples[i];
        if (samples[i] < v_min) v_min = samples[i];
        if (samples[i] > v_max) v_max = samples[i];
    }
    float v_node_mv = (ADC_SAMPLES_TO_AVERAGE > 2)
        ? (float)(v_sum - v_min - v_max) / (ADC_SAMPLES_TO_AVERAGE - 2)
        : (float)v_sum / ADC_SAMPLES_TO_AVERAGE;

    Serial.print(F("[Sensor] Node voltage (trimmed mean): "));
    Serial.print(v_node_mv);
    Serial.println(F(" mV"));

    const float v_top_mv = VCC_PROBE_VOLTAGE * 1000.0f;

    // Short circuit / extremely wet: node pulled near 0 V.
    if (v_node_mv < ADC_SHORT_CIRCUIT_MV) {
        Serial.println(F("[Sensor] Node near 0 V — short circuit / extremely wet"));
        return 1.0e-3f; // Near-zero resistance
    }
    // Safety guard for the divider denominator (calibrated mV should stay below
    // V_top, but a noisy over-range sample must not produce a negative R).
    if (v_node_mv >= (v_top_mv - 1.0f)) {
        adc_nonlinear = true;
        Serial.println(F("[Sensor] Node at V_top — treating as open circuit"));
        return 1.0e12f;
    }
    // Past the ADC linearity knee the conversion is compressed and the returned
    // R is systematically wrong (silent zone). Report it but flag low-confidence.
    if (v_node_mv > ADC_LINEARITY_LIMIT_MV) {
        adc_nonlinear = true;
        Serial.println(F("[Sensor] Node past ADC linearity knee — reading low-confidence (flagged)"));
    }

    float R_wood = R_PULLUP_OHMS * (v_node_mv / (v_top_mv - v_node_mv));
    return R_wood;
}
#endif

#if USE_OSCILLATOR
// Rising-edge timestamps from the oscillator output, filled by the ISR.
static volatile uint32_t osc_edge_us[OSC_MAX_EDGES];
static volatile uint8_t osc_edge_count = 0;

static void IRAM_ATTR osc_on_rising_edge() {
    if (osc_edge_count < OSC_MAX_EDGES) {
        osc_edge_us[osc_edge_count++] = micros();
    }
}

/**
 * Read wood resistance on the oscillator input by timing the rising edges of
 * its output on OSC_PIN. The first edge after power-up is discarded; the
 * period is the mean of the full periods after it, collected for at least
 * OSC_WINDOW_MS (fast signals) or until OSC_MIN_PERIODS arrive (slow ones).
 * Returns false when no steady signal arrives within OSC_TIMEOUT_MS: nothing
 * connected to the oscillator input, or wood drier than its range.
 *
 * NOTE: The probe power pin must already be HIGH (it also powers the op-amp).
 */
inline bool read_oscillator_resistance_ohms(float &R_ohms) {
    pinMode(OSC_PIN, INPUT);
    delay(OSC_SETTLE_MS);

    osc_edge_count = 0;
    attachInterrupt(digitalPinToInterrupt(OSC_PIN), osc_on_rising_edge, RISING);
    const uint32_t start_ms = millis();
    while (millis() - start_ms < OSC_TIMEOUT_MS) {
        uint8_t n = osc_edge_count;
        if (n >= OSC_MAX_EDGES) break;
        if (n >= OSC_MIN_PERIODS + 2 && millis() - start_ms >= OSC_WINDOW_MS) break;
        esp_task_wdt_reset();  // slow (dry) signals take tens of seconds
        delay(10);
    }
    detachInterrupt(digitalPinToInterrupt(OSC_PIN));

    const uint8_t n = osc_edge_count;
    if (n < OSC_MIN_PERIODS + 2) {
        Serial.print(F("[Sensor] Oscillator: no steady signal within "));
        Serial.print(OSC_TIMEOUT_MS / 1000);
        Serial.print(F(" s ("));
        Serial.print(n);
        Serial.println(F(" edges) - nothing connected or above range"));
        R_ohms = 1.0e12f;
        return false;
    }

    const float period_s = (float)(osc_edge_us[n - 1] - osc_edge_us[1]) / 1.0e6f / (float)(n - 2);
    R_ohms = OSC_CAL_A * powf(fmaxf(period_s - OSC_CAL_T0_S, 0.0f), OSC_CAL_B);
    Serial.print(F("[Sensor] Oscillator: period "));
    Serial.print(period_s * 1000.0f, 3);
    Serial.print(F(" ms over "));
    Serial.print(n - 2);
    Serial.print(F(" periods -> "));
    Serial.print(R_ohms / 1.0e6f, 3);
    Serial.println(F(" MOhm"));
    return true;
}
#endif

/**
 * Check if the measured resistance is within the valid calibration range
 * for typical resistive moisture meters.
 * Returns true if valid, false if suspect.
 */
inline bool is_resistance_in_valid_range(float R_ohms) {
    if (R_ohms < MIN_VALID_RESISTANCE_OHMS) {
        Serial.print(F("[Sensor] WARNING: Resistance "));
        Serial.print(R_ohms);
        Serial.println(F(" Ohm is below valid range — possible short or sensor issue"));
        return false;
    }
    if (R_ohms > MAX_VALID_RESISTANCE_OHMS) {
        Serial.print(F("[Sensor] WARNING: Resistance "));
        Serial.print(R_ohms / 1e6f);
        Serial.println(F(" MOhm is above valid range — very dry or open circuit"));
        return false;
    }
    return true;
}

#endif // SENSOR_H
