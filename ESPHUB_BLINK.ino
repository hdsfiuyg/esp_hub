#include <Arduino.h>

// External LED on GPIO23: GPIO23 -> 220-330 ohm resistor -> LED anode (long leg),
// LED cathode (short leg) -> GND.
constexpr uint8_t LED_PIN = 23;
constexpr uint32_t BLINK_MS = 500;

void setup() {
  Serial.begin(115200);
  pinMode(LED_PIN, OUTPUT);
  Serial.println("Blink test: LED on GPIO23");
}

void loop() {
  digitalWrite(LED_PIN, HIGH);
  Serial.println("LED ON");
  delay(BLINK_MS);
  digitalWrite(LED_PIN, LOW);
  Serial.println("LED OFF");
  delay(BLINK_MS);
}
