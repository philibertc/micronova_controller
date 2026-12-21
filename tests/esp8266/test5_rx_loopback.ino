// RX loopback test: checks that RX can be pulled LOW through the board's own optocouplers,
// without depending on the stove's data line.
//
// Wiring: the board stays connected to the stove interface (5V_Stove and 0V_Stove plugged in, stove
// switched on at the mains), only the Stove_Serial wire is UNPLUGGED.
// With ENABLE_RX on and TX LOW, current flows:
//   5V_Stove -> ENABLE_RX optocoupler -> RX optocoupler LED -> 500 Ohm -> Stove_Serial node
//            -> TX optocoupler -> 0V_Stove
// so the RX optocoupler must pull RX LOW. In every other combination, no current flows and RX must stay HIGH.
//
// Open the serial monitor at 115200 baud. The tests run once at boot, then:
//   a  run all the tests again
//   e  toggle ENABLE_RX      } the state is held so that the board can be probed with a multimeter
//   t  toggle TX             }
//   r  watch RX for 1 s and report its level and number of changes
//   p  switch the RX pin between D3 and D1, then run all the tests again
//
// RX is read without the internal pull-up: a board rewired per issue #31 (RX on D1) needs its external
// pull-up to 3.3 V, otherwise RX floats and the test reports it.

#include <ESP8266WiFi.h>

#define RX_PIN D3 // D3 (original wiring) or D1 (issue #31 rewiring)
#define TX_PIN D4
#define ENABLE_RX D2 // LOW = RX enabled (optocoupler LED on), HIGH = RX disabled

#define RX_ON LOW
#define RX_OFF HIGH
#define BIT_US 833UL       // 1200 baud
#define EDGE_TIMEOUT_US 5000UL
#define EDGE_CYCLES 20

static uint8_t rxPin = RX_PIN;
static uint8_t manualEnable = RX_OFF;
static uint8_t manualTx = HIGH;

static const char *rxPinName()
{
    return rxPin == D1 ? "D1" : rxPin == D3 ? "D3" : "?";
}

static const char *lvl(uint8_t level)
{
    return level ? "HIGH" : "LOW";
}

// ---------------------------------------------------------------------------
// Measurements
// ---------------------------------------------------------------------------

struct Sample
{
    uint8_t level;    // Majority level over the window
    uint8_t lowPct;   // Percentage of reads that were LOW
    uint16_t changes; // Number of level changes (0 = stable)
};

// Sets ENABLE_RX and TX, waits for the optocouplers to settle, then samples RX
static Sample sampleRx(uint8_t enable, uint8_t tx, uint32_t windowUs = 100000)
{
    digitalWrite(ENABLE_RX, enable);
    digitalWrite(TX_PIN, tx);
    delay(20);
    uint8_t last = digitalRead(rxPin);
    uint16_t changes = 0;
    uint32_t total = 0, low = 0;
    uint32_t start = micros();
    while (micros() - start < windowUs)
    {
        uint8_t l = digitalRead(rxPin);
        if (l != last)
        {
            if (changes < 65535)
                changes++;
            last = l;
        }
        total++;
        if (!l)
            low++;
        if ((total & 0x3FF) == 0)
            yield();
    }
    uint8_t pct = total ? (uint8_t)(low * 100 / total) : 0;
    return {(uint8_t)(pct >= 50 ? LOW : HIGH), pct, changes};
}

static void printSample(const char *label, const Sample &s, uint8_t expected)
{
    bool ok = s.level == expected && s.changes == 0;
    Serial.printf("   %-34s RX = %-4s", label, lvl(s.level));
    if (s.changes)
        Serial.printf(" (unstable: %u changes, %u%% LOW)", s.changes, s.lowPct);
    Serial.printf("  expected %-4s %s\n", lvl(expected), ok ? "OK" : "<-- WRONG");
}

// Time for RX to reach level, -1 on timeout
static int32_t waitRx(uint8_t level)
{
    uint32_t t0 = micros();
    while (digitalRead(rxPin) != level)
    {
        if (micros() - t0 > EDGE_TIMEOUT_US)
            return -1;
    }
    return (int32_t)(micros() - t0);
}

struct EdgeStats
{
    uint32_t minUs, maxUs, sumUs;
    uint8_t count, timeouts;
};

static void addEdge(EdgeStats &e, int32_t t)
{
    if (t < 0)
    {
        e.timeouts++;
        return;
    }
    if (e.count == 0 || (uint32_t)t < e.minUs)
        e.minUs = t;
    if ((uint32_t)t > e.maxUs)
        e.maxUs = t;
    e.sumUs += t;
    e.count++;
}

static void printEdgeStats(const char *label, const EdgeStats &e)
{
    Serial.printf("   %s: ", label);
    if (e.count)
        Serial.printf("min %lu us, avg %lu us, max %lu us", (unsigned long)e.minUs,
                      (unsigned long)(e.sumUs / e.count), (unsigned long)e.maxUs);
    else
        Serial.print("never");
    if (e.timeouts)
        Serial.printf(", %u/%u timed out (> %lu us)", e.timeouts, EDGE_CYCLES, EDGE_TIMEOUT_US);
    Serial.println();
}

// Toggles TX at the stove bit rate with ENABLE_RX on and measures how long RX takes to follow
static void edgeTiming(EdgeStats &fall, EdgeStats &rise)
{
    memset(&fall, 0, sizeof(fall));
    memset(&rise, 0, sizeof(rise));
    digitalWrite(ENABLE_RX, RX_ON);
    digitalWrite(TX_PIN, HIGH);
    delay(10);
    for (uint8_t i = 0; i < EDGE_CYCLES; i++)
    {
        uint32_t t0 = micros();
        digitalWrite(TX_PIN, LOW);
        addEdge(fall, waitRx(LOW));
        while (micros() - t0 < BIT_US) // Hold for one bit, like a 0 bit on the bus
        {
        }
        t0 = micros();
        digitalWrite(TX_PIN, HIGH);
        addEdge(rise, waitRx(HIGH));
        while (micros() - t0 < BIT_US)
        {
        }
        yield();
    }
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

static void printProbeGuide()
{
    Serial.println("   Probe with a multimeter (use e / t to hold each state):");
    Serial.println("   - TX LOW: the Stove_Serial terminal must be near 0 V vs 0V_Stove (TX optocoupler).");
    Serial.println("   - ENABLE_RX on: the enable optocoupler emitter (RX optocoupler anode) must be near 5V_Stove.");
    Serial.println("   - ENABLE_RX on + TX LOW: the RX pin must be below 0.8 V vs ESP GND (RX optocoupler).");
}

static void runAll()
{
    Serial.println();
    Serial.printf("=== RX loopback test (RX on %s, Stove_Serial unplugged) ===\n", rxPinName());

    Serial.println("1. Static levels");
    Sample a = sampleRx(RX_OFF, HIGH);
    Sample b = sampleRx(RX_OFF, LOW);
    Sample c = sampleRx(RX_ON, HIGH);
    Sample d = sampleRx(RX_ON, LOW);
    digitalWrite(TX_PIN, HIGH);
    digitalWrite(ENABLE_RX, RX_OFF);
    printSample("ENABLE_RX off, TX HIGH:", a, HIGH);
    printSample("ENABLE_RX off, TX LOW:", b, HIGH);
    printSample("ENABLE_RX on,  TX HIGH:", c, HIGH);
    printSample("ENABLE_RX on,  TX LOW (main test):", d, LOW);

    EdgeStats fall, rise;
    bool staticOk = a.level == HIGH && b.level == HIGH && c.level == HIGH && d.level == LOW &&
                    !a.changes && !b.changes && !c.changes && !d.changes;
    if (staticOk)
    {
        Serial.printf("2. Edge timing (ENABLE_RX on, TX toggled every %lu us, %u cycles)\n", BIT_US, EDGE_CYCLES);
        edgeTiming(fall, rise);
        digitalWrite(TX_PIN, HIGH);
        digitalWrite(ENABLE_RX, RX_OFF);
        printEdgeStats("TX LOW  -> RX LOW ", fall);
        printEdgeStats("TX HIGH -> RX HIGH", rise);
    }

    Serial.println("--- Result ---");
    if (a.level == LOW || a.changes)
    {
        Serial.println("FAIL: RX is not a clean HIGH at rest (everything off).");
        if (rxPin == D1)
            Serial.println("      D1 has no pull-up on the D1 mini: check the external 4.7-10 kOhm pull-up to 3.3 V.");
        else
            Serial.println("      Check for a short between RX and GND, or an RX optocoupler that always conducts.");
    }
    else if (b.level == LOW)
        Serial.println("FAIL: RX goes LOW while ENABLE_RX is off: the ENABLE_RX optocoupler does not block (shorted?).");
    else if (c.level == LOW)
    {
        Serial.println("FAIL: RX is LOW with TX HIGH: something pulls the Stove_Serial node LOW.");
        Serial.println("      Is Stove_Serial really unplugged? Otherwise the TX optocoupler always conducts (shorted?).");
    }
    else if (d.level == HIGH && d.lowPct == 0)
    {
        Serial.println("FAIL: RX never goes LOW with ENABLE_RX on and TX LOW.");
        Serial.println("      One of the 3 optocouplers (TX, ENABLE_RX, RX) or the RX pin itself does not work.");
        Serial.println("      Check that 5V_Stove and 0V_Stove are connected and the stove is powered.");
        if (rxPin == D3)
            Serial.println("      If the RX pin reads below 0.8 V but RX stays HIGH, D3 is at fault (issue #31): move RX to D1.");
        printProbeGuide();
    }
    else if (d.level == HIGH || d.changes || a.changes || b.changes || c.changes)
    {
        Serial.println("FAIL: RX is unstable: it does not reach a clean LOW, or picks up noise.");
        Serial.println("      Low optocoupler current margin (low-CTR PC817?) or too weak a pull-up.");
        Serial.println("      Lowering the ENABLE_RX optocoupler resistor (500 -> 220-330 Ohm) increases the margin.");
        printProbeGuide();
    }
    else if (fall.timeouts || rise.timeouts)
        Serial.println("FAIL: RX goes LOW statically but does not follow TX at the stove bit rate.");
    else if (fall.maxUs > BIT_US / 2 || rise.maxUs > BIT_US / 2)
        Serial.println("FAIL: RX follows TX but too slowly (> half a bit): bytes will be corrupted. Use a stronger pull-up.");
    else if (fall.maxUs > BIT_US / 4 || rise.maxUs > BIT_US / 4)
        Serial.println("PASS (marginal): RX works but its edges take more than a quarter of a bit.");
    else
        Serial.println("PASS: TX, ENABLE_RX and RX optocouplers work and RX turns LOW cleanly.");

    manualEnable = RX_OFF;
    manualTx = HIGH;
    Serial.println("Commands: a = run again, e = toggle ENABLE_RX, t = toggle TX, r = watch RX for 1 s, "
                   "p = switch RX pin D3/D1");
}

static void printManualState()
{
    delay(20);
    Serial.printf("ENABLE_RX %s, TX %s -> RX (%s) = %s\n", manualEnable == RX_ON ? "ON" : "OFF", lvl(manualTx),
                  rxPinName(), lvl(digitalRead(rxPin)));
}

// ---------------------------------------------------------------------------

void setup()
{
    WiFi.mode(WIFI_OFF); // No radio interrupts while timing edges
    pinMode(ENABLE_RX, OUTPUT);
    digitalWrite(ENABLE_RX, RX_OFF);
    pinMode(TX_PIN, OUTPUT);
    digitalWrite(TX_PIN, HIGH);
    pinMode(rxPin, INPUT);
    Serial.begin(115200);
    delay(2000);
    runAll();
}

void loop()
{
    if (!Serial.available())
        return;
    char c = Serial.read();
    if (c == 'a')
        runAll();
    else if (c == 'e')
    {
        manualEnable = manualEnable == RX_ON ? RX_OFF : RX_ON;
        digitalWrite(ENABLE_RX, manualEnable);
        printManualState();
    }
    else if (c == 't')
    {
        manualTx = manualTx == HIGH ? LOW : HIGH;
        digitalWrite(TX_PIN, manualTx);
        printManualState();
    }
    else if (c == 'r')
    {
        Sample s = sampleRx(manualEnable, manualTx, 1000000);
        Serial.printf("ENABLE_RX %s, TX %s: RX (%s) = %s, %u changes, %u%% LOW\n", manualEnable == RX_ON ? "ON" : "OFF",
                      lvl(manualTx), rxPinName(), lvl(s.level), s.changes, s.lowPct);
    }
    else if (c == 'p')
    {
        rxPin = rxPin == D1 ? D3 : D1;
        pinMode(rxPin, INPUT);
        Serial.printf("RX pin is now %s\n", rxPinName());
        runAll();
    }
}
