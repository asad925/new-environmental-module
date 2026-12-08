#include <Wire.h>
#include <BME280I2C.h>
#include <BH1750.h>
#include "SparkFun_SCD4x_Arduino_Library.h"

BME280I2C bme;
BH1750 lightMeter;
SCD4x scd4x;

const uint8_t pins[6] = {A0, A1, A2, A3, A6, A7};
bool bmeOk, luxOk, scdOk;
unsigned long lastSend = 0;
uint16_t co2 = 0;
float scdT = 0, scdH = 0;

void setup() {
  Serial.begin(9600);
  Wire.begin();
  bmeOk = bme.begin();
  luxOk = lightMeter.begin();
  scdOk = scd4x.begin();
}

void loop() {
  if (millis() - lastSend < 10000UL) return;
  lastSend = millis();

  int raw[6];
  for (uint8_t i = 0; i < 6; i++) {
    long s = 0;
    for (uint8_t k = 0; k < 8; k++) { s += analogRead(pins[i]); delay(3); }
    raw[i] = s / 8;
  }

  float lux = luxOk ? lightMeter.readLightLevel() : -1;

  float bt = 0, bh = 0, bp = 0;
  if (bmeOk) bme.read(bp, bt, bh, BME280::TempUnit_Celsius, BME280::PresUnit_hPa);

  if (scdOk && scd4x.readMeasurement()) {
    co2 = scd4x.getCO2();
    scdT = scd4x.getTemperature();
    scdH = scd4x.getHumidity();
  }

  // ESP32-র জন্য একটিই লাইন
  Serial.print('D');
  for (uint8_t i = 0; i < 6; i++) { Serial.print(','); Serial.print(raw[i]); }
  Serial.print(','); Serial.print(lux, 1);
  Serial.print(','); Serial.print(bt, 2);
  Serial.print(','); Serial.print(bh, 2);
  Serial.print(','); Serial.print(bp, 2);
  Serial.print(','); Serial.print(co2);
  Serial.print(','); Serial.print(scdT, 2);
  Serial.print(','); Serial.println(scdH, 2);
}
