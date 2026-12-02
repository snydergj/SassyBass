#pragma once
// =====================================================================
//  SassyBass Cam (build with -DSASSY_CAMERA)
//
//  - OV2640/OV3660/OV5640 on the Waveshare ESP32-S3-AUDIO-Board camera slot
//  - On-device detection with Espressif ESP-DL models (person, dog, cat, face),
//    ~120 ms per model on core 0 while Billy waits for his wake word.
//    Something you picked walks into view -> Billy starts a chat and greets it.
//  - Live view + detection boxes on the web page, and a "look" tool so Gemini
//    can see a snapshot when asked "what do you see?".
//  - Models (~0.5 MB each) are downloaded once from the GitHub Pages site
//    into flash storage (LittleFS), so they survive updates.
//
//  Settings live in personasDoc["camera"] (so they're in the backup file).
// =====================================================================
#ifdef SASSY_CAMERA
#include "esp_camera.h"
#include "img_converters.h"
#include <LittleFS.h>
#include <HTTPClient.h>
#include <NetworkClientSecure.h>
#include "base64.h"
#include "dl_model_base.hpp"
#include "dl_detect_base.hpp"
#include "dl_detect_espdet_postprocessor.hpp"
#include "dl_detect_pico_postprocessor.hpp"
#include "dl_image_preprocessor.hpp"
#include "persona.h"
#include "logtee.h"
#include "ota.h"

// Waveshare ESP32-S3-AUDIO-Board camera pins (from Waveshare's own camera demo).
// SCCB shares the board I2C bus (GPIO10/11) that Wire already runs on.
#define CAM_PIN_XCLK  43
#define CAM_PIN_PCLK  44
#define CAM_PIN_VSYNC 21
#define CAM_PIN_HREF  1
#define CAM_PIN_D0    2
#define CAM_PIN_D1    17
#define CAM_PIN_D2    18
#define CAM_PIN_D3    39
#define CAM_PIN_D4    45
#define CAM_PIN_D5    46
#define CAM_PIN_D6    47
#define CAM_PIN_D7    48
#define CAM_EXIO_PWDN 5     // TCA9555 EXIO5: LOW = camera powered
#define CAM_EXIO_SEL  6     // TCA9555 EXIO6: HIGH = GPIO43/44 routed to the camera

#ifndef MODELS_URL
#define MODELS_URL "https://snydergj.github.io/SassyBass/models/"
#endif

void tcaWrite(uint8_t reg, uint8_t val);
uint8_t tcaRead(uint8_t reg);

// ---------------------------------------------------------------- models
struct CamModel {
  const char *id, *label, *file;
  bool pico;                       // pedestrian model uses the Pico post-processor, the rest ESPDet
  dl::detect::Detect *det;
};
CamModel camModels[] = {
  {"person", "person", "person.espdl", true,  nullptr},
  {"dog",    "dog",    "dog.espdl",    false, nullptr},
  {"cat",    "cat",    "cat.espdl",    false, nullptr},
  {"face",   "face",   "face.espdl",   false, nullptr},
};
const int NUM_CAM_MODELS = sizeof(camModels) / sizeof(camModels[0]);

class CamDetector : public dl::detect::DetectImpl {
public:
  CamDetector(const char *path, bool pico) {
    m_model = new dl::Model(path, fbs::MODEL_LOCATION_IN_SDCARD);   // "SD card" = any file path (LittleFS here)
    m_model->minimize();
    const std::vector<dl::detect::anchor_point_stage_t> anchors = {{8, 8, 4, 4}, {16, 16, 8, 8}, {32, 32, 16, 16}};
    if (pico) {
      m_image_preprocessor = new dl::image::ImagePreprocessor(m_model, {0, 0, 0}, {1, 1, 1});
      m_postprocessor = new dl::detect::PicoPostprocessor(m_model, m_image_preprocessor, 0.35f, 0.5f, 10, anchors);
    } else {
      m_image_preprocessor = new dl::image::ImagePreprocessor(m_model, {0, 0, 0}, {255, 255, 255});
      m_image_preprocessor->enable_letterbox({114, 114, 114});
      m_postprocessor = new dl::detect::ESPDetPostProcessor(m_model, m_image_preprocessor, 0.35f, 0.6f, 10, anchors);
    }
  }
};

static String modelPath(const CamModel &m) { return String("/models/") + m.file; }

// ---------------------------------------------------------------- state
bool camReady = false;
String camSensor = "none";
SemaphoreHandle_t camMutex = nullptr;
volatile bool camDetectAllowed = false;      // false while chatting
volatile bool camModelsDirty = true;          // settings changed: (un)load models
volatile const char *camTrigger = nullptr;    // set by the detect task, consumed by loop()
volatile uint32_t camLastChatEnd = 0;
volatile bool camDisarm = false;              // a chat just ended: wait for cooldown + absence
volatile uint32_t camLastViewer = 0;          // web live view polled recently
volatile float camFps = 0;
volatile bool camNeedDownload = false;
String camStatus = "";

struct CamBox { const char *label; float score; int x0, y0, x1, y1; };
CamBox camBoxes[12];
volatile int camBoxCount = 0;
volatile uint32_t camBoxesAt = 0;

JsonObject camCfg() {
  JsonObject c = personasDoc["camera"];
  if (c.isNull()) {
    c = personasDoc["camera"].to<JsonObject>();
    c["trigger"] = true;
    c["classes"].to<JsonArray>().add("person");
    c["score"] = 60;          // % confidence needed
    c["cooldown"] = 300;      // s after a chat before the camera can start another
    c["rearm"] = 20;          // s the target must be gone before it can trigger again
    c["snapshot"] = true;     // send Gemini a picture with the greeting
    c["vflip"] = false;
    c["hmirror"] = false;
  }
  return c;
}

bool camClassOn(const char *id) {          // loop()/web context only
  for (JsonVariant v : camCfg()["classes"].as<JsonArray>()) if (v == id) return true;
  return false;
}

// Plain copy of the settings for the detect task (it must never touch personasDoc,
// which the web handlers can rewrite at any time).
struct CamSettings { bool trigger = true; int score = 60, cooldown = 300, rearm = 20; bool cls[4] = {true, false, false, false}; };
volatile CamSettings camSet;

bool camModelsMissing() {
  for (auto &m : camModels)
    if (camClassOn(m.id) && !LittleFS.exists(modelPath(m))) return true;
  return false;
}

void camApplySettings();

// Called from loop() with the wake engine stopped (TLS needs the RAM).
bool camDownloadModels() {
  bool ok = true;
  LittleFS.mkdir("/models");
  for (auto &m : camModels) {
    if (!camClassOn(m.id) || LittleFS.exists(modelPath(m))) continue;
    String url = String(MODELS_URL) + m.file;
    camStatus = String("downloading the ") + m.label + " model...";
    Log.printf("[cam] downloading %s\n", url.c_str());
    NetworkClientSecure client; secureClient(client);
    HTTPClient http;
    http.setTimeout(15000);
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    if (!http.begin(client, url)) { ok = false; continue; }
    int code = http.GET();
    int len = http.getSize();
    if (code != 200) { Log.printf("[cam] model download failed (%d)\n", code); http.end(); ok = false; continue; }
    String tmp = modelPath(m) + ".part";
    File f = LittleFS.open(tmp, "w");
    int got = f ? http.writeToStream(&f) : -1;
    if (f) f.close();
    http.end();
    if (got <= 0 || (len > 0 && got != len)) {
      Log.printf("[cam] model download incomplete (%d of %d bytes)\n", got, len);
      LittleFS.remove(tmp); ok = false; continue;
    }
    LittleFS.rename(tmp, modelPath(m));
    Log.printf("[cam] saved %s (%d bytes)\n", m.file, got);
  }
  camStatus = ok ? "" : "model download failed - will retry";
  camApplySettings();
  return ok;
}

// ---------------------------------------------------------------- camera
static void exioPort0(uint8_t bit, bool high) {
  uint8_t out = tcaRead(0x02), cfg = tcaRead(0x06);
  out = high ? (out | (1 << bit)) : (out & ~(1 << bit));
  tcaWrite(0x02, out);
  tcaWrite(0x06, cfg & ~(1 << bit));       // make it an output
}

void camApplySettings() {
  JsonObject c = camCfg();
  camSet.trigger = c["trigger"] | true;
  camSet.score = c["score"] | 60;
  camSet.cooldown = c["cooldown"] | 300;
  camSet.rearm = c["rearm"] | 20;
  for (int i = 0; i < NUM_CAM_MODELS; i++)
    camSet.cls[i] = camClassOn(camModels[i].id) && LittleFS.exists(modelPath(camModels[i]));
  camModelsDirty = true;
  sensor_t *s = esp_camera_sensor_get();
  if (!s) return;
  s->set_vflip(s, (c["vflip"] | false) ? 1 : 0);
  s->set_hmirror(s, (c["hmirror"] | false) ? 1 : 0);
}

bool camBegin() {
  exioPort0(CAM_EXIO_SEL, true);
  exioPort0(CAM_EXIO_PWDN, false);
  delay(60);

  camera_config_t cfg = {};
  cfg.ledc_channel = LEDC_CHANNEL_7;        // the motors' ledcAttach() takes the low channels
  cfg.ledc_timer = LEDC_TIMER_3;
  cfg.pin_d0 = CAM_PIN_D0; cfg.pin_d1 = CAM_PIN_D1; cfg.pin_d2 = CAM_PIN_D2; cfg.pin_d3 = CAM_PIN_D3;
  cfg.pin_d4 = CAM_PIN_D4; cfg.pin_d5 = CAM_PIN_D5; cfg.pin_d6 = CAM_PIN_D6; cfg.pin_d7 = CAM_PIN_D7;
  cfg.pin_xclk = CAM_PIN_XCLK; cfg.pin_pclk = CAM_PIN_PCLK;
  cfg.pin_vsync = CAM_PIN_VSYNC; cfg.pin_href = CAM_PIN_HREF;
  cfg.pin_sccb_sda = -1; cfg.pin_sccb_scl = -1;
  cfg.sccb_i2c_port = 0;                    // reuse the Wire bus
  cfg.pin_pwdn = -1; cfg.pin_reset = -1;
  cfg.xclk_freq_hz = 20000000;
  cfg.pixel_format = PIXFORMAT_RGB565;      // what the detectors want; JPEG made on demand
  cfg.frame_size = FRAMESIZE_QVGA;          // 320x240
  cfg.fb_count = 1;
  cfg.fb_location = CAMERA_FB_IN_PSRAM;
  cfg.grab_mode = CAMERA_GRAB_WHEN_EMPTY;
  esp_err_t err = esp_camera_init(&cfg);
  if (err != ESP_OK) {
    Log.printf("[cam] no camera found (0x%x) - camera features off\n", err);
    exioPort0(CAM_EXIO_PWDN, true);
    return false;
  }
  sensor_t *s = esp_camera_sensor_get();
  if (s) {
    camera_sensor_info_t *info = esp_camera_sensor_get_info(&s->id);
    camSensor = info ? info->name : "camera";
  }
  camMutex = xSemaphoreCreateMutex();
  camApplySettings();
  camReady = true;
  Log.printf("[cam] %s ready (320x240)\n", camSensor.c_str());
  return true;
}

// Grab a frame and JPEG it (live view / Gemini). quality 0-100.
bool camJpeg(uint8_t **jpg, size_t *len, int quality = 70) {
  if (!camReady) return false;
  if (xSemaphoreTake(camMutex, pdMS_TO_TICKS(1500)) != pdTRUE) return false;
  camera_fb_t *fb = esp_camera_fb_get();
  bool ok = false;
  if (fb) { ok = frame2jpg(fb, quality, jpg, len); esp_camera_fb_return(fb); }
  xSemaphoreGive(camMutex);
  return ok;
}

// Fresh snapshot as base64 JPEG (for the Gemini "look" tool / greeting).
bool camSnapshotB64(String &out) {
  if (!camReady) return false;
  if (xSemaphoreTake(camMutex, pdMS_TO_TICKS(1500)) == pdTRUE) {   // drop the stale buffered frame
    camera_fb_t *fb = esp_camera_fb_get(); if (fb) esp_camera_fb_return(fb);
    xSemaphoreGive(camMutex);
  }
  uint8_t *jpg = nullptr; size_t len = 0;
  if (!camJpeg(&jpg, &len, 80)) return false;
  out = base64::encode(jpg, len);
  free(jpg);
  return out.length() > 0;
}

// ---------------------------------------------------------------- detection task
volatile bool camInferring = false;

// Pause detection and wait for the current inference to finish (before (un)loading models).
void camPauseAndWait() {
  camDetectAllowed = false;
  for (int i = 0; i < 100 && camInferring; i++) delay(20);
}

// Only from loop()/setup() with detection paused and the wake engine stopped:
// opening a model file needs internal RAM the wake engine otherwise holds.
void camLoadModels() {
  camModelsDirty = false;
  for (int i = 0; i < NUM_CAM_MODELS; i++) {
    CamModel &m = camModels[i];
    bool want = camSet.cls[i];
    if (want && !m.det) {
      String p = String("/littlefs") + modelPath(m);
      Log.printf("[cam] loading %s model (internal free %u)\n", m.label, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
      heap_caps_malloc_extmem_enable(0);      // the model's hundreds of small objects -> PSRAM, not internal RAM
      m.det = new CamDetector(p.c_str(), m.pico);
      heap_caps_malloc_extmem_enable(2048);
      Log.printf("[cam] %s model loaded (internal free %u)\n", m.label, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    } else if (!want && m.det) {
      delete m.det; m.det = nullptr;
      Log.printf("[cam] unloaded %s model\n", m.label);
    }
  }
}

static void camDetectTask(void *) {
  uint8_t *frame = (uint8_t *)ps_malloc(320 * 240 * 2);
  uint32_t lastSeen = 0, armedAfter = millis() + 10000;   // let things settle after boot
  int hits = 0;
  bool armed = true;
  uint32_t tFps = millis(); int nFps = 0;
  for (;;) {
    bool trig = camSet.trigger;
    bool viewer = millis() - camLastViewer < 4000;
    if (!camDetectAllowed || (!trig && !viewer)) { camBoxCount = 0; vTaskDelay(pdMS_TO_TICKS(250)); continue; }

    if (camModelsDirty) { vTaskDelay(pdMS_TO_TICKS(200)); continue; }   // loop() is about to reload
    camInferring = true;
    bool any = false;
    for (auto &m : camModels) if (m.det) any = true;
    if (!any || !camDetectAllowed) { camInferring = false; vTaskDelay(pdMS_TO_TICKS(500)); continue; }

    // copy the frame out so the live view isn't blocked while the models run
    int w = 0, h = 0;
    if (xSemaphoreTake(camMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
      camera_fb_t *fb = esp_camera_fb_get();
      if (fb && fb->format == PIXFORMAT_RGB565 && fb->len <= 320 * 240 * 2) {
        memcpy(frame, fb->buf, fb->len); w = fb->width; h = fb->height;
      }
      if (fb) esp_camera_fb_return(fb);
      xSemaphoreGive(camMutex);
    }
    if (!w) { camInferring = false; vTaskDelay(pdMS_TO_TICKS(200)); continue; }

    dl::image::img_t img = {frame, (uint16_t)w, (uint16_t)h, dl::image::DL_IMAGE_PIX_TYPE_RGB565BE};
    float thr = camSet.score / 100.0f;
    CamBox boxes[12]; int nb = 0;
    const char *best = nullptr; float bestScore = 0;
    for (auto &m : camModels) {
      if (!m.det || !camDetectAllowed) continue;
      auto &res = m.det->run(img);
      for (auto &r : res) {
        if (r.score < thr || r.box.size() < 4) continue;
        if (nb < 12) boxes[nb++] = {m.label, r.score, r.box[0], r.box[1], r.box[2], r.box[3]};
        if (r.score > bestScore) { bestScore = r.score; best = m.label; }
      }
    }
    camInferring = false;
    memcpy(camBoxes, boxes, sizeof(CamBox) * nb);
    camBoxCount = nb; camBoxesAt = millis();
    nFps++;
    if (millis() - tFps > 2000) { camFps = nFps * 1000.0f / (millis() - tFps); nFps = 0; tFps = millis(); }

    // ---- trigger: seen twice in a row, after it was gone for a while and the cooldown passed
    uint32_t now = millis();
    if (best) { hits++; lastSeen = now; } else hits = 0;
    if (camDisarm) { camDisarm = false; armed = false; }   // any chat (wake word, button or camera) resets it
    uint32_t cooldown = (uint32_t)camSet.cooldown * 1000, rearm = (uint32_t)camSet.rearm * 1000;
    if (!armed && now - lastSeen > rearm && now - camLastChatEnd > cooldown) armed = true;
    if (trig && armed && now > armedAfter && hits >= 2 && camDetectAllowed && !camTrigger) {
      camTrigger = best;   // labels are string literals, safe to hand over
      armed = false; hits = 0;
      Log.printf("[cam] spotted a %s (%.0f%%) - waking Billy\n", best, bestScore * 100);
    }
    vTaskDelay(pdMS_TO_TICKS(30));
  }
}

void camStartTask() {
  if (camReady) xTaskCreatePinnedToCore(camDetectTask, "camdet", 12288, NULL, 1, NULL, 0);
}

void camSetDetecting(bool on) {
  camDetectAllowed = on;
  if (!on) camBoxCount = 0;
}
void camChatEnded() { camLastChatEnd = millis(); camDisarm = true; }

// ---------------------------------------------------------------- web
String camBoxesJson() {
  String s = "[";
  int n = camBoxCount;
  for (int i = 0; i < n; i++) {
    char b[96];
    snprintf(b, sizeof b, "%s{\"l\":\"%s\",\"s\":%d,\"b\":[%d,%d,%d,%d]}", i ? "," : "", camBoxes[i].label,
             (int)(camBoxes[i].score * 100), camBoxes[i].x0, camBoxes[i].y0, camBoxes[i].x1, camBoxes[i].y1);
    s += b;
  }
  return s + "]";
}

void camStateJson(JsonObject o) {
  o["sensor"] = camSensor;
  o["detecting"] = (bool)camDetectAllowed;
  o["fps"] = (int)(camFps * 10) / 10.0;
  o["status"] = camStatus.length() ? camStatus : (camModelsMissing() ? String("models will download shortly") : String(""));
  o["cfg"] = camCfg();
  JsonArray ms = o["models"].to<JsonArray>();
  for (auto &m : camModels) {
    JsonObject x = ms.add<JsonObject>();
    x["id"] = m.id; x["have"] = LittleFS.exists(modelPath(m)); x["loaded"] = m.det != nullptr;
  }
}

void camRegisterWeb(WebServer &web) {
  web.on("/cam.jpg", HTTP_GET, [&web] {
    camLastViewer = millis();
    if (!camDetectAllowed) {     // chatting: don't let JPEG encoding + Wi-Fi sends starve the Gemini connection
      web.sendHeader("Retry-After", "2");
      web.send(503, "text/plain", "paused while Billy is chatting");
      return;
    }
    uint8_t *jpg = nullptr; size_t len = 0;
    if (!camJpeg(&jpg, &len, 60)) { web.send(503, "text/plain", "no camera frame"); return; }
    web.sendHeader("Cache-Control", "no-store");
    web.sendHeader("X-Det", camBoxesJson());
    web.sendHeader("X-Det-Age", String(millis() - camBoxesAt));
    web.setContentLength(len);
    web.send(200, "image/jpeg", "");
    web.sendContent((const char *)jpg, len);
    free(jpg);
  });
  web.on("/api/cam", HTTP_POST, [&web] {
    PDoc in;
    if (deserializeJson(in, web.arg("plain"))) { web.send(400, "text/plain", "bad json"); return; }
    JsonObject c = camCfg();
    for (const char *k : {"trigger", "snapshot", "vflip", "hmirror"})
      if (in[k].is<bool>()) c[k] = in[k].as<bool>();
    for (const char *k : {"score", "cooldown", "rearm"})
      if (in[k].is<int>()) c[k] = in[k].as<int>();
    if (in["classes"].is<JsonArray>()) {
      JsonArray a = c["classes"].to<JsonArray>();
      for (JsonVariant v : in["classes"].as<JsonArray>())
        for (auto &m : camModels) if (v == m.id) a.add(m.id);
    }
    c["score"] = constrain((int)(c["score"] | 60), 20, 95);
    savePersonas();
    camApplySettings();
    if (camModelsMissing()) camNeedDownload = true;
    web.send(200, "text/plain", "ok");
  });
}
#endif  // SASSY_CAMERA
