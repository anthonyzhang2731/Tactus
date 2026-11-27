#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ILI9341.h>
#include <DFRobotDFPlayerMini.h>
#include <HardwareSerial.h>

// ============================================================
// CONFIGURATION
// ============================================================
#define TAKEYOURMARKS_MS  1300
constexpr uint32_t FLASH_MS = 300;
constexpr uint32_t FLASH_LEAD_MS = 150;

// ============================================================
// PIN DEFINITIONS
// ============================================================
#define TFT_CS    13
#define TFT_RST   26
#define TFT_DC    25
#define TFT_MOSI  23
#define TFT_SCK   18

#define BTN_CANCEL    15
#define BTN_NAV       5
#define BTN_CONFIRM   22

#define LED_RED   14
#define LED_WHITE 27

HardwareSerial dfSerial(2);
DFRobotDFPlayerMini dfPlayer;

// ============================================================
// DISPLAY
// ============================================================
// Hardware SPI uses the existing display wiring; CS remains library-controlled.
Adafruit_ILI9341 tft = Adafruit_ILI9341(&SPI, TFT_DC, TFT_CS, TFT_RST);
constexpr uint32_t TFT_SPI_HZ = 20000000;

#define C_BG      0x0000
#define C_WHITE   0xFFFF
#define C_CYAN    0x07FF
#define C_RED     0xF800
#define C_GREEN   0x07E0
#define C_GRAY    0x7BEF

// ============================================================
// LANE INTERVALS
// ============================================================
constexpr uint8_t MIN_SWIMMERS = 2;
constexpr uint8_t MAX_SWIMMERS = 32;
constexpr uint8_t RESULT_ROWS = 6;
constexpr uint8_t INTERVALS[] = {3, 5, 10, 15};
constexpr uint8_t INTERVAL_COUNT = sizeof(INTERVALS) / sizeof(INTERVALS[0]);
constexpr uint16_t DIST_25[] = {25, 50, 100, 200};
constexpr uint16_t DIST_50[] = {50, 100, 200, 400};

constexpr const uint16_t* distances(uint8_t pool) {
  return pool == 2 ? DIST_50 : DIST_25;
}

constexpr bool sendOffDue(uint32_t now, uint32_t lastBeep, uint8_t seconds) {
  return now - lastBeep >= seconds * 1000U;
}

constexpr uint8_t nextResultRow(uint8_t first, uint8_t count) {
  return first + RESULT_ROWS < count ? first + 1 : 0;
}

// ============================================================
// SWITCH INPUT
// ============================================================
constexpr uint32_t BUTTON_DEBOUNCE_MS = 50;

// One event per qualified press, with a stable release before rearming.
// A switch already held at initialization must first be released.
class QualifiedPress {
 public:
  constexpr QualifiedPress(uint32_t pressMs, uint32_t releaseMs)
      : pressMs_(pressMs), releaseMs_(releaseMs) {}

  void reset(uint32_t now, bool pressed) {
    rawPressed_ = pressed;
    rawSince_ = now;
    armed_ = false;
  }

  bool update(uint32_t now, bool pressed) {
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
uint8_t touchpadMAC[] = {0xB0, 0xCB, 0xD8, 0xCB, 0x99, 0x3C};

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

TimingInbox inbox;

// ============================================================
// STATE MACHINE
// ============================================================
enum StarterState {
  MODE_SELECT,
  COUNT_SELECT,
  INTERVAL_SELECT,
  POOL_SELECT,
  DIST_SELECT,
  DELAY_SELECT,
  READY,
  COUNTDOWN,
  MARKS,
  SWIM_IN_PROGRESS,
  SWIM_DONE,
  ABORT_CONFIRM
};
StarterState currentState = MODE_SELECT;
uint32_t finalTimeMs = 0;
uint32_t phaseStart = 0;
uint32_t marksWait = 0;
uint8_t countdownShown = 0;
uint32_t firstBeep = 0;
uint32_t lastBeep = 0;
bool flashing = false;
LaneStarts lane = {};
LaneResults results = {};
uint8_t firstResult = 0;
uint32_t lastLaneSend = 0;
uint32_t pendingAbort = 0;
uint32_t lastAbortSend = 0;
QualifiedPress navButton{BUTTON_DEBOUNCE_MS, BUTTON_DEBOUNCE_MS};
QualifiedPress confirmButton{BUTTON_DEBOUNCE_MS, BUTTON_DEBOUNCE_MS};
QualifiedPress cancelButton{BUTTON_DEBOUNCE_MS, BUTTON_DEBOUNCE_MS};

// Idle white, a white pulse on each send-off, and blinking red during the swim.
bool swimActive        = false;
bool redBlinkState      = false;
unsigned long lastBlinkToggle = 0;
#define BLINK_INTERVAL_MS 500 // toggle every 500ms = 1 full on/off cycle per second

// ============================================================
// SELECTION VARIABLES
// ============================================================
uint8_t poolIndex  = 0;
uint8_t distIndex  = 0;
uint8_t delayIndex = 0;
bool laneMode = false;
uint8_t swimmerCount = MIN_SWIMMERS;
uint8_t intervalIndex = 0;

const char* poolLabels[]     = {"25 yd", "25 m", "50 m"};
const uint8_t delayOptions[] = {10, 15, 20, 30};
const uint8_t delayCount     = 4;

const uint8_t  distCount = 4;

// ============================================================
// ROW GEOMETRY
// ============================================================
#define ROW_START_Y  50
#define ROW_HEIGHT   40
#define ROW_H        28
#define ROW_W        320

int rowY(int i) { return ROW_START_Y + i * ROW_HEIGHT; }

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
  if (count > RESULT_ROWS) tft.print("NAV: scroll   ");
  tft.print("Reset touchpad to continue");
}

void tftClear() {
  tft.fillScreen(C_BG);
}

void tftTitle(const char* title) {
  tft.setTextColor(C_CYAN);
  tft.setTextSize(2);
  tft.setCursor(10, 10);
  tft.print(title);
  tft.drawFastHLine(0, 34, 320, C_GRAY);
}

void drawRow(const char* label, int index, bool selected) {
  int y = rowY(index);
  if (selected) {
    tft.fillRect(0, y - 4, ROW_W, ROW_H, C_CYAN);
    tft.setTextColor(C_BG);
  } else {
    tft.fillRect(0, y - 4, ROW_W, ROW_H, C_BG);
    tft.setTextColor(C_WHITE);
  }
  tft.setTextSize(2);
  tft.setCursor(10, y);
  tft.print(label);
}

void menuFooter(const char* text) {
  tft.setTextColor(C_GRAY);
  tft.setTextSize(1);
  tft.setCursor(10, 225);
  tft.print(text);
}

void showModeSelect() {
  tftClear();
  tftTitle("Swim Mode");
  drawRow("Mock Race", 0, !laneMode);
  drawRow("Lane Intervals", 1, laneMode);
  menuFooter("NAV: scroll   CONFIRM: select");
}

void drawCount() {
  char label[20];
  snprintf(label, sizeof(label), "%u swimmers", swimmerCount);
  drawRow(label, 0, true);
}

void showCountSelect() {
  tftClear();
  tftTitle("Swimmers in Lane");
  drawCount();
  tft.setTextColor(C_GRAY);
  tft.setCursor(10, 105);
  tft.printf("Choose %u to %u", MIN_SWIMMERS, MAX_SWIMMERS);
  menuFooter("NAV: change   CONFIRM: next   CANCEL: back");
}

void drawInterval(uint8_t index, bool selected) {
  char label[12];
  snprintf(label, sizeof(label), "%u sec", INTERVALS[index]);
  drawRow(label, index, selected);
}

void showIntervalSelect() {
  tftClear();
  tftTitle("Send-off Interval");
  for (uint8_t i = 0; i < INTERVAL_COUNT; ++i) drawInterval(i, i == intervalIndex);
  menuFooter("NAV: scroll   CONFIRM: next   CANCEL: back");
}

// ============================================================
// SCREEN: POOL SELECT
// ============================================================
void showPoolSelect() {
  tftClear();
  tftTitle("Pool Length");
  for (int i = 0; i < 3; i++) {
    drawRow(poolLabels[i], i, i == poolIndex);
  }
  tft.setTextColor(C_GRAY);
  tft.setTextSize(1);
  tft.setCursor(10, 225);
  tft.print("NAV: scroll   CONFIRM: next   CANCEL: back");
}

void updatePoolHighlight(uint8_t oldIdx, uint8_t newIdx) {
  drawRow(poolLabels[oldIdx], oldIdx, false);
  drawRow(poolLabels[newIdx], newIdx, true);
}

// ============================================================
// SCREEN: DISTANCE SELECT
// ============================================================
static char distLabels[4][12];

void buildDistLabels() {
  const uint16_t* dists = distances(poolIndex);
  const char* unit = (poolIndex == 0) ? " yd" : " m";
  for (int i = 0; i < distCount; i++) {
    snprintf(distLabels[i], sizeof(distLabels[i]), "%u%s", dists[i], unit);
  }
}

void showDistSelect() {
  buildDistLabels();
  tftClear();
  tftTitle("Swim Distance");
  for (int i = 0; i < distCount; i++) {
    drawRow(distLabels[i], i, i == distIndex);
  }
  tft.setTextColor(C_GRAY);
  tft.setTextSize(1);
  tft.setCursor(10, 225);
  tft.print("NAV: scroll   CONFIRM: next   CANCEL: back");
}

void updateDistHighlight(uint8_t oldIdx, uint8_t newIdx) {
  drawRow(distLabels[oldIdx], oldIdx, false);
  drawRow(distLabels[newIdx], newIdx, true);
}

// ============================================================
// SCREEN: DELAY SELECT
// ============================================================
static char delayLabels[4][10];

void buildDelayLabels() {
  for (int i = 0; i < delayCount; i++) {
    snprintf(delayLabels[i], sizeof(delayLabels[i]), "%u sec", delayOptions[i]);
  }
}

void showDelaySelect() {
  buildDelayLabels();
  tftClear();
  tftTitle("Start Delay");
  for (int i = 0; i < delayCount; i++) {
    drawRow(delayLabels[i], i, i == delayIndex);
  }
  tft.setTextColor(C_GRAY);
  tft.setTextSize(1);
  tft.setCursor(10, 225);
  tft.print("NAV: scroll   CONFIRM: next   CANCEL: back");
}

void updateDelayHighlight(uint8_t oldIdx, uint8_t newIdx) {
  drawRow(delayLabels[oldIdx], oldIdx, false);
  drawRow(delayLabels[newIdx], newIdx, true);
}

// ============================================================
// SCREEN: READY
// ============================================================
void showReady() {
  const uint16_t* dists = distances(poolIndex);
  const char* unit = (poolIndex == 0) ? "yd" : "m";
  tftClear();
  tftTitle("Ready");

  char buf[32];
  snprintf(buf, sizeof(buf), "%s | %u%s", poolLabels[poolIndex], dists[distIndex], unit);
  tft.setTextColor(C_WHITE); tft.setTextSize(2);
  tft.setCursor(10, 50); tft.print(buf);

  snprintf(buf, sizeof(buf), "Delay: %u sec", delayOptions[delayIndex]);
  tft.setTextColor(C_GRAY); tft.setTextSize(2);
  tft.setCursor(10, 82); tft.print(buf);
  if (laneMode) {
    tft.setTextColor(C_CYAN);
    tft.setCursor(10, 112);
    tft.printf("%u swimmers / %u sec", swimmerCount, INTERVALS[intervalIndex]);
  }

  tft.fillRect(0, 145, 320, 50, C_CYAN);
  tft.setTextColor(C_BG); tft.setTextSize(3);
  tft.setCursor(90, 157); tft.print("START");

  tft.setTextColor(C_GRAY); tft.setTextSize(1);
  tft.setCursor(10, 225); tft.print("CANCEL: back to menu");
}

// ============================================================
// SCREEN: COUNTDOWN
// ============================================================
int16_t countdownX = 0;
uint8_t countdownChars = 0;

void showCountdownInit(int secs) {
  tftClear();
  tftTitle("Get Ready");
  tft.setTextColor(C_GRAY); tft.setTextSize(1);
  tft.setCursor(10, 225); tft.print("CANCEL to abort");
  tft.setTextColor(C_WHITE); tft.setTextSize(8);
  char buf[4];
  snprintf(buf, sizeof(buf), "%d", secs);
  int x = (secs >= 10) ? 60 : 120;
  tft.setCursor(x, 80); tft.print(buf);
  countdownX = x;
  countdownChars = strlen(buf);
}

void updateCountdownNumber(int secs) {
  char buf[4];
  snprintf(buf, sizeof(buf), "%d", secs);
  int x = (secs >= 10) ? 60 : 120;
  uint8_t chars = strlen(buf);
  if (x != countdownX || chars != countdownChars) {
    // Clear only the old number when changing from two digits to one.
    tft.fillRect(countdownX, 80, countdownChars * 48, 64, C_BG);
  }
  tft.setTextColor(C_WHITE, C_BG); tft.setTextSize(8);
  tft.setCursor(x, 80); tft.print(buf);
  countdownX = x;
  countdownChars = chars;
}

// ============================================================
// SCREEN: TAKE YOUR MARKS
// ============================================================
void showTakeYourMarks() {
  tftClear();
  tft.setTextColor(C_CYAN); tft.setTextSize(3);
  tft.setCursor(20, 100); tft.print("Take your");
  tft.setCursor(60, 135); tft.print("marks...");
}

// ============================================================
// SCREEN: SWIM IN PROGRESS — static
// ============================================================
void showSwimInProgress() {
  tftClear();
  if (laneMode) {
    tftTitle("Lane Intervals");
    tft.setTextColor(C_WHITE); tft.setTextSize(2);
    tft.setCursor(10, 90);
    tft.printf("Sent off: %u / %u", lane.started, lane.count);
  } else {
    tft.setTextColor(C_CYAN); tft.setTextSize(3);
    tft.setCursor(30, 90);  tft.print("Swim in");
    tft.setCursor(30, 130); tft.print("progress...");
  }
  tft.setTextColor(C_GRAY); tft.setTextSize(1);
  tft.setCursor(10, 225); tft.print("CANCEL to abort");
}

// ============================================================
// SCREEN: ABORT CONFIRM
// ============================================================
void showAbortConfirm() {
  tftClear();
  tftTitle(laneMode ? "Abort Lane Intervals?" : "Abort Race?");
  tft.setTextColor(C_GREEN); tft.setTextSize(2);
  tft.setCursor(10, 80); tft.print("CONFIRM: go back");
  tft.setTextColor(C_RED); tft.setTextSize(2);
  tft.setCursor(10, 120); tft.print("CANCEL: abort");
}

// ============================================================
// SCREEN: SWIM DONE
// ============================================================
void showSwimDone() {
  tftClear();
  tftTitle("Swim Done");
  tft.setTextColor(C_GREEN); tft.setTextSize(2);
  tft.setCursor(10, 80); tft.print("Touchpad recorded");

  char buf[12];
  formatTime(buf, sizeof(buf), finalTimeMs);
  tft.setTextColor(C_WHITE); tft.setTextSize(4);
  tft.setCursor(10, 110); tft.print(buf);

  tft.setTextColor(C_GRAY); tft.setTextSize(2);
  tft.setCursor(10, 170); tft.print("Reset touchpad");
  tft.setCursor(10, 200); tft.print("to continue.");
}

// ============================================================
// RETURN TO SETUP
// ============================================================
void resetMenu() {
  currentState = MODE_SELECT;
  laneMode = false;
  swimmerCount = MIN_SWIMMERS;
  poolIndex = distIndex = delayIndex = intervalIndex = 0;
  lane = {};
  results = {};
  firstResult = 0;
  flashing = swimActive = false;
  digitalWrite(LED_RED, LOW);
  digitalWrite(LED_WHITE, HIGH);
  showModeSelect();
}

// ============================================================
// DFPLAYER DEBUG HELPERS
// ============================================================
// Decodes DFPlayer error/status codes into readable serial output.
// Call this any time dfPlayer.available() is true to see what it reported.
void printDFPlayerDetail(uint8_t type, int value) {
  switch (type) {
    case TimeOut:
      Serial.println("[DFPlayer] Time Out! (no response from module — check UART wiring/baud)");
      break;
    case WrongStack:
      Serial.println("[DFPlayer] Wrong Stack (bad response frame)");
      break;
    case DFPlayerCardInserted:
      Serial.println("[DFPlayer] SD card inserted");
      break;
    case DFPlayerCardRemoved:
      Serial.println("[DFPlayer] SD card removed");
      break;
    case DFPlayerCardOnline:
      Serial.println("[DFPlayer] SD card online");
      break;
    case DFPlayerPlayFinished:
      Serial.print("[DFPlayer] Finished playing track: ");
      Serial.println(value);
      break;
    case DFPlayerError:
      Serial.print("[DFPlayer] ERROR code: ");
      Serial.println(value);
      switch (value) {
        case Busy:
          Serial.println("  -> Busy: SD card not found / not readable. Check FAT32 format + card seated.");
          break;
        case Sleeping:
          Serial.println("  -> Sleeping: module in sleep mode.");
          break;
        case SerialWrongStack:
          Serial.println("  -> Serial Wrong Stack: bad UART frame received.");
          break;
        case CheckSumNotMatch:
          Serial.println("  -> Checksum mismatch: noisy/unstable UART line.");
          break;
        case FileIndexOut:
          Serial.println("  -> File Index Out: requested track number doesn't exist on card.");
          break;
        case FileMismatch:
          Serial.println("  -> File Mismatch.");
          break;
        case Advertise:
          Serial.println("  -> Advertise error.");
          break;
        default:
          Serial.println("  -> Unrecognized error value.");
          break;
      }
      break;
    default:
      Serial.print("[DFPlayer] Unrecognized status type: ");
      Serial.print(type);
      Serial.print("  value: ");
      Serial.println(value);
      break;
  }
}

// Call this anywhere you want a snapshot of DFPlayer's reported state.
void pollDFPlayerStatus(const char* context) {
  if (dfPlayer.available()) {
    Serial.print("[DFPlayer status @ ");
    Serial.print(context);
    Serial.println("]");
    printDFPlayerDetail(dfPlayer.readType(), dfPlayer.read());
  } else {
    Serial.print("[DFPlayer] No status update available @ ");
    Serial.println(context);
  }
}

// ============================================================
// ESP-NOW CALLBACKS
// ============================================================
void onSent(const uint8_t *mac_addr, esp_now_send_status_t status) {
  if (status != ESP_NOW_SEND_SUCCESS) Serial.println("ESP-NOW send failed");
}

void onReceive(const uint8_t *mac_addr, const uint8_t *data, int len) {
  inbox.receive(touchpadMAC, mac_addr, data, len);
}

bool swimming() {
  return currentState == SWIM_IN_PROGRESS || currentState == ABORT_CONFIRM;
}

void finishLights() {
  currentState = SWIM_DONE;
  flashing = swimActive = false;
  digitalWrite(LED_RED, LOW);
  digitalWrite(LED_WHITE, HIGH);
}

void sendResultView() {
  lastLaneSend = millis();
  sendControl(touchpadMAC, LANE_VIEW, lane.session, firstResult);
}

void handleRadio(const RadioPacket& packet) {
  switch (packet.data[0]) {
    case RACE_FINISH: {
      FinishMessage msg;
      if (laneMode || !swimming() || !packet.decode(msg)) return;
      finalTimeMs = msg.totalTimeMs;
      finishLights();
      showSwimDone();
      break;
    }
    case RACE_RESET:
      if (packet.size == 1 && !laneMode && currentState == SWIM_DONE) resetMenu();
      break;
    case LANE_RESULTS: {
      LaneResults msg;
      if (!laneMode || !packet.decode(msg) || !lane.session ||
          msg.session != lane.session || msg.count != lane.count) return;
      if (swimming()) {
        results = msg;
        firstResult = 0;
        finishLights();
        drawLaneResults(results.times, results.count, firstResult);
      }
      if (currentState == SWIM_DONE) sendResultView();
      break;
    }
    case LANE_RESET: {
      LaneControl msg;
      if (!packet.decode(msg)) return;
      sendControl(touchpadMAC, LANE_RESET_ACK, msg.session);
      if (laneMode && lane.session && msg.session == lane.session) resetMenu();
      break;
    }
    case LANE_ABORT_ACK: {
      LaneControl msg;
      if (packet.decode(msg) && pendingAbort == msg.session) pendingAbort = 0;
      break;
    }
  }
}

void publishDepartures() {
  lastLaneSend = millis();
  lane.ageMs = lastLaneSend - firstBeep;
  esp_now_send(touchpadMAC, reinterpret_cast<const uint8_t*>(&lane), sizeof(lane));
}

void sendOff(bool first) {
  if (first && laneMode) {
    lane = {};
    lane.type = LANE_STARTS;
    lane.session = esp_random();
    if (!lane.session) lane.session = 1;
    lane.pool = poolIndex;
    lane.distance = distances(poolIndex)[distIndex];
    lane.count = swimmerCount;
    lane.interval = INTERVALS[intervalIndex];
  }
  if (first && !laneMode) {
    StartMessage msg = {RACE_START, poolIndex, distances(poolIndex)[distIndex]};
    esp_now_send(touchpadMAC, reinterpret_cast<const uint8_t*>(&msg), sizeof(msg));
  }

  lastBeep = millis();
  if (first) firstBeep = lastBeep;
  digitalWrite(LED_WHITE, HIGH);
  flashing = true;
  dfPlayer.play(2);
  if (laneMode) {
    lane.departures[lane.started++] = lastBeep - firstBeep;
    publishDepartures();
  }
  if (first) {
    currentState = SWIM_IN_PROGRESS;
    showSwimInProgress();
  } else if (currentState == SWIM_IN_PROGRESS) {
    tft.setTextSize(2);
    tft.setTextColor(C_WHITE, C_BG);
    tft.setCursor(10, 90);
    tft.printf("Sent off: %u / %u", lane.started, lane.count);
  }
}

void serviceTiming() {
  const uint32_t now = millis();
  if (currentState == COUNTDOWN) {
    const uint32_t secondsPassed = (now - phaseStart) / 1000;
    const uint8_t delaySecs = delayOptions[delayIndex];
    if (secondsPassed >= delaySecs) {
      currentState = MARKS;
      showTakeYourMarks();
      phaseStart = millis();
      dfPlayer.play(1);
      marksWait = TAKEYOURMARKS_MS + 50 + random(1000, 3001);
    } else if (delaySecs - secondsPassed != countdownShown) {
      countdownShown = delaySecs - secondsPassed;
      updateCountdownNumber(countdownShown);
    }
  } else if (currentState == MARKS) {
    const uint32_t elapsed = now - phaseStart;
    // White is normally on at idle. Briefly darken it so the first flash is visible.
    if (elapsed >= marksWait - FLASH_LEAD_MS) digitalWrite(LED_WHITE, LOW);
    if (elapsed >= marksWait) sendOff(true);
  } else if (swimming() && laneMode) {
    if (lane.started < lane.count && sendOffDue(now, lastBeep, lane.interval)) sendOff(false);
    else if (now - lastLaneSend >= RADIO_RETRY_MS) publishDepartures();
  } else if (currentState == SWIM_DONE && laneMode && now - lastLaneSend >= RADIO_RETRY_MS) {
    sendResultView();
  }
  if (pendingAbort && now - lastAbortSend >= RADIO_RETRY_MS) {
    lastAbortSend = now;
    sendControl(touchpadMAC, LANE_ABORT, pendingAbort);
  }
}

void serviceLights() {
  const uint32_t now = millis();
  if (flashing && now - lastBeep >= FLASH_MS) {
    flashing = false;
    digitalWrite(LED_WHITE, LOW);
    if (!swimActive) {
      swimActive = redBlinkState = true;
      lastBlinkToggle = now;
      digitalWrite(LED_RED, HIGH);
    }
  }
  if (swimActive && now - lastBlinkToggle >= BLINK_INTERVAL_MS) {
    lastBlinkToggle = now;
    redBlinkState = !redBlinkState;
    digitalWrite(LED_RED, redBlinkState ? HIGH : LOW);
  }
}

// ============================================================
// SETUP
// ============================================================
void setup() {
  Serial.begin(115200);
  delay(500); // give serial monitor time to attach before init logs fire

  pinMode(BTN_CANCEL,  INPUT_PULLUP);
  pinMode(BTN_NAV,     INPUT_PULLUP);
  pinMode(BTN_CONFIRM, INPUT_PULLUP);
  pinMode(LED_RED,     OUTPUT);
  pinMode(LED_WHITE,   OUTPUT);
  digitalWrite(LED_RED,   LOW);
  digitalWrite(LED_WHITE, HIGH);

  // Explicit SPI pins and library-controlled CS leave GPIO 5 for the navigation button.
  SPI.begin(TFT_SCK, -1, TFT_MOSI, -1);
  tft.begin(TFT_SPI_HZ);
  tft.setRotation(3);

  Serial.println("=== Starter boot ===");

  dfSerial.begin(9600, SERIAL_8N1, 16, 17);
  Serial.println("Initializing DFPlayer...");

  // The reset still waits for the module's card-online notification. Playback
  // commands then use UART without waiting for a previous command acknowledgement.
  dfPlayer.begin(dfSerial, false);
  const uint8_t audioStatus = dfPlayer.readType();
  if (audioStatus != DFPlayerCardOnline && audioStatus != DFPlayerUSBOnline) {
    Serial.println("DFPlayer init FAILED");
    Serial.println("Check: UART TX/RX wiring, 1k resistor on RX line, SD card seated, SD card is FAT32.");
    pollDFPlayerStatus("init-fail");
  } else {
    Serial.println("DFPlayer OK");
    dfPlayer.volume(30);
    dfPlayer.EQ(DFPLAYER_EQ_BASS);
    Serial.println("Volume set to 30 (max), EQ set to BASS");
  }

  inbox.begin();
  WiFi.mode(WIFI_STA);
  if (esp_now_init() != ESP_OK) {
    Serial.println("ESP-NOW init FAILED");
    return;
  }
  esp_now_register_send_cb(onSent);
  esp_now_register_recv_cb(onReceive);

  esp_now_peer_info_t peerInfo = {};
  memcpy(peerInfo.peer_addr, touchpadMAC, 6);
  peerInfo.channel = 0;
  peerInfo.encrypt = false;
  if (esp_now_add_peer(&peerInfo) != ESP_OK) {
    Serial.println("Failed to add peer");
    return;
  }

  const uint32_t now = millis();
  navButton.reset(now, digitalRead(BTN_NAV) == LOW);
  confirmButton.reset(now, digitalRead(BTN_CONFIRM) == LOW);
  cancelButton.reset(now, digitalRead(BTN_CANCEL) == LOW);
  showModeSelect();
  Serial.println("Starter ready.");
}

// ============================================================
// MAIN LOOP
// ============================================================
void loop() {
  RadioPacket packet;
  while (inbox.next(packet)) handleRadio(packet);
  if (dfPlayer.available()) printDFPlayerDetail(dfPlayer.readType(), dfPlayer.read());

  const uint32_t now = millis();
  const bool cancel = cancelButton.update(now, digitalRead(BTN_CANCEL) == LOW);
  const bool nav = navButton.update(now, digitalRead(BTN_NAV) == LOW);
  const bool confirm = confirmButton.update(now, digitalRead(BTN_CONFIRM) == LOW);

  switch (currentState) {
    case MODE_SELECT:
      if (nav) {
        laneMode = !laneMode;
        drawRow("Mock Race", 0, !laneMode);
        drawRow("Lane Intervals", 1, laneMode);
      } else if (confirm) {
        currentState = laneMode ? COUNT_SELECT : POOL_SELECT;
        if (laneMode) showCountSelect();
        else showPoolSelect();
      }
      break;

    case COUNT_SELECT:
      if (cancel) {
        currentState = MODE_SELECT;
        showModeSelect();
      } else if (nav) {
        swimmerCount = swimmerCount == MAX_SWIMMERS ? MIN_SWIMMERS : swimmerCount + 1;
        drawCount();
      } else if (confirm) {
        currentState = INTERVAL_SELECT;
        showIntervalSelect();
      }
      break;

    case INTERVAL_SELECT:
      if (cancel) {
        currentState = COUNT_SELECT;
        showCountSelect();
      } else if (nav) {
        drawInterval(intervalIndex, false);
        intervalIndex = (intervalIndex + 1) % INTERVAL_COUNT;
        drawInterval(intervalIndex, true);
      } else if (confirm) {
        currentState = POOL_SELECT;
        showPoolSelect();
      }
      break;

    case POOL_SELECT:
      if (cancel) {
        currentState = laneMode ? INTERVAL_SELECT : MODE_SELECT;
        if (laneMode) showIntervalSelect();
        else showModeSelect();
      } else if (nav) {
        const uint8_t old = poolIndex;
        poolIndex = (poolIndex + 1) % 3;
        distIndex = 0;
        updatePoolHighlight(old, poolIndex);
      } else if (confirm) {
        currentState = DIST_SELECT;
        showDistSelect();
      }
      break;

    case DIST_SELECT:
      if (cancel) {
        currentState = POOL_SELECT;
        showPoolSelect();
      } else if (nav) {
        const uint8_t old = distIndex;
        distIndex = (distIndex + 1) % distCount;
        updateDistHighlight(old, distIndex);
      } else if (confirm) {
        currentState = DELAY_SELECT;
        showDelaySelect();
      }
      break;

    case DELAY_SELECT:
      if (cancel) {
        currentState = DIST_SELECT;
        showDistSelect();
      } else if (nav) {
        const uint8_t old = delayIndex;
        delayIndex = (delayIndex + 1) % delayCount;
        updateDelayHighlight(old, delayIndex);
      } else if (confirm) {
        currentState = READY;
        showReady();
      }
      break;

    case READY:
      if (cancel) resetMenu();
      else if (confirm) {
        currentState = COUNTDOWN;
        countdownShown = delayOptions[delayIndex];
        showCountdownInit(countdownShown);
        phaseStart = millis();
      }
      break;

    case COUNTDOWN:
    case MARKS:
      if (cancel) {
        if (currentState == MARKS) dfPlayer.stop();
        resetMenu();
      }
      break;

    case SWIM_IN_PROGRESS:
      if (cancel) {
        currentState = ABORT_CONFIRM;
        showAbortConfirm();
      }
      break;

    case ABORT_CONFIRM:
      if (cancel) {
        if (laneMode) {
          pendingAbort = lane.session;
          lastAbortSend = now;
          sendControl(touchpadMAC, LANE_ABORT, pendingAbort);
        } else {
          const uint8_t abortMsg = RACE_ABORT;
          esp_now_send(touchpadMAC, &abortMsg, sizeof(abortMsg));
        }
        resetMenu();
      } else if (confirm) {
        currentState = SWIM_IN_PROGRESS;
        showSwimInProgress();
      }
      break;

    case SWIM_DONE:
      if (laneMode && nav && results.count > RESULT_ROWS) {
        firstResult = nextResultRow(firstResult, results.count);
        sendResultView();
        drawLaneResults(results.times, results.count, firstResult);
      }
      break;
  }

  serviceTiming();
  serviceLights();
  delay(1);
}

// ============================================================
// LANE REGRESSION CHECKS
// ============================================================
static_assert(INTERVAL_COUNT == 4 && INTERVALS[0] == 3 && INTERVALS[1] == 5 &&
              INTERVALS[2] == 10 && INTERVALS[3] == 15, "Offer the four send-off intervals");
static_assert(!sendOffDue(3999, 1000, 3) && sendOffDue(4000, 1000, 3),
              "Beep once the full interval has elapsed");
static_assert(nextResultRow(0, 8) == 1 && nextResultRow(1, 8) == 2 && nextResultRow(2, 8) == 0,
              "Scroll results one swimmer at a time and wrap at the bottom");

#if __cplusplus >= 201402L
namespace {

constexpr bool oneResultRowAtATime() {
  for (uint8_t count = MIN_SWIMMERS; count <= MAX_SWIMMERS; ++count) {
    uint8_t first = 0;
    while (first + RESULT_ROWS < count) {
      const uint8_t next = nextResultRow(first, count);
      if (next != first + 1) return false;
      first = next;
    }
    if (nextResultRow(first, count) != 0) return false;
  }
  return true;
}

constexpr bool allSendOffDeadlinesSurviveRollover() {
  const uint32_t firstBeep = 0xfffffff0U;
  for (auto seconds : INTERVALS) {
    const uint32_t due = firstBeep + seconds * 1000U;
    if (sendOffDue(due - 1, firstBeep, seconds) || !sendOffDue(due, firstBeep, seconds))
      return false;
  }
  return true;
}

static_assert(oneResultRowAtATime(), "Scroll to every last swimmer on both displays");
static_assert(allSendOffDeadlinesSurviveRollover(), "Send-off deadlines survive clock rollover");

}  // namespace
#endif
