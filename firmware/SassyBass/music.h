#pragma once
// ---------------------------------------------------------------------------
//  Songs: MP3s on the micro-SD card (folder /music), uploaded from the web page.
//  Decoded with the Helix fixed-point MP3 decoder (src/helixmp3), mixed to mono,
//  resampled to 24 kHz and fed into the same playback path as Gemini's voice,
//  so lip sync, volume and the speaker FIR all just work.
//
//  Waveshare ESP32-S3-AUDIO-Board SD slot: SDMMC 1-bit, CLK 40, CMD 42, D0 41,
//  TCA9555 EXIO3 = D3 (pulled high to select SD mode).
// ---------------------------------------------------------------------------
#include <SD_MMC.h>
#include <WebServer.h>
#include "logtee.h"
#include "persona.h"
extern "C" {
#include "src/helixmp3/mp3dec.h"
}

#define SD_CLK_PIN 40
#define SD_CMD_PIN 42
#define SD_D0_PIN  41
#define SD_EXIO_D3 3
#define MUSIC_DIR  "/music"

void tcaWrite(uint8_t reg, uint8_t val);
uint8_t tcaRead(uint8_t reg);
extern StreamBufferHandle_t playBuf;
extern volatile bool flushRequested;
extern volatile bool replyComplete;

bool sdOk = false;
volatile bool songPlaying = false;      // decoder running or audio still queued
volatile bool songStopReq = false;
volatile bool songDecoding = false;
volatile int songLevel = 0;             // 0-100 loudness, for the body animation
volatile uint32_t songBeatAt = 0;       // last detected beat (millis)
String songNow;                         // file name playing
String songPending;                     // started by the voice tool once the chat ends

bool sdBegin() {
  // EXIO3 high = SD card D3 (card select) - port 0 output
  uint8_t out = tcaRead(0x02), cfg = tcaRead(0x06);
  tcaWrite(0x02, out | (1 << SD_EXIO_D3));
  tcaWrite(0x06, cfg & ~(1 << SD_EXIO_D3));
  delay(10);
  if (!SD_MMC.setPins(SD_CLK_PIN, SD_CMD_PIN, SD_D0_PIN)) { Log.println("[sd] pin setup failed"); return false; }
  if (!SD_MMC.begin("/sdcard", true /*1-bit*/, false /*never format*/, 20000)) {
    Log.println("[sd] no SD card (songs off)");
    return false;
  }
  if (!SD_MMC.exists(MUSIC_DIR)) SD_MMC.mkdir(MUSIC_DIR);
  sdOk = true;
  Log.printf("[sd] card ready: %llu MB, %llu MB free\n", SD_MMC.totalBytes() >> 20,
             (SD_MMC.totalBytes() - SD_MMC.usedBytes()) >> 20);
  return true;
}

static bool isMp3(const String &n) { String l = n; l.toLowerCase(); return l.endsWith(".mp3"); }

void songList(std::vector<String> &out) {
  out.clear();
  if (!sdOk) return;
  File dir = SD_MMC.open(MUSIC_DIR);
  if (!dir) return;
  for (File f = dir.openNextFile(); f; f = dir.openNextFile())
    if (!f.isDirectory() && isMp3(f.name())) out.push_back(f.name());
  dir.close();
  std::sort(out.begin(), out.end(), [](const String &a, const String &b) { return a.compareTo(b) < 0; });
}

static String songTitle(const String &file) {   // "Take_Me_To_The_River.mp3" -> "Take Me To The River"
  String t = file.substring(0, file.length() - 4);
  t.replace('_', ' ');
  return t;
}

// Fuzzy match a spoken name to a file. Empty -> random.
String songFind(const String &want) {
  std::vector<String> all; songList(all);
  if (all.empty()) return "";
  if (want.length() == 0) return all[esp_random() % all.size()];
  String w = want; w.toLowerCase();
  int bestScore = 0; String best;
  for (auto &f : all) {
    String t = songTitle(f); t.toLowerCase();
    if (t == w) return f;
    int score = t.indexOf(w) >= 0 ? 1000 : 0;
    // count matching words
    int start = 0;
    while (start < (int)w.length()) {
      int sp = w.indexOf(' ', start); if (sp < 0) sp = w.length();
      String word = w.substring(start, sp);
      if (word.length() > 2 && t.indexOf(word) >= 0) score += 10 + word.length();
      start = sp + 1;
    }
    if (score > bestScore) { bestScore = score; best = f; }
  }
  return best;
}

// ---------------------------------------------------------------- decoder task
static void songTask(void *arg) {
  String *pathp = (String *)arg;
  String path = *pathp; delete pathp;
  File f = SD_MMC.open(path);
  HMP3Decoder dec = MP3InitDecoder();
  const int INBUF = 8192;
  uint8_t *in = (uint8_t *)heap_caps_malloc(INBUF, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  int16_t *pcm = (int16_t *)heap_caps_malloc(1152 * 2 * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  int16_t *mono = (int16_t *)heap_caps_malloc(1152 * 2 * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!f || !dec || !in || !pcm || !mono) {
    Log.printf("[song] couldn't start %s\n", path.c_str());
  } else {
    // skip an ID3v2 tag (album art can be big)
    uint8_t hdr[10];
    if (f.read(hdr, 10) == 10 && memcmp(hdr, "ID3", 3) == 0) {
      uint32_t sz = ((hdr[6] & 0x7f) << 21) | ((hdr[7] & 0x7f) << 14) | ((hdr[8] & 0x7f) << 7) | (hdr[9] & 0x7f);
      f.seek(10 + sz + ((hdr[5] & 0x10) ? 10 : 0));
    } else f.seek(0);

    int have = 0;
    uint8_t *rp = in;
    bool eof = false;
    // resampler state: biquad low-pass (anti-alias) + linear interpolation to 24 kHz
    float b0 = 0, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
    int srcRate = 0;
    double phase = 0, step = 1;
    float prev = 0;
    float envFast = 0, envSlow = 0;
    const float GAIN = 0.7f;          // headroom for loud masters
    while (!songStopReq) {
      if (!eof && have < INBUF / 2) {   // refill
        memmove(in, rp, have); rp = in;
        int n = f.read(in + have, INBUF - have);
        if (n <= 0) eof = true; else have += n;
      }
      if (have <= 0) break;
      int off = MP3FindSyncWord(rp, have);
      if (off < 0) { if (eof) break; have = 0; continue; }
      rp += off; have -= off;
      int err = MP3Decode(dec, &rp, &have, pcm, 0);
      if (err) {
        if (err == ERR_MP3_INDATA_UNDERFLOW || err == ERR_MP3_MAINDATA_UNDERFLOW) { if (eof) break; continue; }
        if (have > 0) { rp++; have--; }   // skip bad byte and resync
        continue;
      }
      MP3FrameInfo fi; MP3GetLastFrameInfo(dec, &fi);
      if (fi.samprate != srcRate) {     // (re)design the filter for this rate
        srcRate = fi.samprate;
        float fc = std::min(10000.0f, srcRate * 0.42f);
        float w0 = 2 * PI * fc / srcRate, alpha = sinf(w0) / (2 * 0.7071f), cs = cosf(w0), a0 = 1 + alpha;
        b0 = (1 - cs) / 2 / a0; b1 = (1 - cs) / a0; b2 = b0; a1 = -2 * cs / a0; a2 = (1 - alpha) / a0;
        step = (double)srcRate / API_OUT_RATE;
        Log.printf("[song] %d Hz, %d ch, %d kbps\n", fi.samprate, fi.nChans, fi.bitrate / 1000);
      }
      int frames = fi.outputSamps / fi.nChans;
      // mono + low-pass + resample
      int nOut = 0;
      long levelSum = 0;
      for (int i = 0; i < frames; i++) {
        float x = fi.nChans == 2 ? (pcm[2 * i] + pcm[2 * i + 1]) * 0.5f : pcm[i];
        float y = b0 * x + z1; z1 = b1 * x - a1 * y + z2; z2 = b2 * x - a2 * y;   // biquad (DF2T)
        levelSum += (long)fabsf(x);
        while (phase < 1.0) {           // emit output samples between prev and y
          float v = (prev + (y - prev) * (float)phase) * GAIN;
          mono[nOut++] = (int16_t)constrain((int)v, -32768, 32767);
          phase += step;
        }
        phase -= 1.0;
        prev = y;
      }
      // loudness + crude beat detection for the tail
      float lvl = frames ? (float)levelSum / frames : 0;
      envFast = envFast * 0.6f + lvl * 0.4f;
      envSlow = envSlow * 0.97f + lvl * 0.03f;
      songLevel = constrain((int)(envFast / 80), 0, 100);
      if (envFast > envSlow * 1.45f && envFast > 1500) songBeatAt = millis();
      // queue it (blocks while the playback buffer is full)
      size_t bytes = nOut * 2, sent = 0;
      while (sent < bytes && !songStopReq)
        sent += xStreamBufferSend(playBuf, (uint8_t *)mono + sent, bytes - sent, pdMS_TO_TICKS(200));
    }
  }
  if (f) f.close();
  if (dec) MP3FreeDecoder(dec);
  free(in); free(pcm); free(mono);
  if (songStopReq) flushRequested = true;
  songDecoding = false;
  vTaskDelete(NULL);
}

bool songStart(const String &file) {
  if (!sdOk || songDecoding) return false;
  String path = String(MUSIC_DIR) + "/" + file;
  if (!SD_MMC.exists(path)) { Log.printf("[song] %s not found\n", path.c_str()); return false; }
  songNow = file;
  songStopReq = false;
  songDecoding = true;
  songPlaying = true;
  replyComplete = true;                 // playback path: no jitter-buffer wait
  Log.printf("[song] playing %s\n", file.c_str());
  xTaskCreatePinnedToCore(songTask, "song", 8192, new String(path), 3, NULL, 0);
  return true;
}

void songStop() {
  if (!songPlaying) return;
  songStopReq = true;
  flushRequested = true;
}

// ---------------------------------------------------------------- web
static File upFile;
static uint8_t *upBuf = nullptr;
static size_t upLen = 0;
static String upErr;

static String cleanName(String n) {
  int s = n.lastIndexOf('/'); if (s >= 0) n = n.substring(s + 1);
  s = n.lastIndexOf('\\'); if (s >= 0) n = n.substring(s + 1);
  String o;
  for (char c : n) o += (isalnum((unsigned char)c) || strchr(" ._-()'&,!", c)) ? c : '_';
  o.trim();
  if (o.length() > 80) o = o.substring(0, 76) + ".mp3";
  return o;
}

void musicStateJson(JsonObject o) {
  o["sd"] = sdOk;
  if (!sdOk) return;
  o["freeMB"] = (uint32_t)((SD_MMC.totalBytes() - SD_MMC.usedBytes()) >> 20);
  o["totalMB"] = (uint32_t)(SD_MMC.totalBytes() >> 20);
  o["playing"] = songPlaying ? songNow : String("");
  JsonArray a = o["songs"].to<JsonArray>();
  File dir = SD_MMC.open(MUSIC_DIR);
  if (dir) {
    std::vector<std::pair<String, uint32_t>> v;
    for (File f = dir.openNextFile(); f; f = dir.openNextFile())
      if (!f.isDirectory() && isMp3(f.name())) v.push_back({f.name(), (uint32_t)f.size()});
    dir.close();
    std::sort(v.begin(), v.end(), [](auto &x, auto &y) { return x.first.compareTo(y.first) < 0; });
    for (auto &p : v) { JsonObject s = a.add<JsonObject>(); s["f"] = p.first; s["kb"] = p.second / 1024; }
  }
}

bool billyChatting();
void songRequest(const String &file);   // main sketch: start a song from the idle state

void musicRegisterWeb(WebServer &web) {
  web.on("/api/music/upload", HTTP_POST,
    [&web] {   // done
      if (upErr.length()) web.send(400, "text/plain", upErr);
      else web.send(200, "text/plain", "ok");
    },
    [&web] {   // chunks
      HTTPUpload &up = web.upload();
      if (up.status == UPLOAD_FILE_START) {
        upErr = "";
        String name = cleanName(up.filename);
        if (!sdOk) upErr = "no SD card";
        else if (!isMp3(name)) upErr = "only .mp3 files";
        else if (billyChatting()) upErr = "Billy is chatting - upload when he's done";
        if (upErr.length()) return;
        if (!upBuf) upBuf = (uint8_t *)heap_caps_malloc(32768, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        upLen = 0;
        upFile = SD_MMC.open(String(MUSIC_DIR) + "/" + name + ".part", FILE_WRITE);
        if (!upFile) upErr = "can't write to the SD card";
        else Log.printf("[sd] receiving %s\n", name.c_str());
      } else if (up.status == UPLOAD_FILE_WRITE && !upErr.length() && upFile) {
        size_t n = up.currentSize, off = 0;
        while (off < n) {                // batch into 32 KB writes (much faster on SD)
          size_t c = std::min(n - off, (size_t)32768 - upLen);
          memcpy(upBuf + upLen, up.buf + off, c); upLen += c; off += c;
          if (upLen == 32768) {
            if (upFile.write(upBuf, upLen) != upLen) { upErr = "SD card full?"; break; }
            upLen = 0;
          }
        }
      } else if (up.status == UPLOAD_FILE_END && upFile) {
        String name = cleanName(up.filename);
        if (!upErr.length() && upLen && upFile.write(upBuf, upLen) != upLen) upErr = "SD card full?";
        upFile.close();
        String part = String(MUSIC_DIR) + "/" + name + ".part", fin = String(MUSIC_DIR) + "/" + name;
        if (upErr.length()) SD_MMC.remove(part);
        else { SD_MMC.remove(fin); SD_MMC.rename(part, fin); Log.printf("[sd] saved %s (%u KB)\n", name.c_str(), (unsigned)(up.totalSize / 1024)); }
      } else if (up.status == UPLOAD_FILE_ABORTED && upFile) {
        upFile.close();
        SD_MMC.remove(String(MUSIC_DIR) + "/" + cleanName(up.filename) + ".part");
        upErr = "upload interrupted";
      }
    });
  web.on("/api/music/delete", HTTP_POST, [&web] {
    PDoc in; deserializeJson(in, web.arg("plain"));
    String f = cleanName(in["f"] | "");
    if (songPlaying && f == songNow) songStop();
    bool ok = sdOk && SD_MMC.remove(String(MUSIC_DIR) + "/" + f);
    web.send(ok ? 200 : 400, "text/plain", ok ? "ok" : "couldn't delete");
  });
  web.on("/api/music/play", HTTP_POST, [&web] {
    PDoc in; deserializeJson(in, web.arg("plain"));
    if (billyChatting()) { web.send(409, "text/plain", "Billy is chatting - ask him to play it, or try after"); return; }
    String f = cleanName(in["f"] | "");
    if (f.isEmpty()) f = songFind("");
    songRequest(f);
    web.send(200, "text/plain", "ok");
  });
  web.on("/api/music/stop", HTTP_POST, [&web] { songStop(); web.send(200, "text/plain", "ok"); });
}

// Gemini tools (only declared when an SD card with songs is present)
static const char MUSIC_TOOL_DECLS[] PROGMEM = R"JSON(
  {"name":"list_songs","description":"List the songs Billy can play (MP3s on his SD card). Call when asked what songs he knows or can sing."},
  {"name":"play_song","description":"Sing/play a song from Billy's SD card. Call when asked to sing or play music. Leave name empty for a random song. Say a short intro; the song starts as soon as you stop talking and ends the conversation.","parameters":{"type":"OBJECT","properties":{"name":{"type":"STRING","description":"Song title, or part of it"}}}},)JSON";

String musicListForAi() {
  std::vector<String> all; songList(all);
  if (all.empty()) return "there are no songs on the SD card yet - tell them to upload MP3s on Billy's web page";
  String s = "songs available: ";
  for (size_t i = 0; i < all.size() && i < 40; i++) { if (i) s += "; "; s += songTitle(all[i]); }
  return s;
}
