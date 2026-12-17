// src/main.cpp - Wood Moisture Sensor Firmware (LoRaWAN via RadioLib)
//
// Target: TTGO T-Beam v1.1/v1.2 (ESP32 + SX1262 + AXP192/AXP2101)
// LoRaWAN: RadioLib, region runtime-selected from NVS (EU868/EU433; default
// LORAWAN_REGION_DEFAULT in config.h), OTAA.
//
// Single-file firmware: the whole measure-send-sleep cycle runs once in
// setup(), then the ESP32 deep-sleeps and restarts on timer wake. loop() is
// never reached. See docs/firmware_architecture.md for the phase breakdown.

#include <Arduino.h>
#include <SPI.h>
#include <RadioLib.h>
#include <esp_task_wdt.h>            // ESP32 Task Watchdog Timer
#include <Preferences.h>             // NVS for saving settings

#include "config.h"
#include "wood_species_data.h"
#include "wood_temp_correction_data.h"
#include "wood_mc_math.h"            // pure MC math, shared with the native test suite
#include "session_manager.h"
#include "sensor.h"
#include <CayenneLPP.h>

// The LoRaWAN deployment build measures every reading interval and sends the
// readings in batches (docs/uplink_profiles.md). The P2P and bench builds keep
// one reading per cycle.
#if !defined(P2P_MODE) && !defined(BENCH_MODE)
#define BATCH_UPLINK 1
#include <sys/time.h>
#include <time.h>
#include "uplink_batch.h"
#endif

#ifdef P2P_MODE
// === TEMPORARY bench bring-up only - NOT a deployment path ===================
// Shared raw-LoRa wire format with the Heltec receiver. Pulled from
// receiver/include via -I in the [env:tbeam-p2p] build ONLY; the default
// LoRaWAN build never sees this. Remove with the rest of the P2P_MODE blocks
// once an EU433 gateway exists and the LoRaWAN path is the only transmitter.
#include "p2p_frame.h"
#define P2P_NODE_ID 1   // single bench node; matches the smoke transmitter
#endif

#ifdef USE_AXP_POWER_MANAGEMENT
#include <XPowersAXP192.tpp>
#include <XPowersAXP2101.tpp>
XPowersAXP192  *PMU192  = nullptr;  // T-Beam v1.1
XPowersAXP2101 *PMU2101 = nullptr;  // T-Beam v1.2
bool pmic_initialized = false;
#endif

// =============================================================================
// FORWARD DECLARATIONS
// =============================================================================
void setup_axp();
float pmic_batt_voltage();
bool pmic_usb_present();
void deep_sleep_with_timer(uint32_t seconds);
void print_wakeup_reason();
void process_downlink(uint8_t *data, uint8_t len);
uint32_t calculate_sleep_interval();

// setup() phase steps (each runs once, in order). A phase that hits an abort path
// enters deep sleep itself with the phase-appropriate duration; esp_deep_sleep_start
// halts the CPU, so those phases never return and are void — setup() cannot and need
// not continue past them. build_payload is the one real branch: it reports whether a
// payload was produced, so setup() skips the uplink when it is empty.
void execute_phase_pmic_and_battery();
#ifndef BENCH_MODE
void execute_phase_radio_and_join();   // the bench build has no radio
#endif
void execute_phase_measurement();
#ifdef P2P_MODE
bool execute_phase_build_payload();
void execute_phase_uplink();
#endif
#ifdef BENCH_MODE
void print_bench_line();
#endif
#ifdef BATCH_UPLINK
void batch_store_reading();
void batch_schedule_next(uint32_t interval_s);
uint32_t batch_seconds_to_next_slot();
bool batch_uplink_due(bool cold_boot);
void batch_record_join_airtime();
void batch_send();
#endif

// =============================================================================
// RADIOLIB: SX1262 Radio + LoRaWAN Node
// =============================================================================
// SX1262 radio module: Module(NSS, DIO1, RST, BUSY)
SX1262 radio = new Module(LORA_CS_PIN, LORA_DIO1_PIN, LORA_RST_PIN, LORA_BUSY_PIN);

// LoRaWAN node bound to the radio — region selected at startup from NVS
// (default LORAWAN_REGION_DEFAULT in config.h, changeable via downlink command 0x05)
LoRaWANNode* node = nullptr;

// Note: RadioLib v7.6.0 uses internal buffers accessed via getBufferNonces()/getBufferSession().
// We store copies in NVS (nonces) and RTC RAM (session) for persistence across sleep/power cycles.

// =============================================================================
// RTC-PERSISTENT VARIABLES (survive deep sleep)
// =============================================================================
RTC_DATA_ATTR uint32_t current_interval_seconds = NORMAL_SEND_INTERVAL_SECONDS;
RTC_DATA_ATTR uint8_t join_retry_count = 0;
RTC_DATA_ATTR uint8_t selected_species_index = SELECTED_WOOD_SPECIES_INDEX;

#ifdef BATCH_UPLINK
// Batched readings (include/uplink_batch.h). Reading n since cold boot sits in
// batch_ring[n % BATCH_RING]; readings below batch_sent went out at least once.
static const size_t BATCH_RING = 64;           // 32 h at 30 min readings
static const size_t BATCH_FOPTS_RESERVE = 3;   // room for MAC commands
RTC_DATA_ATTR ub::Rec batch_ring[BATCH_RING];
RTC_DATA_ATTR uint32_t batch_total = 0;
RTC_DATA_ATTR uint32_t batch_sent = 0;
RTC_DATA_ATTR bool batch_first_uplink_done = false;  // first uplink after cold boot
RTC_DATA_ATTR int16_t batch_day_done_yday = -1;      // local day of the last day uplink
RTC_DATA_ATTR bool batch_clock_synced = false;
RTC_DATA_ATTR time_t batch_last_sync = 0;
RTC_DATA_ATTR time_t batch_next_slot = 0;            // time of the next reading
RTC_DATA_ATTR ub::Ledger batch_ledger;               // airtime of the last 24 h
static ub::Rec batch_scratch[BATCH_RING];
static ub::Pick batch_pick;
#endif

// =============================================================================
// PAYLOAD & SENSOR DATA
// =============================================================================
CayenneLPP lpp(128);

float last_R_kOhms      = -1.0f;
float last_mc_indicated  = -1.0f;
float last_wood_temp_c   = -100.0f;
float last_mc_corrected  = -1.0f;
float last_battery_v     = -1.0f;
float last_esp_temp_c    = -100.0f;
// Measurement quality flags: produced in the measurement phase and consumed when
// building the payload (they cross the phase-function boundary via file scope).
bool  last_adc_nonlinear      = false;
uint8_t last_front_end        = FRONT_END_DIVIDER;
bool  last_wood_temp_fallback = false;

// =============================================================================
// SETUP
// =============================================================================
void setup() {
    Serial.begin(SERIAL_BAUD);
#if DEBUG_MODE
    // Wait up to 2 s for the serial port so debug boot logs are not lost.
    // Skipped in deployment builds (DEBUG_MODE 0): idling at full power every
    // wake cycle significantly degrades long-term battery life.
    while (!Serial && millis() < 2000);
#endif
    DEBUG_PRINTLN(F("\n========================================"));
    DEBUG_PRINTLN(F(" Wood Moisture Sensor (LoRaWAN/RadioLib)"));
    DEBUG_PRINTLN(F("========================================"));

    // Print firmware version
    DEBUG_PRINT(F("Firmware v"));
    DEBUG_PRINT(FIRMWARE_VERSION_MAJOR); DEBUG_PRINT(F("."));
    DEBUG_PRINT(FIRMWARE_VERSION_MINOR); DEBUG_PRINT(F("."));
    DEBUG_PRINTLN(FIRMWARE_VERSION_PATCH);

#ifdef P2P_MODE
    DEBUG_PRINTLN(F("*** TEMPORARY P2P BENCH MODE - NOT LoRaWAN, NOT FOR DEPLOYMENT ***"));
#endif
#ifdef BENCH_MODE
    DEBUG_PRINTLN(F("*** LAB BENCH MODE - NO RADIO, NOT FOR DEPLOYMENT ***"));
#endif

    print_wakeup_reason();

#ifdef BATCH_UPLINK
    // The RTC clock survives deep sleep; the TZ rule lives in RAM and does not.
    setenv("TZ", LOCAL_TZ, 1);
    tzset();
#endif

    // --- Watchdog Timer ---
    // (timeout, bool) is the Arduino-ESP32 v2.x signature - pins us to the
    // current platform; see the platform note in platformio.ini before
    // upgrading (replacement: esp_task_wdt_config_t struct init).
    esp_task_wdt_init(WATCHDOG_TIMEOUT_SECONDS, true);
    esp_task_wdt_add(NULL);
    DEBUG_PRINT(F("[WDT] Enabled. Timeout: "));
    DEBUG_PRINT(WATCHDOG_TIMEOUT_SECONDS);
    DEBUG_PRINTLN(F(" s"));

    // --- Determine boot type ---
    esp_sleep_wakeup_cause_t wakeup_reason = esp_sleep_get_wakeup_cause();
    bool cold_boot = (wakeup_reason == ESP_SLEEP_WAKEUP_UNDEFINED) || (wakeup_reason == 0);
    if (cold_boot) {
        DEBUG_PRINTLN(F("Cold boot or reset. Full initialization."));
        join_retry_count = 0;

        Preferences prefs;
        prefs.begin("app_config", true); // Open read-only
        current_interval_seconds = prefs.getUInt("interval", NORMAL_SEND_INTERVAL_SECONDS);
        selected_species_index = prefs.getUChar("species", SELECTED_WOOD_SPECIES_INDEX);
        prefs.end();

        session_invalidate();
    } else {
        DEBUG_PRINTLN(F("Woke from deep sleep."));
    }

    // --- Probe power pin (OFF initially) ---
    pinMode(MOISTURE_PROBE_POWER_PIN, OUTPUT);
    digitalWrite(MOISTURE_PROBE_POWER_PIN, LOW);

    // --- Print selected species ---
    WoodSpecies sp;
    memcpy_P(&sp, &species_data[selected_species_index], sizeof(WoodSpecies));
    DEBUG_PRINT(F("Selected species ["));
    DEBUG_PRINT(selected_species_index);
    DEBUG_PRINT(F("]: "));
    const char* name_ptr = reinterpret_cast<const char*>(pgm_read_ptr(&sp.name));
    char name_buf[40];
    strncpy_P(name_buf, name_ptr, sizeof(name_buf) - 1);
    name_buf[sizeof(name_buf) - 1] = '\0';
    DEBUG_PRINTLN(name_buf);

    execute_phase_pmic_and_battery();

    // =====================================================================
    // PHASE 2: Sensor Init
    // =====================================================================
    DEBUG_PRINTLN(F("[Phase] Sensor Init"));
    sensor_init();

#ifdef BENCH_MODE
    // Lab bench: no radio at all, the reading goes out over USB serial only.
    execute_phase_measurement();
    print_bench_line();
#elif defined(P2P_MODE)
    execute_phase_radio_and_join();

    execute_phase_measurement();

    if (execute_phase_build_payload()) {
        execute_phase_uplink();
    }
#else
    // Measure first: the radio only starts when an uplink is due, and a slow
    // oscillator reading (minutes) does not delay the schedule, which runs on
    // the clock (batch_next_slot).
    execute_phase_measurement();
    batch_store_reading();
    batch_schedule_next(calculate_sleep_interval());
    if (batch_uplink_due(cold_boot)) {
        execute_phase_radio_and_join();
        batch_send();
    }
#endif

    // =====================================================================
    // PHASE 8: Deep Sleep
    // =====================================================================
#ifdef BATCH_UPLINK
    uint32_t sleep_seconds = batch_seconds_to_next_slot();
#else
    uint32_t sleep_seconds = calculate_sleep_interval();
#endif
    DEBUG_PRINT(F("[Sleep] Entering deep sleep for "));
    DEBUG_PRINT(sleep_seconds);
    DEBUG_PRINTLN(F(" seconds"));
    Serial.flush();

    // Disable watchdog before sleep
    esp_task_wdt_delete(NULL);
    deep_sleep_with_timer(sleep_seconds);
}

// =============================================================================
// SETUP PHASE STEPS (extracted from setup(); each runs exactly once, in order)
// =============================================================================

// PHASE 1 + 1b: PMIC init, then a critical-battery check that aborts (extended
// sleep) before the power-hungry radio init when the cell is too low and USB is
// absent. The abort enters deep sleep and does not return (void).
void execute_phase_pmic_and_battery() {
    // =====================================================================
    // PHASE 1: PMIC Setup
    // =====================================================================
    DEBUG_PRINTLN(F("[Phase] PMIC Setup"));
    #ifdef USE_AXP_POWER_MANAGEMENT
        setup_axp();
    #endif

    // =====================================================================
    // PHASE 1b: Critical Battery Check
    // =====================================================================
    // Read battery voltage immediately after PMIC init and abort before the
    // expensive radio init / OTAA join: on a critically low battery there is no
    // point spending the most power-hungry operation just to skip the cycle.
    // When USB is present, skip the abort — the device runs fine on USB power
    // regardless of battery state (warn only).
    #ifdef USE_AXP_POWER_MANAGEMENT
    if (pmic_initialized) {
        last_battery_v = pmic_batt_voltage();
        DEBUG_PRINT(F("[Battery] Voltage: ")); DEBUG_PRINT(last_battery_v); DEBUG_PRINTLN(F(" V"));
        bool usb_present = pmic_usb_present();
        if (last_battery_v < CRITICAL_BATTERY_THRESHOLD_V) {
            if (usb_present) {
                if (last_battery_v < BATTERY_ABSENT_THRESHOLD_V) {
                    DEBUG_PRINTLN(F("[Battery] No battery detected, USB present. Continuing on USB power."));
                } else {
                    DEBUG_PRINTLN(F("[Battery] Low battery, but USB present. Continuing on USB power."));
                }
            } else {
                DEBUG_PRINTLN(F("[Battery] CRITICAL! Skipping measurement. Extended sleep."));
                uint32_t sleep_s = current_interval_seconds * CRITICAL_BATTERY_SLEEP_MULTIPLIER;
                deep_sleep_with_timer(sleep_s);
                return;
            }
        }
    }
    #endif
}

#ifndef BENCH_MODE
// REGION DETECTION + PHASE 3: pick the band from NVS, construct the node, init the
// radio, and join/restore the LoRaWAN session (or drive the TEMPORARY P2P bring-up
// path). Aborts (short retry sleep on radio-init/join failure, extended sleep once
// max join retries are hit) enter deep sleep and do not return (void).
void execute_phase_radio_and_join() {
    // =====================================================================
    // REGION DETECTION: read from NVS, default LORAWAN_REGION_DEFAULT (config.h)
    // =====================================================================
    const LoRaWANBand_t* region = &EU868;
    {
        Preferences prefs;
        prefs.begin(NVS_NAMESPACE, true);
        uint8_t regionVal = prefs.getUChar(NVS_KEY_REGION, LORAWAN_REGION_DEFAULT);
        prefs.end();
        if (regionVal == 1) region = &EU433;
    }
    DEBUG_PRINT(F("[Region] ")); DEBUG_PRINTLN(region == &EU433 ? "EU433" : "EU868");

    // Construct LoRaWAN node with detected region
    node = new LoRaWANNode(&radio, region);

    // =====================================================================
    // PHASE 3: Radio Init + LoRaWAN Join/Restore
    // =====================================================================
    DEBUG_PRINTLN(F("[Phase] Radio Init"));

    // The T-Beam wires the LoRa modem to a dedicated SPI bus (not the ESP32
    // default VSPI pins) - bind the default SPIClass to it before radio.begin()
    SPI.begin(LORA_SCK_PIN, LORA_MISO_PIN, LORA_MOSI_PIN, LORA_CS_PIN);

#ifdef P2P_MODE
    // === TEMPORARY P2P BRING-UP PATH - NOT THE DEPLOYMENT PATH ===============
    // Drive the SX1262 as a raw private-LoRa transmitter on the channel the
    // Heltec receiver listens on, instead of joining a LoRaWAN network. No
    // OTAA, no session, no downlink. This exists ONLY so real measurements can
    // be watched end-to-end before an EU433 gateway is available. The thesis
    // data path stays LoRaWAN (the #else branch). Delete once the gateway
    // exists; the shared wire format lives in receiver/include/p2p_frame.h.
    int state = radio.begin(P2P_FREQUENCY_MHZ, P2P_BANDWIDTH_KHZ, P2P_SPREADING_FACTOR,
                            P2P_CODING_RATE, P2P_SYNC_WORD, P2P_TX_POWER_DBM,
                            P2P_PREAMBLE_LENGTH);
    if (state != RADIOLIB_ERR_NONE) {
        DEBUG_PRINT(F("[Radio] P2P init FAILED, code: "));
        DEBUG_PRINTLN(state);
        deep_sleep_with_timer(LORAWAN_JOIN_RETRY_SLEEP_SECONDS);
        return;
    }
    DEBUG_PRINTLN(F("[Radio] SX1262 OK - *** TEMPORARY P2P MODE *** (no LoRaWAN)"));
#else
    // Initialize the SX1262 radio
    int state = radio.begin();
    if (state != RADIOLIB_ERR_NONE) {
        DEBUG_PRINT(F("[Radio] Init FAILED, code: "));
        DEBUG_PRINTLN(state);
        DEBUG_PRINTLN(F("Check wiring: CS=18, DIO1=33, RST=23, BUSY=32"));
        // The reading is stored; retry at the next reading slot.
        deep_sleep_with_timer(batch_seconds_to_next_slot());
        return; // won't reach here after deep_sleep_start
    }
    DEBUG_PRINTLN(F("[Radio] SX1262 initialized OK"));

    // --- Restore session persistence buffers ---
    // RadioLib v7.6.0 API: getBufferNonces()/getBufferSession() return pointers
    //   to internal buffers. setBufferNonces()/setBufferSession() take a single pointer.
    //   Buffer sizes are RADIOLIB_LORAWAN_NONCES_BUF_SIZE and RADIOLIB_LORAWAN_SESSION_BUF_SIZE.

    // beginOTAA() must come first: it calls clearNonces(), which zeroes DevNonce
    // and the key checksum, and setBufferNonces() rejects a buffer whose key
    // checksum does not match. Restoring before it silently restarted DevNonce
    // at 0 on every boot.
    node->beginOTAA(joinEUI, devEUI, nwkKey, appKey);

    // Load nonces from NVS (survives power loss)
    uint8_t noncesTemp[RADIOLIB_LORAWAN_NONCES_BUF_SIZE] = {0};
    size_t noncesLen = session_load_nonces(noncesTemp, sizeof(noncesTemp));
    if (noncesLen > 0) {
        int16_t nState = node->setBufferNonces(noncesTemp);
        if (nState != RADIOLIB_ERR_NONE) {
            DEBUG_PRINT(F("[Session] RadioLib rejected saved nonces, code: "));
            DEBUG_PRINTLN(nState);
        }
    }

    // Load session from RTC (survives deep sleep only)
    uint8_t sessionTemp[RADIOLIB_LORAWAN_SESSION_BUF_SIZE] = {0};
    size_t sessionLen = 0;
    if (session_restore_rtc(sessionTemp, sizeof(sessionTemp), sessionLen)) {
        int16_t sState = node->setBufferSession(sessionTemp);
        if (sState != RADIOLIB_ERR_NONE) {
            DEBUG_PRINT(F("[Session] RadioLib rejected saved session, code: "));
            DEBUG_PRINTLN(sState);
        }
    }

    // --- Attempt OTAA activation (join or restore) ---
    DEBUG_PRINTLN(F("[LoRaWAN] Activating OTAA..."));
    state = node->activateOTAA();

    if (state == RADIOLIB_LORAWAN_SESSION_RESTORED) {
        DEBUG_PRINTLN(F("[LoRaWAN] Session restored from saved state!"));
        join_retry_count = 0;
    } else if (state == RADIOLIB_LORAWAN_NEW_SESSION) {
        DEBUG_PRINTLN(F("[LoRaWAN] New session - fresh join successful!"));
        join_retry_count = 0;
        batch_record_join_airtime();

        // Save the new nonces to NVS (they only change on join)
        uint8_t* noncesPtr = node->getBufferNonces();
        if (noncesPtr != nullptr) {
            session_save_nonces(noncesPtr, RADIOLIB_LORAWAN_NONCES_BUF_SIZE);
        }
    } else {
        DEBUG_PRINT(F("[LoRaWAN] Activation FAILED, code: "));
        DEBUG_PRINTLN(state);
        join_retry_count++;
        batch_record_join_airtime();

        // A sent JoinRequest advanced DevNonce even though no JoinAccept came
        // back. Save it before deep sleep wipes RAM, or every retry resends the
        // same DevNonce and the network server rejects them all.
        uint8_t* noncesPtr = node->getBufferNonces();
        if (noncesPtr != nullptr) {
            session_save_nonces(noncesPtr, RADIOLIB_LORAWAN_NONCES_BUF_SIZE);
            // RadioLib stores the field little-endian; this is the DevNonce the
            // next JoinRequest will carry, so it must rise across wakes.
            DEBUG_PRINT(F("[LoRaWAN] Next DevNonce: "));
            DEBUG_PRINTLN((uint16_t)(noncesPtr[RADIOLIB_LORAWAN_NONCES_DEV_NONCE]
                          | (noncesPtr[RADIOLIB_LORAWAN_NONCES_DEV_NONCE + 1] << 8)));
        }

        // The reading is stored. Retry at the next reading slot that has an
        // uplink due, not after 30 s: each JoinRequest costs airtime, and the
        // ledger counts it against the daily budget.
        DEBUG_PRINT(F("[LoRaWAN] Join attempt "));
        DEBUG_PRINT(join_retry_count);
        DEBUG_PRINTLN(F(" failed, retry at a later reading slot"));
        deep_sleep_with_timer(batch_seconds_to_next_slot());
        return;
    }
#endif // P2P_MODE (LoRaWAN join/restore is the #else deployment path)
}
#endif // BENCH_MODE

// PHASE 5: power the probe, measure resistance / indicated MC / temperature, apply
// the temperature correction, and re-read the battery for the payload. Results land
// in the file-scope last_* globals (including the two measurement quality flags).
void execute_phase_measurement() {
    // =====================================================================
    // PHASE 5: Sensor Measurement
    // =====================================================================
    DEBUG_PRINTLN(F("[Phase] Sensor Measurement"));
    esp_task_wdt_reset();

    // Power up moisture probe
    digitalWrite(MOISTURE_PROBE_POWER_PIN, HIGH);

    // --- Resistance Measurement ---
    bool adc_nonlinear = false;
    float R_ohms = read_wood_resistance_ohms(adc_nonlinear);
    uint8_t front_end = FRONT_END_DIVIDER;
#if USE_OSCILLATOR
    // Divider open or compressed: the wood may be on the oscillator input instead.
    if (adc_nonlinear) {
        float R_osc = 0.0f;
        if (read_oscillator_resistance_ohms(R_osc)) {
            R_ohms = R_osc;
            adc_nonlinear = false;
            front_end = FRONT_END_OSCILLATOR;
        } else {
            front_end = FRONT_END_NONE;
        }
    }
#endif
    last_front_end = front_end;
    last_adc_nonlinear = adc_nonlinear;
    last_R_kOhms = R_ohms / 1000.0f;
    DEBUG_PRINT(F("Wood Resistance: "));
    DEBUG_PRINT(last_R_kOhms);
    DEBUG_PRINTLN(F(" kOhms"));

    // The divider's valid range does not apply to oscillator readings.
    bool resistance_valid = (front_end == FRONT_END_OSCILLATOR) || is_resistance_in_valid_range(R_ohms);

    // --- Indicated Moisture Content ---
    WoodSpecies current_species;
    memcpy_P(&current_species, &species_data[selected_species_index], sizeof(WoodSpecies));
    last_mc_indicated = wood_mc::calculate_indicated_mc(R_ohms, current_species);
    DEBUG_PRINT(F("Indicated MC: "));
    DEBUG_PRINT(last_mc_indicated);
    DEBUG_PRINTLN(F(" %"));

    if (!resistance_valid) {
        DEBUG_PRINTLN(F("WARNING: MC may be unreliable (out-of-range resistance)."));
    }

    // --- Temperature ---
    bool wood_temp_fallback = false;
    last_wood_temp_c = read_wood_temperature(wood_temp_fallback);
    last_wood_temp_fallback = wood_temp_fallback;
    last_esp_temp_c = read_esp_temperature_celsius();
    DEBUG_PRINT(F("Wood Temp: ")); DEBUG_PRINT(last_wood_temp_c); DEBUG_PRINTLN(F(" C"));
    DEBUG_PRINT(F("ESP32 Temp: ")); DEBUG_PRINT(last_esp_temp_c); DEBUG_PRINTLN(F(" C"));

    // --- Temperature Correction ---
    #if ENABLE_TEMPERATURE_COMPENSATION == true
        float temp_correction = wood_mc::get_temperature_correction(last_mc_indicated, last_wood_temp_c);
        DEBUG_PRINT(F("Temp Correction: ")); DEBUG_PRINT(temp_correction); DEBUG_PRINTLN(F(" % MC"));
        last_mc_corrected = constrain(last_mc_indicated + temp_correction, 0.0f, 100.0f);
    #else
        last_mc_corrected = constrain(last_mc_indicated, 0.0f, 100.0f);
        DEBUG_PRINTLN(F("Temperature compensation disabled."));
    #endif
    DEBUG_PRINT(F("FINAL Corrected MC: ")); DEBUG_PRINT(last_mc_corrected); DEBUG_PRINTLN(F(" %"));

    // --- Battery Voltage (re-read for payload) ---
    #ifdef USE_AXP_POWER_MANAGEMENT
    if (pmic_initialized) {
        last_battery_v = pmic_batt_voltage();
        DEBUG_PRINT(F("Battery: ")); DEBUG_PRINT(last_battery_v); DEBUG_PRINTLN(F(" V"));
    }
    #endif

    // Power down moisture probe
    digitalWrite(MOISTURE_PROBE_POWER_PIN, LOW);
}

#ifdef BENCH_MODE
// One machine-readable line per reading for tools/bench_capture.py, printed
// whatever DEBUG_MODE is. Fields: BENCH, firmware, reading number since cold
// boot, resistance (kOhm), front end (FRONT_END_*), ADC nonlinear flag, MC on
// the firmware's selected species, species index, ESP32 temperature (C).
RTC_DATA_ATTR uint32_t bench_seq = 0;

void print_bench_line() {
    if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_UNDEFINED) bench_seq = 0;
    bench_seq++;
    Serial.print(F("BENCH,"));
    Serial.print(FIRMWARE_VERSION_MAJOR); Serial.print('.');
    Serial.print(FIRMWARE_VERSION_MINOR); Serial.print('.');
    Serial.print(FIRMWARE_VERSION_PATCH); Serial.print(',');
    Serial.print(bench_seq); Serial.print(',');
    Serial.print(last_R_kOhms, 3); Serial.print(',');
    Serial.print(last_front_end); Serial.print(',');
    Serial.print(last_adc_nonlinear ? 1 : 0); Serial.print(',');
    Serial.print(last_mc_indicated, 2); Serial.print(',');
    Serial.print(selected_species_index); Serial.print(',');
    Serial.println(last_esp_temp_c, 1);
    Serial.flush();
}
#endif

#ifdef P2P_MODE
// PHASE 6: build the Cayenne LPP payload from the measured last_* globals. Returns
// false (skip TX) when nothing qualified and the payload is empty.
bool execute_phase_build_payload() {
    // =====================================================================
    // PHASE 6: Build Payload
    // =====================================================================
    DEBUG_PRINTLN(F("[Phase] Build Payload"));
    lpp.reset();
    if (last_mc_corrected >= 0 && last_mc_corrected <= 100)
        lpp.addAnalogInput(LPP_CHANNEL_WOOD_MC, last_mc_corrected);
    // Only send wood temp when actually measured - never report the
    // fallback default as a measurement
    if (!last_wood_temp_fallback && last_wood_temp_c > -50 && last_wood_temp_c < 100)
        lpp.addTemperature(LPP_CHANNEL_WOOD_TEMP, last_wood_temp_c);
    if (last_battery_v > 0)
        lpp.addAnalogInput(LPP_CHANNEL_BATTERY_VOLTAGE, last_battery_v);
    // Always sent: 1 = corrected MC used DEFAULT_WOOD_TEMP_CELSIUS, not a
    // measured temp - lets downstream analysis filter affected readings
    lpp.addDigitalInput(LPP_CHANNEL_TEMP_FALLBACK, last_wood_temp_fallback ? 1 : 0);
    // Always sent: 1 = the ADC was past its linearity knee or saturated, so the
    // returned resistance is compressed (silent zone) and the MC is low-confidence.
    // Flagged on the ADC voltage, not the R value (see read_wood_resistance_ohms).
    lpp.addDigitalInput(LPP_CHANNEL_ADC_NONLINEAR, last_adc_nonlinear ? 1 : 0);
    // Always sent: which front end produced the reading (FRONT_END_*).
    lpp.addDigitalInput(LPP_CHANNEL_FRONT_END, last_front_end);
    // Raw resistance: paired with the quality flag so flagged readings can be
    // re-judged offline, and the main lever for dry-end analysis. Encoded as a
    // Generic Sensor (4-byte unsigned, integer kOhm) - NOT Analog Input, whose
    // signed x100 int16 wraps above 327.67 kOhm and would corrupt the entire
    // dry end (issue #20). Clamp first so the open-circuit sentinel ships as a
    // bounded over-range marker instead of an absurd 1e9.
    if (last_R_kOhms >= 0) {
        float r_tx = (last_R_kOhms > LPP_RESISTANCE_MAX_KOHMS)
                     ? LPP_RESISTANCE_MAX_KOHMS : last_R_kOhms;
        lpp.addGenericSensor(LPP_CHANNEL_RESISTANCE, r_tx);
    }

    // Optional debug channels (uncomment to include in payload)
    // if (last_mc_indicated >= 0)
    //     lpp.addAnalogInput(LPP_CHANNEL_INDICATED_MC, last_mc_indicated);
    // if (last_esp_temp_c > -50)
    //     lpp.addTemperature(LPP_CHANNEL_ESP_TEMP, last_esp_temp_c);

    if (lpp.getSize() == 0) {
        DEBUG_PRINTLN(F("No data to send. Skipping TX."));
        return false;
    }
    return true;
}

// PHASE 7: transmit — LoRaWAN uplink + downlink handling on the deployment path, or
// a raw P2P frame on the TEMPORARY bench path.
void execute_phase_uplink() {
        // === TEMPORARY P2P TRANSMIT - NOT LoRaWAN ============================
        // Wrap the freshly measured Cayenne LPP in the bench frame envelope and
        // send it raw to the Heltec receiver. No join, no downlink, no ACK.
        // Same payload bytes the LoRaWAN path sends, just a different carrier.
        // Remove with the rest of the P2P_MODE blocks once the gateway exists.
        DEBUG_PRINTLN(F("[Phase] P2P Transmit (TEMPORARY)"));
        esp_task_wdt_reset();

        uint8_t lppLen = lpp.getSize();
        if (lppLen > P2P_MAX_LPP) lppLen = P2P_MAX_LPP;
        uint8_t frame[P2P_HEADER_LEN + P2P_MAX_LPP];
        frame[0] = P2P_MAGIC_0;
        frame[1] = P2P_MAGIC_1;
        frame[2] = P2P_PROTO_VERSION;
        frame[3] = P2P_NODE_ID;
        frame[4] = lppLen;
        memcpy(frame + P2P_HEADER_LEN, lpp.getBuffer(), lppLen);

        int txResult = radio.transmit(frame, P2P_HEADER_LEN + lppLen);
        if (txResult == RADIOLIB_ERR_NONE) {
            DEBUG_PRINTLN(F("[TX] P2P frame sent"));
        } else {
            DEBUG_PRINT(F("[TX] P2P transmit FAILED, code: "));
            DEBUG_PRINTLN(txResult);
        }
    }
#endif // P2P_MODE

#ifdef BATCH_UPLINK
// =============================================================================
// BATCHED UPLINKS (LoRaWAN build; docs/uplink_profiles.md)
// =============================================================================

// Spreading factor of the fixed uplink data rate (EU868 and EU433 at 125 kHz).
static uint8_t batch_sf() {
    return (uint8_t)(12 - LORAWAN_UPLINK_DATARATE);
}

// Payload bytes for one uplink at the fixed data rate, minus room for MAC
// commands. Same limits on EU868 and EU433 (DR0-2: 51 B, DR3: 115 B, DR4-5: 242 B).
static size_t batch_cap() {
    static const uint8_t max_payload[6] = {51, 51, 51, 115, 242, 242};
    uint8_t dr = LORAWAN_UPLINK_DATARATE > 5 ? 5 : LORAWAN_UPLINK_DATARATE;
    return max_payload[dr] - BATCH_FOPTS_RESERVE;
}

static size_t batch_per_uplink() {
    uint32_t n = (uint32_t)DAY_UPLINK_INTERVAL_MIN * 60 / current_interval_seconds;
    return n == 0 ? 1 : n;
}

// Store this wake's reading in the RTC ring.
void batch_store_reading() {
    // MC is invalid when the resistance was (indicated MC < 0); the corrected
    // value is clamped to 0..100 and would hide that.
    float mc = last_mc_indicated < 0 ? -1.0f : last_mc_corrected;
    ub::Rec r = ub::make_rec(last_R_kOhms * 1000.0f, mc, !last_wood_temp_fallback,
                             last_wood_temp_c, last_wood_temp_fallback,
                             last_adc_nonlinear, last_front_end);
    batch_ring[batch_total % BATCH_RING] = r;
    batch_total++;
    DEBUG_PRINT(F("[Batch] Reading #"));
    DEBUG_PRINT(batch_total - 1);
    DEBUG_PRINT(F(" stored, unsent "));
    uint32_t oldest = ub::ring_oldest(BATCH_RING, batch_total);
    DEBUG_PRINTLN(batch_total - (batch_sent > oldest ? batch_sent : oldest));
}

// Advance the reading schedule by one interval. Slots run on the RTC clock, so
// a measurement that took minutes does not push later readings back.
void batch_schedule_next(uint32_t interval_s) {
    time_t now = time(nullptr);
    if (batch_next_slot == 0 || batch_next_slot + (time_t)interval_s <= now + 10) {
        batch_next_slot = now + interval_s;     // first wake, or slots were missed
    } else {
        batch_next_slot += interval_s;
    }
}

uint32_t batch_seconds_to_next_slot() {
    time_t d = batch_next_slot - time(nullptr);
    return d < 10 ? 10 : (uint32_t)d;
}

// Log a JoinRequest's airtime in the 24 h ledger (it counts for fair use).
void batch_record_join_airtime() {
    uint32_t ms = node ? (uint32_t)node->getLastToA() : 0;
    if (ms == 0) ms = ub::airtime_ms(23, batch_sf());
    ub::ledger_add(batch_ledger, (uint32_t)time(nullptr), ms);
}

// Decide whether this wake sends, and pick the readings (batch_pick).
bool batch_uplink_due(bool cold_boot) {
    time_t now = time(nullptr);
    struct tm lt;
    localtime_r(&now, &lt);
    bool day = lt.tm_hour >= DAY_START_HOUR && lt.tm_hour < DAY_END_HOUR;
    bool first_day_wake = batch_clock_synced && day && lt.tm_yday != batch_day_done_yday;

    uint32_t oldest = ub::ring_oldest(BATCH_RING, batch_total);
    uint32_t unsent = batch_total - (batch_sent > oldest ? batch_sent : oldest);
    bool full = ub::batch_full(batch_ring, BATCH_RING, batch_total, batch_sent,
                               batch_cap(), batch_scratch);
    // After a cold boot, send at once: it proves the link and syncs the clock.
    bool due = !batch_first_uplink_done ||
               ub::uplink_due(batch_clock_synced, lt.tm_hour, DAY_START_HOUR, DAY_END_HOUR,
                              first_day_wake, unsent, batch_per_uplink(), full);
    if (!due) {
        DEBUG_PRINTLN(F("[Batch] No uplink due"));
        return false;
    }

    batch_pick = ub::pick_batch(batch_ring, BATCH_RING, batch_total, batch_sent,
                                UPLINK_REPEAT ? batch_per_uplink() : 0, batch_cap(),
                                batch_scratch);
    size_t len = ub::encoded_size(batch_scratch, batch_pick.count);
    // Planned airtime: the payload with full FOpts, plus a JoinRequest when
    // there is no session to restore (cold boot or after a failed join).
    uint32_t planned = ub::airtime_ms(len + 13 + BATCH_FOPTS_RESERVE, batch_sf());
    if (cold_boot || join_retry_count > 0) planned += ub::airtime_ms(23, batch_sf());
    uint32_t used = ub::ledger_used_ms(batch_ledger, (uint32_t)now);
    if (!ub::ledger_allows(batch_ledger, (uint32_t)now, planned, FAIR_USE_AIRTIME_MS_PER_DAY)) {
        DEBUG_PRINT(F("[Batch] Fair use: "));
        DEBUG_PRINT(used);
        DEBUG_PRINT(F(" ms used in 24 h, "));
        DEBUG_PRINT(planned);
        DEBUG_PRINTLN(F(" ms planned. Uplink deferred."));
        return false;
    }
    DEBUG_PRINT(F("[Batch] Uplink due: "));
    DEBUG_PRINT(batch_pick.count);
    DEBUG_PRINT(F(" readings, "));
    DEBUG_PRINT(len);
    DEBUG_PRINT(F(" B, airtime used in 24 h "));
    DEBUG_PRINT(used);
    DEBUG_PRINTLN(F(" ms"));
    return true;
}

// Apply a DeviceTimeAns from the last downlink, if there was one.
static void batch_apply_device_time() {
    uint32_t ts = 0;
    uint16_t ms = 0;
    if (node->getMacDeviceTimeAns(&ts, &ms, true) != RADIOLIB_ERR_NONE || ts == 0) return;
    time_t before = time(nullptr);
    struct timeval tv = {(time_t)ts, (suseconds_t)ms * 1000};
    settimeofday(&tv, nullptr);
    int64_t delta = (int64_t)ts - (int64_t)before;
    // Keep the ledger window and the reading schedule on the same clock.
    ub::ledger_shift(batch_ledger, delta);
    batch_next_slot += (time_t)delta;
    batch_clock_synced = true;
    batch_last_sync = (time_t)ts;
    struct tm lt;
    time_t now = (time_t)ts;
    localtime_r(&now, &lt);
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &lt);
    DEBUG_PRINT(F("[Time] Synced from network: "));
    DEBUG_PRINT(buf);
    DEBUG_PRINT(F(" local, clock moved "));
    DEBUG_PRINT((int32_t)delta);
    DEBUG_PRINTLN(F(" s"));
}

// PHASE 7: LoRaWAN uplink of the picked readings, downlink handling, time sync.
void batch_send() {
    DEBUG_PRINTLN(F("[Phase] LoRaWAN Uplink"));
    esp_task_wdt_reset();

    uint8_t payload[256];
    size_t cap = batch_cap();
    size_t node_cap = node->getMaxPayloadLen();
    if (node_cap > BATCH_FOPTS_RESERVE && node_cap - BATCH_FOPTS_RESERVE < cap) {
        cap = node_cap - BATCH_FOPTS_RESERVE;
        batch_pick = ub::pick_batch(batch_ring, BATCH_RING, batch_total, batch_sent,
                                    UPLINK_REPEAT ? batch_per_uplink() : 0, cap, batch_scratch);
    }
    uint32_t newest = batch_pick.first + batch_pick.count - 1;
    uint32_t lag = batch_total - 1 - newest;
    uint32_t interval_min = current_interval_seconds / 60;
    size_t len = ub::encode(batch_scratch, batch_pick.count, ub::encode_battery(last_battery_v),
                            (uint8_t)(interval_min > 255 ? 255 : interval_min),
                            (uint8_t)newest, (uint8_t)(lag > 255 ? 255 : lag), payload, cap);
    if (len == 0) {
        DEBUG_PRINTLN(F("[Batch] Nothing to send."));
        return;
    }

    // Ask for the network time once a day (and until the first answer).
    time_t now = time(nullptr);
    if (!batch_clock_synced || now - batch_last_sync > 86400) {
        node->sendMacCommandReq(RADIOLIB_LORAWAN_MAC_DEVICE_TIME);
    }

    // Fixed data rate, ADR off (LORAWAN_UPLINK_DATARATE in config.h). Set
    // before every uplink so a restored session cannot carry another rate.
    node->setADR(false);
    node->setDatarate(LORAWAN_UPLINK_DATARATE);

    uint8_t downlinkPayload[256];
    size_t downlinkLen = sizeof(downlinkPayload);
    LoRaWANEvent_t evUp = {};             // filled by RadioLib with what it sent
    int txResult = node->sendReceive(payload, len, ub::UB_FPORT,
                                     downlinkPayload, &downlinkLen, false, &evUp);

    if (txResult >= 0) {
        ub::ledger_add(batch_ledger, (uint32_t)now, (uint32_t)node->getLastToA());
        batch_sent = batch_pick.sent;
        batch_first_uplink_done = true;
        DEBUG_PRINT(F("[TX] Uplink successful: readings #"));
        DEBUG_PRINT(batch_pick.first);
        DEBUG_PRINT(F("-#"));
        DEBUG_PRINT(newest);
        DEBUG_PRINT(F(", "));
        DEBUG_PRINT(len);
        DEBUG_PRINT(F(" B, ToA "));
        DEBUG_PRINT((uint32_t)node->getLastToA());
        DEBUG_PRINTLN(F(" ms"));
        // RadioLib's own record of the uplink, to compare with what the
        // network server saw (or did not see) for the same FCnt.
        DEBUG_PRINT(F("[TX] DR "));
        DEBUG_PRINT(evUp.datarate);
        DEBUG_PRINT(F(", "));
        DEBUG_PRINT(String(evUp.freq, 3));
        DEBUG_PRINT(F(" MHz, "));
        DEBUG_PRINT(evUp.power);
        DEBUG_PRINT(F(" dBm, FCnt "));
        DEBUG_PRINTLN(evUp.fCnt);

        batch_apply_device_time();
        if (batch_clock_synced) {
            time_t t = time(nullptr);
            struct tm lt;
            localtime_r(&t, &lt);
            if (lt.tm_hour >= DAY_START_HOUR && lt.tm_hour < DAY_END_HOUR)
                batch_day_done_yday = (int16_t)lt.tm_yday;
        }

        if (txResult > 0 && downlinkLen > 0) {
            DEBUG_PRINT(F("[RX] Downlink on fPort "));
            DEBUG_PRINT(txResult);
            DEBUG_PRINT(F(", "));
            DEBUG_PRINT(downlinkLen);
            DEBUG_PRINTLN(F(" bytes"));
            process_downlink(downlinkPayload, downlinkLen);
        }

        // Save session after successful TX (frame counters updated)
        uint8_t* sessionPtr = node->getBufferSession();
        if (sessionPtr != nullptr) {
            session_save_rtc(sessionPtr, RADIOLIB_LORAWAN_SESSION_BUF_SIZE);
        }
        // Also save nonces in case they were updated
        uint8_t* noncesPtr2 = node->getBufferNonces();
        if (noncesPtr2 != nullptr) {
            session_save_nonces(noncesPtr2, RADIOLIB_LORAWAN_NONCES_BUF_SIZE);
        }
    } else {
        DEBUG_PRINT(F("[TX] Uplink FAILED, code: "));
        DEBUG_PRINTLN(txResult);

        // On TX failure, still save session to preserve frame counter
        uint8_t* sessionPtr = node->getBufferSession();
        if (sessionPtr != nullptr) {
            session_save_rtc(sessionPtr, RADIOLIB_LORAWAN_SESSION_BUF_SIZE);
        }
    }
}
#endif // BATCH_UPLINK

// =============================================================================
// LOOP - Not used (everything runs in setup, then deep sleep)
// =============================================================================
// RadioLib uses a synchronous/blocking API. The entire measure-send-sleep cycle
// runs in setup(). After deep sleep, the ESP32 restarts and setup() runs again.
void loop() {
    // Should never reach here. If it does, sleep immediately.
    DEBUG_PRINTLN(F("[WARN] Entered loop() unexpectedly. Sleeping..."));
    deep_sleep_with_timer(NORMAL_SEND_INTERVAL_SECONDS);
}

// =============================================================================
// DOWNLINK COMMAND PROCESSING
// =============================================================================
void process_downlink(uint8_t *data, uint8_t len) {
    if (len < 1) return;

    uint8_t cmd = data[0];
    switch (cmd) {
        case DOWNLINK_CMD_SET_INTERVAL:
            if (len >= 3) {
                uint16_t interval_minutes = (data[1] << 8) | data[2];
                if (interval_minutes >= 1 && interval_minutes <= 1440) {
                    current_interval_seconds = (uint32_t)interval_minutes * 60;
                    Preferences prefs;
                    prefs.begin("app_config", false);
                    prefs.putUInt("interval", current_interval_seconds);
                    prefs.end();
                    DEBUG_PRINT(F("  [DL] Interval set to "));
                    DEBUG_PRINT(interval_minutes);
                    DEBUG_PRINTLN(F(" minutes"));
                } else {
                    DEBUG_PRINTLN(F("  [DL] Invalid interval value"));
                }
            }
            break;

        case DOWNLINK_CMD_SET_SPECIES:
            if (len >= 2) {
                uint8_t species_idx = data[1];
                if (species_idx < NUM_WOOD_SPECIES) {
                    selected_species_index = species_idx;
                    Preferences prefs;
                    prefs.begin("app_config", false);
                    prefs.putUChar("species", selected_species_index);
                    prefs.end();
                    DEBUG_PRINT(F("  [DL] Species changed to index "));
                    DEBUG_PRINTLN(species_idx);
                } else {
                    DEBUG_PRINTLN(F("  [DL] Invalid species index"));
                }
            }
            break;

        case DOWNLINK_CMD_FORCE_REJOIN:
            DEBUG_PRINTLN(F("  [DL] Force rejoin requested"));
            session_invalidate();
            join_retry_count = 0;
            break;

        case DOWNLINK_CMD_SET_TX_POWER:
            if (len >= 2) {
                DEBUG_PRINT(F("  [DL] TX power index: "));
                DEBUG_PRINTLN(data[1]);
                // RadioLib can set TX power via node->setTxPower(data[1])
                // but ADR typically manages this. Left for future use.
            }
            break;

        case DOWNLINK_CMD_SET_REGION:
            if (len >= 2 && data[1] <= 1) {
                Preferences prefs;
                prefs.begin(NVS_NAMESPACE, false);
                prefs.putUChar(NVS_KEY_REGION, data[1]);
                prefs.end();
                DEBUG_PRINT(F("  [DL] Region -> "));
                DEBUG_PRINTLN(data[1] == 1 ? "EU433" : "EU868");
                // Force rejoin so the new region takes effect on next boot
                session_invalidate();
                join_retry_count = 0;
            } else {
                DEBUG_PRINTLN(F("  [DL] Invalid region (0=EU868, 1=EU433)"));
            }
            break;

        default:
            DEBUG_PRINT(F("  [DL] Unknown command: 0x"));
            if (cmd < 16) Serial.print('0');
            Serial.println(cmd, HEX);
            break;
    }
}

// =============================================================================
// BATTERY-AWARE SLEEP INTERVAL
// =============================================================================
uint32_t calculate_sleep_interval() {
#ifdef BENCH_MODE
    // Lab bench cadence: a fresh reading every BENCH_INTERVAL_SECONDS. No
    // radio, so no fair-use floor and no battery multipliers.
    return BENCH_INTERVAL_SECONDS;
#endif
#ifdef P2P_MODE
    // TEMPORARY demo cadence: the P2P bench build transmits every
    // P2P_DEMO_INTERVAL_SECONDS so a live demo shows fresh wood-MC readings
    // instead of one per hour. Bypasses the deployment interval and the
    // battery multipliers on purpose. Remove with the rest of the P2P_MODE
    // blocks once the gateway exists.
    return P2P_DEMO_INTERVAL_SECONDS;
#endif

    uint32_t interval = current_interval_seconds;

    #ifdef USE_AXP_POWER_MANAGEMENT
    bool usb_present = pmic_usb_present();
    if (!usb_present && last_battery_v > 0) {
        if (last_battery_v < CRITICAL_BATTERY_THRESHOLD_V) {
            interval *= CRITICAL_BATTERY_SLEEP_MULTIPLIER;
            DEBUG_PRINT(F("[Battery] CRITICAL ("));
            DEBUG_PRINT(last_battery_v);
            DEBUG_PRINT(F("V). Sleep x"));
            DEBUG_PRINTLN(CRITICAL_BATTERY_SLEEP_MULTIPLIER);
        } else if (last_battery_v < LOW_BATTERY_THRESHOLD_V) {
            interval *= LOW_BATTERY_SLEEP_MULTIPLIER;
            DEBUG_PRINT(F("[Battery] LOW ("));
            DEBUG_PRINT(last_battery_v);
            DEBUG_PRINT(F("V). Sleep x"));
            DEBUG_PRINTLN(LOW_BATTERY_SLEEP_MULTIPLIER);
        }
    }
    #endif

    // TTN fair use is enforced per uplink by the 24 h airtime ledger
    // (batch_uplink_due), not by stretching the interval.

    return interval;
}

// =============================================================================
// HARDWARE SETUP & UTILITY FUNCTIONS
// =============================================================================

#ifdef USE_AXP_POWER_MANAGEMENT
// Detect the PMIC (AXP192 on T-Beam v1.1, AXP2101 on v1.2), power the LoRa
// rail, cut GPS power, and configure the charger.
void setup_axp() {
    DEBUG_PRINTLN(F("Init PMIC (AXP192/AXP2101)..."));

    // --- AXP192 (T-Beam v1.1) ---
    PMU192 = new XPowersAXP192();
    if (PMU192 && PMU192->init(Wire, 21, 22, AXP192_SLAVE_ADDRESS)) {
        DEBUG_PRINTLN(F("PMIC: AXP192 (T-Beam v1.1) initialized OK."));
        pmic_initialized = true;

        PMU192->enableLDO2();    // LoRa radio power
        PMU192->disableLDO3();   // GPS off - saves ~50mA
        PMU192->enableDC1();     // ESP32 core power
        PMU192->clearIrqStatus();
        PMU192->setChargeTargetVoltage(XPOWERS_AXP192_CHG_VOL_4V2);
        PMU192->setChargerConstantCurr(XPOWERS_AXP192_CHG_CUR_100MA);
        return;
    }
    delete PMU192;
    PMU192 = nullptr;

    // --- AXP2101 (T-Beam v1.2) ---
    PMU2101 = new XPowersAXP2101();
    if (PMU2101 && PMU2101->init(Wire, 21, 22, AXP2101_SLAVE_ADDRESS)) {
        DEBUG_PRINTLN(F("PMIC: AXP2101 (T-Beam v1.2) initialized OK."));
        pmic_initialized = true;

        PMU2101->setALDO2Voltage(3300);  // LoRa radio power (3.3V for SX1262)
        PMU2101->enableALDO2();
        PMU2101->disableALDO3(); // GPS off
        PMU2101->enableDC1();    // ESP32 core power
        PMU2101->clearIrqStatus();
        PMU2101->setChargeTargetVoltage(XPOWERS_AXP2101_CHG_VOL_4V2);
        PMU2101->setChargerConstantCurr(XPOWERS_AXP2101_CHG_CUR_100MA);
        return;
    }
    delete PMU2101;
    PMU2101 = nullptr;

    DEBUG_PRINTLN(F("PMIC init failed! (no AXP192/AXP2101 found)"));
    pmic_initialized = false;
}

/**
 * Battery voltage in volts from whichever PMIC was detected (-1 if none).
 */
float pmic_batt_voltage() {
    if (PMU192)  return PMU192->getBattVoltage() / 1000.0f;
    if (PMU2101) return PMU2101->getBattVoltage() / 1000.0f;
    return -1.0f;
}

/**
 * USB (VBUS) presence from whichever PMIC was detected (false if none).
 */
bool pmic_usb_present() {
    if (PMU192)  return PMU192->isVbusIn();
    if (PMU2101) return PMU2101->isVbusIn();
    return false;
}
#endif

void deep_sleep_with_timer(uint32_t seconds) {
    esp_sleep_enable_timer_wakeup(seconds * 1000000ULL);
    DEBUG_PRINTLN(F("Entering deep sleep..."));
    Serial.flush();
    esp_deep_sleep_start();
}

void print_wakeup_reason() {
    esp_sleep_wakeup_cause_t r = esp_sleep_get_wakeup_cause();
    switch (r) {
        case ESP_SLEEP_WAKEUP_TIMER:
            DEBUG_PRINTLN(F("Wake reason: Timer"));
            break;
        default:
            DEBUG_PRINT(F("Wake reason: Other ("));
            DEBUG_PRINT(r);
            DEBUG_PRINTLN(F(")"));
            break;
    }
}
