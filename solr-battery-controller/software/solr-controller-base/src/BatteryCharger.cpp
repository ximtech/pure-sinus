#include "BatteryCharger.h"

#define CHARGER_DELAY_MS 50

#define SLA_FLOATING_VOLTAGE  13.7f
#define SLA_RECONNECT_VOLTAGE 12.6
#define LI_ION_3S_VOLTAGE_AT_85_PERCENT (12.33f)
#define LI_ION_3S_VOLTAGE_AT_50_PERCENT (11.8f)

static SlaBatteryCharger slaBattery = {};
static LiIonBatteryCharger liIonBattery = {.allowCharge = true};

SlaBatteryCharger *handleSlaBatteryCharger(uint8_t chargerSwitchPin, float batteryVoltage) {
    if (millis() - slaBattery.previousCheckMs < CHARGER_DELAY_MS) {
        return &slaBattery;
    }

    if (slaBattery.chargeState == SLA_CHARGE_MAIN) {
        slaBattery.pwmValue = 255;

        // when battery fully charged, starting 1-hour timer and wait until battery fully saturated
        if (batteryVoltage >= getBatteryMaxVoltage(SEALED_LEAD_ACID_BATTERY)) {
            if (slaBattery.maxVoltageChargeMs == 0) {
                slaBattery.maxVoltageChargeMs = millis();
            }

            if ((millis() - slaBattery.maxVoltageChargeMs) > MINUTES_TO_MS_DELAY(60)) {
                slaBattery.chargeState = SLA_CHARGE_HOLD_FLOAT;
            }
        } else {
            slaBattery.maxVoltageChargeMs = 0;  // voltage dropped, reset timer
        }


    } else if (slaBattery.chargeState == SLA_CHARGE_HOLD_FLOAT) {   // holding voltage at 13.7V, changing PWM value

        if (batteryVoltage < SLA_FLOATING_VOLTAGE && slaBattery.pwmValue < 255) {
            slaBattery.pwmValue++;
        }

        if (batteryVoltage > SLA_FLOATING_VOLTAGE && slaBattery.pwmValue > 0) {
            slaBattery.pwmValue--;
        }

        if (batteryVoltage < SLA_RECONNECT_VOLTAGE) {
            slaBattery.chargeState = SLA_CHARGE_MAIN;
            slaBattery.maxVoltageChargeMs = 0;
        }
    }

    analogWrite(chargerSwitchPin, slaBattery.pwmValue);
    slaBattery.previousCheckMs = millis();
    return &slaBattery;
}

LiIonBatteryCharger *handleLiIon3SBatteryCharger(uint8_t chargerSwitchPin, float batteryVoltage) {
    if (batteryVoltage >= LI_ION_3S_VOLTAGE_AT_85_PERCENT ) {
        liIonBattery.allowCharge = false; // Battery is about 85% or more, for battery longer life disable charger

    } else if (batteryVoltage <= LI_ION_3S_VOLTAGE_AT_50_PERCENT) {
        liIonBattery.allowCharge = true;    // Battery discharged for about 50%, start charging
    }
    digitalWrite(chargerSwitchPin, liIonBattery.allowCharge ? HIGH : LOW);
    return &liIonBattery;
}

const char * getBatteryName(BatteryType battery) {
    switch (battery) {
        #define X(ENUM, MAX_V, MIN_V, RECOVERY_V) \
            case ENUM:  \
                return #ENUM;
        BATTERY_TYPE_ENUM
        default:
            return "UNKNOWN";
            #undef X
    }
}

float getBatteryMaxVoltage(BatteryType battery) {
    switch (battery) {
        #define X(ENUM, MAX_V, MIN_V, RECOVERY_V) \
            case ENUM:  \
                return MAX_V;
        BATTERY_TYPE_ENUM
        default:
            return 0.0;
            #undef X
    }
}

float getBatteryMinVoltage(BatteryType battery) {
    switch (battery) {
        #define X(ENUM, MAX_V, MIN_V, RECOVERY_V) \
            case ENUM:  \
                return MIN_V;
        BATTERY_TYPE_ENUM
        default:
            return 0.0;
            #undef X
    }
}

float getBatteryRecoveryVoltage(BatteryType battery) {
    switch (battery) {
        #define X(ENUM, MAX_V, MIN_V, RECOVERY_V) \
            case ENUM:  \
                return RECOVERY_V;
        BATTERY_TYPE_ENUM
        default:
            return 0.0;
            #undef X
    }
}