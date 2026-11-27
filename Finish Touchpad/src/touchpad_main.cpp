#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ILI9341.h>

// ============================================================
// PIN DEFINITIONS
// ============================================================
#define TFT_CS    13
#define TFT_RST   26
#define TFT_DC    25
#define TFT_MOSI  23
#define TFT_SCK   18

#define FINISH_PIN  15
#define BTN_RESET   5

#define LED_RED   22
#define LED_WHITE 14
#define LED_GREEN 27

#define BLINK_INTERVAL_MS 500 // toggle every 500ms = 1 full on/off cycle per second

// ============================================================
// DISPLAY
// ============================================================
// Hardware SPI uses the existing display wiring; CS remains library-controlled.
Adafruit_ILI9341 tft = Adafruit_ILI9341(&SPI, TFT_DC, TFT_CS, TFT_RST);
constexpr uint32_t TFT_SPI_HZ = 20000000;

#define C_BG    0x0000
#define C_WHITE 0xFFFF
#define C_CYAN  0x07FF
#define C_RED   0xF800
#define C_GREEN 0x07E0
#define C_GRAY  0x7BEF

// Display-only state. Race timestamps and touch detection remain independent.
constexpr unsigned long TIMER_REFRESH_MS = 50;
bool liveTimerDrawn = false;
unsigned long lastTimerRefresh = 0;
char lastTimerText[12] = {};
uint8_t lastTimerTextSize = 5;

// ============================================================
// LANE INTERVALS
// ============================================================
constexpr uint8_t MIN_SWIMMERS = 2;
constexpr uint8_t MAX_SWIMMERS = 32;
constexpr uint8_t RESULT_ROWS = 6;
constexpr uint32_t TOUCH_GRACE_MS = 3000;
constexpr uint32_t TOUCH_COOLDOWN_MS = 2000;
constexpr uint8_t INTERVALS[] = {3, 5, 10, 15};
constexpr uint16_t DIST_25[] = {25, 50, 100, 200};
constexpr uint16_t DIST_50[] = {50, 100, 200, 400};

constexpr const uint16_t* distances(uint8_t pool) {
  return pool == 2 ? DIST_50 : DIST_25;
}

constexpr bool validCourse(uint8_t pool, uint16_t distance) {
  return pool <= 2 && (distance == distances(pool)[0] || distance == distances(pool)[1] ||
                       distance == distances(pool)[2] || distance == distances(pool)[3]);
}

constexpr uint8_t expectedTouches(uint8_t pool, uint16_t distance) {
  return distance < (pool == 2 ? 100 : 50) ? 1 : distance / (pool == 2 ? 100 : 50);
}

constexpr bool validInterval(uint8_t seconds) {
  return seconds == INTERVALS[0] || seconds == INTERVALS[1] ||
         seconds == INTERVALS[2] || seconds == INTERVALS[3];
}

constexpr uint32_t swimmerTime(uint32_t elapsed, uint32_t departure) {
  return elapsed - departure;
}

// The original PlatformIO configuration uses C++11. C++14 builds also evaluate
// the multi-touch simulations at the end of this file during compilation.
#if __cplusplus >= 201402L
#define LANE_CONSTEXPR14 constexpr
#else
#define LANE_CONSTEXPR14
#endif

// A single instrumented wall sees swimmers in departure order on every return.
// times[] holds the latest elapsed time for each swimmer, including the final one.
struct LaneTiming {
  uint32_t times[MAX_SWIMMERS] = {};
  uint8_t swimmer = 0;
  uint8_t completedRounds = 0;

  LANE_CONSTEXPR14 bool record(uint32_t elapsed, const uint32_t* departures,
                        uint8_t started, uint8_t count, uint8_t rounds) {
    if (completedRounds >= rounds || swimmer >= started || elapsed < departures[swimmer])
      return false;
    const uint32_t ownTime = swimmerTime(elapsed, departures[swimmer]);
    if (ownTime <= TOUCH_GRACE_MS ||
        (completedRounds > 0 && ownTime - times[swimmer] <= TOUCH_COOLDOWN_MS))
      return false;

    times[swimmer] = ownTime;
    if (++swimmer == count) {
      swimmer = 0;
      ++completedRounds;
    }
    return true;
  }
};

// ============================================================
// SWITCH INPUT
// ============================================================
constexpr uint32_t TOUCH_PRESS_MS = 150;
constexpr uint32_t TOUCH_RELEASE_MS = 30;
constexpr uint32_t BUTTON_DEBOUNCE_MS = 50;

// One event per qualified press, with a stable release before rearming.
// A switch already held at initialization must first be released.
class QualifiedPress {
 public:
  constexpr QualifiedPress(uint32_t pressMs, uint32_t releaseMs)
      : pressMs_(pressMs), releaseMs_(releaseMs) {}

  LANE_CONSTEXPR14 void reset(uint32_t now, bool pressed) {
    rawPressed_ = pressed;
    rawSince_ = now;
    armed_ = false;
  }

  LANE_CONSTEXPR14 bool update(uint32_t now, bool pressed) {
    if (pressed != rawPressed_) {
      rawPressed_ = pressed;
      rawSince_ = now;
    }
    const uint32_t stableMs = now - rawSince_;
    if (!rawPressed_) {
      if (stableMs >= releaseMs_) armed_ = true;
    } else if (armed_ && stableMs >= pressMs_) {
      armed_ = false;
      return true;
    }
    return false;
  }

 private:
  uint32_t pressMs_;
  uint32_t releaseMs_;
  uint32_t rawSince_ = 0;
  bool rawPressed_ = false;
  bool armed_ = false;
};

// ============================================================
// ESP-NOW
// ============================================================
uint8_t starterMAC[] = {0xB0, 0xCB, 0xD8, 0xCD, 0x99, 0xCC};

// Keep these ESP-NOW packet numbers and field layouts identical on both boards.
enum PacketType : uint8_t {
  RACE_START = 1, RACE_RESET, RACE_FINISH, RACE_ABORT,
  LANE_STARTS, LANE_RESULTS, LANE_VIEW, LANE_ABORT, LANE_RESET,
  LANE_ABORT_ACK, LANE_RESET_ACK
};

struct StartMessage {
  uint8_t type;
  uint8_t poolType;
  uint16_t distance;
};

struct __attribute__((packed)) FinishMessage {
  uint8_t type;
  uint32_t totalTimeMs;
};
static_assert(sizeof(StartMessage) == 4 && sizeof(FinishMessage) == 5, "Mock race wire format");

// Repeat the complete departure history. A lost send-off packet can therefore
// be recovered without inventing a start time or needing synchronized clocks.
struct LaneStarts {
  uint8_t type;
  uint8_t pool;
  uint8_t count;
  uint8_t interval;
  uint32_t session;
  uint16_t distance;
  uint8_t started;
  uint8_t reserved;
  uint32_t ageMs;  // Age of the first beep when this copy was sent
  uint32_t departures[MAX_SWIMMERS];  // Actual beep-command offsets from the first
};

struct LaneResults {
  uint8_t type;
  uint8_t count;
  uint8_t reserved[2];
  uint32_t session;
  uint32_t times[MAX_SWIMMERS];
};

struct LaneControl {
  uint8_t type;
  uint8_t firstRow;
  uint8_t reserved[2];
  uint32_t session;
};

static_assert(sizeof(LaneStarts) == 16 + 4 * MAX_SWIMMERS, "Lane start wire format");
static_assert(sizeof(LaneResults) == 8 + 4 * MAX_SWIMMERS, "Lane result wire format");
static_assert(sizeof(LaneControl) == 8, "Lane control wire format");
static_assert(sizeof(LaneStarts) <= ESP_NOW_MAX_DATA_LEN, "Lane state must fit one packet");
constexpr uint32_t RADIO_RETRY_MS = 500;

inline void sendControl(const uint8_t* peer, uint8_t type, uint32_t session, uint8_t row = 0) {
  LaneControl msg = {type, row, {}, session};
  esp_now_send(peer, reinterpret_cast<const uint8_t*>(&msg), sizeof(msg));
}

struct RadioPacket {
  uint32_t receivedAt;
  uint8_t size;
  uint8_t data[sizeof(LaneStarts)];

  template <typename T>
  bool decode(T& message) const {
    if (size != sizeof(message)) return false;
    memcpy(&message, data, sizeof(message));
    return true;
  }
};

// ESP-NOW callbacks run on the Wi-Fi task. Only loop() changes session state,
// paints the display, or reads buttons. Preserve radio arrival time in the queue.
class TimingInbox {
 public:
  void begin() { queue_ = xQueueCreate(8, sizeof(RadioPacket)); }

  void receive(const uint8_t* peer, const uint8_t* sender, const uint8_t* data, int len) {
    if (!queue_ || len < 1 || size_t(len) > sizeof(RadioPacket::data) ||
        memcmp(peer, sender, 6) != 0) return;
    RadioPacket packet = {};
    packet.receivedAt = millis();
    packet.size = len;
    memcpy(packet.data, data, len);
    xQueueSend(queue_, &packet, 0);
  }

  bool next(RadioPacket& packet) {
    return queue_ && xQueueReceive(queue_, &packet, 0) == pdTRUE;
  }

 private:
  QueueHandle_t queue_ = nullptr;
};

bool validLaneStart(const LaneStarts& msg) {
  if (!msg.session || msg.count < MIN_SWIMMERS || msg.count > MAX_SWIMMERS ||
      !validCourse(msg.pool, msg.distance) || !validInterval(msg.interval) ||
      !msg.started || msg.started > msg.count || msg.departures[0] != 0) return false;
  for (uint8_t i = 1; i < msg.started; ++i) {
    if (msg.departures[i] <= msg.departures[i - 1] || msg.departures[i] > msg.ageMs) return false;
  }
  return true;
}

TimingInbox inbox;

// ============================================================
// RACE STATE
// ============================================================
bool raceStarted = false;
bool finished = false;
LaneStarts lane = {};
LaneTiming laneTiming;
QualifiedPress laneContact{TOUCH_PRESS_MS, TOUCH_RELEASE_MS};
QualifiedPress resetButton{BUTTON_DEBOUNCE_MS, BUTTON_DEBOUNCE_MS};
uint32_t closedSession = 0;
uint32_t pendingReset = 0;
uint32_t lastResetSend = 0;
uint32_t lastResultSend = 0;
bool resultsReceived = false;
uint8_t firstResult = 0;

uint8_t  requiredTouches = 0;
uint8_t  touchCount      = 0;

unsigned long startTime     = 0;
unsigned long lastTouchTime = 0;
unsigned long splitTimes[8] = {};
unsigned long legTimes[8]   = {};

// LED state: white is solid ON whenever powered, in every state,
// EXCEPT during swim-in-progress, where it's off and red blinks instead.
// Green keeps its existing finish-indicator behavior, untouched.
bool swimActive         = false;
bool redBlinkState      = false;
unsigned long lastBlinkToggle = 0;

// ============================================================
// DISPLAY HELPERS
// ============================================================
void formatTime(char* buf, size_t size, unsigned long ms) {
  snprintf(buf, size, "%lu:%02lu.%02lu", ms / 60000, ms / 1000 % 60, ms / 10 % 100);
}

// Both TFTs are 320 x 240 in rotation 3. Keep the same visible window on each.
void drawLaneResults(const uint32_t* times, uint8_t count, uint8_t first) {
  const uint8_t end = min(int(count), int(first + RESULT_ROWS));
  tft.fillScreen(C_BG);
  tft.setTextColor(C_GREEN);
  tft.setTextSize(2);
  tft.setCursor(10, 10);
  tft.print("Lane Results");
  tft.setTextColor(C_GRAY);
  tft.setTextSize(1);
  tft.setCursor(240, 16);
  tft.printf("%u-%u of %u", first + 1, end, count);
  tft.drawFastHLine(0, 34, tft.width(), C_GRAY);
  for (uint8_t i = first; i < end; ++i) {
    const int y = 48 + (i - first) * 26;
    char time[12];
    formatTime(time, sizeof(time), times[i]);
    tft.setTextColor(C_CYAN);
    tft.setTextSize(2);
    tft.setCursor(10, y);
    tft.printf("Swimmer %u", i + 1);
    tft.setTextColor(C_WHITE);
    tft.setCursor(150, y);
    tft.print(time);
  }
  tft.setTextColor(C_GRAY);
  tft.setTextSize(1);
  tft.setCursor(10, 222);
  if (count > RESULT_ROWS) tft.print("Starter NAV: scroll   ");
  tft.print("RESET: new swim");
}

void tftClear() {
  tft.fillScreen(C_BG);
  liveTimerDrawn = false;
  memset(lastTimerText, 0, sizeof(lastTimerText));
}

void tftTitle(const char* title, uint16_t color = C_CYAN) {
  tft.setTextColor(color);
  tft.setTextSize(2);
  tft.setCursor(10, 10);
  tft.print(title);
  tft.drawFastHLine(0, 34, 240, C_GRAY);
}

// ============================================================
// SCREEN: READY
// ============================================================
void showReady() {
  tftClear();
  tftTitle("Touchpad Ready");
  tft.setTextColor(C_GRAY);
  tft.setTextSize(2);
  tft.setCursor(10, 80);
  tft.print("Waiting for");
  tft.setCursor(10, 110);
  tft.print("start signal...");
}

// ============================================================
// SCREEN: LIVE TIMER
// ============================================================
void showLiveTimer(unsigned long elapsed) {
  if (touchCount == 0) {
    if (liveTimerDrawn && elapsed - lastTimerRefresh < TIMER_REFRESH_MS) return;

    if (!liveTimerDrawn) {
      tftClear();
      tftTitle("Swimming...", C_GRAY);
      liveTimerDrawn = true;
    }

    char buf[12];
    formatTime(buf, sizeof(buf), elapsed);
    size_t length = strlen(buf);
    // Keep even unusually long minute values within the display width.
    uint8_t textSize = min(5, (tft.width() - 10) / (6 * (int)length));
    if (textSize != lastTimerTextSize) {
      tft.fillRect(10, 100, tft.width() - 10, 40, C_BG);
      memset(lastTimerText, 0, sizeof(lastTimerText));
      lastTimerTextSize = textSize;
    }

    size_t oldLength = strlen(lastTimerText);
    for (size_t i = 0; i < length || i < oldLength; i++) {
      char next = (i < length) ? buf[i] : ' ';
      char previous = (i < oldLength) ? lastTimerText[i] : ' ';
      if (next != previous) {
        // Opaque characters overwrite old pixels without a blank-screen flash.
        tft.drawChar(10 + i * 6 * textSize, 100, next, C_WHITE, C_BG, textSize);
      }
    }
    memcpy(lastTimerText, buf, length + 1);
    lastTimerRefresh = elapsed;
  } else {
    // This path is called only for a newly recorded split.
    char buf[12];
    formatTime(buf, sizeof(buf), elapsed);
    tftClear();
    tft.drawFastHLine(0, 34, 240, C_GRAY);
    tft.setTextColor(C_GRAY);
    tft.setTextSize(2);
    tft.setCursor(10, 10);
    tft.print("Split times:");

    int y = 50;
    for (uint8_t i = 0; i < touchCount && i < 6; i++) {
      char lb[12];
      formatTime(lb, sizeof(lb), legTimes[i]);
      char line[20];
      snprintf(line, sizeof(line), "L%u: %s", i + 1, lb);
      tft.setTextColor(C_CYAN);
      tft.setTextSize(1);
      tft.setCursor(10, y);
      tft.print(line);
      y += 18;
    }

    tft.setTextColor(C_WHITE);
    tft.setTextSize(3);
    tft.setCursor(10, 260);
    tft.print(buf);
  }
}

// ============================================================
// SCREEN: FINISH
// ============================================================
void showFinish() {
  tftClear();
  tftTitle("FINISH!", C_GREEN);

  unsigned long totalTime = splitTimes[touchCount - 1];
  char totalBuf[12];
  formatTime(totalBuf, sizeof(totalBuf), totalTime);

  // Total time big
  tft.setTextColor(C_WHITE);
  tft.setTextSize(4);
  tft.setCursor(10, 50);
  tft.print(totalBuf);

  // Leg splits below
  int y = 130;
  for (uint8_t i = 0; i < touchCount && i < 6; i++) {
    char lb[12];
    formatTime(lb, sizeof(lb), legTimes[i]);
    char line[20];
    snprintf(line, sizeof(line), "L%u: %s", i + 1, lb);
    tft.setTextColor(C_CYAN);
    tft.setTextSize(2);
    tft.setCursor(10, y);
    tft.print(line);
    y += 30;
  }

  tft.setTextColor(C_GRAY);
  tft.setTextSize(1);
  tft.setCursor(10, 305);
  tft.print("Press RESET to go again");
}

// ============================================================
// SCREEN: ABORTED
// ============================================================
void showAborted() {
  tftClear();
  tftTitle("Race Aborted", C_RED);
  tft.setTextColor(C_GRAY);
  tft.setTextSize(2);
  tft.setCursor(10, 80);
  tft.print("Waiting for");
  tft.setCursor(10, 110);
  tft.print("start signal...");
}

// ============================================================
// TOUCH DETECTION
// ============================================================
bool readTouch() {
  if (digitalRead(FINISH_PIN) == LOW) {
    unsigned long pressStart = millis();
    while (millis() - pressStart < TOUCH_PRESS_MS) {
      if (digitalRead(FINISH_PIN) == HIGH) return false;
    }
    return true;
  }
  return false;
}

// ============================================================
// ESP-NOW CALLBACKS
// ============================================================
void onSent(const uint8_t *mac_addr, esp_now_send_status_t status) {
  if (status != ESP_NOW_SEND_SUCCESS) Serial.println("ESP-NOW send failed");
}

void onReceive(const uint8_t *mac_addr, const uint8_t *data, int len) {
  inbox.receive(starterMAC, mac_addr, data, len);
}

void beginSwim(uint8_t pool, uint16_t distance, uint32_t origin) {
  requiredTouches = expectedTouches(pool, distance);
  touchCount = 0;
  lastTouchTime = 0;
  startTime = origin;
  liveTimerDrawn = false;
  raceStarted = swimActive = redBlinkState = true;
  finished = false;
  digitalWrite(LED_WHITE, LOW);
  digitalWrite(LED_RED, HIGH);
  digitalWrite(LED_GREEN, LOW);
  lastBlinkToggle = millis();
}

void finishSwim() {
  raceStarted = swimActive = false;
  finished = true;
  digitalWrite(LED_WHITE, HIGH);
  digitalWrite(LED_RED, LOW);
  digitalWrite(LED_GREEN, HIGH);
  resetButton.reset(millis(), digitalRead(BTN_RESET) == LOW);
}

void closeSwim(bool aborted) {
  if (lane.session) closedSession = lane.session;
  lane = {};
  raceStarted = finished = swimActive = false;
  digitalWrite(LED_GREEN, LOW);
  digitalWrite(LED_RED, LOW);
  digitalWrite(LED_WHITE, HIGH);
  if (aborted) showAborted();
  else showReady();
}

void sendResults() {
  LaneResults msg = {};
  msg.type = LANE_RESULTS;
  msg.session = lane.session;
  msg.count = lane.count;
  memcpy(msg.times, laneTiming.times, sizeof(msg.times));
  lastResultSend = millis();
  esp_now_send(starterMAC, reinterpret_cast<const uint8_t*>(&msg), sizeof(msg));
}

void handleRadio(const RadioPacket& packet) {
  switch (packet.data[0]) {
    case RACE_START: {
      StartMessage msg;
      if (raceStarted || finished || !packet.decode(msg) || !validCourse(msg.poolType, msg.distance)) return;
      beginSwim(msg.poolType, msg.distance, packet.receivedAt);
      break;
    }
    case RACE_ABORT:
      if (packet.size == 1 && !lane.session) closeSwim(true);
      break;
    case LANE_STARTS: {
      LaneStarts msg;
      if (!packet.decode(msg) || !validLaneStart(msg) || msg.session == closedSession) return;
      if (raceStarted || finished) {
        // Repeats repair missed departures without resetting the clock or a split.
        if (raceStarted && msg.session == lane.session && msg.started >= lane.started) lane = msg;
        return;
      }
      lane = msg;
      laneTiming = {};
      firstResult = 0;
      resultsReceived = false;
      laneContact.reset(millis(), digitalRead(FINISH_PIN) == LOW);
      beginSwim(lane.pool, lane.distance, packet.receivedAt - lane.ageMs);
      break;
    }
    case LANE_VIEW: {
      LaneControl msg;
      if (!finished || !lane.session || !packet.decode(msg) || msg.session != lane.session) return;
      resultsReceived = true;
      const int maxFirst = max(0, int(lane.count) - int(RESULT_ROWS));
      if (msg.firstRow <= maxFirst && firstResult != msg.firstRow) {
        firstResult = msg.firstRow;
        drawLaneResults(laneTiming.times, lane.count, firstResult);
      }
      break;
    }
    case LANE_ABORT: {
      LaneControl msg;
      if (!packet.decode(msg) || !msg.session) return;
      if (msg.session == lane.session) closeSwim(true);
      else if (!raceStarted && !finished) closedSession = msg.session;
      sendControl(starterMAC, LANE_ABORT_ACK, msg.session);
      break;
    }
    case LANE_RESET_ACK: {
      LaneControl msg;
      if (packet.decode(msg) && msg.session == pendingReset) pendingReset = 0;
      break;
    }
  }
}

void runLane() {
  const uint32_t now = millis();
  const uint32_t elapsed = now - startTime;
  const uint8_t index = laneTiming.swimmer;
  const uint8_t round = laneTiming.completedRounds;
  const bool pressed = laneContact.update(now, digitalRead(FINISH_PIN) == LOW);
  if (!pressed || !laneTiming.record(elapsed, lane.departures, lane.started,
                                     lane.count, requiredTouches)) {
    if (index == 0 && round == 0) showLiveTimer(elapsed);
    return;
  }

  if (laneTiming.completedRounds == requiredTouches) {
    finishSwim();
    sendResults();
    drawLaneResults(laneTiming.times, lane.count, firstResult);
  } else {
    // Hold this swimmer's elapsed split. Opaque characters keep the input loop
    // responsive between closely spaced contacts.
    const uint32_t ownTime = laneTiming.times[index];
    lastTimerRefresh = ownTime - TIMER_REFRESH_MS;
    showLiveTimer(ownTime);
    tft.setTextColor(C_CYAN, C_BG);
    tft.setTextSize(2);
    tft.setCursor(10, 55);
    tft.printf("Swimmer %-2u", index + 1);
    tft.setCursor(10, 170);
    tft.printf("Touch %u / %u", round + 1, requiredTouches);
  }
}

// ============================================================
// SETUP
// ============================================================
void setup() {
  Serial.begin(115200);

  pinMode(FINISH_PIN, INPUT_PULLUP);
  pinMode(BTN_RESET,  INPUT_PULLUP);
  pinMode(LED_RED,    OUTPUT);
  pinMode(LED_WHITE,  OUTPUT);
  pinMode(LED_GREEN,  OUTPUT);
  digitalWrite(LED_RED,   LOW);
  digitalWrite(LED_WHITE, HIGH); // on permanently whenever powered, per spec
  digitalWrite(LED_GREEN, LOW);

  // Explicit SPI pins and library-controlled CS leave GPIO 5 for the reset button.
  SPI.begin(TFT_SCK, -1, TFT_MOSI, -1);
  tft.begin(TFT_SPI_HZ);
  tft.setRotation(3);
  tftClear();

  inbox.begin();
  WiFi.mode(WIFI_STA);
  if (esp_now_init() != ESP_OK) {
    Serial.println("ESP-NOW init FAILED");
    return;
  }
  esp_now_register_recv_cb(onReceive);
  esp_now_register_send_cb(onSent);

  esp_now_peer_info_t peerInfo = {};
  memcpy(peerInfo.peer_addr, starterMAC, 6);
  peerInfo.channel = 0;
  peerInfo.encrypt = false;
  if (esp_now_add_peer(&peerInfo) != ESP_OK) {
    Serial.println("Failed to add peer");
    return;
  }

  showReady();
  Serial.println("Touchpad ready.");
}

// ============================================================
// MAIN LOOP
// ============================================================
void runMockRace() {
  const uint32_t elapsed = millis() - startTime;
  if (touchCount == 0) showLiveTimer(elapsed);

  const bool cooldownOk = touchCount == 0 || millis() - lastTouchTime > TOUCH_COOLDOWN_MS;
  if (elapsed <= TOUCH_GRACE_MS || !cooldownOk || !readTouch()) return;
  lastTouchTime = millis();
  const uint32_t touchTime = lastTouchTime - startTime;
  const uint32_t previous = touchCount == 0 ? 0 : splitTimes[touchCount - 1];
  legTimes[touchCount] = touchTime - previous;
  splitTimes[touchCount++] = touchTime;
  Serial.printf("Touch %u at %lu ms\n", touchCount, (unsigned long)touchTime);
  if (touchCount == requiredTouches) {
    finishSwim();
    showFinish();
    FinishMessage msg = {RACE_FINISH, touchTime};
    esp_now_send(starterMAC, reinterpret_cast<const uint8_t*>(&msg), sizeof(msg));
  } else {
    showLiveTimer(touchTime);
  }
}

void loop() {
  RadioPacket packet;
  while (inbox.next(packet)) handleRadio(packet);

  const uint32_t now = millis();
  const bool reset = resetButton.update(now, digitalRead(BTN_RESET) == LOW);
  if (swimActive && now - lastBlinkToggle >= BLINK_INTERVAL_MS) {
    lastBlinkToggle = now;
    redBlinkState = !redBlinkState;
    digitalWrite(LED_RED, redBlinkState ? HIGH : LOW);
  }

  if (raceStarted) {
    if (lane.session) runLane();
    else runMockRace();
  } else if (finished) {
    if (reset) {
      if (lane.session) {
        pendingReset = lane.session;
        lastResetSend = now;
        sendControl(starterMAC, LANE_RESET, pendingReset);
      } else {
        const uint8_t msg = RACE_RESET;
        esp_now_send(starterMAC, &msg, sizeof(msg));
      }
      closeSwim(false);
    } else if (lane.session && !resultsReceived && now - lastResultSend >= RADIO_RETRY_MS) {
      sendResults();
    }
  }
  if (pendingReset && now - lastResetSend >= RADIO_RETRY_MS) {
    lastResetSend = now;
    sendControl(starterMAC, LANE_RESET, pendingReset);
  }
  delay(1);
}

// ============================================================
// LANE REGRESSION CHECKS
// ============================================================
static_assert(expectedTouches(0, 25) == 1 && expectedTouches(1, 100) == 2 &&
              expectedTouches(2, 400) == 4, "Count instrumented-wall returns per swimmer");
static_assert(swimmerTime(31500, 5006) == 26494, "Time from the swimmer's actual send-off");
static_assert(validInterval(3) && validInterval(5) && validInterval(10) &&
              validInterval(15) && !validInterval(4), "Accept the four starter intervals");

#if __cplusplus >= 201402L
namespace {

constexpr bool coursesAndDistances() {
  const uint8_t contacts[] = {1, 1, 2, 4};
  for (uint8_t pool = 0; pool < 3; ++pool) {
    for (uint8_t i = 0; i < 4; ++i) {
      const uint16_t distance = distances(pool)[i];
      if (!validCourse(pool, distance) || expectedTouches(pool, distance) != contacts[i]) return false;
    }
  }
  return !validCourse(3, 100) && !validCourse(2, 25) && !validCourse(0, 400);
}

constexpr bool individualClocksAndCloseTouches() {
  LaneTiming lane;
  const uint32_t starts[] = {0, 5006, 10037};
  // Two visits per swimmer. Swimmers 1 and 2 reach the wall 450 ms apart.
  if (!lane.record(12000, starts, 3, 3, 2) || !lane.record(12450, starts, 3, 3, 2) ||
      !lane.record(15350, starts, 3, 3, 2) || lane.completedRounds != 1 ||
      lane.times[0] != 12000 || lane.times[1] != 7444 || lane.times[2] != 5313) return false;
  if (!lane.record(31000, starts, 3, 3, 2) || !lane.record(31500, starts, 3, 3, 2) ||
      !lane.record(32000, starts, 3, 3, 2)) return false;
  return lane.completedRounds == 2 && lane.times[0] == 31000 &&
         lane.times[1] == 26494 && lane.times[2] == 21963 &&
         !lane.record(40000, starts, 3, 3, 2);
}

constexpr bool finishBeforeNextDeparture() {
  LaneTiming lane;
  const uint32_t starts[] = {0, 15000};
  if (lane.record(3000, starts, 1, 2, 1) || !lane.record(9000, starts, 1, 2, 1)) return false;
  if (lane.record(13000, starts, 1, 2, 1) || lane.record(14999, starts, 2, 2, 1) ||
      lane.record(18000, starts, 2, 2, 1) || lane.swimmer != 1) return false;
  return lane.record(29500, starts, 2, 2, 1) && lane.completedRounds == 1 &&
         lane.times[0] == 9000 && lane.times[1] == 14500;
}

constexpr bool cooldownPerSwimmer() {
  LaneTiming lane;
  const uint32_t starts[] = {0, 3000};
  if (!lane.record(10000, starts, 2, 2, 2) || !lane.record(10400, starts, 2, 2, 2)) return false;
  return !lane.record(12000, starts, 2, 2, 2) && lane.swimmer == 0 &&
         lane.record(12001, starts, 2, 2, 2);
}

constexpr bool fullLaneAndLongestDistance() {
  for (auto seconds : INTERVALS) {
    LaneTiming lane;
    uint32_t starts[MAX_SWIMMERS] = {};
    for (uint8_t s = 0; s < MAX_SWIMMERS; ++s) starts[s] = s * seconds * 1000U;
    const uint32_t lap = starts[MAX_SWIMMERS - 1] + 30000;
    const uint8_t rounds = expectedTouches(2, 400);
    for (uint8_t round = 1; round <= rounds; ++round) {
      for (uint8_t s = 0; s < MAX_SWIMMERS; ++s) {
        const uint32_t ownTime = round * lap + s * 7U;
        if (!lane.record(starts[s] + ownTime, starts, MAX_SWIMMERS, MAX_SWIMMERS, rounds) ||
            lane.times[s] != ownTime) return false;
      }
    }
    if (lane.completedRounds != rounds || lane.swimmer != 0) return false;
  }
  return true;
}

constexpr bool heldContactAndCloseRelease() {
  QualifiedPress pad{TOUCH_PRESS_MS, TOUCH_RELEASE_MS};
  pad.reset(0, true);
  if (pad.update(4000, true)) return false;
  pad.update(4010, false);
  pad.update(4040, false);
  if (pad.update(4050, true) || pad.update(4199, true) || !pad.update(4200, true)) return false;
  if (pad.update(9000, true)) return false;
  pad.update(9010, false);
  pad.update(9040, false);
  pad.update(9050, true);
  return pad.update(9200, true);
}

constexpr bool latePacketAcrossClockRollover() {
  const uint32_t firstBeep = 0xfffffff0U;
  const uint32_t receivedAt = firstBeep + 6040U;
  const uint32_t origin = receivedAt - 6040U;
  const uint32_t starts[] = {0, 5002};
  LaneTiming lane;
  return lane.record(uint32_t(firstBeep + 14000U) - origin, starts, 2, 2, 1) &&
         lane.record(uint32_t(firstBeep + 15200U) - origin, starts, 2, 2, 1) &&
         lane.times[1] == 10198;
}

static_assert(coursesAndDistances(), "Use the mock race distance rules for every swimmer");
static_assert(individualClocksAndCloseTouches(), "Each result uses its swimmer's actual departure");
static_assert(finishBeforeNextDeparture(), "No touch can belong to an unstarted swimmer");
static_assert(cooldownPerSwimmer(), "A swimmer's cooldown does not block a teammate");
static_assert(fullLaneAndLongestDistance(), "Track 32 swimmers through four returns, at all four intervals");
static_assert(heldContactAndCloseRelease(), "One continuous pad contact counts once");
static_assert(latePacketAcrossClockRollover(), "Recover the first beep across clock rollover");

}  // namespace
#endif
