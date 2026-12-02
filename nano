// Arduino Nano -> ESP32 sender (500 ms, 38400 baud)
#include <Wire.h>
#include <BME280I2C.h>
#include <BH1750.h>
#include "SparkFun_SCD4x_Arduino_Library.h"

#define SEND_MS 500UL
#define BAUD 38400

BME280I2C bme;
BH1750 lightMeter;
SCD4x scd4x;

const uint8_t pins[6] = {A0, A1, A2, A3, A6, A7};
bool bmeOk, luxOk, scdOk;
unsigned long lastSend = 0;
uint16_t co2 = 0;
float scdT = 0, scdH = 0;

void setup() {
  Serial.begin(BAUD);
  Wire.begin();
  bmeOk = bme.begin();
  luxOk = lightMeter.begin();
  scdOk = scd4x.begin();
}

void loop() {
  if (millis() - lastSend < SEND_MS) return;
  lastSend = millis();

  int raw[6];
  for (uint8_t i = 0; i < 6; i++) {
    analogRead(pins[i]);            // dummy read: mux settle
    long s = 0;
    for (uint8_t k = 0; k < 4; k++) { s += analogRead(pins[i]); delay(2); }
    raw[i] = s / 4;
  }

  float lux = luxOk ? lightMeter.readLightLevel() : -1;

  float bt = 0, bh = 0, bp = 0;
  if (bmeOk) bme.read(bp, bt, bh, BME280::TempUnit_Celsius, BME280::PresUnit_hPa);

  // SCD40 updates every ~5 s; keep last value in between
  if (scdOk && scd4x.readMeasurement()) {
    co2 = scd4x.getCO2();
    scdT = scd4x.getTemperature();
    scdH = scd4x.getHumidity();
  }

  // D,raw0..raw5,lux,bmeT,bmeH,bmeP,co2,scdT,scdH   (13 values)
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
