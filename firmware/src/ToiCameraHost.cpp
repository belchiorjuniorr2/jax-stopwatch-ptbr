#include "ToiCameraHost.h"
#include "config.h"

#if STACKCHAN_DEVICE_STOPWATCH

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <M5Unified.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_heap_caps.h>
#include <math.h>

#include "AudioController.h"
#include "FaceController.h"
#include "RelayCerts.h"
#include "RelayVoice.h"
#include "config.h"
#include "fonts/PtBrDejaVu12.h"

#if __has_include("config_relay.h")
#include "config_relay.h"
#else
#include "config_relay.example.h"
#endif

#ifndef TOICAMERA_WORKER_URL
#ifdef WORKER_URL
#define TOICAMERA_WORKER_URL WORKER_URL
#else
#define TOICAMERA_WORKER_URL ""
#endif
#endif

#ifndef TOICAMERA_DEVICE_TOKEN
#define TOICAMERA_DEVICE_TOKEN ""
#endif

#ifndef TOI_AP_SSID
#define TOI_AP_SSID "ToiCamera"
#endif
#ifndef TOI_AP_PASS
#define TOI_AP_PASS "toi-cam-2026"
#endif

extern FaceController faceController;
extern AudioController audioController;
extern bool displayOn;
extern bool infoScreenVisible;
void setInfoScreenVisible(bool visible);
void noteUserActivity(unsigned long now);
void pauseStreetPassRadio(const char* reason);
void resumeStreetPassRadio();

namespace ToiCameraHost {
namespace {

enum class State : uint8_t { Off, Finder, Result, Error };

struct WifiCred {
  const char* ssid;
  const char* pass;
};

static const WifiCred kWifi[] = WIFI_NETWORKS;
static constexpr size_t kWifiCount = sizeof(kWifi) / sizeof(kWifi[0]);

static constexpr size_t kMaxJpeg = 512 * 1024;
static constexpr size_t kStreamBufCap = 180 * 1024;
static constexpr int kTextWidth = 320;

static State state = State::Off;
static bool sessionOpen = false;
static bool camOk = false;
static bool discoveryDone = false;
static String camBase;
static String caption;
static String detailText;
static String lastError;

static uint8_t* jpegBuf = nullptr;
static size_t jpegLen = 0;
static uint8_t* retainBuf = nullptr;
static size_t retainLen = 0;
static size_t retainCap = 0;
static uint32_t retainAt = 0;

static WiFiClient streamClient;
static uint8_t* streamBuf = nullptr;
static size_t streamLen = 0;
static bool streamInJpeg = false;
static uint32_t streamLastFrameAt = 0;
static int previewFails = 0;
static uint32_t lastDiscoverMs = 0;

enum class ChunkState : uint8_t { Header, Size, Data, CrLf };
static ChunkState chunkState = ChunkState::Header;
static String chunkLine;
static size_t chunkRemain = 0;
static bool chunked = false;

static M5Canvas resultCanvas(&M5.Display);
static bool resultCanvasReady = false;
static int resultScrollY = 0;
static int resultTextHeight = 0;
static int touchStartY = 0;
static int touchLastY = 0;
static bool touchDragging = false;
static bool pageTouchTracking = false;
static int32_t pageTouchStartX = 0;
static int32_t pageTouchStartY = 0;
static bool pageSwipeDone = false;
static constexpr int kFotoCx = 233;
static constexpr int kFotoCy = 392;
static constexpr int kFotoR = 34;

static WiFiClientSecure analyzeClient;
static HTTPClient analyzeHttp;
static bool analyzeReady = false;

static void pump() {
  M5.update();
  delay(1);
}

static void showStatus(const char* msg, uint16_t color = TFT_WHITE) {
  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.setFont(&fonts::PtBrDejaVu12);
  M5.Display.setTextSize(2);
  M5.Display.setTextColor(color, TFT_BLACK);
  M5.Display.setTextDatum(middle_center);
  const String text = msg ? msg : "";
  int lineCount = 1;
  for (int at = text.indexOf('\n'); at >= 0; at = text.indexOf('\n', at + 1)) {
    ++lineCount;
  }
  constexpr int kLineSpacing = 36;
  const int firstY = M5.Display.height() / 2 - ((lineCount - 1) * kLineSpacing) / 2;
  int lineStart = 0;
  for (int line = 0; line < lineCount; ++line) {
    const int lineEnd = text.indexOf('\n', lineStart);
    M5.Display.drawString(
        text.substring(lineStart, lineEnd >= 0 ? lineEnd : text.length()),
        M5.Display.width() / 2, firstY + line * kLineSpacing);
    lineStart = lineEnd >= 0 ? lineEnd + 1 : text.length();
  }
  M5.Display.setTextDatum(top_left);
  M5.Display.setTextSize(1);
}

static void drawFinderChrome() {
  M5.Display.setFont(&fonts::PtBrDejaVu12);
  M5.Display.setTextSize(1);
  M5.Display.setTextDatum(middle_center);
  M5.Display.setTextColor(TFT_YELLOW, TFT_BLACK);
  M5.Display.fillCircle(kFotoCx, kFotoCy, kFotoR, TFT_WHITE);
  M5.Display.drawCircle(kFotoCx, kFotoCy, kFotoR, TFT_YELLOW);
  M5.Display.setTextColor(TFT_BLACK, TFT_WHITE);
  M5.Display.drawString("Foto", kFotoCx, kFotoCy);
  M5.Display.setTextColor(TFT_DARKGREY, TFT_BLACK);
  M5.Display.drawString("Deslize para voltar   Amarelo: foto", M5.Display.width() / 2, 28);
  if (WiFi.status() != WL_CONNECTED) {
    M5.Display.setTextColor(TFT_ORANGE, TFT_BLACK);
    M5.Display.drawString("Sem internet (sem IA)", M5.Display.width() / 2, 348);
  }
  if (!camOk) {
    M5.Display.setTextColor(TFT_ORANGE, TFT_BLACK);
    M5.Display.drawString("Câmera não encontrada", M5.Display.width() / 2, 366);
  }
  M5.Display.setTextDatum(top_left);
}

static void showFinderIdle() {
  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.setFont(&fonts::PtBrDejaVu12);
  M5.Display.setTextDatum(middle_center);
  M5.Display.setTextSize(2);
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.drawString("Câmera IA", M5.Display.width() / 2, 180);
  M5.Display.setTextSize(1);
  drawFinderChrome();
}

static void drawBusy(const char* label, uint16_t color) {
  const int w = 240, h = 32, x = (M5.Display.width() - w) / 2, y = 26;
  M5.Display.fillRoundRect(x, y, w, h, 16, TFT_BLACK);
  M5.Display.drawRoundRect(x, y, w, h, 16, color);
  M5.Display.setFont(&fonts::PtBrDejaVu12);
  M5.Display.setTextSize(1);
  M5.Display.setTextDatum(middle_center);
  M5.Display.setTextColor(color, TFT_BLACK);
  M5.Display.drawString(label, M5.Display.width() / 2, y + h / 2 + 1);
  M5.Display.setTextDatum(top_left);
}

static void keepWifiSleepForBle();

static bool reconnectHomeWifi() {
  if (WiFi.status() == WL_CONNECTED) return true;
  showStatus("Reconectando Wi-Fi...");
  for (size_t i = 0; i < kWifiCount; ++i) {
    if (kWifi[i].ssid == nullptr || kWifi[i].ssid[0] == '\0') continue;
    WiFi.begin(kWifi[i].ssid, kWifi[i].pass);
    keepWifiSleepForBle();
    for (int n = 0; n < 24 && WiFi.status() != WL_CONNECTED; ++n) {
      delay(250);
      pump();
    }
    if (WiFi.status() == WL_CONNECTED) {
      Serial.printf("[toi] STA ok ssid=%s\n", WiFi.SSID().c_str());
      return true;
    }
    WiFi.disconnect(false, false);
  }
  Serial.println("[toi] STA reconnect failed");
  return false;
}

// Jax keeps NimBLE up. ESP-IDF abort()s if Wi-Fi modem sleep is off while
// Bluetooth is enabled: "Should enable WiFi modem sleep when both WiFi and
// Bluetooth are enabled". Mode switches can drop the sleep setting, so every
// camera radio change puts WIFI_PS_MIN_MODEM back. Do not deinit BLE here:
// this firmware already reboots if NimBLE starts after STA is connected.
static void keepWifiSleepForBle() {
  WiFi.setSleep(true);
}

static void startSoftAp() {
  WiFi.mode(WIFI_AP_STA);
  keepWifiSleepForBle();
  WiFi.softAP(TOI_AP_SSID, TOI_AP_PASS);
  keepWifiSleepForBle();
  Serial.printf("[toi] softAP up ip=%s ch=%d sleep=on\n",
                WiFi.softAPIP().toString().c_str(), WiFi.channel());
}

static void stopSoftAp() {
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  keepWifiSleepForBle();
}

static uint8_t* readBody(HTTPClient& http, size_t maxLen, size_t& outLen) {
  const int contentLen = http.getSize();
  WiFiClient* stream = http.getStreamPtr();
  size_t cap = (contentLen > 0) ? (size_t)contentLen : (64 * 1024);
  if (cap > maxLen) return nullptr;
  uint8_t* buf = (uint8_t*)ps_malloc(cap);
  if (!buf) return nullptr;

  size_t got = 0;
  uint32_t lastData = millis();
  while (http.connected() && (contentLen < 0 || got < (size_t)contentLen)) {
    size_t avail = stream->available();
    if (avail) {
      if (got + avail > cap) {
        if (contentLen > 0 || cap >= maxLen) break;
        size_t newCap = min(cap * 2, maxLen);
        uint8_t* grown = (uint8_t*)ps_realloc(buf, newCap);
        if (!grown) break;
        buf = grown;
        cap = newCap;
      }
      got += stream->readBytes(buf + got, min(avail, cap - got));
      lastData = millis();
    } else if (millis() - lastData > 4000) {
      break;
    } else {
      delay(1);
    }
  }
  if (got == 0 || (contentLen > 0 && got != (size_t)contentLen)) {
    free(buf);
    return nullptr;
  }
  outLen = got;
  return buf;
}

static bool camGet(const String& pathAndQuery, uint16_t timeoutMs = 3000) {
  if (camBase.isEmpty()) return false;
  HTTPClient http;
  http.setTimeout(timeoutMs);
  if (!http.begin(camBase + pathAndQuery)) return false;
  const int code = http.GET();
  http.end();
  return code == HTTP_CODE_OK;
}

static bool cameraReachable() {
  if (!camBase.isEmpty() && camGet("/api/v1/get_mac", 2000)) return true;
  const IPAddress ap = WiFi.softAPIP();
  const String net = String(ap[0]) + "." + ap[1] + "." + ap[2] + ".";
  for (int host = 2; host <= 8; ++host) {
    camBase = "http://" + net + host;
    if (camGet("/api/v1/get_mac", 800)) {
      Serial.printf("[toi] camera found at %s stations=%d\n", camBase.c_str(),
                    WiFi.softAPgetStationNum());
      return true;
    }
    pump();
  }
  Serial.printf("[toi] camera not found stations=%d\n", WiFi.softAPgetStationNum());
  camBase = "";
  return false;
}

static void powerCycleCamera() {
  M5.Power.setExtOutput(false);
  delay(1500);
  M5.Power.setExtOutput(true);
}

static void streamStop();

static bool pairCamera() {
  showStatus("Pareando câmera...");
  Serial.println("[toi] pair: power-cycle camera");
  streamStop();
  powerCycleCamera();
  for (int i = 0; i < 32; ++i) {
    delay(250);
    pump();
  }

  WiFi.softAPdisconnect(true);
  WiFi.disconnect(true);
  delay(300);
  WiFi.mode(WIFI_STA);
  keepWifiSleepForBle();
  bool joined = false;
  for (int attempt = 0; attempt < 3 && !joined; ++attempt) {
    WiFi.begin("UnitCamS3-WiFi");
    keepWifiSleepForBle();
    for (int i = 0; i < 24 && WiFi.status() != WL_CONNECTED; ++i) {
      delay(500);
      pump();
    }
    joined = WiFi.status() == WL_CONNECTED;
    Serial.printf("[toi] pair: join UnitCamS3-WiFi attempt %d -> %s\n", attempt + 1,
                  joined ? "ok" : "FAIL");
    if (!joined) {
      WiFi.disconnect(true);
      delay(800);
    }
  }

  bool ok = false;
  if (joined) {
    JsonDocument doc;
    doc["wifiSsid"] = TOI_AP_SSID;
    doc["wifiPass"] = TOI_AP_PASS;
    doc["startPoster"] = "no";
    doc["postInterval"] = 5;
    doc["nickname"] = "ToiCamera";
    doc["timeZone"] = "GMT-3";
    String body;
    serializeJson(doc, body);
    HTTPClient http;
    http.setTimeout(5000);
    if (http.begin("http://192.168.4.1/api/v1/set_config")) {
      http.addHeader("Content-Type", "application/json");
      const int code = http.POST(body);
      ok = code == HTTP_CODE_OK;
      Serial.printf("[toi] pair: set_config -> HTTP %d\n", code);
      http.end();
    }
  }
  WiFi.disconnect(true);

  WiFi.mode(WIFI_AP_STA);
  keepWifiSleepForBle();
  reconnectHomeWifi();
  startSoftAp();
  powerCycleCamera();
  showStatus(ok ? "Aguardando câmera..." : "Buscando câmera...");
  M5.Display.setFont(&fonts::PtBrDejaVu12);
  M5.Display.setTextSize(1);
  M5.Display.setTextDatum(middle_center);
  M5.Display.setTextColor(TFT_ORANGE, TFT_BLACK);
  M5.Display.drawString("LED aceso? Reconecte o Grove", M5.Display.width() / 2, 340);
  M5.Display.setTextDatum(top_left);

  for (int i = 0; i < 20; ++i) {
    for (int n = 0; n < 10; ++n) {
      delay(250);
      pump();
    }
    if (cameraReachable()) return true;
  }
  Serial.println("[toi] pair: camera never joined SoftAP");
  return false;
}

static void configureCamera() {
  static const char* kInit[] = {
      "/api/v1/control?var=awb&val=1",
      "/api/v1/control?var=awb_gain&val=1",
      "/api/v1/control?var=aec&val=1",
      "/api/v1/control?var=agc&val=1",
      "/api/v1/control?var=gainceiling&val=2",
      "/api/v1/control?var=framesize&val=6",
      "/api/v1/control?var=quality&val=1",
  };
  for (auto path : kInit) {
    const bool ok = camGet(path);
    Serial.printf("[toi] camcfg %s -> %s\n", path, ok ? "ok" : "FAIL");
  }
}

static void streamStop() {
  streamClient.stop();
  streamLen = 0;
  streamInJpeg = false;
  chunkState = ChunkState::Header;
  chunkLine = "";
  chunkRemain = 0;
  chunked = false;
}

static bool streamConnect() {
  if (camBase.length() < 8) return false;
  const String host = camBase.substring(7);
  if (!streamClient.connect(host.c_str(), 80, 1500)) return false;
  streamClient.print("GET /api/v1/stream HTTP/1.1\r\nHost: " + host + "\r\n\r\n");
  streamLen = 0;
  streamInJpeg = false;
  chunkState = ChunkState::Header;
  chunkLine = "";
  chunkRemain = 0;
  chunked = false;
  if (!streamBuf) streamBuf = (uint8_t*)ps_malloc(kStreamBufCap);
  Serial.println("[toi] finder: stream connected");
  return streamBuf != nullptr;
}

static void feedJpeg(const uint8_t* data, size_t n) {
  if (!streamBuf) return;
  if (streamLen + n > kStreamBufCap) {
    streamLen = 0;
    streamInJpeg = false;
  }
  memcpy(streamBuf + streamLen, data, n);
  streamLen += n;

  if (!streamInJpeg) {
    for (size_t i = 0; i + 1 < streamLen; ++i) {
      if (streamBuf[i] == 0xFF && streamBuf[i + 1] == 0xD8) {
        memmove(streamBuf, streamBuf + i, streamLen - i);
        streamLen -= i;
        streamInJpeg = true;
        break;
      }
    }
    if (!streamInJpeg && streamLen > 1) {
      streamBuf[0] = streamBuf[streamLen - 1];
      streamLen = 1;
    }
  }
  if (!streamInJpeg) return;

  for (size_t i = 2; i + 1 < streamLen; ++i) {
    if (streamBuf[i] == 0xFF && streamBuf[i + 1] == 0xD9) {
      const size_t frameLen = i + 2;
      if (frameLen > retainCap) {
        free(retainBuf);
        retainCap = frameLen + 8192;
        retainBuf = (uint8_t*)ps_malloc(retainCap);
        if (!retainBuf) retainCap = 0;
      }
      if (retainBuf) {
        memcpy(retainBuf, streamBuf, frameLen);
        retainLen = frameLen;
        retainAt = millis();
      }
      if (state == State::Finder) {
        const float scale = M5.Display.width() / 320.0f;
        M5.Display.drawJpg(streamBuf, frameLen, 0,
                           (int)((M5.Display.height() - 240 * scale) / 2),
                           M5.Display.width(), (int)(240 * scale), 0, 0, scale, scale);
        drawFinderChrome();
      }
      memmove(streamBuf, streamBuf + frameLen, streamLen - frameLen);
      streamLen -= frameLen;
      streamInJpeg = false;
      streamLastFrameAt = millis();
      break;
    }
  }
}

static void previewTick() {
  if (!streamClient.connected()) {
    if (!streamConnect()) {
      if (++previewFails >= 5) {
        camOk = false;
        previewFails = 0;
        streamStop();
        showFinderIdle();
      }
      return;
    }
    previewFails = 0;
    streamLastFrameAt = millis();
  }
  if (!streamBuf) return;

  uint8_t tmp[1460];
  int budget = 16 * 1024;
  while (budget > 0) {
    const int avail = streamClient.available();
    if (avail <= 0) break;

    if (chunkState == ChunkState::Header || chunkState == ChunkState::Size ||
        chunkState == ChunkState::CrLf) {
      const char c = (char)streamClient.read();
      --budget;
      if (chunkState == ChunkState::Header) {
        chunkLine += c;
        if (chunkLine.length() > 800) chunkLine = chunkLine.substring(400);
        if (chunkLine.endsWith("\r\n\r\n")) {
          chunked = chunkLine.indexOf("chunked") >= 0;
          chunkLine = "";
          chunkState = chunked ? ChunkState::Size : ChunkState::Data;
          if (!chunked) chunkRemain = SIZE_MAX;
        }
      } else if (chunkState == ChunkState::Size) {
        chunkLine += c;
        if (chunkLine.endsWith("\r\n")) {
          chunkRemain = strtoul(chunkLine.c_str(), nullptr, 16);
          chunkLine = "";
          chunkState = chunkRemain ? ChunkState::Data : ChunkState::Header;
        }
      } else {
        chunkLine += c;
        if (chunkLine.endsWith("\r\n")) {
          chunkLine = "";
          chunkState = ChunkState::Size;
        }
      }
      continue;
    }

    const size_t want = min(min((size_t)avail, (size_t)budget), min(chunkRemain, sizeof(tmp)));
    const int n = streamClient.read(tmp, want);
    if (n <= 0) break;
    budget -= n;
    feedJpeg(tmp, (size_t)n);
    if (chunked) {
      chunkRemain -= (size_t)n;
      if (chunkRemain == 0) chunkState = ChunkState::CrLf;
    }
  }
  if (streamClient.connected() && millis() - streamLastFrameAt > 6000) {
    Serial.println("[toi] finder: stream stalled, reconnecting");
    streamStop();
  }
}

static bool captureFromCam(bool useRetained) {
  free(jpegBuf);
  jpegBuf = nullptr;
  jpegLen = 0;

  if (useRetained && retainBuf && retainLen && millis() - retainAt < 2000) {
    jpegBuf = (uint8_t*)ps_malloc(retainLen);
    if (jpegBuf) {
      memcpy(jpegBuf, retainBuf, retainLen);
      jpegLen = retainLen;
      Serial.printf("[toi] capture: finder frame %u bytes\n", (unsigned)retainLen);
      return true;
    }
  }
  if (camBase.isEmpty() && !cameraReachable()) {
    lastError = "Câmera desconectada";
    return false;
  }
  HTTPClient http;
  http.setTimeout(8000);
  if (!http.begin(camBase + "/api/v1/capture")) return false;
  const int code = http.GET();
  if (code == HTTP_CODE_OK) {
    jpegBuf = readBody(http, kMaxJpeg, jpegLen);
  } else {
    lastError = "câmera HTTP " + String(code);
  }
  http.end();
  Serial.printf("[toi] capture: %u bytes HTTP %d\n", (unsigned)jpegLen, code);
  return jpegBuf != nullptr;
}

static void drawPhoto() {
  if (!jpegBuf) return;
  M5.Display.fillScreen(TFT_BLACK);
  const float scale = M5.Display.width() / 320.0f;
  M5.Display.drawJpg(jpegBuf, jpegLen, 0,
                     (int)((M5.Display.height() - 240 * scale) / 2),
                     M5.Display.width(), (int)(240 * scale), 0, 0, scale, scale);
}

static void appendWrapped(M5Canvas& canvas, const String& utf8, int32_t& y, int lineHeight) {
  String line;
  size_t i = 0;
  while (i < utf8.length()) {
    const uint8_t b = utf8[i];
    const size_t charLen = (b < 0x80) ? 1 : (b < 0xE0) ? 2 : (b < 0xF0) ? 3 : 4;
    const String ch = utf8.substring(i, i + charLen);
    i += charLen;
    if (ch == "\n") {
      canvas.drawString(line, 0, y);
      y += lineHeight;
      line = "";
      continue;
    }
    if (canvas.textWidth(line + ch) > kTextWidth) {
      const int space = line.lastIndexOf(' ');
      String rest;
      if (space > 0 && ch != " ") {
        rest = line.substring(space + 1);
        line = line.substring(0, space);
      }
      canvas.drawString(line, 0, y);
      y += lineHeight;
      line = rest;
      if (ch == " ") continue;
    }
    line += ch;
  }
  if (line.length()) {
    canvas.drawString(line, 0, y);
    y += lineHeight;
  }
}

static void buildResultCanvas() {
  if (resultCanvasReady) {
    resultCanvas.deleteSprite();
    resultCanvasReady = false;
  }
  resultCanvas.setPsram(true);
  resultCanvas.setColorDepth(16);
  if (!resultCanvas.createSprite(kTextWidth, 900)) {
    Serial.println("[toi] result canvas alloc failed");
    return;
  }
  resultCanvasReady = true;
  resultCanvas.fillSprite(TFT_BLACK);
  resultCanvas.setFont(&fonts::PtBrDejaVu12);
  int32_t y = 0;
  resultCanvas.setTextSize(2);
  resultCanvas.setTextColor(TFT_YELLOW, TFT_BLACK);
  appendWrapped(resultCanvas, caption, y, 28);
  y += 10;
  resultCanvas.setTextColor(TFT_WHITE, TFT_BLACK);
  appendWrapped(resultCanvas, detailText, y, 26);
  resultTextHeight = y;
  resultScrollY = 0;
}

static void drawResult(bool full) {
  if (full) {
    M5.Display.fillScreen(TFT_BLACK);
    M5.Display.setFont(&fonts::PtBrDejaVu12);
    M5.Display.setTextSize(1);
    M5.Display.setTextDatum(middle_center);
    M5.Display.setTextColor(TFT_DARKGREY, TFT_BLACK);
    M5.Display.drawString("Amarelo: outra foto   Azul: visor", M5.Display.width() / 2, 424);
    M5.Display.setTextDatum(top_left);
  }
  if (!resultCanvasReady) return;
  const int x = (M5.Display.width() - kTextWidth) / 2;
  const int viewTop = 70;
  const int viewH = M5.Display.height() - viewTop - 56;
  const int maxScroll = max(0, resultTextHeight - viewH);
  if (resultScrollY > maxScroll) resultScrollY = maxScroll;
  if (resultScrollY < 0) resultScrollY = 0;
  M5.Display.setClipRect(x, viewTop, kTextWidth, viewH);
  resultCanvas.pushSprite(x, viewTop - resultScrollY);
  M5.Display.clearClipRect();
}

static void enterError(const String& msg) {
  lastError = msg;
  state = State::Error;
  streamStop();
  showStatus((String("Erro: ") + msg).c_str(), TFT_RED);
  M5.Display.setFont(&fonts::PtBrDejaVu12);
  M5.Display.setTextSize(1);
  M5.Display.setTextDatum(middle_center);
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.drawString("Amarelo: repetir  Azul: voltar", M5.Display.width() / 2, 320);
  M5.Display.setTextDatum(top_left);
}

static bool analyzePhoto() {
  const char* worker = TOICAMERA_WORKER_URL;
  const char* token = TOICAMERA_DEVICE_TOKEN;
  if (worker == nullptr || worker[0] == '\0' || token == nullptr || token[0] == '\0') {
    lastError = "Falta Worker ou token da câmera";
    return false;
  }
  if (WiFi.status() != WL_CONNECTED && !reconnectHomeWifi()) {
    lastError = "Sem internet (sem IA)";
    return false;
  }
  if (!analyzeReady) {
    analyzeClient.setCACert(ROOT_CA_BUNDLE);
    analyzeClient.setHandshakeTimeout(30);
    analyzeHttp.setReuse(true);
    analyzeHttp.setConnectTimeout(15000);
    analyzeHttp.setTimeout(30000);
    analyzeReady = true;
  }

  const String url = String(worker) + "/analyze";
  bool ok = false;
  int code = -1;
  for (int attempt = 0; attempt < 2 && !ok; ++attempt) {
    if (!analyzeHttp.begin(analyzeClient, url)) continue;
    analyzeHttp.addHeader("Content-Type", "image/jpeg");
    analyzeHttp.addHeader("X-Device-Token", token);
    analyzeHttp.addHeader("X-Lang", "pt");
    analyzeHttp.addHeader("X-Detail", "low");
    code = analyzeHttp.POST(jpegBuf, jpegLen);
    if (code == HTTP_CODE_OK) {
      JsonDocument doc;
      if (deserializeJson(doc, analyzeHttp.getString()) == DeserializationError::Ok) {
        caption = doc["caption"].as<String>();
        detailText = doc["detail"].as<String>();
        ok = caption.length() > 0;
      }
    } else if (code == 429) {
      lastError = "Limite grátis da IA";
      analyzeHttp.end();
      break;
    } else if (code == 401) {
      lastError = "Token da câmera recusado";
      analyzeHttp.end();
      break;
    } else {
      lastError = "IA HTTP " + String(code);
      analyzeHttp.end();
    }
  }
  Serial.printf("[toi] analyze HTTP %d ok=%d\n", code, ok ? 1 : 0);
  return ok;
}

static void flushButtons() {
  do {
    M5.update();
    delay(10);
  } while (M5.BtnA.isPressed() || M5.BtnB.isPressed() || M5.BtnPWR.isPressed());
  (void)M5.BtnA.wasClicked();
  (void)M5.BtnB.wasClicked();
  (void)M5.BtnA.wasHold();
  (void)M5.BtnB.wasHold();
  (void)M5.BtnPWR.wasClicked();
  (void)M5.BtnPWR.wasHold();
}

static void prepareRadio() {
  if (infoScreenVisible) setInfoScreenVisible(false);
  faceController.setEnabled(false);
  faceController.shrinkSpeakingCache();
  audioController.setInteractionMicBlocked(true, "toicamera");
  M5.Speaker.stop();
  pauseStreetPassRadio("toicamera");
  delay(80);
  M5.Power.setExtOutput(true);
  // Keep modem sleep on. Disabling it while StreetPass BLE is initialized abort()s.
  keepWifiSleepForBle();
  sessionOpen = true;
  discoveryDone = false;
  camOk = false;
  camBase = "";
  lastError = "";
  if (WiFi.status() != WL_CONNECTED) reconnectHomeWifi();
  startSoftAp();
}

static bool waitForCamera(uint32_t timeoutMs) {
  const uint32_t started = millis();
  while (millis() - started < timeoutMs) {
    if (cameraReachable()) return true;
    for (int i = 0; i < 8 && millis() - started < timeoutMs; ++i) {
      delay(50);
      pump();
    }
  }
  return false;
}

static void enterFinder(bool pairIfMissing) {
  state = State::Finder;
  if (!discoveryDone) {
    discoveryDone = true;
    showStatus("Conectando câmera");
    if (pairIfMissing) {
      camOk = cameraReachable();
      if (!camOk) camOk = pairCamera();
    } else {
      camOk = waitForCamera(15000);
    }
    if (camOk) {
      configureCamera();
    } else if (!pairIfMissing) {
      showStatus("Câmera não encontrada", TFT_RED);
      delay(1600);
    }
  }
  showFinderIdle();
}

static void rePairCamera() {
  streamStop();
  showStatus("Buscando câmera...");
  camOk = cameraReachable() || pairCamera();
  if (camOk) configureCamera();
  state = State::Finder;
  showFinderIdle();
}

static void runCaptureCycle() {
  state = State::Finder;
  streamStop();
  M5.Speaker.tone(1500, 22);
  delay(24);
  M5.Speaker.tone(880, 42);

  showStatus("Tirando foto", TFT_YELLOW);
  if (!captureFromCam(true)) {
    enterError(lastError.length() ? lastError : String("Câmera indisponível"));
    return;
  }
  drawPhoto();

  state = State::Result;
  showStatus("Pensando", TFT_CYAN);
  if (!analyzePhoto()) {
    enterError(lastError.length() ? lastError : String("Falha na análise"));
    return;
  }
  buildResultCanvas();
  drawResult(true);
  state = State::Result;
}

static void freeSessionBuffers() {
  streamStop();
  free(streamBuf);
  streamBuf = nullptr;
  free(retainBuf);
  retainBuf = nullptr;
  retainLen = retainCap = 0;
  free(jpegBuf);
  jpegBuf = nullptr;
  jpegLen = 0;
  if (resultCanvasReady) {
    resultCanvas.deleteSprite();
    resultCanvasReady = false;
  }
  if (analyzeReady) {
    analyzeHttp.end();
    analyzeClient.stop();
    analyzeReady = false;
  }
}

}  // namespace

bool active() { return sessionOpen; }

bool open(bool pairIfMissing) {
  if (sessionOpen) return true;
  if (RelayVoice::busy()) return false;

  prepareRadio();
  enterFinder(pairIfMissing);
  noteUserActivity(millis());
  Serial.printf("[toi] open pair=%d psram=%u heap=%u\n", pairIfMissing ? 1 : 0,
                (unsigned)ESP.getFreePsram(), (unsigned)ESP.getFreeHeap());
  return true;
}

void close() {
  if (!sessionOpen) return;
  freeSessionBuffers();
  stopSoftAp();
  sessionOpen = false;
  state = State::Off;
  discoveryDone = false;
  pageTouchTracking = false;
  pageSwipeDone = false;
  audioController.setInteractionMicBlocked(false, "toicamera");
  resumeStreetPassRadio();
  faceController.setEnabled(displayOn && !infoScreenVisible);
  M5.Display.fillScreen(TFT_BLACK);
  noteUserActivity(millis());
  Serial.println("[toi] closed");
}

bool handleButtons(unsigned long now) {
  if (!sessionOpen || !displayOn) return false;
  noteUserActivity(now);

  const bool both = M5.BtnA.isPressed() && M5.BtnB.isPressed();
  if (both) {
    close();
    flushButtons();
    return true;
  }

  if (state == State::Finder) {
    if (M5.BtnB.wasHold()) {
      rePairCamera();
      flushButtons();
      return true;
    }
    if (M5.BtnA.wasClicked() || M5.BtnA.wasSingleClicked()) {
      runCaptureCycle();
      flushButtons();
      return true;
    }
    if (M5.BtnB.wasClicked() || M5.BtnB.wasSingleClicked()) {
      close();
      flushButtons();
      return true;
    }
  } else if (state == State::Result) {
    if (M5.BtnA.wasClicked() || M5.BtnA.wasSingleClicked()) {
      runCaptureCycle();
      flushButtons();
      return true;
    }
    if (M5.BtnB.wasClicked() || M5.BtnB.wasSingleClicked()) {
      enterFinder(false);
      flushButtons();
      return true;
    }
  } else if (state == State::Error) {
    if (M5.BtnA.wasClicked() || M5.BtnA.wasSingleClicked()) {
      runCaptureCycle();
      flushButtons();
      return true;
    }
    if (M5.BtnB.wasClicked() || M5.BtnB.wasSingleClicked()) {
      enterFinder(false);
      flushButtons();
      return true;
    }
  }

  if (M5.BtnA.isPressed() || M5.BtnB.isPressed() || M5.BtnA.wasPressed() ||
      M5.BtnB.wasPressed() || M5.BtnA.wasReleased() || M5.BtnB.wasReleased() ||
      M5.BtnA.wasHold() || M5.BtnB.wasHold() || M5.BtnA.wasClicked() ||
      M5.BtnB.wasClicked() || M5.BtnA.wasDecideClickCount() ||
      M5.BtnB.wasDecideClickCount()) {
    return true;
  }
  return true;
}

static bool fotoHit(int32_t x, int32_t y) {
  const int32_t dx = x - kFotoCx;
  const int32_t dy = y - kFotoCy;
  return dx * dx + dy * dy <= kFotoR * kFotoR;
}

bool handleTouch() {
  if (!sessionOpen) return false;
  const auto touch = M5.Touch.getDetail();

  if (touch.isPressed()) {
    if (!pageTouchTracking) {
      pageTouchTracking = true;
      pageTouchStartX = touch.x;
      pageTouchStartY = touch.y;
      pageSwipeDone = false;
      touchStartY = touch.y;
      touchLastY = touch.y;
      touchDragging = false;
    }
    const int32_t dx = touch.x - pageTouchStartX;
    const int32_t dy = touch.y - pageTouchStartY;
    if (!pageSwipeDone && abs(dx) >= 90 && abs(dx) > 2 * abs(dy)) {
      pageSwipeDone = true;
      if (state == State::Finder || state == State::Error) {
        close();
        return true;
      }
      if (state == State::Result) {
        enterFinder(false);
        return true;
      }
    }
  }

  if (state == State::Finder && touch.wasClicked() && !pageSwipeDone &&
      fotoHit(touch.x, touch.y)) {
    runCaptureCycle();
    flushButtons();
    pageTouchTracking = false;
    return true;
  }

  if (touch.wasReleased()) pageTouchTracking = false;

  if (state != State::Result) return true;
  if (touch.wasPressed()) {
    touchStartY = touch.y;
    touchLastY = touch.y;
    touchDragging = false;
  }
  if (touch.isPressed() && abs(touch.y - touchStartY) > 8) {
    touchDragging = true;
    resultScrollY += touchLastY - touch.y;
    touchLastY = touch.y;
    drawResult(false);
  }
  if (touch.wasReleased()) {
    touchDragging = false;
  }
  return true;
}

void update(unsigned long now) {
  if (!sessionOpen) return;
  if (!displayOn) {
    close();
    return;
  }
  noteUserActivity(now);
  if (state != State::Finder) return;

  if (camOk) {
    previewTick();
  } else if (WiFi.softAPgetStationNum() > 0 && now - lastDiscoverMs > 4000) {
    lastDiscoverMs = now;
    camOk = cameraReachable();
    if (camOk) {
      configureCamera();
      showFinderIdle();
    }
  }
}

}  // namespace ToiCameraHost

#else

namespace ToiCameraHost {
bool active() { return false; }
bool open(bool) { return false; }
void close() {}
bool handleButtons(unsigned long) { return false; }
bool handleTouch() { return false; }
void update(unsigned long) {}
}  // namespace ToiCameraHost

#endif
