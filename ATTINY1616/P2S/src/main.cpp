#include <Arduino.h>
#include <Wire.h>

// ==========================================
// MAC PRO FAN ADAPTER - ATtiny1616
// ==========================================

// Check the PlatformIO timer configuration
#ifndef MILLIS_USE_TIMERB0
#error "Set -DMILLIS_USE_TIMERB0 in platformio.ini"
#endif

// ------------------------------------------
// I2C SETTINGS
// ------------------------------------------
#define I2C_ADDRESS 0x30

// ------------------------------------------
// PIN ASSIGNMENTS
// ------------------------------------------
#define ADC_PIN   2    // PA6 - Apple analog input
#define PWM_PIN   7    // PB2 - PWM output
#define TACH_PIN  3    // PA7 - Tachometer input

// ------------------------------------------
// ANALOG INPUT SETTINGS
// ------------------------------------------
#define R_TOP     33000UL
#define R_BOTTOM  10000UL
#define VREF_MV   3300UL

// ------------------------------------------
// FAN PWM SETTINGS
// ------------------------------------------
#define PWM_FREQ       25000UL
#define PWM_PERIOD     ((F_CPU / PWM_FREQ) - 1)

#define MIN_DUTY       30
#define MAX_DUTY       100

// ------------------------------------------
// TACHOMETER SETTINGS
// ------------------------------------------
#define PULSES_PER_REV 2

// ------------------------------------------
// TIMING
// ------------------------------------------
#define ADC_INTERVAL  100
#define RPM_INTERVAL  1000

// ------------------------------------------
// GLOBAL VARIABLES
// ------------------------------------------
volatile uint32_t tachPulses = 0;

uint16_t adcRaw = 0;
uint16_t appleVoltageMV = 0;
uint16_t fanRPM = 0;

uint8_t fanDuty = 100;

// 8-byte data packet sent to STM32
volatile uint8_t i2cPacket[8] = {0};

uint32_t lastADC = 0;
uint32_t lastRPM = 0;

// ==========================================
// TACHOMETER INTERRUPT
// ==========================================
void tachISR()
{
    tachPulses++;
}

// ==========================================
// PWM INITIALIZATION
// ==========================================
void setupPWM()
{
    // Default LOW = external 2N3904 OFF
    // This commands full fan speed
    pinMode(PWM_PIN, OUTPUT);
    digitalWrite(PWM_PIN, LOW);

    // Take control of Timer A0
    takeOverTCA0();

    // Route WO2 to PB2 (pin 7)
    PORTMUX.CTRLC &= ~PORTMUX_TCA02_bm;

    // Configure single-slope PWM
    TCA0.SINGLE.CTRLB =
        TCA_SINGLE_WGMODE_SINGLESLOPE_gc;

    // 10 MHz / 400 = 25 kHz
    TCA0.SINGLE.PER = PWM_PERIOD;

    TCA0.SINGLE.CMP2 = 0;

    // Start timer with prescaler 1
    TCA0.SINGLE.CTRLA =
        TCA_SINGLE_CLKSEL_DIV1_gc |
        TCA_SINGLE_ENABLE_bm;
}

// ==========================================
// SET FAN DUTY CYCLE
// ==========================================
void setFanDuty(uint8_t duty)
{
    if (duty > 100)
        duty = 100;

    fanDuty = duty;

    // The 2N3904 inverts PWM.
    // 100% fan = 0% MCU PWM
    // 50% fan  = 50% MCU PWM
    // 30% fan  = 70% MCU PWM

    if (duty == 100)
    {
        // Disable waveform output and drive
        // transistor base LOW for full speed
        TCA0.SINGLE.CTRLB &=
            ~TCA_SINGLE_CMP2EN_bm;

        PORTB.OUTCLR = PIN2_bm;
    }
    else
    {
        uint16_t compare =
            ((uint32_t)(100 - duty) *
             (PWM_PERIOD + 1)) / 100;

        TCA0.SINGLE.CMP2 = compare;

        // Enable hardware PWM on WO2
        TCA0.SINGLE.CTRLB |=
            TCA_SINGLE_CMP2EN_bm;
    }
}

// ==========================================
// READ APPLE CONTROL VOLTAGE
// ==========================================
void readAppleControl()
{
    // Read 10-bit ADC (0-1023)
    adcRaw = analogRead(ADC_PIN);

    // Convert ADC reading to millivolts
    uint32_t adcMV =
        ((uint32_t)adcRaw * VREF_MV) / 1023UL;

    // Calculate original Apple voltage
    uint32_t inputMV =
        adcMV * (R_TOP + R_BOTTOM) / R_BOTTOM;

    appleVoltageMV = (uint16_t)inputMV;

    // Convert 0-12V to 0-100% duty
    uint32_t duty =
        ((uint32_t)appleVoltageMV * 100UL)
        / 12000UL;

    if (duty > MAX_DUTY)
        duty = MAX_DUTY;

    // Temporary minimum running speed
    if (duty < MIN_DUTY)
        duty = MIN_DUTY;

    setFanDuty((uint8_t)duty);
}

// ==========================================
// CALCULATE FAN RPM
// ==========================================
void updateRPM(uint32_t elapsedMS)
{
    noInterrupts();

    uint32_t pulses = tachPulses;
    tachPulses = 0;

    interrupts();

    if (elapsedMS == 0)
        return;

    uint32_t rpm =
        (pulses * 60000UL) /
        ((uint32_t)PULSES_PER_REV * elapsedMS);

    if (rpm > 65535UL)
        rpm = 65535UL;

    fanRPM = (uint16_t)rpm;
}

// ==========================================
// UPDATE I2C DATA PACKET
// ==========================================
void updateI2CPacket(uint8_t status)
{
    noInterrupts();

    // Bytes 0-1: Apple voltage (mV)
    i2cPacket[0] = appleVoltageMV & 0xFF;
    i2cPacket[1] = appleVoltageMV >> 8;

    // Bytes 2-3: Fan RPM
    i2cPacket[2] = fanRPM & 0xFF;
    i2cPacket[3] = fanRPM >> 8;

    // Byte 4: PWM duty (%)
    i2cPacket[4] = fanDuty;

    // Bytes 5-6: Raw ADC
    i2cPacket[5] = adcRaw & 0xFF;
    i2cPacket[6] = adcRaw >> 8;

    // Byte 7: Status
    i2cPacket[7] = status;

    interrupts();
}

// ==========================================
// I2C REQUEST CALLBACK
// ==========================================
void onI2CRequest()
{
    uint8_t data[8];

    for (uint8_t i = 0; i < 8; i++)
    {
        data[i] = i2cPacket[i];
    }

    Wire.write(data, sizeof(data));
}

// ==========================================
// SETUP
// ==========================================
void setup()
{
    pinMode(ADC_PIN, INPUT);
    pinMode(TACH_PIN, INPUT);

    // ADC uses 3.3V VDD reference
    analogReference(VDD);
    analogReadResolution(10);

    // Initialize fan PWM
    setupPWM();
    setFanDuty(100);

    // Configure tachometer interrupt
    attachInterrupt(
        digitalPinToInterrupt(TACH_PIN),
        tachISR,
        FALLING
    );

    // Initialize I2C packet
    updateI2CPacket(0);

    // Initialize I2C target
    Wire.begin(I2C_ADDRESS);
    Wire.onRequest(onI2CRequest);

    lastADC = millis();
    lastRPM = millis();
}

// ==========================================
// MAIN LOOP
// ==========================================
void loop()
{
    uint32_t now = millis();

    // Read Apple voltage every 100 ms
    if (now - lastADC >= ADC_INTERVAL)
    {
        lastADC = now;

        readAppleControl();

        updateI2CPacket(1);
    }

    // Calculate RPM every 1000 ms
    if (now - lastRPM >= RPM_INTERVAL)
    {
        uint32_t elapsed = now - lastRPM;
        lastRPM = now;

        updateRPM(elapsed);

        updateI2CPacket(1);
    }
}