#include <Arduino.h>

#include <avr/sleep.h>
#include <avr/power.h>
#include <avr/wdt.h>

#include "Sound.h"
#include "ACS712.h"
#include "BatteryCharger.h"

#define DEBUG_EN_PIN        9       // For board ver. 1.0 -> 7
#define BUILD_IN_LED_PIN    13
#define BUZZER_PIN          10
#define LOAD_OUT_PIN        11
#define CHARGER_PIN         4       // For board ver. 1.0 -> 12
#define BUTTON_PIN          2
#define WAKEUP_PIN          3
#define ACS_SENSOR_PIN      A1
#define VOLTAGE_SENSOR_PIN  A0

#define MCU_SUPPLY_VOLTAGE              5.15f   // Manually measured value
#define ADC_RESOLUTION                  1023.0f

#define VOLTAGE_READ_COUNT              4
#define MIN_CURRENT_THRESHOLD_VALUE     0.1f
#define CURRENT_CORRECTION_COEFFICIENT  0.2f
#define CURRENT_OVERLOAD_TIMEOUT_MS     5000
#define MAX_SEQUENTIAL_OVERLOAD_COUNT   4
#define LOW_BATTERY_SIGNAL_COUNT        5

#define CURRENT_READ_CYCLES           50
#define MAX_LOAD_CURRENT              2
#define MIN_BATTERY_VOLTAGE           (getBatteryMinVoltage(BATTERY_TYPE) + 0.1f)
#define BATTERY_RECOVERY_VOLTAGE      getBatteryRecoveryVoltage(BATTERY_TYPE)

typedef enum ControllerState{
    STATE_OK = 0,
    STATE_BATTERY_LOW,
    STATE_CURRENT_OVERLOAD,
    STATE_FATAL_ERROR,  // Short circuit in a load etc. Cannot recover
} ControllerState;

typedef enum ControllerMode {
    MODE_UPS,   // Output always ON by default
    MODE_SWITCH // Output on/off depending on button switch
} ControllerMode;

/*
 * Two resistors divider of 30K and 7.5K
 *
 * Vbat     Vin      GND
 *  |        |        |
 *  +--[R1]--+--[R2]--+
 *
 *  R1 = 30kOhms
 *  R2 = 7.5kOhms
*/
static constexpr float R1 = 30000;
static constexpr float R2 = 7500;
static constexpr float correctionFactor = 0.2f;

static ControllerState state = STATE_OK;
static ControllerMode mode = MODE_SWITCH;
static constexpr BatteryType BATTERY_TYPE = LI_ION_3S_BATTERY;

static volatile boolean isLoadEnabled = false;
static float batteryVoltage = 0.0f;
static float loadCurrent = 0.0f;

//  Arduino NANO has 5.0 volt with a max ADC value of 1023 steps
//  ACS712 30A uses 66mV per A
static ACS712 ACS712_CURRENT_SENSOR(ACS_SENSOR_PIN, MCU_SUPPLY_VOLTAGE, ADC_RESOLUTION, 66);
//static OneButton onOffOutputButton(BUTTON_PIN);

static uint8_t errorSignalCounter = 0;
static uint64_t loadDisableTimeoutMs = 0;
static uint8_t sequentialOverloadCount = 0;
static uint64_t sequentialOverloadMs = 0;
static uint64_t loadEnabledTimeoutMs = 0;

static void handleBatteryVoltage();
static void handleLoadCurrent();
static void handleControllerState();

static float getPowerSupplyVoltage(uint16_t samplingCount);
static void handleBatteryCharger();
static float getLoadAmps(ACS712 acs);

static void ledToggle();
static bool isDebugEnabled();
static void outputRelayOn();
static void outputRelayOff();

static void setupWatchdog();
static void enterDeepSleepMode();

ISR(WDT_vect) {
    if (state != STATE_OK) {
        ledToggle();    // blink only when the battery is low or some other error
    }
}

static void buttonInterruptHandler() {
    if (isLoadEnabled) {
        outputRelayOff();
        loadEnabledTimeoutMs = 0;

    } else if (state == STATE_OK && !isLoadEnabled) {
        outputRelayOn();
        loadEnabledTimeoutMs = millis();
        wdt_disable();
    }
    while (digitalRead(BUTTON_PIN) == LOW);
}

void setup() {
    Serial.begin(9600);
    pinMode(BUILD_IN_LED_PIN, OUTPUT);
    pinMode(LOAD_OUT_PIN, OUTPUT);
    pinMode(BUZZER_PIN, OUTPUT);
    pinMode(CHARGER_PIN, OUTPUT);
    pinMode(DEBUG_EN_PIN, INPUT_PULLUP);
    pinMode(VOLTAGE_SENSOR_PIN, INPUT);
    pinMode(WAKEUP_PIN, INPUT);

    outputRelayOff();// disable outputs at startup

    Serial.print("ACS712_LIB_VERSION: ");
    Serial.println(ACS712_LIB_VERSION);
    delay(100);

    ACS712_CURRENT_SENSOR.autoMidPointDC(10);
    ACS712_CURRENT_SENSOR.incMidPoint();
    ACS712_CURRENT_SENSOR.incMidPoint();
    ACS712_CURRENT_SENSOR.suppressNoise(true);

    Serial.print("ACS MidPoint= ");
    Serial.println(ACS712_CURRENT_SENSOR.getMidPoint());

    mode = digitalRead(BUTTON_PIN) == LOW ? MODE_UPS : MODE_SWITCH; // If button jumper is set, then enable UPS mode from startup
    if (mode == MODE_SWITCH) {
        attachInterrupt(digitalPinToInterrupt(BUTTON_PIN), buttonInterruptHandler, LOW);
    }
    // stabilize values
    ACS712_CURRENT_SENSOR.mA_DC(150);
    getPowerSupplyVoltage(100);
    playStartupSound(BUZZER_PIN);
}

void loop() {
    handleBatteryVoltage();
    handleBatteryCharger();
    handleLoadCurrent();
    handleControllerState();

    if (isDebugEnabled()) {
        Serial.print(" | Amps= ");
        Serial.print(loadCurrent, 3);
        Serial.println();
        delay(1000);
        return;
    }

    if (state == STATE_OK && mode == MODE_SWITCH && isLoadEnabled && ((millis() - loadEnabledTimeoutMs) >= MINUTES_TO_MS_DELAY(30))) {
        buttonInterruptHandler();   // turn off output relay by timeout
    }

    if (state == STATE_OK && mode == MODE_SWITCH && !isLoadEnabled) {
        setupWatchdog();    // Relay switched off, then go to sleep. Wake up each 4s to check battery and charger state
        enterDeepSleepMode();
    }
    delay(25);
}

static void handleBatteryVoltage() {
    batteryVoltage = getPowerSupplyVoltage(VOLTAGE_READ_COUNT);
    if (batteryVoltage < MIN_BATTERY_VOLTAGE) {
        state = STATE_BATTERY_LOW;
        outputRelayOff();
    }
}

static void handleLoadCurrent() {
    if (state != STATE_OK || (mode == MODE_SWITCH && !isLoadEnabled)) {
        loadCurrent = 0.0f;
        return;
    }

    if (mode == MODE_UPS && !isLoadEnabled) {
        outputRelayOn();
    }

    loadCurrent = getLoadAmps(ACS712_CURRENT_SENSOR);
    if (loadCurrent > MAX_LOAD_CURRENT) {
        outputRelayOff();
        state = STATE_CURRENT_OVERLOAD;
        sequentialOverloadCount++;
        loadDisableTimeoutMs = millis();
    }
}

static void handleControllerState() {
    if (state == STATE_OK || state == STATE_FATAL_ERROR) return;

    uint64_t currentMillis = millis();
    if (state == STATE_BATTERY_LOW && (batteryVoltage < BATTERY_RECOVERY_VOLTAGE)) { // battery charge should be at least 10% to recover
        while (errorSignalCounter < LOW_BATTERY_SIGNAL_COUNT) { // sound only one cycle, do not be annoying
            lowBatterySound(BUZZER_PIN);
            errorSignalCounter++;
            delay(1000);
        }

        setupWatchdog();
        enterDeepSleepMode();
        return;
    }

    if (state == STATE_CURRENT_OVERLOAD && ((currentMillis - loadDisableTimeoutMs) < CURRENT_OVERLOAD_TIMEOUT_MS)) {
        currentTooHighSound(BUZZER_PIN);
        ledToggle();

        if ((currentMillis - sequentialOverloadMs) > (CURRENT_OVERLOAD_TIMEOUT_MS * MAX_SEQUENTIAL_OVERLOAD_COUNT)) {
            sequentialOverloadCount = 0;    // reset counter if overloads are not in time frame
            sequentialOverloadMs = 0;
        }

        if (sequentialOverloadCount >= MAX_SEQUENTIAL_OVERLOAD_COUNT) {
            fatalErrorSound(BUZZER_PIN);
            state = STATE_FATAL_ERROR; // too many sequential overloads, looks like a short circuit
            wdt_disable();
            digitalWrite(BUILD_IN_LED_PIN, HIGH);   // show error constantly
            enterDeepSleepMode();
            return;
        }
        sequentialOverloadMs = currentMillis;
        return;
    }

    state = STATE_OK;
    wdt_disable();
    systemUpSound(BUZZER_PIN);
    digitalWrite(BUILD_IN_LED_PIN, LOW);
    loadDisableTimeoutMs = 0;
    errorSignalCounter = 0;
}

static float getPowerSupplyVoltage(uint16_t samplingCount) {
    float accumulatedValue = 0;
    for (uint16_t i = 0; i < samplingCount; i++) {
        float adcValue = analogRead(VOLTAGE_SENSOR_PIN);
        float outVoltage = (adcValue * MCU_SUPPLY_VOLTAGE) / ADC_RESOLUTION;
        float dividerVoltage = outVoltage / (R2 / (R1 + R2));
        accumulatedValue += (dividerVoltage - correctionFactor);
        delay(10); // Sampling delay
    }
    return accumulatedValue / samplingCount;
}

static void handleBatteryCharger() {
    if (BATTERY_TYPE == SEALED_LEAD_ACID_BATTERY) {
        SlaBatteryCharger *batteryCharger = handleSlaBatteryCharger(CHARGER_PIN, batteryVoltage);
        if (isDebugEnabled()) {
            Serial.print("Battery V= ");
            Serial.println(batteryVoltage, 3);
            Serial.print(" | SLA Mode: ");
            Serial.print(batteryCharger->chargeState == SLA_CHARGE_MAIN ? "MAIN" : "FLOAT");
            Serial.print(" | PWM: ");
            Serial.println(batteryCharger->pwmValue);
        }

    } else if (BATTERY_TYPE == LI_ION_3S_BATTERY) {
        LiIonBatteryCharger *batteryCharger = handleLiIon3SBatteryCharger(CHARGER_PIN, batteryVoltage);
        if (isDebugEnabled()) {
            Serial.print("Battery V= ");
            Serial.println(batteryVoltage, 3);
            Serial.print(" | Li-Ion 3S Charger: ");
            Serial.print(batteryCharger->allowCharge ? "ON" : "OFF");
        }
    }
}

static float getLoadAmps(ACS712 acs) {
    float amps = abs((acs.mA_DC(10) / 1000) + CURRENT_CORRECTION_COEFFICIENT);
    return (amps > MIN_CURRENT_THRESHOLD_VALUE) ? amps : 0.0f;
}

static void ledToggle() {
    digitalWrite(BUILD_IN_LED_PIN, !digitalRead(BUILD_IN_LED_PIN));
}

static bool isDebugEnabled() {
    return digitalRead(DEBUG_EN_PIN) == LOW;     // check that debug jumper is set to GND
}

static void outputRelayOn() {
    digitalWrite(LOAD_OUT_PIN, LOW);
    isLoadEnabled = true;
}

static void outputRelayOff() {
    digitalWrite(LOAD_OUT_PIN, HIGH);
    isLoadEnabled = false;
}

static void setupWatchdog() {
    cli();
    wdt_reset();
    MCUSR &= ~(1 << WDRF);
    WDTCSR |= (1 << WDCE) | (1 << WDE);
    WDTCSR = (1 << WDIE) | (1 << WDP3); // 4 seconds delay
    sei();
}


static void enterDeepSleepMode() {
    delay(10);                   // Short delay before entering sleep mode
    set_sleep_mode(SLEEP_MODE_PWR_DOWN);
    sleep_enable();                  // Enable sleep safety bit
    power_adc_disable();

    sleep_cpu();                     // MCU goes to sleep here

    sleep_disable();                 // First thing to do after waking up
    power_all_enable();
}