// config.h - Project Configuration File (LoRaWAN Wood Moisture Version)
//
// Every tunable parameter for the wood moisture sensor firmware:
// pins, thresholds, intervals, LPP channels, and downlink command bytes.
// Uses RadioLib (SX1262). The LoRaWAN region is runtime-selected from NVS
// (see LORAWAN_REGION_DEFAULT).

#ifndef CONFIG_H
#define CONFIG_H

#include <Arduino.h>
#include "wood_species_data.h"      // Include for species selection
#include "lorawan_keys.h"           // Include for LoRaWAN OTAA keys

// =============================================================================
// DEBUG OPTIONS
// =============================================================================
#define SERIAL_BAUD 115200
// Set to 0 for deployment builds: skips the boot serial-ready wait that idles
// at full power every wake cycle (significant long-term battery cost).
#define DEBUG_MODE 1
#define DEBUG_PRINTLN(x) Serial.println(x)
#define DEBUG_PRINT(x)   Serial.print(x)
// Uncomment to disable all debug prints (saves flash/RAM in release builds):
// #define DEBUG_PRINTLN(x)
// #define DEBUG_PRINT(x)

// =============================================================================
// FIRMWARE VERSION
// =============================================================================
#define FIRMWARE_VERSION_MAJOR 1
#define FIRMWARE_VERSION_MINOR 4
#define FIRMWARE_VERSION_PATCH 4

// =============================================================================
// POWER MANAGEMENT (AXP192 on T-Beam v1.1, AXP2101 on v1.2 - auto-detected)
// =============================================================================
#define USE_AXP_POWER_MANAGEMENT true
// Note: AXP192_SLAVE_ADDRESS / AXP2101_SLAVE_ADDRESS are defined by XPowersLib.
// Do NOT redefine them here.

// =============================================================================
// WOOD MOISTURE SENSOR (RESISTIVE PROBE)
// =============================================================================
// NOTE: GPIO 32 is the SX1262 BUSY line on the T-Beam - do not use it here.
// GPIO 35 is ADC1_CH7, input-only, free on the T-Beam header.
#define MOISTURE_PROBE_ADC_PIN   35
#define MOISTURE_PROBE_POWER_PIN 25
#define ADC_READ_STABILIZATION_MS 100
#define ADC_SAMPLES_TO_AVERAGE    10

// External ADC selection: true = read the divider node via an ADS1115 (16-bit
// I2C ADC), the canonical harness per deployment_guide.md section 2.1 - this
// is the default. false = fall back to the internal ESP32 ADC on
// MOISTURE_PROBE_ADC_PIN, for boards wired per the legacy harness in the same
// section.
#define USE_EXTERNAL_ADC true

// --- ADS1115 external ADC (used when USE_EXTERNAL_ADC is true) ---
#define ADS1115_I2C_ADDRESS 0x48  // ADDR pin -> GND. (ADDR -> 3V3 would be 0x49.)

// I2C bus pins (ESP32 default). The AXP192/AXP2101 PMIC already shares this
// bus at address 0x34 - no address clash with the ADS1115 at 0x48.
#define I2C_SDA_PIN 21
#define I2C_SCL_PIN 22

// With the 16-bit ADS1115 there is no converter linearity knee to flag (unlike
// the internal ESP32 ADC below). The low-confidence limit here is instead the
// 100 kOhm divider itself losing sensitivity as the node approaches V_top
// (3150 mV corresponds to R_wood ~2.7 MOhm with the constants below). Drives
// the same adc_nonlinear flag (LPP channel 8).
#define EXT_ADC_COMPRESSION_LIMIT_MV 3150.0f
// The ADS1115 input sits in parallel with the wood. Fitted 2026-12-16 with
// VCC_PROBE_VOLTAGE (thesis Experimentation/data/oscillator_bench_2026-12-16.csv);
// it predicts the open-input node voltage within 2 mV. Datasheet order: ~6 MOhm.
#define EXT_ADC_INPUT_IMPEDANCE_OHMS 5.71e6f

// --- Relaxation oscillator (dry range, ~10 MOhm - 100 GOhm) ---
// Second front end with its own probe input (docs/oscillator_schematic.svg):
// the wood sets the period of an MCP6002 relaxation oscillator (Casans Berga
// et al., 2019). Powered from MOISTURE_PROBE_POWER_PIN like the divider; its
// output is timed on OSC_PIN. Read only when the divider reports open or
// compressed (adc_nonlinear), so wetter wood never waits on it.
#define USE_OSCILLATOR      true
#define OSC_PIN             13       // left header position 10
#define OSC_SETTLE_MS       250      // mid rail: 500 kOhm x 100 nF = 50 ms, x5
#define OSC_MIN_PERIODS     2        // full periods averaged, after the discarded first edge
#define OSC_MAX_EDGES       64       // edge buffer: fast signals stop here
#define OSC_WINDOW_MS       1000     // keep collecting edges this long when the signal is fast
#define OSC_TIMEOUT_MS      180000   // no steady signal by then: nothing connected or above range.
                                     // Beech at 8% MC (~29 GOhm) ticks every ~21 s and needs
                                     // 4 edges, up to ~85 s.
// Calibration R = OSC_CAL_A * (T - OSC_CAL_T0_S)^OSC_CAL_B (R in Ohm, T = period in s).
// Fitted 2026-12-16 on the breadboard build to test resistors of 1 MOhm, 10 MOhm,
// 100 MOhm and 1 GOhm (thesis Experimentation/data/oscillator_bench_2026-12-16.csv):
// linear in T with a fixed switching delay T0, every point within 0.32%. A power law
// without T0 missed the 1 GOhm point by 8%. Design values were A 1.379e9, B 1, T0 0.
#define OSC_CAL_A           1.348e9f
#define OSC_CAL_B           1.0f
#define OSC_CAL_T0_S        40.06e-6f

// Which front end produced the reading (LPP channel 9).
#define FRONT_END_DIVIDER     0
#define FRONT_END_OSCILLATOR  1
#define FRONT_END_NONE        2      // neither in range: open circuit or above the oscillator's range

#define R_PULLUP_OHMS      99900.0f   // Pull-up resistor (Ohms), 99.9 kOhm on the multimeter (2026-12-16).
#define ADC_MAX_READING    4095.0f    // 12-bit ADC max (ESP32)
#define VCC_PROBE_VOLTAGE  3.321f     // Divider top voltage (probe power pin HIGH), in ADS1115
                                      // units: fitted 2026-12-16 with EXT_ADC_INPUT_IMPEDANCE_OHMS
                                      // to 100 kOhm and 1 MOhm test resistors (the multimeter
                                      // reads the rail at 3.302 V; the ADS1115 gain error is in here).
#define ADC_SHORT_CIRCUIT_MV 5.0f     // Node below this (mV) = short / extremely wet
// ESP32 ADC (11 dB) linearity knee. Above this node voltage the converter is
// nonlinear and the divider R is compressed (the "silent zone"): readings are
// still returned but flagged low-confidence (LPP channel 8). ~2.45 V per the
// front-end plan (docs/ai/2026-06-05-001-feat-measurement-front-end-plan.md).
// Applies to the internal-ADC path only (USE_EXTERNAL_ADC false); see
// EXT_ADC_COMPRESSION_LIMIT_MV above for the ADS1115 path.
#define ADC_LINEARITY_LIMIT_MV 2450.0f

// ADC Attenuation - ADC_11db gives full 0-3.3V range on ESP32
// Options: ADC_0db (0-1.1V), ADC_2_5db (0-1.5V), ADC_6db (0-2.2V), ADC_11db (0-3.3V)
#define ADC_ATTENUATION    ADC_11db

// Species selection (index into species_data[] in wood_species_data.h)
#define SELECTED_WOOD_SPECIES_INDEX 0

// Resistance sanity bounds (Ohms) - coarse value-based check that drives a
// serial warning only. The trustworthy-measurement signal is the ADC linearity
// flag (ADC_LINEARITY_LIMIT_MV, LPP channel 8), NOT these bounds: in the silent
// compression zone the returned R is itself corrupted, so a value bound would
// pass readings that are quantitatively wrong. MAX is the practical ADC clip
// (~1.55 MOhm at ~3.1 V); above it the node is rail-pinned (see front-end plan).
#define MIN_VALID_RESISTANCE_OHMS   1000.0f       // 1 kOhm (very wet / short)
#define MAX_VALID_RESISTANCE_OHMS   1550000.0f    // ~1.55 MOhm (practical ADC clip)

// Transmit ceiling for the resistance uplink (channel 4). The value is encoded
// as a Cayenne LPP Generic Sensor (4-byte unsigned, integer kOhm), so it must
// be clamped before encoding: the open-circuit sentinel (1e12 Ohm -> 1e9 kOhm)
// is not a measurement and would otherwise ship as an absurd number. Any value
// >= this ceiling means "at or above range" (pair it with channels 8 and 9).
// 1e8 kOhm (100 GOhm) sits above the oscillator's range and well inside the
// 4-byte field. TTN's built-in Cayenne LPP formatter cannot decode Generic
// Sensor; use tools/ttn_uplink_formatter.js.
#define LPP_RESISTANCE_MAX_KOHMS    1.0e8f

// =============================================================================
// TEMPERATURE SENSING
// =============================================================================
#define ENABLE_TEMPERATURE_COMPENSATION true
#define DEFAULT_WOOD_TEMP_CELSIUS 21.0f   // ~70F, used if temp sensor fails

// DS18B20 1-Wire Temperature Sensor (integrated in probe assembly)
// GPIO 14 is free on the T-Beam v1.1 and suitable for 1-Wire
#define ONEWIRE_PIN              14
#define DS18B20_RESOLUTION_BITS  12       // 9..12 bits (12 = 0.0625C, ~750ms conversion)
#define DS18B20_READ_TIMEOUT_MS  1000     // Max wait for conversion

// =============================================================================
// LORA RADIO PINS (SX1262 on T-Beam v1.1/v1.2)
// =============================================================================
// The T-Beam wires the LoRa modem to a dedicated SPI bus - these are NOT the
// ESP32 default VSPI pins. main.cpp must call
// SPI.begin(LORA_SCK_PIN, LORA_MISO_PIN, LORA_MOSI_PIN, LORA_CS_PIN)
// before radio.begin(), otherwise the SX1262 never responds (CHIP_NOT_FOUND).
#define LORA_SCK_PIN  5   // SPI clock
#define LORA_MISO_PIN 19  // SPI MISO
#define LORA_MOSI_PIN 27  // SPI MOSI
#define LORA_CS_PIN   18  // NSS / SPI Chip Select
#define LORA_RST_PIN  23  // RESET
#define LORA_DIO1_PIN 33  // DIO1 (IRQ)
#define LORA_BUSY_PIN 32  // BUSY

// =============================================================================
// OPERATIONAL INTERVALS
// =============================================================================
// Uplink profile: copy one block from docs/uplink_profiles.md (generated by
// tools/uplink_profiles.py). The sensor measures every READING_INTERVAL_MIN,
// keeps the readings in RTC memory and sends them in batches: by day (local
// DAY_START_HOUR to DAY_END_HOUR) once DAY_UPLINK_INTERVAL_MIN worth has
// collected, at night only when an uplink is full; the rest of the night goes
// out at the first day wake. UPLINK_REPEAT 1: each uplink also re-sends up to
// one day batch of already sent readings, so one lost uplink loses nothing.
// Data rate fixed, ADR off. EU868: 0 = SF12, 1 = SF11, 2 = SF10, 3 = SF9,
// 4 = SF8, 5 = SF7 (125 kHz). SF12 since 2026-11-25: from the balcony test site
// SF9 uplinks on the 867.x channels were lost (docs/ai/issues.md #25).
// Profile: SF12 balanced (chosen 2026-12-17).
#define LORAWAN_UPLINK_DATARATE        0
#define READING_INTERVAL_MIN           30
#define DAY_UPLINK_INTERVAL_MIN        120
#define UPLINK_REPEAT                  1

// Day window in local time, and the local time zone (POSIX TZ string; Swiss
// time with summer time). The board learns the time from the network
// (DeviceTimeReq) on its uplinks; until then every hour counts as day.
#define DAY_START_HOUR                 7
#define DAY_END_HOUR                   20
#define LOCAL_TZ                       "CET-1CEST,M3.5.0,M10.5.0/3"

// TTN Fair Use Policy: at most 30 s of uplink airtime per device per day. The
// firmware keeps a 24 h ledger of its own airtime (uplinks and join requests)
// and defers an uplink rather than exceed this budget; 5 s stay free for
// joins after a reboot and MAC commands.
#define FAIR_USE_AIRTIME_MS_PER_DAY    25000UL

// Reading interval used until a downlink (0x01) sets another; the P2P and
// bench builds use their own cadence.
#define NORMAL_SEND_INTERVAL_SECONDS   (READING_INTERVAL_MIN * 60)

// =============================================================================
// BATTERY-AWARE SLEEP
// =============================================================================
#define LOW_BATTERY_THRESHOLD_V        3.4f    // Below this, extend sleep to conserve power
#define CRITICAL_BATTERY_THRESHOLD_V   3.2f    // Below this, sleep even longer
#define BATTERY_ABSENT_THRESHOLD_V     0.5f    // Below this + USB present = no battery connected
#define LOW_BATTERY_SLEEP_MULTIPLIER   2       // 2x normal interval when low
#define CRITICAL_BATTERY_SLEEP_MULTIPLIER 4    // 4x normal interval when critical

// =============================================================================
// DEEP SLEEP & LORAWAN RETRIES
// =============================================================================
#define LORAWAN_JOIN_RETRY_SLEEP_SECONDS  30

// =============================================================================
// WATCHDOG TIMER
// =============================================================================
#define WATCHDOG_TIMEOUT_SECONDS  120  // Reset if loop hangs for > 2 minutes

// =============================================================================
// CAYENNE LPP CHANNELS
// =============================================================================
#define LPP_CHANNEL_WOOD_MC         1  // Wood Moisture Content (%)
#define LPP_CHANNEL_WOOD_TEMP       2  // Wood Temperature (C)
#define LPP_CHANNEL_INDICATED_MC    3  // Indicated MC (before temp correction)
#define LPP_CHANNEL_RESISTANCE      4  // Wood Resistance (kOhms), Generic Sensor: 4-byte unsigned, integer kOhm
#define LPP_CHANNEL_BATTERY_VOLTAGE 5  // Battery Voltage (V)
#define LPP_CHANNEL_ESP_TEMP        6  // ESP32 Internal Chip Temperature (C)
#define LPP_CHANNEL_TEMP_FALLBACK   7  // Digital: 1 = no valid DS18B20 reading, MC corrected with DEFAULT_WOOD_TEMP_CELSIUS
#define LPP_CHANNEL_ADC_NONLINEAR   8  // Digital: 1 = ADC past linearity knee/saturated, returned R compressed, MC low-confidence
#define LPP_CHANNEL_FRONT_END       9  // Digital: FRONT_END_* (0 divider, 1 oscillator, 2 none in range)

// =============================================================================
// DOWNLINK COMMAND BYTES (for remote configuration via LoRaWAN downlink)
// =============================================================================
// Downlink payload format: [CMD_BYTE] [VALUE_BYTE(s)]
#define DOWNLINK_CMD_SET_INTERVAL   0x01  // + 2 bytes: interval in minutes (uint16 big-endian)
#define DOWNLINK_CMD_SET_SPECIES    0x02  // + 1 byte: species index
#define DOWNLINK_CMD_FORCE_REJOIN   0x03  // No extra bytes - forces a fresh OTAA join
#define DOWNLINK_CMD_SET_TX_POWER   0x04  // + 1 byte: TX power index
#define DOWNLINK_CMD_SET_REGION     0x05  // + 1 byte: 0=EU868, 1=EU433 (persisted in NVS)

// =============================================================================
// NVS (Non-Volatile Storage) KEYS for RadioLib session persistence
// =============================================================================
#define NVS_NAMESPACE       "lorawan"
#define NVS_KEY_NONCES      "nonces"
#define NVS_KEY_REGION      "region"       // 0=EU868, 1=EU433 (persisted via downlink)

// Region used when NVS holds no value (fresh device): 0=EU868, 1=EU433.
// Runtime override is downlink 0x05, but a fresh device can only receive that
// downlink after joining in this default region - pick the region matching the
// board's RF matching/gateway before first flash.
#define LORAWAN_REGION_DEFAULT 0

#endif // CONFIG_H
