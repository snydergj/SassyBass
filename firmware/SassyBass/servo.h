#pragma once
// ---------------------------------------------------------------------------
//  Servo support: PCA9685 16-channel PWM board on the shared I2C bus.
//
//  IMPORTANT: the PCA9685 defaults to address 0x40, which is the board's ES7210
//  mic chip. Bridge the A0 pad so it answers at 0x41 (the default here).
//
//  For now this is the setup/test tool on the web page (Billy tab -> Servos):
//  move each servo by angle, centre it before fitting the horn, and record the
//  head/tail limits. Settings live in personasDoc["servo"].
// ---------------------------------------------------------------------------
#include <Wire.h>
#include "persona.h"
#include "logtee.h"

#define PCA_MODE1    0x00
#define PCA_PRESCALE 0xFE
#define PCA_LED0     0x06
#define SERVO_MIN_US 500     // pulse width at 0 degrees  (SG90 / MG90S range)
#define SERVO_MAX_US 2500    // pulse width at 180 degrees

uint8_t pcaAddr = 0x41;
bool pcaOk = false;

JsonObject servoCfg() {
  JsonObject s = personasDoc["servo"];
  if (s.isNull()) {
    s = personasDoc["servo"].to<JsonObject>();
    s["addr"] = 0x41;
    JsonObject h = s["head"].to<JsonObject>(); h["ch"] = 0; h["rest"] = 90; h["out"] = 90;
    JsonObject t = s["tail"].to<JsonObject>(); t["ch"] = 1; t["rest"] = 90; t["out"] = 90;
  }
  return s;
}

static bool pcaWrite(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(pcaAddr);
  Wire.write(reg); Wire.write(val);
  return Wire.endTransmission() == 0;
}

bool servoBegin() {
  pcaAddr = servoCfg()["addr"] | 0x41;
  pcaOk = false;
  if (pcaAddr == 0x40) {                       // never poke the mic chip
    Log.println("[servo] address 0x40 is the mic chip - bridge A0 on the PCA9685 and use 0x41");
    return false;
  }
  Wire.beginTransmission(pcaAddr);
  if (Wire.endTransmission() != 0) { Log.printf("[servo] no PCA9685 at 0x%02X\n", pcaAddr); return false; }
  // 50 Hz: prescale = round(25 MHz / (4096 * 50)) - 1 = 121
  pcaWrite(PCA_MODE1, 0x10);                   // sleep (needed to change the prescaler)
  pcaWrite(PCA_PRESCALE, 121);
  pcaWrite(PCA_MODE1, 0x20);                   // wake, auto-increment
  delay(2);
  pcaWrite(PCA_MODE1, 0xA0);                   // restart + auto-increment
  pcaOk = true;
  Log.printf("[servo] PCA9685 ready at 0x%02X (50 Hz)\n", pcaAddr);
  return true;
}

// Raw pulse on a channel; us = 0 turns the output off (servo goes limp).
bool servoPulse(int ch, int us) {
  if (!pcaOk || ch < 0 || ch > 15) return false;
  uint16_t off = us <= 0 ? 0 : (uint16_t)((uint32_t)us * 4096 / 20000);
  Wire.beginTransmission(pcaAddr);
  Wire.write(PCA_LED0 + 4 * ch);
  Wire.write(0); Wire.write(0);                               // ON at count 0
  Wire.write(off & 0xFF); Wire.write(us <= 0 ? 0x10 : (off >> 8));   // 0x10 = full off
  return Wire.endTransmission() == 0;
}

int servoAngleToUs(float deg) {
  deg = constrain(deg, 0.0f, 180.0f);
  return SERVO_MIN_US + (int)((SERVO_MAX_US - SERVO_MIN_US) * deg / 180.0f);
}
bool servoAngle(int ch, float deg) { return servoPulse(ch, servoAngleToUs(deg)); }
void servoLimp(int ch) { servoPulse(ch, 0); }

void servoStateJson(JsonObject o) {
  o["ok"] = pcaOk;
  o["cfg"] = servoCfg();
}

void servoRegisterWeb(WebServer &web) {
  // move: {"ch":0,"angle":90}  or  {"ch":0,"us":1500}  or  {"ch":0,"off":true}
  web.on("/api/servo/move", HTTP_POST, [&web] {
    PDoc in;
    if (deserializeJson(in, web.arg("plain"))) { web.send(400, "text/plain", "bad json"); return; }
    if (!pcaOk && !servoBegin()) { web.send(503, "text/plain", "servo board not found - check wiring and the A0 address pad"); return; }
    int ch = in["ch"] | 0;
    bool ok;
    if (in["off"] | false) ok = servoPulse(ch, 0);
    else if (in["us"].is<int>()) ok = servoPulse(ch, constrain(in["us"].as<int>(), 400, 2600));
    else ok = servoAngle(ch, in["angle"] | 90.0f);
    if (!ok) pcaOk = false;
    web.send(ok ? 200 : 500, "text/plain", ok ? "ok" : "I2C write failed");
  });
  // settings: {"addr":65,"head":{"ch":0,"rest":30,"out":120},"tail":{...}}
  web.on("/api/servo/cfg", HTTP_POST, [&web] {
    PDoc in;
    if (deserializeJson(in, web.arg("plain"))) { web.send(400, "text/plain", "bad json"); return; }
    JsonObject s = servoCfg();
    if (in["addr"].is<int>()) s["addr"] = constrain(in["addr"].as<int>(), 0x41, 0x7F);
    for (const char *part : {"head", "tail"}) {
      if (!in[part].is<JsonObject>()) continue;
      for (JsonPair kv : in[part].as<JsonObject>()) s[part][kv.key()] = kv.value();
    }
    if (!savePersonas()) { web.send(507, "text/plain", "Couldn't save: Billy's storage is full"); return; }
    servoBegin();
    web.send(200, "text/plain", pcaOk ? "ok" : "saved, but no servo board found at that address");
  });
}
