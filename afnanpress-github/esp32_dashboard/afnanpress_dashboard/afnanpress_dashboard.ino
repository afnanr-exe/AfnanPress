#include <NimBLEDevice.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include "esp_wifi.h"

const char* WIFI_SSID = "YOUR_WIFI_NAME";
const char* WIFI_PASS = "YOUR_WIFI_PASSWORD";

#define SCREEN_W 128
#define SCREEN_H 64
Adafruit_SSD1306 display(SCREEN_W, SCREEN_H, &Wire, -1);

#define SVC_UUID   "12345678-1234-1234-1234-123456789abc"
#define STAGE_UUID "12345678-1234-1234-1234-123456789abd"
#define DATA_UUID  "12345678-1234-1234-1234-123456789abe"
#define CMD_UUID   "12345678-1234-1234-1234-123456789abf"
#define NANO_NAME  "BrewCoach"

static NimBLEClient* pClient = nullptr;
static NimBLERemoteCharacteristic* pStageC = nullptr;
static NimBLERemoteCharacteristic* pDataC = nullptr;
static NimBLERemoteCharacteristic* pCmdC = nullptr;
static bool connected = false;
static bool doConnect = false;
static const NimBLEAdvertisedDevice* pTarget = nullptr;

float AX = 0, AY = 0, AZ = 0, GX = 0, GY = 0, GZ = 0;
int Mic = 0;

enum NanoState {
  NANO_IDLE,
  NANO_ACTIVATION,
  NANO_BLOOM,
  NANO_STIR,
  NANO_PRESS
};

int nanoState = NANO_IDLE;
int activeHits = 0;
int bloomHits = 0;
int stirHits = 0;
bool stirGood = false;

const char* STAGES[] = {"bloom", "flip", "press", "stir"};
const int NUM_STAGES = 4;

String currentStage = "waiting";
bool brewActive = false;

Preferences prefs;
int idealBloom = 30, idealStir = 10, idealFlip = 0, idealPress = 30;
int toleranceBloom = 5, toleranceStir = 4, toleranceFlip = 0, tolerancePress = 6;

struct StageRecord {
  String name;
  int actualSec;
  int idealSec;
  int toleranceSec;
  int hits;
  bool good;
  bool skipped;
};

StageRecord currentRun[6];
int currentRunCount = 0;
unsigned long currentStageStart = 0;
String activeStageName = "";

StageRecord lastRun[6];
int lastRunCount = 0;
bool hasLastRun = false;
int lastRunScore = 0;
bool brewRanComplete = false;

bool wifiReconnecting = false;
unsigned long lastWifiCheck = 0;

WebServer server(80);

int idealFor(String stage) {
  if (stage == "bloom") return idealBloom;
  if (stage == "stir") return idealStir;
  if (stage == "flip") return idealFlip;
  if (stage == "press") return idealPress;
  return 0;
}

int toleranceFor(String stage) {
  if (stage == "bloom") return toleranceBloom;
  if (stage == "stir") return toleranceStir;
  if (stage == "flip") return toleranceFlip;
  if (stage == "press") return tolerancePress;
  return 0;
}

int hitsFor(String stage) {
  if (stage == "bloom") return bloomHits;
  if (stage == "stir") return stirHits;
  return 0;
}

bool goodFor(String stage, int actual, int hits) {
  if (stage == "stir") return hits >= 7;
  if (stage == "flip") return true;

  int diff = abs(actual - idealFor(stage));
  return diff <= toleranceFor(stage);
}

void loadSettings() {
  prefs.begin("brewcoach", true);
  idealBloom = prefs.getInt("idBloom", 30);
  idealStir = prefs.getInt("idStir", 10);
  idealFlip = prefs.getInt("idFlip", 0);
  idealPress = prefs.getInt("idPress", 30);
  toleranceBloom = prefs.getInt("tolBloom", 5);
  toleranceStir = prefs.getInt("tolStir", 4);
  toleranceFlip = prefs.getInt("tolFlip", 0);
  tolerancePress = prefs.getInt("tolPress", 6);
  prefs.end();
}

void saveSettings() {
  prefs.begin("brewcoach", false);
  prefs.putInt("idBloom", idealBloom);
  prefs.putInt("idStir", idealStir);
  prefs.putInt("idFlip", idealFlip);
  prefs.putInt("idPress", idealPress);
  prefs.putInt("tolBloom", toleranceBloom);
  prefs.putInt("tolStir", toleranceStir);
  prefs.putInt("tolFlip", toleranceFlip);
  prefs.putInt("tolPress", tolerancePress);
  prefs.end();
}

void finalizeCurrentStage() {
  if (activeStageName == "" || currentRunCount >= 6) return;

  int actual = (millis() - currentStageStart) / 1000;
  int hits = hitsFor(activeStageName);

  currentRun[currentRunCount].name = activeStageName;
  currentRun[currentRunCount].actualSec = actual;
  currentRun[currentRunCount].idealSec = idealFor(activeStageName);
  currentRun[currentRunCount].toleranceSec = toleranceFor(activeStageName);
  currentRun[currentRunCount].hits = hits;
  currentRun[currentRunCount].good = goodFor(activeStageName, actual, hits);
  currentRun[currentRunCount].skipped = false;
  currentRunCount++;

  activeStageName = "";
}

void completeBrewRun() {
  brewRanComplete = true;

  for (int i = 0; i < currentRunCount; i++) lastRun[i] = currentRun[i];

  lastRunCount = currentRunCount;
  hasLastRun = lastRunCount > 0;

  int goodCount = 0;
  int validStages = 0;

  for (int i = 0; i < lastRunCount; i++) {
    if (lastRun[i].skipped) continue;
    if (lastRun[i].name == "flip") continue;

    validStages++;
    if (lastRun[i].good) goodCount++;
  }

  if (validStages < 1) {
    lastRunScore = -1;
  } else {
    float ratio = (float)goodCount / validStages;
    if (ratio >= 0.75f) lastRunScore = 3;
    else if (ratio >= 0.4f) lastRunScore = 2;
    else lastRunScore = 1;
  }

  currentRunCount = 0;
  activeStageName = "";
}

void startNewRunLocal() {
  brewActive = true;
  brewRanComplete = false;
  currentRunCount = 0;
  activeStageName = "";
  currentStage = "activating";
  activeHits = 0;
  bloomHits = 0;
  stirHits = 0;
  stirGood = false;
}

void endRunLocal() {
  if (!brewRanComplete) {
    finalizeCurrentStage();
    if (currentRunCount > 0) completeBrewRun();
  }

  brewActive = false;
  currentStage = "waiting";
  activeStageName = "";
  nanoState = NANO_IDLE;
}

void enterStage(String stage) {
  if (!brewActive) brewActive = true;

  if (activeStageName == stage) {
    currentStage = stage;
    return;
  }

  finalizeCurrentStage();

  currentStage = stage;
  activeStageName = stage;
  currentStageStart = millis();

  Serial.print("[STAGE] ");
  Serial.println(stage);
}

void syncStageFromNanoState() {
  if (!brewActive && nanoState != NANO_IDLE) {
    brewActive = true;
  }

  if (nanoState == NANO_IDLE) {
    return;
  }

  if (nanoState == NANO_ACTIVATION) {
    if (currentStage != "activating") {
      currentStage = "activating";
      activeStageName = "";
    }
  } else if (nanoState == NANO_BLOOM) {
    if (currentStage != "bloom") enterStage("bloom");
  } else if (nanoState == NANO_STIR) {
    if (currentStage != "stir") enterStage("stir");
  } else if (nanoState == NANO_PRESS) {
    if (currentStage != "press") enterStage("press");
  }
}

int oledFrame = 0;
unsigned long lastOledAnim = 0;

void drawActivityIndicator(int x, int y) {
  int r = 6;
  display.drawCircle(x, y, r, SSD1306_WHITE);

  switch (oledFrame % 4) {
    case 0: display.fillRect(x, y - r, r, r, SSD1306_WHITE); break;
    case 1: display.fillRect(x, y, r, r, SSD1306_WHITE); break;
    case 2: display.fillRect(x - r, y, r, r, SSD1306_WHITE); break;
    case 3: display.fillRect(x - r, y - r, r, r, SSD1306_WHITE); break;
  }
}

void oled(String stage, bool recording) {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  display.setTextSize(1);
  display.setCursor(0, 0);
  display.print("AFNANPRESS");

  if (recording) {
    display.setCursor(94, 0);
    display.print("REC");
    display.fillCircle(88, 4, 2, SSD1306_WHITE);
  }

  display.drawLine(0, 13, 127, 13, SSD1306_WHITE);

  display.setTextSize(2);
  String upper = stage;
  upper.toUpperCase();
  int textWidth = upper.length() * 12;
  int xPos = max(0, (128 - textWidth) / 2);
  display.setCursor(xPos, 24);
  display.print(upper);

  display.setTextSize(1);
  display.setCursor(0, 52);
  if (stage == "activating") {
    display.print("hits ");
    display.print(activeHits);
    display.print("/6");
  } else if (stage == "bloom") {
    display.print("stir hits ");
    display.print(bloomHits);
    display.print("/20");
  } else if (stage == "stir") {
    display.print("hits ");
    display.print(stirHits);
    display.print("/7");
    if (stirGood) display.print(" good");
  } else if (stage == "press") {
    display.print("flip cap to end");
  }

  if (brewActive) drawActivityIndicator(115, 56);

  display.display();
}

void oledWaiting() {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  display.setTextSize(1);
  display.setCursor(0, 0);
  display.print("AFNANPRESS");
  display.drawLine(0, 13, 127, 13, SSD1306_WHITE);

  display.setCursor(20, 34);
  display.print("ready on");
  display.setCursor(8, 46);
  display.print("dashboard");

  display.display();
}

void handleData() {
  String j = "{";
  j += "\"stage\":\"" + currentStage + "\",";
  j += "\"active\":" + String(brewActive ? "true" : "false") + ",";
  j += "\"connected\":" + String(connected ? "true" : "false") + ",";
  j += "\"reconnecting\":" + String(wifiReconnecting ? "true" : "false") + ",";
  j += "\"AX\":" + String(AX, 3) + ",";
  j += "\"AY\":" + String(AY, 3) + ",";
  j += "\"AZ\":" + String(AZ, 3) + ",";
  j += "\"GX\":" + String(GX, 3) + ",";
  j += "\"GY\":" + String(GY, 3) + ",";
  j += "\"GZ\":" + String(GZ, 3) + ",";
  j += "\"Mic\":" + String(Mic) + ",";
  j += "\"activeHits\":" + String(activeHits) + ",";
  j += "\"bloomHits\":" + String(bloomHits) + ",";
  j += "\"stirHits\":" + String(stirHits) + ",";
  j += "\"stirGood\":" + String(stirGood ? "true" : "false") + ",";

  int elapsed = (activeStageName != "" && brewActive) ? (millis() - currentStageStart) / 1000 : 0;
  j += "\"stageElapsed\":" + String(elapsed) + ",";
  j += "\"stageIdeal\":" + String(idealFor(currentStage)) + ",";

  j += "\"currentRun\":[";
  for (int i = 0; i < currentRunCount; i++) {
    j += "{\"name\":\"" + currentRun[i].name + "\",";
    j += "\"actual\":" + String(currentRun[i].actualSec) + ",";
    j += "\"ideal\":" + String(currentRun[i].idealSec) + ",";
    j += "\"tolerance\":" + String(currentRun[i].toleranceSec) + ",";
    j += "\"hits\":" + String(currentRun[i].hits) + ",";
    j += "\"good\":" + String(currentRun[i].good ? "true" : "false") + ",";
    j += "\"skipped\":" + String(currentRun[i].skipped ? "true" : "false") + "}";
    if (i < currentRunCount - 1) j += ",";
  }
  j += "],";

  j += "\"hasLastRun\":" + String(hasLastRun ? "true" : "false") + ",";
  j += "\"lastScore\":" + String(lastRunScore) + ",";
  j += "\"lastRun\":[";
  for (int i = 0; i < lastRunCount; i++) {
    j += "{\"name\":\"" + lastRun[i].name + "\",";
    j += "\"actual\":" + String(lastRun[i].actualSec) + ",";
    j += "\"ideal\":" + String(lastRun[i].idealSec) + ",";
    j += "\"tolerance\":" + String(lastRun[i].toleranceSec) + ",";
    j += "\"hits\":" + String(lastRun[i].hits) + ",";
    j += "\"good\":" + String(lastRun[i].good ? "true" : "false") + ",";
    j += "\"skipped\":" + String(lastRun[i].skipped ? "true" : "false") + "}";
    if (i < lastRunCount - 1) j += ",";
  }
  j += "],";

  j += "\"settings\":{";
  j += "\"bloom\":" + String(idealBloom) + ",";
  j += "\"bloomTol\":" + String(toleranceBloom) + ",";
  j += "\"stir\":" + String(idealStir) + ",";
  j += "\"stirTol\":" + String(toleranceStir) + ",";
  j += "\"flip\":" + String(idealFlip) + ",";
  j += "\"flipTol\":" + String(toleranceFlip) + ",";
  j += "\"press\":" + String(idealPress) + ",";
  j += "\"pressTol\":" + String(tolerancePress);
  j += "}";

  j += "}";

  server.send(200, "application/json", j);
}

void handleStart() {
  if (pCmdC && connected) {
    uint8_t val = 1;
    pCmdC->writeValue(&val, 1, true);
    startNewRunLocal();
    Serial.println("[CMD] Sent START to Nano");
    server.send(200, "text/plain", "ok");
  } else {
    server.send(503, "text/plain", "Nano not connected");
  }
}

void handleStop() {
  if (pCmdC && connected) {
    uint8_t val = 0;
    pCmdC->writeValue(&val, 1, true);
    Serial.println("[CMD] Sent STOP to Nano");
    endRunLocal();
    server.send(200, "text/plain", "ok");
  } else {
    server.send(503, "text/plain", "Nano not connected");
  }
}

void handleSkip() {
  if (pCmdC && connected) {
    uint8_t val = 2;
    pCmdC->writeValue(&val, 1, true);
    Serial.println("[CMD] Sent SKIP to Nano");

    if (activeStageName != "" && currentRunCount < 6) {
      int actual = (millis() - currentStageStart) / 1000;
      int hits = hitsFor(activeStageName);

      currentRun[currentRunCount].name = activeStageName;
      currentRun[currentRunCount].actualSec = actual;
      currentRun[currentRunCount].idealSec = idealFor(activeStageName);
      currentRun[currentRunCount].toleranceSec = toleranceFor(activeStageName);
      currentRun[currentRunCount].hits = hits;
      currentRun[currentRunCount].good = false;
      currentRun[currentRunCount].skipped = true;
      currentRunCount++;
      activeStageName = "";
    }

    server.send(200, "text/plain", "ok");
  } else {
    server.send(503, "text/plain", "Nano not connected");
  }
}

void handleReset() {
  if (pCmdC && connected) {
    uint8_t val = 3;
    pCmdC->writeValue(&val, 1, true);
    Serial.println("[CMD] Sent RESET to Nano");

    brewActive = false;
    currentStage = "waiting";
    currentRunCount = 0;
    activeStageName = "";
    nanoState = NANO_IDLE;

    server.send(200, "text/plain", "ok");
  } else {
    server.send(503, "text/plain", "Nano not connected");
  }
}

void handleSaveSettings() {
  if (server.hasArg("bloom")) idealBloom = server.arg("bloom").toInt();
  if (server.hasArg("bloomTol")) toleranceBloom = server.arg("bloomTol").toInt();
  if (server.hasArg("stir")) idealStir = server.arg("stir").toInt();
  if (server.hasArg("stirTol")) toleranceStir = server.arg("stirTol").toInt();
  if (server.hasArg("flip")) idealFlip = server.arg("flip").toInt();
  if (server.hasArg("flipTol")) toleranceFlip = server.arg("flipTol").toInt();
  if (server.hasArg("press")) idealPress = server.arg("press").toInt();
  if (server.hasArg("pressTol")) tolerancePress = server.arg("pressTol").toInt();

  saveSettings();
  server.send(200, "text/plain", "ok");
}

void handleRoot() {
  String h = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>AfnanPress</title>
<link rel="preconnect" href="https://fonts.googleapis.com">
<link href="https://fonts.googleapis.com/css2?family=Fraunces:opsz,wght@9..144,300;9..144,500;9..144,600&family=JetBrains+Mono:wght@400;500;600&display=swap" rel="stylesheet">
<style>
*{box-sizing:border-box;margin:0;padding:0}
:root{--bg:#0a0a0a;--surface:#1a1a1a;--border:#2a2a2a;--text:#fafafa;--text-dim:#8a8a8a;--ok:#4ade80;--warn:#fbbf24}
body{background:var(--bg);color:var(--text);font-family:'JetBrains Mono',monospace;min-height:100vh;padding:24px 20px;max-width:760px;margin:0 auto}
.topbar{display:flex;align-items:center;justify-content:space-between;padding-bottom:16px;border-bottom:1px solid var(--border);margin-bottom:30px}
.topbar .brand{font-family:'Fraunces',serif;font-size:24px;letter-spacing:1px;color:var(--text);text-transform:uppercase}
.rec-badge{display:flex;align-items:center;gap:6px;font-size:11px;letter-spacing:2px;color:var(--text-dim);text-transform:uppercase;opacity:0;transition:opacity .3s}
.rec-badge.on{opacity:1;color:var(--text)}
.rec-dot{width:6px;height:6px;border-radius:50%;background:#fff;animation:pulse 1.2s infinite}
@keyframes pulse{0%,100%{opacity:1}50%{opacity:.2}}
.reconnect-banner{display:none;background:#2a1a1a;border:1px solid #5a2a2a;color:#f0a0a0;font-size:11px;padding:8px 12px;text-align:center;letter-spacing:1px;margin-bottom:16px;border-radius:2px}
.reconnect-banner.show{display:block}
.hero{text-align:center;margin-bottom:8px}
.hero .stage{font-family:'Fraunces',serif;font-weight:500;font-size:clamp(42px,10vw,82px);letter-spacing:.02em;line-height:1;text-transform:uppercase}
.hero .rule{width:80px;height:1px;background:var(--border);margin:20px auto}
.hit-pill{display:none;text-align:center;margin:0 auto 18px;border:1px solid var(--border);background:var(--surface);padding:10px 14px;width:max-content;min-width:210px;border-radius:4px}
.hit-pill.show{display:block}
.hit-main{font-size:18px;font-weight:600}
.hit-sub{font-size:10px;color:var(--text-dim);text-transform:uppercase;letter-spacing:1.5px;margin-top:3px}
.timer-wrap{text-align:center;margin-bottom:8px}
.timer-track{width:240px;height:4px;background:var(--border);border-radius:2px;margin:0 auto;position:relative;overflow:visible}
.timer-fill{height:4px;background:var(--text);border-radius:2px;width:0%;transition:width .2s}
.timer-ideal-mark{position:absolute;top:-3px;width:1px;height:10px;background:var(--ok)}
.timer-label{font-size:11px;color:var(--text-dim);margin-top:8px;letter-spacing:.5px}
.session{text-align:center;margin:32px 0}
.btn-row{display:flex;gap:8px;justify-content:center;flex-wrap:wrap}
.session-btn{background:transparent;border:1px solid var(--border);color:var(--text);font-family:'JetBrains Mono',monospace;font-size:12px;letter-spacing:2px;text-transform:uppercase;padding:14px 28px;border-radius:2px;cursor:pointer;transition:all .2s}
.session-btn:hover{border-color:var(--text);background:var(--surface)}
.session-btn.stop{border-color:#fff;background:var(--text);color:var(--bg)}
.session-btn.small{padding:10px 18px;font-size:11px}
.session-btn:disabled{opacity:.3;cursor:not-allowed}
.session-hint{font-size:11px;color:var(--text-dim);margin-top:12px;letter-spacing:.5px}
.pace-panel,.report-panel,.settings-panel{display:none;background:var(--surface);border:1px solid var(--border);border-radius:4px;padding:16px;margin-bottom:24px}
.pace-panel.show,.report-panel.show,.settings-panel.show{display:block}
.pace-title,.report-title{font-size:10px;letter-spacing:2px;text-transform:uppercase;color:var(--text-dim);margin-bottom:10px}
.pace-row{display:flex;justify-content:space-between;align-items:center;padding:6px 0;font-size:12px;border-bottom:1px solid var(--border);gap:8px}
.pace-row:last-child{border-bottom:none}
.pace-name{text-transform:uppercase;letter-spacing:1px;color:var(--text-dim);width:70px}
.pace-time{font-weight:600}
.pace-verdict{font-size:11px;text-align:right}
.pace-verdict.ok{color:var(--ok)}
.pace-verdict.warn{color:var(--warn)}
.report-head{display:flex;justify-content:space-between;align-items:baseline;margin-bottom:16px}
.report-score{font-family:'Fraunces',serif;font-size:28px}
.report-line{font-size:11px;color:var(--text-dim);margin-top:14px;line-height:1.6}
.settings-toggle{font-size:11px;color:var(--text-dim);text-align:center;cursor:pointer;letter-spacing:1px;margin-bottom:16px;text-decoration:underline;text-underline-offset:3px}
.settings-row{display:flex;align-items:center;gap:8px;margin-bottom:10px;font-size:12px}
.settings-row label{width:80px;color:var(--text-dim);text-transform:uppercase;letter-spacing:1px;font-size:10px}
.settings-row input{width:50px;background:var(--bg);border:1px solid var(--border);color:var(--text);font-family:inherit;padding:4px 6px;border-radius:2px}
.settings-row span{color:var(--text-dim);font-size:10px}
.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(280px,1fr));gap:1px;background:var(--border);border:1px solid var(--border)}
.card{background:var(--bg);padding:18px}
.card-head{display:flex;justify-content:space-between;align-items:baseline;margin-bottom:10px}
.card-label{font-size:10px;letter-spacing:2px;text-transform:uppercase;color:var(--text-dim)}
.card-val{font-size:15px;font-weight:600;color:var(--text);font-variant-numeric:tabular-nums}
canvas{width:100%;height:56px;display:block}
.card-meta{font-size:10px;color:var(--text-dim);margin-top:8px;letter-spacing:.3px}
@media(max-width:480px){.topbar .brand{font-size:20px}.hero .stage{font-size:40px}.pace-row{font-size:11px}}
</style>
</head>
<body>
<div class="topbar"><span class="brand">AfnanPress</span><span class="rec-badge" id="recBadge"><span class="rec-dot"></span>SESSION ACTIVE</span></div>
<div class="reconnect-banner" id="reconnectBanner">Reconnecting to brewer...</div>
<div class="hero"><div class="stage" id="stg">Waiting</div><div class="rule"></div></div>
<div class="hit-pill" id="hitPill"><div class="hit-main" id="hitMain">0 / 0</div><div class="hit-sub" id="hitSub">hits</div></div>
<div class="timer-wrap" id="timerWrap" style="display:none"><div class="timer-track"><div class="timer-fill" id="timerFill"></div><div class="timer-ideal-mark" id="timerMark"></div></div><div class="timer-label" id="timerLabel">0s</div></div>
<div class="session"><div class="btn-row"><button class="session-btn" id="sessionBtn" onclick="toggleSession()">Start Brew</button><button class="session-btn small" id="skipBtn" onclick="skipStage()" style="display:none">Skip Stage</button><button class="session-btn small" id="resetBtn" onclick="resetSession()" style="display:none">Reset</button></div><div class="session-hint" id="hint">Connecting to brewer...</div></div>
<div class="pace-panel" id="pacePanel"><div class="pace-title">This Brew</div><div id="paceRows"></div></div>
<div class="report-panel" id="reportPanel"><div class="report-head"><span class="report-title">Last Brew</span><span class="report-score" id="reportScore">-</span></div><div id="reportRows"></div><div class="report-line" id="reportSummary"></div></div>
<div class="settings-toggle" onclick="toggleSettings()">Adjust ideal timing</div>
<div class="settings-panel" id="settingsPanel">
<div class="settings-row"><label>Bloom</label><input id="setBloom" type="number"><span>s ideal +/-</span><input id="setBloomTol" type="number"><span>s</span></div>
<div class="settings-row"><label>Stir</label><input id="setStir" type="number"><span>s ideal +/-</span><input id="setStirTol" type="number"><span>s</span></div>
<div class="settings-row"><label>Flip</label><input id="setFlip" type="number"><span>s ideal +/-</span><input id="setFlipTol" type="number"><span>s</span></div>
<div class="settings-row"><label>Press</label><input id="setPress" type="number"><span>s ideal +/-</span><input id="setPressTol" type="number"><span>s</span></div>
<button class="session-btn small" onclick="saveSettings()" style="margin-top:8px">Save</button>
</div>
<div class="grid">
<div class="card"><div class="card-head"><span class="card-label">Accel X</span><span class="card-val" id="vAX">-</span></div><canvas id="cAX"></canvas><div class="card-meta">g - tilt left / right</div></div>
<div class="card"><div class="card-head"><span class="card-label">Accel Y</span><span class="card-val" id="vAY">-</span></div><canvas id="cAY"></canvas><div class="card-meta">g - tilt forward / back</div></div>
<div class="card"><div class="card-head"><span class="card-label">Accel Z</span><span class="card-val" id="vAZ">-</span></div><canvas id="cAZ"></canvas><div class="card-meta">g - vertical force</div></div>
<div class="card"><div class="card-head"><span class="card-label">Gyro X</span><span class="card-val" id="vGX">-</span></div><canvas id="cGX"></canvas><div class="card-meta">deg/s - pitch</div></div>
<div class="card"><div class="card-head"><span class="card-label">Gyro Y</span><span class="card-val" id="vGY">-</span></div><canvas id="cGY"></canvas><div class="card-meta">deg/s - roll</div></div>
<div class="card"><div class="card-head"><span class="card-label">Gyro Z</span><span class="card-val" id="vGZ">-</span></div><canvas id="cGZ"></canvas><div class="card-meta">deg/s - yaw</div></div>
</div>
<script>
const N=80,C={AX:{c:'#4ade80',mn:-2,mx:2},AY:{c:'#2dd4bf',mn:-2,mx:2},AZ:{c:'#38bdf8',mn:-2,mx:2},GX:{c:'#818cf8',mn:-250,mx:250},GY:{c:'#a78bfa',mn:-250,mx:250},GZ:{c:'#c084fc',mn:-250,mx:250}};
const B={};Object.keys(C).forEach(k=>B[k]=Array(N).fill(0));
let sessionActive=false,settingsOpen=false,settingsLoaded=false;
function draw(k){const cfg=C[k],cv=document.getElementById('c'+k);if(!cv)return;cv.width=cv.offsetWidth||260;cv.height=56;const ctx=cv.getContext('2d'),d=B[k],r=cfg.mx-cfg.mn||1;ctx.clearRect(0,0,cv.width,cv.height);ctx.strokeStyle='#2a2a2a';ctx.lineWidth=.5;ctx.beginPath();ctx.moveTo(0,cv.height/2);ctx.lineTo(cv.width,cv.height/2);ctx.stroke();ctx.strokeStyle=cfg.c;ctx.lineWidth=1.5;ctx.beginPath();d.forEach((v,i)=>{const x=i/(N-1)*cv.width,y=cv.height-((v-cfg.mn)/r)*cv.height;i?ctx.lineTo(x,y):ctx.moveTo(x,y)});ctx.stroke();}
function toggleSession(){fetch(sessionActive?'/stop':'/start').catch(()=>{});}
function skipStage(){fetch('/skip').catch(()=>{});}
function resetSession(){fetch('/reset').catch(()=>{});}
function toggleSettings(){settingsOpen=!settingsOpen;document.getElementById('settingsPanel').classList.toggle('show',settingsOpen);}
function saveSettings(){const p=new URLSearchParams({bloom:setBloom.value,bloomTol:setBloomTol.value,stir:setStir.value,stirTol:setStirTol.value,flip:setFlip.value,flipTol:setFlipTol.value,press:setPress.value,pressTol:setPressTol.value});fetch('/savesettings?'+p.toString());}
function stageVerdict(s){if(s.skipped)return{cls:'warn',text:'skipped'};if(s.name==='flip')return{cls:'ok',text:'instant'};if(s.name==='stir')return s.hits>=7?{cls:'ok',text:'good - '+s.hits+' hits'}:{cls:'warn',text:'needs 7 hits - '+s.hits};const diff=s.actual-s.ideal;if(Math.abs(diff)<=s.tolerance)return{cls:'ok',text:'on pace'};return diff>0?{cls:'warn',text:'too slow +'+diff+'s'}:{cls:'warn',text:'too fast '+diff+'s'};}
function renderRows(arr,elId){document.getElementById(elId).innerHTML=arr.map(s=>{const v=stageVerdict(s);return `<div class="pace-row"><span class="pace-name">${s.name}</span><span class="pace-time">${s.actual}s / ${s.ideal}s</span><span class="pace-verdict ${v.cls}">${v.text}</span></div>`;}).join('');}
function updateHitPill(d){const pill=document.getElementById('hitPill'),main=document.getElementById('hitMain'),sub=document.getElementById('hitSub');if(!d.active){pill.classList.remove('show');return;}if(d.stage==='activating'){pill.classList.add('show');main.textContent=d.activeHits+' / 6';sub.textContent='activation hits';}else if(d.stage==='bloom'){pill.classList.add('show');main.textContent=d.bloomHits+' / 20';sub.textContent='bloom stir hits';}else if(d.stage==='stir'){pill.classList.add('show');main.textContent=d.stirHits+' / 7';sub.textContent=d.stirGood?'stir marked good':'stir hits for good score';}else{pill.classList.remove('show');}}
async function poll(){try{const d=await(await fetch('/data')).json();document.getElementById('stg').textContent=d.stage;sessionActive=d.active;const badge=recBadge,hint=document.getElementById('hint'),btn=sessionBtn,skip=skipBtn,reset=resetBtn,banner=reconnectBanner;banner.classList.toggle('show',d.reconnecting);updateHitPill(d);if(d.connected){btn.disabled=false;if(d.active){badge.classList.add('on');hint.textContent='Stages change by motion; timer is for score tracking';btn.textContent='End Session';btn.classList.add('stop');skip.style.display='inline-block';reset.style.display='inline-block';pacePanel.classList.add('show');reportPanel.classList.remove('show');renderRows(d.currentRun,'paceRows');timerWrap.style.display='block';const pct=Math.min((d.stageElapsed/Math.max(d.stageIdeal,1))*100,100);timerFill.style.width=pct+'%';timerMark.style.left='100%';timerLabel.textContent=d.stageElapsed+'s / '+d.stageIdeal+'s target';}else{badge.classList.remove('on');hint.textContent='Tap to begin a brew session';btn.textContent='Start Brew';btn.classList.remove('stop');skip.style.display='none';reset.style.display='none';pacePanel.classList.remove('show');timerWrap.style.display='none';if(d.hasLastRun){reportPanel.classList.add('show');reportScore.textContent=d.lastScore<0?'-':d.lastScore+'/3';renderRows(d.lastRun,'reportRows');reportSummary.textContent=d.lastScore===3?'Solid brew. Stir hit target and timing looked good.':'Review the stage breakdown above.';}}if(!settingsLoaded&&d.settings){setBloom.value=d.settings.bloom;setBloomTol.value=d.settings.bloomTol;setStir.value=d.settings.stir;setStirTol.value=d.settings.stirTol;setFlip.value=d.settings.flip;setFlipTol.value=d.settings.flipTol;setPress.value=d.settings.press;setPressTol.value=d.settings.pressTol;settingsLoaded=true;}}else{btn.disabled=true;hint.textContent='Connecting to brewer...';}Object.keys(C).forEach(k=>{B[k].push(d[k]);if(B[k].length>N)B[k].shift();draw(k);const el=document.getElementById('v'+k);if(el)el.textContent=typeof d[k]==='number'?d[k].toFixed(2):d[k];});}catch(e){}setTimeout(poll,200);}
poll();
</script>
</body>
</html>
)rawliteral";

  server.send(200, "text/html", h);
}

void onStage(NimBLERemoteCharacteristic*, uint8_t* d, size_t l, bool) {
  if (l < 1) return;

  uint8_t i = d[0];

  if (i == 255) {
    startNewRunLocal();
    Serial.println("[NANO] Session started");
    return;
  }

  if (i == 254) {
    Serial.println("[NANO] Session ended");
    endRunLocal();
    return;
  }

  if (i == 253) {
    Serial.println("[NANO] Stage skipped");
    return;
  }

  if (i == 252) {
    Serial.println("[NANO] Reset");
    brewActive = false;
    currentStage = "waiting";
    currentRunCount = 0;
    activeStageName = "";
    nanoState = NANO_IDLE;
    return;
  }

  if (i < NUM_STAGES) {
    enterStage(STAGES[i]);
  }
}

void onData(NimBLERemoteCharacteristic*, uint8_t* d, size_t l, bool) {
  String raw = "";
  for (size_t i = 0; i < l; i++) raw += (char)d[i];

  float v[12] = {0};
  int idx = 0;
  int st = 0;

  for (int i = 0; i <= (int)raw.length() && idx < 12; i++) {
    if (i == (int)raw.length() || raw[i] == ',') {
      v[idx++] = raw.substring(st, i).toFloat();
      st = i + 1;
    }
  }

  AX = v[0];
  AY = v[1];
  AZ = v[2];
  GX = v[3];
  GY = v[4];
  GZ = v[5];
  Mic = (int)v[6];

  if (idx >= 12) {
    nanoState = (int)v[7];
    activeHits = (int)v[8];
    bloomHits = (int)v[9];
    stirHits = (int)v[10];
    stirGood = ((int)v[11]) == 1;
    syncStageFromNanoState();
  }
}

void startScan();

class ScanCB : public NimBLEScanCallbacks {
  void onResult(const NimBLEAdvertisedDevice* d) override {
    if (d->getName() == NANO_NAME) {
      NimBLEDevice::getScan()->stop();
      pTarget = d;
      doConnect = true;
      Serial.println("[BLE] Found Nano");
    }
  }
};

class ClientCB : public NimBLEClientCallbacks {
  void onConnect(NimBLEClient*) override {
    connected = true;
    Serial.println("[BLE] Connected");
  }

  void onDisconnect(NimBLEClient*, int) override {
    connected = false;
    pStageC = nullptr;
    pDataC = nullptr;
    pCmdC = nullptr;
    Serial.println("[BLE] Lost");
    startScan();
  }
};

bool connectNano() {
  pClient = NimBLEDevice::createClient();
  pClient->setClientCallbacks(new ClientCB(), false);

  if (!pClient->connect((NimBLEAdvertisedDevice*)pTarget)) {
    NimBLEDevice::deleteClient(pClient);
    pClient = nullptr;
    return false;
  }

  NimBLERemoteService* svc = pClient->getService(SVC_UUID);
  if (!svc) {
    pClient->disconnect();
    return false;
  }

  pStageC = svc->getCharacteristic(STAGE_UUID);
  pDataC = svc->getCharacteristic(DATA_UUID);
  pCmdC = svc->getCharacteristic(CMD_UUID);

  if (!pStageC || !pDataC || !pCmdC) {
    pClient->disconnect();
    return false;
  }

  if (pStageC->canNotify()) pStageC->subscribe(true, onStage);
  if (pDataC->canNotify()) pDataC->subscribe(true, onData);

  return true;
}

void startScan() {
  oledWaiting();

  NimBLEScan* s = NimBLEDevice::getScan();
  s->setScanCallbacks(new ScanCB(), false);
  s->setActiveScan(true);
  s->start(0);
}

void checkWifi() {
  if (millis() - lastWifiCheck < 3000) return;
  lastWifiCheck = millis();

  if (WiFi.status() != WL_CONNECTED) {
    wifiReconnecting = true;
    WiFi.reconnect();
  } else {
    wifiReconnecting = false;
  }
}

void setup() {
  Serial.begin(115200);
  delay(400);

  Wire.begin();

  if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    Serial.println("[ERR] OLED");
    while (true);
  }

  oledWaiting();
  loadSettings();

  WiFi.begin(WIFI_SSID, WIFI_PASS);
  while (WiFi.status() != WL_CONNECTED) {
    delay(400);
    Serial.print(".");
  }

  esp_wifi_set_ps(WIFI_PS_NONE);

  Serial.println();
  Serial.print("[WiFi] ");
  Serial.println(WiFi.localIP());

  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, 2);
  display.println("AFNANPRESS");
  display.drawLine(0, 14, 127, 14, SSD1306_WHITE);
  display.setCursor(0, 24);
  display.println("Dashboard:");
  display.setCursor(0, 36);
  display.println(WiFi.localIP().toString());
  display.display();
  delay(2000);

  server.on("/data", handleData);
  server.on("/start", handleStart);
  server.on("/stop", handleStop);
  server.on("/skip", handleSkip);
  server.on("/reset", handleReset);
  server.on("/savesettings", handleSaveSettings);
  server.on("/", handleRoot);
  server.begin();

  Serial.println("[HTTP] Ready");

  NimBLEDevice::init("ESP32-BrewCoach");
  startScan();
}

void loop() {
  server.handleClient();
  checkWifi();

  if (doConnect) {
    doConnect = false;

    if (connectNano()) {
      Serial.println("[OK] Nano connected");
    } else {
      Serial.println("[BLE] Connect failed, scanning again");
      startScan();
    }
  }

  static unsigned long lastOledUpdate = 0;
  if (millis() - lastOledUpdate > 300) {
    lastOledUpdate = millis();

    if (millis() - lastOledAnim > 400) {
      lastOledAnim = millis();
      oledFrame++;
    }

    if (brewActive) {
      oled(currentStage, true);
    } else {
      oledWaiting();
    }
  }

  delay(8);
}
