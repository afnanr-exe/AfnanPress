#include <Brew_Coach_inferencing.h>
#include <Arduino_BMI270_BMM150.h>
#include <ArduinoBLE.h>

#define BREW_SERVICE_UUID    "12345678-1234-1234-1234-123456789abc"
#define BREW_STAGE_CHAR_UUID "12345678-1234-1234-1234-123456789abd"
#define BREW_DATA_CHAR_UUID  "12345678-1234-1234-1234-123456789abe"
#define BREW_CMD_CHAR_UUID   "12345678-1234-1234-1234-123456789abf"

BLEService brewService(BREW_SERVICE_UUID);
BLEByteCharacteristic brewStageChar(BREW_STAGE_CHAR_UUID, BLERead | BLENotify);
BLEStringCharacteristic brewDataChar(BREW_DATA_CHAR_UUID, BLERead | BLENotify, 128);
BLEByteCharacteristic brewCmdChar(BREW_CMD_CHAR_UUID, BLEWrite);

const char* MODEL_LABELS[] = {"bloom", "flip", "press", "stir"};
const int NUM_LABELS = 4;

const int ACTIVATION_REQUIRED_HITS = 6;
const int BLOOM_REQUIRED_STIR_HITS = 20;
const int STIR_GOOD_HITS = 7;

const unsigned long HIT_COOLDOWN_MS = 120;
const unsigned long PRESS_IGNORE_FLIPS_MS = 2000;
const unsigned long STIR_TIMEOUT_MS = 60000;

const float STIR_GYRO_THRESHOLD = 1.25f;

const float FLIP_SPIKE_THRESHOLD = 100.0f;
const float FLIP_FLAT_THRESHOLD = 10.0f;
const int FLIP_FLAT_FRAMES = 5;

const float CAP_SPIKE_THRESHOLD = 100.0f;
const float CAP_FLAT_THRESHOLD = 10.0f;
const int CAP_FLAT_FRAMES = 5;

const float ML_FLIP_CONFIDENCE = 0.80f;

#define FRAME_SIZE EI_CLASSIFIER_DSP_INPUT_FRAME_SIZE
#define VALUES_PER_SAMPLE EI_CLASSIFIER_RAW_SAMPLES_PER_FRAME
static float buffer[FRAME_SIZE] = {0};

enum BrewState {
  STATE_IDLE,
  STATE_ACTIVATION,
  STATE_BLOOM,
  STATE_STIR,
  STATE_PRESS
};

BrewState brewState = STATE_IDLE;
bool brewActive = false;

unsigned long stateStartedAt = 0;

bool gyroWasHigh = false;
unsigned long lastHitAt = 0;

int activationHits = 0;
int bloomStirHits = 0;
int stirHits = 0;

bool flipSpikeDetected = false;
int flipFlatFrames = 0;

bool capSpikeDetected = false;
int capFlatFrames = 0;

float lastAX = 0, lastAY = 0, lastAZ = 0;
float lastGX = 0, lastGY = 0, lastGZ = 0;

int labelIndex(const char* label) {
  for (int i = 0; i < NUM_LABELS; i++) {
    if (strcmp(label, MODEL_LABELS[i]) == 0) return i;
  }
  return -1;
}

float gyroMaxAbs(float gx, float gy, float gz) {
  return max(max(fabsf(gx), fabsf(gy)), fabsf(gz));
}

bool gyroAboveStirThreshold(float gx, float gy, float gz) {
  return fabsf(gx) > STIR_GYRO_THRESHOLD ||
         fabsf(gy) > STIR_GYRO_THRESHOLD ||
         fabsf(gz) > STIR_GYRO_THRESHOLD;
}

bool gyroEdgeHit(float gx, float gy, float gz) {
  bool high = gyroAboveStirThreshold(gx, gy, gz);
  bool edge = high && !gyroWasHigh;
  gyroWasHigh = high;

  if (!edge) return false;

  unsigned long now = millis();
  if (now - lastHitAt < HIT_COOLDOWN_MS) return false;

  lastHitAt = now;
  return true;
}

void resetEdgeCounter() {
  gyroWasHigh = false;
  lastHitAt = 0;
}

void resetFlipDetector() {
  flipSpikeDetected = false;
  flipFlatFrames = 0;
}

void resetCapDetector() {
  capSpikeDetected = false;
  capFlatFrames = 0;
}

void sendStageEntryOnce(const char* stage) {
  int idx = labelIndex(stage);
  if (idx < 0) return;

  brewStageChar.writeValue((byte)idx);

  Serial.print("[STAGE ENTRY] ");
  Serial.println(stage);
}

void sendStageEntryReliable(const char* stage) {
  sendStageEntryOnce(stage);
  delay(30);
  sendStageEntryOnce(stage);
}

void enterActivation() {
  brewState = STATE_ACTIVATION;
  stateStartedAt = millis();
  activationHits = 0;
  resetEdgeCounter();
  Serial.println("[BREW] Activation started. Need 6 gyro hits.");
}

void enterBloom() {
  brewState = STATE_BLOOM;
  stateStartedAt = millis();
  bloomStirHits = 0;
  resetEdgeCounter();
  sendStageEntryReliable("bloom");
  Serial.println("[BREW] Bloom started. Need 20 stir hits.");
}

void enterStir() {
  brewState = STATE_STIR;
  stateStartedAt = millis();
  stirHits = 0;
  resetEdgeCounter();
  resetFlipDetector();
  sendStageEntryReliable("stir");
  Serial.println("[BREW] Stir started. Count hits; flip ends stir.");
}

void enterPressAfterInstantFlip() {
  sendStageEntryReliable("flip");
  delay(20);

  brewState = STATE_PRESS;
  stateStartedAt = millis();
  resetCapDetector();
  sendStageEntryReliable("press");
  Serial.println("[BREW] Press started. Ignoring cap-removal flips for first 2s.");
}

void resetAllState() {
  brewState = STATE_IDLE;
  activationHits = 0;
  bloomStirHits = 0;
  stirHits = 0;
  resetEdgeCounter();
  resetFlipDetector();
  resetCapDetector();
}

void startBrew() {
  brewActive = true;
  resetAllState();
  digitalWrite(LED_BUILTIN, HIGH);

  brewStageChar.writeValue(255);
  enterActivation();

  Serial.println("[BREW] Session started.");
}

void endBrew() {
  brewActive = false;
  resetAllState();
  digitalWrite(LED_BUILTIN, LOW);

  Serial.println("[BREW] Session ended.");
  brewStageChar.writeValue(254);
}

void resetBrew() {
  brewActive = false;
  resetAllState();
  digitalWrite(LED_BUILTIN, LOW);

  Serial.println("[RESET] Brew reset.");
  brewStageChar.writeValue(252);
}

void skipStage() {
  if (!brewActive) return;

  Serial.println("[SKIP] Manual skip.");

  if (brewState == STATE_ACTIVATION) {
    enterBloom();
  } else if (brewState == STATE_BLOOM) {
    enterStir();
  } else if (brewState == STATE_STIR) {
    enterPressAfterInstantFlip();
  } else if (brewState == STATE_PRESS) {
    endBrew();
  }

  brewStageChar.writeValue(253);
}

void onCmdWritten(BLEDevice central, BLECharacteristic characteristic) {
  byte cmd = brewCmdChar.value();

  Serial.print("[CMD] ");
  Serial.println(cmd);

  if (cmd == 1 && !brewActive) startBrew();
  else if (cmd == 0 && brewActive) endBrew();
  else if (cmd == 2) skipStage();
  else if (cmd == 3) resetBrew();
}

void updateInferenceBuffer(float ax, float ay, float az, float gx, float gy, float gz) {
  static unsigned long lastBufferUpdate = 0;
  if (millis() - lastBufferUpdate < 83) return;

  lastBufferUpdate = millis();

  numpy::roll(buffer, FRAME_SIZE, -VALUES_PER_SAMPLE);

  int base = FRAME_SIZE - VALUES_PER_SAMPLE;
  if (VALUES_PER_SAMPLE > 0) buffer[base + 0] = ax;
  if (VALUES_PER_SAMPLE > 1) buffer[base + 1] = ay;
  if (VALUES_PER_SAMPLE > 2) buffer[base + 2] = az;
  if (VALUES_PER_SAMPLE > 3) buffer[base + 3] = gx;
  if (VALUES_PER_SAMPLE > 4) buffer[base + 4] = gy;
  if (VALUES_PER_SAMPLE > 5) buffer[base + 5] = gz;

  for (int i = 6; i < VALUES_PER_SAMPLE; i++) {
    buffer[base + i] = 0.0f;
  }
}

float readFlipMlConfidence() {
  signal_t signal;
  int err = numpy::signal_from_buffer(buffer, FRAME_SIZE, &signal);
  if (err != 0) return 0.0f;

  ei_impulse_result_t result = {0};
  err = run_classifier(&signal, &result, false);
  if (err != EI_IMPULSE_OK) return 0.0f;

  for (size_t ix = 0; ix < EI_CLASSIFIER_LABEL_COUNT; ix++) {
    if (strcmp(result.classification[ix].label, "flip") == 0) {
      return result.classification[ix].value;
    }
  }

  return 0.0f;
}

bool updateFlipPhysics(float gx, float gy, float gz) {
  float gMag = gyroMaxAbs(gx, gy, gz);

  if (!flipSpikeDetected) {
    if (gMag >= FLIP_SPIKE_THRESHOLD) {
      flipSpikeDetected = true;
      flipFlatFrames = 0;
      Serial.print("[FLIP] Gyro spike ");
      Serial.println(gMag);
    }
    return false;
  }

  if (gMag <= FLIP_FLAT_THRESHOLD) {
    flipFlatFrames++;
    if (flipFlatFrames >= FLIP_FLAT_FRAMES) {
      Serial.println("[FLIP] Flat period confirmed.");
      return true;
    }
  } else {
    flipFlatFrames = 0;
  }

  return false;
}

bool updateCapRemovalPhysics(float gx, float gy, float gz) {
  float gMag = gyroMaxAbs(gx, gy, gz);

  if (!capSpikeDetected) {
    if (gMag >= CAP_SPIKE_THRESHOLD) {
      capSpikeDetected = true;
      capFlatFrames = 0;
      Serial.print("[PRESS END] Cap-removal spike ");
      Serial.println(gMag);
    }
    return false;
  }

  if (gMag <= CAP_FLAT_THRESHOLD) {
    capFlatFrames++;
    if (capFlatFrames >= CAP_FLAT_FRAMES) {
      Serial.println("[PRESS END] Flat period confirmed.");
      return true;
    }
  } else {
    capFlatFrames = 0;
  }

  return false;
}

void sendDataIfConnected(BLEDevice central, float ax, float ay, float az, float gx, float gy, float gz) {
  if (!central) return;

  int activeHits = 0;

  if (brewState == STATE_ACTIVATION) activeHits = activationHits;
  else if (brewState == STATE_BLOOM) activeHits = bloomStirHits;
  else if (brewState == STATE_STIR) activeHits = stirHits;

  int stirGood = stirHits >= STIR_GOOD_HITS ? 1 : 0;

  String data = String(ax, 3) + "," + String(ay, 3) + "," + String(az, 3) + "," +
                String(gx, 3) + "," + String(gy, 3) + "," + String(gz, 3) + ",0," +
                String((int)brewState) + "," + String(activeHits) + "," +
                String(bloomStirHits) + "," + String(stirHits) + "," + String(stirGood);

  brewDataChar.writeValue(data);
}

void setup() {
  Serial.begin(115200);
  delay(1000);

  Serial.println("=== AfnanPress Nano: event-driven IMU brew flow ===");

  pinMode(LED_BUILTIN, OUTPUT);
  digitalWrite(LED_BUILTIN, LOW);

  if (!IMU.begin()) {
    Serial.println("[ERROR] IMU");
    while (true);
  }

  if (!BLE.begin()) {
    Serial.println("[ERROR] BLE");
    while (true);
  }

  BLE.setLocalName("BrewCoach");
  BLE.setAdvertisedService(brewService);

  brewService.addCharacteristic(brewStageChar);
  brewService.addCharacteristic(brewDataChar);
  brewService.addCharacteristic(brewCmdChar);

  BLE.addService(brewService);

  brewStageChar.writeValue(254);
  brewCmdChar.setEventHandler(BLEWritten, onCmdWritten);

  BLE.advertise();

  Serial.println("[OK] Ready. Waiting for dashboard start command.");
}

void loop() {
  BLEDevice central = BLE.central();
  BLE.poll();

  float ax = lastAX, ay = lastAY, az = lastAZ;
  float gx = lastGX, gy = lastGY, gz = lastGZ;

  if (IMU.accelerationAvailable() && IMU.gyroscopeAvailable()) {
    IMU.readAcceleration(ax, ay, az);
    IMU.readGyroscope(gx, gy, gz);

    lastAX = ax;
    lastAY = ay;
    lastAZ = az;
    lastGX = gx;
    lastGY = gy;
    lastGZ = gz;

    updateInferenceBuffer(ax, ay, az, gx, gy, gz);
  }

  if (brewActive) {
    unsigned long elapsed = millis() - stateStartedAt;

    if (brewState == STATE_ACTIVATION) {
      if (gyroEdgeHit(gx, gy, gz)) {
        activationHits++;
        Serial.print("[ACTIVATION] Hit #");
        Serial.println(activationHits);
      }

      if (activationHits >= ACTIVATION_REQUIRED_HITS) {
        Serial.println("[ACTIVATION] Hit #6 reached. FORCE ENTER BLOOM.");
        enterBloom();
      }
    }

    else if (brewState == STATE_BLOOM) {
      if (gyroEdgeHit(gx, gy, gz)) {
        bloomStirHits++;
        Serial.print("[BLOOM] Stir hit #");
        Serial.println(bloomStirHits);
      }

      if (bloomStirHits >= BLOOM_REQUIRED_STIR_HITS) {
        Serial.println("[BLOOM] Hit #20 reached. FORCE ENTER STIR.");
        enterStir();
      }
    }

    else if (brewState == STATE_STIR) {
      if (gyroEdgeHit(gx, gy, gz)) {
        stirHits++;
        Serial.print("[STIR] Hit #");
        Serial.print(stirHits);
        if (stirHits >= STIR_GOOD_HITS) Serial.print(" GOOD");
        Serial.println();
      }

      bool flipDetected = updateFlipPhysics(gx, gy, gz);

      static unsigned long lastMlCheck = 0;
      if (!flipDetected && millis() - lastMlCheck >= 83) {
        lastMlCheck = millis();

        float flipConfidence = readFlipMlConfidence();
        if (flipConfidence > ML_FLIP_CONFIDENCE) {
          Serial.print("[ML] Flip confidence ");
          Serial.print(flipConfidence * 100.0f);
          Serial.println("%");
          flipDetected = true;
        }
      }

      if (flipDetected) {
        Serial.println("[STIR] Flip detected. Entering press.");
        enterPressAfterInstantFlip();
      } else if (elapsed >= STIR_TIMEOUT_MS) {
        Serial.println("[STIR] Flip timeout after 60s. Entering press.");
        enterPressAfterInstantFlip();
      }
    }

    else if (brewState == STATE_PRESS) {
      if (elapsed >= PRESS_IGNORE_FLIPS_MS) {
        if (updateCapRemovalPhysics(gx, gy, gz)) {
          endBrew();
          sendDataIfConnected(central, ax, ay, az, gx, gy, gz);
          delay(8);
          return;
        }
      }
    }
  }

  sendDataIfConnected(central, ax, ay, az, gx, gy, gz);
  delay(8);
}
