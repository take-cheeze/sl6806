/*
 * UsbSerial - Serial on the player's own USB serial port.
 *
 *   make SKETCH=examples/UsbSerial RUN_MODE=usb upload
 *   picocom /dev/ttyACM0        (any terminal; the baud rate does not matter)
 *
 * Prints a tick every second and echoes what you type in upper case.
 */
#include <Arduino.h>
#include <ctype.h>

void setup()
{
    Serial.println("UsbSerial: type something");
}

void loop()
{
    static uint32_t last, ticks;

    while (Serial.available()) {
        int c = Serial.read();
        Serial.write((uint8_t)toupper(c));
    }
    if (millis() - last >= 1000) {
        last = millis();
        Serial.print("tick ");
        Serial.println(ticks++);
    }
}
