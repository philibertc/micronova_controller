// RX hardware path test: checks that the optocouplers of the serial interface work.
//
// The board must be connected to the stove (the stove powers the serial bus), stove switched on at the mains.
// Open the serial monitor at 115200 baud. The tests run once at boot, then:
//   a  run all the tests again
//   e  toggle ENABLE_RX and print the RX level (to probe the board with a multimeter)
//   r  watch the RX pin for 1 s and report its level and number of changes
//   p  switch the RX pin between D3 and D1, then run all the tests again
//
// RX is read on D3 by default (original wiring). For a board rewired per issue #31 (RX on D1 with an
// external pull-up to 3.3 V), set RX_PIN to D1 below or press p at runtime.
// The pin is read without the internal pull-up, so a missing external pull-up on D1 shows up as a
// LOW or unstable idle level.
//
// Tests:
//   1. Static: RX level with ENABLE_RX off, then on, nothing transmitted.
//   2. ENABLE_RX off while sending a read request: RX must not move (the enable optocoupler blocks it).
//   3. ENABLE_RX on while sending the same request: RX must show the echo of our own bytes
//      (TX optocoupler -> bus -> RX optocoupler), followed by the stove reply.
//
// The request sent is a harmless RAM read of the stove state (0x00 0x21), like the normal firmware does.
// The TX pin is driven by hand (no SoftwareSerial) so that RX can be sampled while transmitting.

#include <ESP8266WiFi.h>

#define RX_PIN D3 // D3 (original wiring) or D1 (issue #31 rewiring)
#define TX_PIN D4
#define ENABLE_RX D2 // LOW = RX enabled (optocoupler LED on), HIGH = RX disabled

#define BIT_US 833.333f // 1200 baud
#define MAX_EDGES 600

#define RX_ON LOW
#define RX_OFF HIGH

static uint8_t rxPin = RX_PIN;

static const char *rxPinName()
{
    return rxPin == D1 ? "D1" : rxPin == D3 ? "D3" : "?";
}

struct Edge
{
    uint32_t t; // µs from the start of the capture
    uint8_t level;
};

static Edge edges[MAX_EDGES];
static uint16_t edgeCount;
static uint8_t startLevel;
static bool overflow;

static const uint8_t request[2] = {0x00, 0x21}; // Read RAM 0x21 (stove state)
static uint8_t manualEnable = RX_OFF;           // ENABLE_RX state set with the 'e' command

// ---------------------------------------------------------------------------
// Capture
// ---------------------------------------------------------------------------

// Sends frame (8N2, 1 idle bit between bytes) on TX_PIN while recording every change of RX_PIN
// for windowUs microseconds. frame may be null to only listen.
static void capture(const uint8_t *frame, uint8_t len, uint32_t windowUs)
{
    uint8_t tx[64];
    uint8_t txCount = 0;
    for (uint8_t i = 0; i < len && txCount + 12u <= sizeof(tx); i++)
    {
        tx[txCount++] = LOW; // Start bit
        for (uint8_t b = 0; b < 8; b++)
            tx[txCount++] = (frame[i] >> b) & 1; // LSB first
        tx[txCount++] = HIGH; // 2 stop bits
        tx[txCount++] = HIGH;
        tx[txCount++] = HIGH; // Inter-byte gap (the firmware waits 1 ms between bytes)
    }

    digitalWrite(TX_PIN, HIGH);
    delay(5);
    edgeCount = 0;
    overflow = false;
    startLevel = digitalRead(rxPin);
    uint8_t last = startLevel;
    uint8_t txIndex = 0;
    uint32_t t0 = micros();
    while (true)
    {
        uint32_t now = micros() - t0;
        if (now >= windowUs)
            break;
        if (txIndex < txCount && now >= (uint32_t)(txIndex * BIT_US))
            digitalWrite(TX_PIN, tx[txIndex++]);
        uint8_t level = digitalRead(rxPin);
        if (level != last)
        {
            if (edgeCount < MAX_EDGES)
                edges[edgeCount++] = {now, level};
            else
                overflow = true;
            last = level;
        }
    }
    digitalWrite(TX_PIN, HIGH);
}

static uint8_t levelAt(uint32_t t)
{
    uint8_t level = startLevel;
    for (uint16_t i = 0; i < edgeCount && edges[i].t <= t; i++)
        level = edges[i].level;
    return level;
}

// UART decoding of the captured edges, relative to the idle level seen at the start of the capture
// (so it works whatever the polarity of the RX path). Returns the number of bytes decoded.
static uint8_t decode(uint8_t *out, uint8_t maxBytes, uint8_t &framingErrors)
{
    const uint8_t idle = startLevel;
    uint8_t count = 0;
    framingErrors = 0;
    uint32_t searchFrom = 0;
    for (uint16_t i = 0; i < edgeCount && count < maxBytes; i++)
    {
        if (edges[i].t < searchFrom || edges[i].level == idle)
            continue;
        uint32_t start = edges[i].t; // Start bit
        uint8_t value = 0;
        for (uint8_t b = 0; b < 8; b++)
            if (levelAt(start + (uint32_t)((1.5f + b) * BIT_US)) == idle)
                value |= 1 << b;
        if (levelAt(start + (uint32_t)(9.5f * BIT_US)) != idle)
            framingErrors++;
        out[count++] = value;
        searchFrom = start + (uint32_t)(9.5f * BIT_US);
    }
    return count;
}

static void printEdges(uint8_t max)
{
    Serial.printf("   RX idle level: %s, %u change(s)%s\n", startLevel ? "HIGH" : "LOW", edgeCount,
                  overflow ? " (buffer full)" : "");
    if (edgeCount == 0)
        return;
    Serial.print("   First changes (µs -> level):");
    for (uint16_t i = 0; i < edgeCount && i < max; i++)
        Serial.printf(" %lu->%u", (unsigned long)edges[i].t, edges[i].level);
    Serial.println(edgeCount > max ? " ..." : "");
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

struct StaticResult
{
    uint8_t level;
    uint16_t changes;
};

// Samples RX for 200 ms with nothing transmitted
static StaticResult staticLevel(uint8_t enable)
{
    digitalWrite(ENABLE_RX, enable);
    delay(20);
    capture(nullptr, 0, 200000);
    return {startLevel, edgeCount};
}

static void runAll()
{
    Serial.println();
    Serial.printf("=== RX hardware path test (RX on %s) ===\n", rxPinName());

    // 1. Static levels
    StaticResult off = staticLevel(RX_OFF);
    StaticResult on = staticLevel(RX_ON);
    Serial.println("1. Static RX level (nothing transmitted)");
    Serial.printf("   ENABLE_RX off: %s%s\n", off.level ? "HIGH" : "LOW",
                  off.changes ? (String(", unstable: ") + off.changes + " changes").c_str() : "");
    Serial.printf("   ENABLE_RX on : %s%s\n", on.level ? "HIGH" : "LOW",
                  on.changes ? (String(", unstable: ") + on.changes + " changes").c_str() : "");
    Serial.printf("   -> RX %s when ENABLE_RX is activated\n", off.level != on.level ? "CHANGES" : "does not change");

    // 2. Transmit with RX disabled
    digitalWrite(ENABLE_RX, RX_OFF);
    delay(200); // Let the stove forget any previous request
    capture(request, sizeof(request), 150000);
    uint16_t edgesDisabled = edgeCount;
    Serial.println("2. Read request sent with ENABLE_RX off (RX must stay still)");
    printEdges(12);

    // 3. Transmit with RX enabled: echo + stove reply
    digitalWrite(ENABLE_RX, RX_ON);
    delay(300);
    capture(request, sizeof(request), 150000);
    digitalWrite(ENABLE_RX, RX_OFF);
    uint8_t bytes[16], framing;
    uint8_t n = decode(bytes, sizeof(bytes), framing);
    Serial.println("3. Read request sent with ENABLE_RX on (expect echo 00 21, then the stove reply)");
    printEdges(24);
    Serial.print("   Decoded bytes:");
    for (uint8_t i = 0; i < n; i++)
        Serial.printf(" %02X", bytes[i]);
    Serial.printf("%s (framing errors: %u)\n", n ? "" : " none", framing);

    bool echo = n >= 2 && bytes[0] == request[0] && bytes[1] == request[1];
    bool reply = echo && n >= 4 && (uint8_t)(request[0] + request[1] + bytes[3]) == bytes[2];
    // Without echo (some buses may not echo), accept a valid reply alone
    if (!echo && n >= 2 && (uint8_t)(request[0] + request[1] + bytes[n - 1]) == bytes[n - 2])
        reply = true;

    // Verdict
    Serial.println("--- Result ---");
    if (edgeCount == 0)
    {
        Serial.println("FAIL: RX never moved with ENABLE_RX on, even while transmitting.");
        if (off.level == on.level)
            Serial.println("      ENABLE_RX has no effect on RX: check the ENABLE_RX optocoupler and the RX optocoupler.");
        Serial.println("      Also check that the stove is connected and powered (it supplies the bus), and the TX optocoupler.");
        Serial.printf("      If the RX wire goes to %s instead of %s, press p.\n", rxPin == D1 ? "D3" : "D1", rxPinName());
    }
    else if (edgesDisabled > 0)
        Serial.println("FAIL: RX moves while ENABLE_RX is off: the ENABLE_RX optocoupler does not block (shorted / always on?).");
    else if (echo && reply)
        Serial.printf("PASS: TX, ENABLE_RX and RX optocouplers work, the stove answered (state = %u).\n", bytes[3]);
    else if (reply)
        Serial.printf("PASS: the stove answered (state = %u). No echo of our own bytes was seen.\n", bytes[n - 1]);
    else if (echo)
        Serial.println("PARTIAL: TX, ENABLE_RX and RX optocouplers work (echo OK) but the stove did not answer.");
    else
        Serial.println("FAIL: RX moves but the bytes are not readable: check the RX optocoupler (slow edges?) and the bus wiring.");
    if (rxPin == D1 && (off.level == LOW || off.changes))
        Serial.println("Note: D1 idles LOW or unstable with ENABLE_RX off: check the external pull-up (4.7-10 kOhm to 3.3 V).");
    manualEnable = RX_OFF;
    Serial.println("Commands: a = run again, e = toggle ENABLE_RX, r = watch RX for 1 s, p = switch RX pin D3/D1");
}

// ---------------------------------------------------------------------------

void setup()
{
    WiFi.mode(WIFI_OFF); // No radio interrupts while sampling
    pinMode(ENABLE_RX, OUTPUT);
    digitalWrite(ENABLE_RX, RX_OFF);
    pinMode(TX_PIN, OUTPUT);
    digitalWrite(TX_PIN, HIGH); // Idle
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
        delay(20);
        Serial.printf("ENABLE_RX %s (pin %s), RX = %s\n", manualEnable == RX_ON ? "ON" : "OFF",
                      manualEnable ? "HIGH" : "LOW", digitalRead(rxPin) ? "HIGH" : "LOW");
    }
    else if (c == 'p')
    {
        rxPin = rxPin == D1 ? D3 : D1;
        pinMode(rxPin, INPUT);
        Serial.printf("RX pin is now %s\n", rxPinName());
        runAll();
    }
    else if (c == 'r')
    {
        capture(nullptr, 0, 1000000);
        Serial.printf("ENABLE_RX %s: ", manualEnable == RX_ON ? "ON" : "OFF");
        printEdges(12);
    }
}
