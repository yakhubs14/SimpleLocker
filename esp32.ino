#include <WiFi.h>
#include <Firebase_ESP_Client.h>
#include <ESP32Servo.h>

// ==================================================
// SMART KEY LOCKER - LOW LATENCY QUEUED FIRMWARE
// ==================================================
// This sketch listens to:
//   /smartLocker/commands/L1/action
//   /smartLocker/commands/L2/action
//   ...
//   /smartLocker/commands/L6/action
//
// Valid command values:
//   OPEN
//   LOCK
//
// After executing a command, ESP32 writes:
//   /smartLocker/commands/Lx/action = NONE
//   /smartLocker/lockers/Lx/state = OPEN or LOCKED
//
// Required libraries:
//   Firebase ESP Client by Mobizt
//   ESP32Servo

// ==================================================
// WIFI
// ==================================================

#define WIFI_SSID "YAKHUB"
#define WIFI_PASSWORD "000111222"

// ==================================================
// FIREBASE
// ==================================================

#define API_KEY "AIzaSyCEbUb66W9EvUk_uPg2e17Em5SejdM0OwI"
#define DATABASE_URL "https://key-locker-a8e35-default-rtdb.asia-southeast1.firebasedatabase.app/"
#define USER_EMAIL "alia@admin.com"
#define USER_PASSWORD "Alia@123"

// ==================================================
// SERVO CONFIGURATION
// ==================================================

const uint8_t LOCKER_COUNT = 6;
const char *LOCKER_IDS[LOCKER_COUNT] = {"L1", "L2", "L3", "L4", "L5", "L6"};

const int SERVO_PINS[LOCKER_COUNT] = {
  13, // L1
  12, // L2
  14, // L3
  27, // L4
  26, // L5
  25  // L6
};

const int OPEN_POS[LOCKER_COUNT] = {
  180, // L1
  0,   // L2
  90,  // L3
  0,   // L4
  90,  // L5
  0    // L6
};

const int LOCK_POS[LOCKER_COUNT] = {
  90,  // L1
  90,  // L2
  0,   // L3
  90,  // L4
  0,   // L5
  90   // L6
};

// Increase this if a locker mechanism needs more time before the next servo moves.
const unsigned long SERVO_SETTLE_MS = 520;

// Keep false if your locks need holding torque. Set true to reduce heat/current after movement.
const bool DETACH_AFTER_MOVE = false;

// ==================================================
// CONNECTION TIMING
// ==================================================

const unsigned long WIFI_RETRY_MS = 3500;
const unsigned long STREAM_RETRY_MS = 4500;
const unsigned long HEARTBEAT_MS = 10000;
const unsigned long MISSED_COMMAND_SCAN_MS = 15000;

// ==================================================
// FIREBASE OBJECTS
// ==================================================

FirebaseData dataFbdo;
FirebaseData streamFbdo;
FirebaseAuth auth;
FirebaseConfig config;

// ==================================================
// COMMAND QUEUE
// ==================================================

enum LockerAction : uint8_t {
  ACTION_NONE = 0,
  ACTION_OPEN = 1,
  ACTION_LOCK = 2
};

struct LockerCommand {
  uint8_t locker;
  LockerAction action;
  unsigned long queuedAt;
};

const uint8_t QUEUE_SIZE = 24;
LockerCommand commandQueue[QUEUE_SIZE];
uint8_t queueHead = 0;
uint8_t queueTail = 0;
uint8_t queueCount = 0;

// ==================================================
// RUNTIME STATE
// ==================================================

Servo servos[LOCKER_COUNT];
bool servoAttached[LOCKER_COUNT] = {false, false, false, false, false, false};
bool lockerOpen[LOCKER_COUNT] = {false, false, false, false, false, false};

bool streamActive = false;
bool firebaseConfigured = false;
bool scanPendingCommands = false;

unsigned long servoBusyUntil = 0;
unsigned long lastWifiTry = 0;
unsigned long lastStreamTry = 0;
unsigned long lastHeartbeat = 0;
unsigned long lastMissedCommandScan = 0;

// ==================================================
// HELPERS
// ==================================================

String rootPath(const String &child) {
  return "/smartLocker/" + child;
}

String commandPath(uint8_t locker) {
  return rootPath(String("commands/L") + String(locker) + "/action");
}

String statePath(uint8_t locker) {
  return rootPath(String("lockers/L") + String(locker) + "/state");
}

String lockerId(uint8_t locker) {
  return "L" + String(locker);
}

String actionToString(LockerAction action) {
  if (action == ACTION_OPEN) return "OPEN";
  if (action == ACTION_LOCK) return "LOCK";
  return "NONE";
}

LockerAction parseAction(String action) {
  action.trim();
  action.toUpperCase();
  if (action == "OPEN") return ACTION_OPEN;
  if (action == "LOCK") return ACTION_LOCK;
  return ACTION_NONE;
}

bool validLocker(uint8_t locker) {
  return locker >= 1 && locker <= LOCKER_COUNT;
}

uint8_t parseLockerNumberFromPath(String path) {
  // Expected stream path: /L1/action, /L2/action ... /L6/action
  path.trim();
  if (!path.startsWith("/L")) return 0;
  int slash = path.indexOf('/', 2);
  if (slash < 0) return 0;
  int locker = path.substring(2, slash).toInt();
  if (locker < 1 || locker > LOCKER_COUNT) return 0;
  if (path.substring(slash) != "/action") return 0;
  return (uint8_t)locker;
}

void printQueueState() {
  Serial.print("Queue depth: ");
  Serial.println(queueCount);
}

bool queueContains(uint8_t locker, LockerAction action) {
  for (uint8_t i = 0; i < queueCount; i++) {
    uint8_t index = (queueHead + i) % QUEUE_SIZE;
    if (commandQueue[index].locker == locker && commandQueue[index].action == action) {
      return true;
    }
  }
  return false;
}

bool enqueueCommand(uint8_t locker, LockerAction action) {
  if (!validLocker(locker) || action == ACTION_NONE) return false;

  if (queueContains(locker, action)) {
    Serial.print("Duplicate command ignored: ");
    Serial.print(lockerId(locker));
    Serial.print(" ");
    Serial.println(actionToString(action));
    return false;
  }

  if (queueCount >= QUEUE_SIZE) {
    Serial.println("Command queue is full. Command ignored to protect the mechanism.");
    return false;
  }

  commandQueue[queueTail].locker = locker;
  commandQueue[queueTail].action = action;
  commandQueue[queueTail].queuedAt = millis();
  queueTail = (queueTail + 1) % QUEUE_SIZE;
  queueCount++;

  Serial.print("Queued ");
  Serial.print(lockerId(locker));
  Serial.print(" ");
  Serial.println(actionToString(action));
  printQueueState();
  return true;
}

bool dequeueCommand(LockerCommand &command) {
  if (queueCount == 0) return false;
  command = commandQueue[queueHead];
  queueHead = (queueHead + 1) % QUEUE_SIZE;
  queueCount--;
  return true;
}

void attachServoIfNeeded(uint8_t locker) {
  uint8_t index = locker - 1;
  if (servoAttached[index]) return;
  servos[index].setPeriodHertz(50);
  servos[index].attach(SERVO_PINS[index], 500, 2400);
  servoAttached[index] = true;
}

void detachServoIfConfigured(uint8_t locker) {
  if (!DETACH_AFTER_MOVE) return;
  uint8_t index = locker - 1;
  servos[index].detach();
  servoAttached[index] = false;
}

void setDeviceStatus(const String &status) {
  if (!Firebase.ready()) return;
  Firebase.RTDB.setString(&dataFbdo, rootPath("device/status"), status);
  Firebase.RTDB.setInt(&dataFbdo, rootPath("device/queueDepth"), queueCount);
  Firebase.RTDB.setInt(&dataFbdo, rootPath("device/rssi"), WiFi.RSSI());
  Firebase.RTDB.setString(&dataFbdo, rootPath("device/ip"), WiFi.localIP().toString());
  Firebase.RTDB.setInt(&dataFbdo, rootPath("device/lastSeen"), millis());
}

void publishLockerState(uint8_t locker, bool open) {
  if (!Firebase.ready()) return;
  Firebase.RTDB.setString(&dataFbdo, statePath(locker), open ? "OPEN" : "LOCKED");
  Firebase.RTDB.setString(&dataFbdo, rootPath(String("lockers/") + lockerId(locker) + "/lastAction"), open ? "Opened" : "Locked");
  Firebase.RTDB.setInt(&dataFbdo, rootPath(String("lockers/") + lockerId(locker) + "/updatedAt"), millis());
}

void resetCommandNode(uint8_t locker) {
  if (!Firebase.ready()) return;
  Firebase.RTDB.setString(&dataFbdo, commandPath(locker), "NONE");
}

void executeCommand(const LockerCommand &command) {
  if (!validLocker(command.locker)) return;

  uint8_t index = command.locker - 1;
  bool targetOpen = command.action == ACTION_OPEN;
  int targetPosition = targetOpen ? OPEN_POS[index] : LOCK_POS[index];

  Serial.print("Executing ");
  Serial.print(lockerId(command.locker));
  Serial.print(" ");
  Serial.println(actionToString(command.action));

  attachServoIfNeeded(command.locker);
  servos[index].write(targetPosition);
  lockerOpen[index] = targetOpen;

  publishLockerState(command.locker, targetOpen);
  resetCommandNode(command.locker);

  servoBusyUntil = millis() + SERVO_SETTLE_MS;

  Serial.print(lockerId(command.locker));
  Serial.println(targetOpen ? " OPENED" : " LOCKED");
}

void processQueue() {
  if (queueCount == 0) return;
  if ((long)(millis() - servoBusyUntil) < 0) return;

  LockerCommand command;
  if (!dequeueCommand(command)) return;

  executeCommand(command);
  setDeviceStatus("ONLINE");
}

void releaseServosAfterMove() {
  if (!DETACH_AFTER_MOVE) return;
  if ((long)(millis() - servoBusyUntil) < 0) return;
  for (uint8_t locker = 1; locker <= LOCKER_COUNT; locker++) {
    detachServoIfConfigured(locker);
  }
}

// ==================================================
// STREAM HANDLERS
// ==================================================

void streamCallback(FirebaseStream stream) {
  String dataPath = stream.dataPath();
  String dataType = stream.dataType();

  if (dataPath == "/") {
    scanPendingCommands = true;
    return;
  }

  uint8_t locker = parseLockerNumberFromPath(dataPath);
  if (locker == 0) return;

  String rawAction;
  if (dataType == "string") {
    rawAction = stream.stringData();
  } else {
    scanPendingCommands = true;
    return;
  }

  LockerAction action = parseAction(rawAction);
  if (action == ACTION_NONE) return;

  enqueueCommand(locker, action);
}

void streamTimeoutCallback(bool timeout) {
  if (timeout) {
    Serial.println("Command stream timeout. Stream will be checked.");
  }

  if (!streamFbdo.httpConnected()) {
    Serial.println("Command stream disconnected.");
    streamActive = false;
  }
}

bool startCommandStream() {
  if (!Firebase.ready() || WiFi.status() != WL_CONNECTED) return false;

  Serial.println("Starting command stream...");
  if (!Firebase.RTDB.beginStream(&streamFbdo, rootPath("commands"))) {
    Serial.print("Stream start failed: ");
    Serial.println(streamFbdo.errorReason());
    streamActive = false;
    return false;
  }

  Firebase.RTDB.setStreamCallback(&streamFbdo, streamCallback, streamTimeoutCallback);
  streamActive = true;
  scanPendingCommands = true;
  Serial.println("Command stream active.");
  return true;
}

void scanPendingCommandNodes() {
  if (!Firebase.ready() || WiFi.status() != WL_CONNECTED) return;

  Serial.println("Scanning pending command nodes...");
  for (uint8_t locker = 1; locker <= LOCKER_COUNT; locker++) {
    if (Firebase.RTDB.getString(&dataFbdo, commandPath(locker))) {
      LockerAction action = parseAction(dataFbdo.stringData());
      if (action != ACTION_NONE) {
        enqueueCommand(locker, action);
      }
    } else {
      Serial.print("Read failed for ");
      Serial.print(commandPath(locker));
      Serial.print(": ");
      Serial.println(dataFbdo.errorReason());
    }
  }
}

// ==================================================
// WIFI AND FIREBASE MANAGEMENT
// ==================================================

void configureFirebase() {
  if (firebaseConfigured) return;

  config.api_key = API_KEY;
  config.database_url = DATABASE_URL;
  auth.user.email = USER_EMAIL;
  auth.user.password = USER_PASSWORD;

  Firebase.begin(&config, &auth);
  Firebase.reconnectWiFi(true);
  firebaseConfigured = true;
}

void startWifiAttempt() {
  Serial.println("Searching for WiFi...");
  WiFi.disconnect(false);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  lastWifiTry = millis();
}

void manageWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;

  streamActive = false;

  if (millis() - lastWifiTry >= WIFI_RETRY_MS) {
    startWifiAttempt();
  }
}

void manageFirebase() {
  if (WiFi.status() != WL_CONNECTED) return;

  configureFirebase();

  if (!Firebase.ready()) return;

  if (!streamActive && millis() - lastStreamTry >= STREAM_RETRY_MS) {
    lastStreamTry = millis();
    startCommandStream();
  }

  if (scanPendingCommands) {
    scanPendingCommands = false;
    scanPendingCommandNodes();
  }

  if (millis() - lastMissedCommandScan >= MISSED_COMMAND_SCAN_MS) {
    lastMissedCommandScan = millis();
    scanPendingCommandNodes();
  }

  if (millis() - lastHeartbeat >= HEARTBEAT_MS) {
    lastHeartbeat = millis();
    setDeviceStatus("ONLINE");
  }
}

// ==================================================
// SERIAL FALLBACK
// ==================================================

void handleSerial() {
  if (!Serial.available()) return;

  String cmd = Serial.readStringUntil('\n');
  cmd.trim();
  cmd.toUpperCase();

  if (cmd.length() < 2) return;

  if (cmd == "OA") {
    for (uint8_t locker = 1; locker <= LOCKER_COUNT; locker++) {
      enqueueCommand(locker, ACTION_OPEN);
    }
    return;
  }

  if (cmd == "LA") {
    for (uint8_t locker = 1; locker <= LOCKER_COUNT; locker++) {
      enqueueCommand(locker, ACTION_LOCK);
    }
    return;
  }

  if (cmd == "STATUS") {
    Serial.println();
    Serial.println("===== LOCKER STATUS =====");
    for (uint8_t i = 0; i < LOCKER_COUNT; i++) {
      Serial.print("Locker ");
      Serial.print(i + 1);
      Serial.print(" : ");
      Serial.println(lockerOpen[i] ? "OPEN" : "LOCKED");
    }
    Serial.println("=========================");
    printQueueState();
    return;
  }

  char mode = cmd.charAt(0);
  int locker = cmd.substring(1).toInt();
  if (!validLocker(locker)) return;

  if (mode == 'O') enqueueCommand(locker, ACTION_OPEN);
  if (mode == 'L') enqueueCommand(locker, ACTION_LOCK);
}

// ==================================================
// SETUP
// ==================================================

void setupServos() {
  ESP32PWM::allocateTimer(0);
  ESP32PWM::allocateTimer(1);
  ESP32PWM::allocateTimer(2);
  ESP32PWM::allocateTimer(3);

  for (uint8_t locker = 1; locker <= LOCKER_COUNT; locker++) {
    attachServoIfNeeded(locker);
  }

  // Boot into a known safe state, one servo at a time.
  for (uint8_t locker = 1; locker <= LOCKER_COUNT; locker++) {
    uint8_t index = locker - 1;
    servos[index].write(LOCK_POS[index]);
    lockerOpen[index] = false;
    delay(140);
  }
}

void setup() {
  Serial.begin(115200);
  delay(250);

  Serial.println();
  Serial.println("SMART LOCKER LOW LATENCY CONTROLLER");
  Serial.println("Stream listener + queued servo execution");
  Serial.println();

  setupServos();

  WiFi.mode(WIFI_STA);
  WiFi.persistent(false);
  WiFi.setAutoReconnect(true);
  startWifiAttempt();

  configureFirebase();

  Serial.println("Ready. Commands can arrive from app or Serial.");
}

// ==================================================
// LOOP
// ==================================================

void loop() {
  handleSerial();
  manageWiFi();
  manageFirebase();
  processQueue();
  releaseServosAfterMove();
  yield();
}
