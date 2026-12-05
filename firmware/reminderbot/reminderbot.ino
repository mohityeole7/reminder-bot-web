#include "secrets.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <WebServer.h>
#include <Wire.h>
#include <U8g2lib.h>
#include <ThreeWire.h>
#include <RtcDS1302.h>

// =================================================
// FIREBASE CONFIGURATION
// =================================================

const char* FIREBASE_URL =
  "https://reminder-bot-e0ab5-default-rtdb.asia-southeast1.firebasedatabase.app/notes.json";

// =================================================
// PIN CONFIGURATION
// =================================================

// OLED
#define OLED_SDA 8
#define OLED_SCL 9

// Buttons (each one between the GPIO and GND, no resistor needed)
#define BTN_NEXT_PIN    7
#define BTN_PREV_PIN    5
#define BTN_REFRESH_PIN 6

// DS1302: CE/RST, IO, SCLK
#define RTC_CE   0
#define RTC_IO   1
#define RTC_SCLK 2

// TB6612FNG
#define AIN1 3
#define AIN2 10
#define BIN1 20
#define BIN2 21

// Battery sense (ADC). Needs a voltage divider:
//
//   Battery (+) ---[100k]---+---[100k]--- GND
//                           |
//                         GPIO4   (optional: 100nF capacitor from GPIO4 to GND)
//
#define BATTERY_PIN 4

// =================================================
// SETTINGS
// =================================================

// Display sleeps after 30 minutes without a button press
const unsigned long SLEEP_TIMEOUT_MS = 30UL * 60UL * 1000UL;

const unsigned long DEBOUNCE_MS = 50;

// Motors stop if no web command arrives for this long
const unsigned long MOTOR_TIMEOUT_MS = 400;

// Battery divider ratio: (R1 + R2) / R2. Two equal resistors = 2.0
const float BATTERY_DIVIDER_RATIO = 2.0;

// Fine tune: measured battery volts / volts shown on Info page
const float BATTERY_CALIBRATION = 1.0;

// =================================================
// OBJECTS
// =================================================

U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2(
  U8G2_R0,
  U8X8_PIN_NONE
);

ThreeWire rtcWire(RTC_IO, RTC_SCLK, RTC_CE);
RtcDS1302<ThreeWire> rtc(rtcWire);

WebServer server(80);

// =================================================
// NOTE STORAGE
// =================================================

const int MAX_NOTES = 30;

String noteTexts[MAX_NOTES];
String noteDates[MAX_NOTES];
String noteTypes[MAX_NOTES];

int noteCount = 0;

// =================================================
// SYSTEM VARIABLES
// =================================================

bool serverStarted = false;
unsigned long lastReconnectAttempt = 0;

// Buttons
struct Button {
  uint8_t pin;
  bool lastReading;
  bool stableState;
  unsigned long lastChange;
};

Button btnNext    = {BTN_NEXT_PIN,    HIGH, HIGH, 0};
Button btnPrev    = {BTN_PREV_PIN,    HIGH, HIGH, 0};
Button btnRefresh = {BTN_REFRESH_PIN, HIGH, HIGH, 0};

// Menu / display
// Page 0             = Home (clock)
// Pages 1..noteCount = Notes
// Last page          = Info
int currentPage = 0;
bool displaySleeping = false;
unsigned long lastActivity = 0;
unsigned long lastRender = 0;

// Clock cache (read once per screen redraw)
RtcDateTime clockNow;
bool clockValid = false;

// Motors / battery
bool motorsRunning = false;
unsigned long lastMotorCommand = 0;

bool batteryPresent = false;
int batteryMv = 0;
int batteryPct = 0;

const char* DAY_NAMES[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
const char* MONTH_NAMES[] = {
  "Jan", "Feb", "Mar", "Apr", "May", "Jun",
  "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
};

// =================================================
// BATTERY
// =================================================

// Typical 1-cell LiPo discharge curve (mV -> %)
const int BAT_MV[]  = {4200, 4150, 4110, 4080, 4020, 3980, 3950, 3910, 3870, 3850, 3840,
                       3820, 3800, 3790, 3770, 3750, 3730, 3710, 3690, 3610, 3270};
const int BAT_PCT[] = { 100,   95,   90,   85,   80,   75,   70,   65,   60,   55,   50,
                         45,   40,   35,   30,   25,   20,   15,   10,    5,    0};
const int BAT_POINTS = sizeof(BAT_MV) / sizeof(BAT_MV[0]);

int mvToPercent(int mv) {

  if (mv >= BAT_MV[0]) return 100;

  for (int i = 1; i < BAT_POINTS; i++) {

    if (mv >= BAT_MV[i]) {

      return BAT_PCT[i] +
             (mv - BAT_MV[i]) * (BAT_PCT[i - 1] - BAT_PCT[i]) /
             (BAT_MV[i - 1] - BAT_MV[i]);
    }
  }

  return 0;
}

int readBatteryMv() {

  const int SAMPLES = 16;
  uint32_t sum = 0;

  for (int i = 0; i < SAMPLES; i++) {
    sum += analogReadMilliVolts(BATTERY_PIN);
    delay(2);
  }

  float pinMv = (float)sum / SAMPLES;

  return (int)(pinMv * BATTERY_DIVIDER_RATIO * BATTERY_CALIBRATION);
}

void updateBattery(bool force) {

  static unsigned long lastRead = 0;

  if (!force) {

    if (millis() - lastRead < 5000) return;

    // Voltage sags under motor load, so skip those readings
    if (motorsRunning) return;
  }

  lastRead = millis();

  int mv = readBatteryMv();

  // Below 2.5V there is no battery connected (running from USB)
  if (mv < 2500) {

    batteryPresent = false;
    batteryMv = 0;
    batteryPct = 0;

    return;
  }

  // Smooth the reading
  if (!batteryPresent || batteryMv == 0) {
    batteryMv = mv;
  } else {
    batteryMv = (batteryMv * 3 + mv) / 4;
  }

  batteryPresent = true;
  batteryPct = mvToPercent(batteryMv);
}

// =================================================
// CLOCK / DATE HELPERS
// =================================================

void refreshClock() {

  clockValid = rtc.IsDateTimeValid();

  if (clockValid) {
    clockNow = rtc.GetDateTime();
  }
}

// Days since 1970-01-01 for a calendar date
long daysFromCivil(int y, int m, int d) {

  y -= (m <= 2);

  long era = (y >= 0 ? y : y - 399) / 400;
  int yoe = y - era * 400;
  int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  long doe = yoe * 365L + yoe / 4 - yoe / 100 + doy;

  return era * 146097L + doe - 719468L;
}

// Expects due date to start with YYYY-MM-DD
bool daysUntilDue(const String& due, long& days) {

  if (!clockValid) return false;

  int y, m, d;

  if (sscanf(due.c_str(), "%d-%d-%d", &y, &m, &d) != 3) return false;

  days = daysFromCivil(y, m, d) -
         daysFromCivil(clockNow.Year(), clockNow.Month(), clockNow.Day());

  return true;
}

// =================================================
// DRAWING HELPERS
// =================================================

void drawBatteryIcon(int x, int y, int pct) {

  u8g2.drawFrame(x, y, 16, 8);
  u8g2.drawBox(x + 16, y + 2, 2, 4);

  int fill = pct * 12 / 100;

  // Blink when low
  bool blinkOff = (pct <= 15) && ((millis() / 1000) % 2 == 0);

  if (fill > 0 && !blinkOff) {
    u8g2.drawBox(x + 2, y + 2, fill, 4);
  }
}

// Header bar: title (left), page counter k/n (middle), battery (right)
void drawHeader(const char* title) {

  int totalPages = noteCount + 2;

  u8g2.setDrawColor(1);
  u8g2.drawBox(0, 0, 128, 13);
  u8g2.setDrawColor(0);

  u8g2.setFont(u8g2_font_6x10_tf);
  u8g2.drawStr(3, 10, title);

  char counter[12];
  snprintf(counter, sizeof(counter), "%d/%d", currentPage + 1, totalPages);
  u8g2.drawStr(52, 10, counter);

  u8g2.setFont(u8g2_font_5x7_tf);

  if (batteryPresent) {

    char pct[8];
    snprintf(pct, sizeof(pct), "%d%%", batteryPct);

    int w = u8g2.getStrWidth(pct);
    u8g2.drawStr(104 - w, 10, pct);

    drawBatteryIcon(107, 3, batteryPct);

  } else {

    u8g2.drawStr(105, 10, "USB");
  }

  u8g2.setDrawColor(1);
}

// Thin progress bar along the bottom edge
void drawProgressBar() {

  int totalPages = noteCount + 2;
  int w = 128 * (currentPage + 1) / totalPages;

  u8g2.drawBox(0, 62, w, 2);
}

void drawWifiBars(int x, int bottomY) {

  bool connected = (WiFi.status() == WL_CONNECTED);
  int rssi = connected ? WiFi.RSSI() : -127;

  int thresholds[4] = {-85, -75, -65, -55};

  for (int i = 0; i < 4; i++) {

    int h = 2 + i * 2;
    int bx = x + i * 5;

    if (connected && rssi >= thresholds[i]) {
      u8g2.drawBox(bx, bottomY - h + 1, 3, h);
    } else {
      u8g2.drawHLine(bx, bottomY, 3);
    }
  }
}

// Word wrap into up to maxLines lines, adds "..." if text is cut
void wrapText(
  const String& text,
  int maxChars,
  int maxLines,
  String* out,
  int& lineCount
) {

  int start = 0;
  int len = text.length();

  lineCount = 0;

  while (start < len && lineCount < maxLines) {

    int end = start + maxChars;

    if (end >= len) {

      end = len;

    } else {

      int space = text.lastIndexOf(' ', end);

      if (space > start) {
        end = space;
      }
    }

    String part = text.substring(start, end);
    part.trim();

    out[lineCount++] = part;

    start = end;

    while (start < len && text[start] == ' ') {
      start++;
    }
  }

  if (start < len && lineCount > 0) {

    String& last = out[lineCount - 1];

    if ((int)last.length() > maxChars - 3) {
      last = last.substring(0, maxChars - 3);
    }

    last += "...";
  }
}

// =================================================
// OLED PAGES
// =================================================

// Simple status message with the same header style
void showMessage(String title, String message) {

  if (displaySleeping) return;

  u8g2.clearBuffer();

  u8g2.setDrawColor(1);
  u8g2.drawBox(0, 0, 128, 13);
  u8g2.setDrawColor(0);
  u8g2.setFont(u8g2_font_6x10_tf);
  u8g2.drawStr(3, 10, title.c_str());
  u8g2.setDrawColor(1);

  u8g2.drawStr(0, 36, message.c_str());

  u8g2.sendBuffer();
}

void showSplash() {

  u8g2.clearBuffer();

  // Little robot face
  u8g2.drawRFrame(44, 8, 40, 30, 6);
  u8g2.drawDisc(56, 21, 3);
  u8g2.drawDisc(72, 21, 3);
  u8g2.drawHLine(56, 30, 16);
  u8g2.drawVLine(64, 3, 5);
  u8g2.drawDisc(64, 3, 2);

  u8g2.setFont(u8g2_font_6x10_tf);
  u8g2.drawStr((128 - u8g2.getStrWidth("REMINDER BOT")) / 2, 52, "REMINDER BOT");

  u8g2.setFont(u8g2_font_5x7_tf);
  u8g2.drawStr((128 - u8g2.getStrWidth("Starting...")) / 2, 62, "Starting...");

  u8g2.sendBuffer();
}

void drawHomePage() {

  drawHeader("HOME");

  char buf[24];

  if (clockValid) {

    // Big time
    snprintf(buf, sizeof(buf), "%02d:%02d", clockNow.Hour(), clockNow.Minute());

    u8g2.setFont(u8g2_font_logisoso20_tn);

    int w = u8g2.getStrWidth(buf);
    int x = (128 - w) / 2 - 6;

    u8g2.drawStr(x, 38, buf);

    // Small seconds
    char sec[4];
    snprintf(sec, sizeof(sec), "%02d", clockNow.Second());

    u8g2.setFont(u8g2_font_5x7_tf);
    u8g2.drawStr(x + w + 3, 38, sec);

    // Date
    snprintf(
      buf, sizeof(buf), "%s, %d %s %d",
      DAY_NAMES[clockNow.DayOfWeek() % 7],
      clockNow.Day(),
      MONTH_NAMES[(clockNow.Month() - 1) % 12],
      clockNow.Year()
    );

    u8g2.setFont(u8g2_font_6x10_tf);
    u8g2.drawStr((128 - u8g2.getStrWidth(buf)) / 2, 51, buf);

  } else {

    u8g2.setFont(u8g2_font_6x10_tf);
    u8g2.drawStr(22, 34, "RTC time not set");
  }

  // Footer
  u8g2.drawHLine(0, 53, 128);
  u8g2.setFont(u8g2_font_5x7_tf);

  // Count notes that are due today or overdue
  int urgent = 0;

  for (int i = 0; i < noteCount; i++) {

    long dl;

    if (daysUntilDue(noteDates[i], dl) && dl <= 0) {
      urgent++;
    }
  }

  if (urgent > 0) {
    snprintf(buf, sizeof(buf), "%d notes  ! %d due", noteCount, urgent);
  } else {
    snprintf(buf, sizeof(buf), "%d notes", noteCount);
  }

  u8g2.drawStr(2, 61, buf);

  drawWifiBars(106, 60);
}

void drawNotePage(int index) {

  // Header title = note type
  String type = noteTypes[index];
  type.toUpperCase();

  if (type.length() > 7) type = type.substring(0, 7);
  if (type.length() == 0) type = "NOTE";

  drawHeader(type.c_str());

  // Accent bar + wrapped text (3 lines)
  u8g2.drawBox(0, 16, 2, 31);

  String lines[3];
  int lineCount = 0;

  wrapText(noteTexts[index], 20, 3, lines, lineCount);

  u8g2.setFont(u8g2_font_6x10_tf);

  for (int i = 0; i < lineCount; i++) {
    u8g2.drawStr(6, 26 + i * 10, lines[i].c_str());
  }

  // Footer: due date + days left
  String due = noteDates[index];
  String footer;
  bool urgent = false;

  if (due.length() == 0) {

    footer = "No due date";

  } else {

    footer = due.substring(0, 10);

    long dl;

    if (daysUntilDue(due, dl)) {

      char tag[20];

      if (dl < 0) {
        snprintf(tag, sizeof(tag), " LATE %ldd", -dl > 99 ? 99 : -dl);
        urgent = true;
      } else if (dl == 0) {
        snprintf(tag, sizeof(tag), " TODAY!");
        urgent = true;
      } else {
        snprintf(tag, sizeof(tag), " in %ldd", dl > 999 ? 999 : dl);
      }

      footer += tag;
    }
  }

  if (urgent) {

    // Inverted strip to grab attention
    u8g2.setDrawColor(1);
    u8g2.drawBox(0, 50, 128, 12);
    u8g2.setDrawColor(0);

  } else {

    u8g2.drawHLine(0, 49, 128);
  }

  // Calendar icon
  u8g2.drawFrame(2, 51, 9, 9);
  u8g2.drawHLine(2, 54, 9);

  u8g2.drawStr(14, 59, footer.c_str());

  u8g2.setDrawColor(1);
}

void drawInfoPage() {

  drawHeader("INFO");

  char buf[32];

  u8g2.setFont(u8g2_font_6x10_tf);

  // Wi-Fi
  if (WiFi.status() == WL_CONNECTED) {
    snprintf(buf, sizeof(buf), "WiFi: OK %ddBm", WiFi.RSSI());
  } else {
    snprintf(buf, sizeof(buf), "WiFi: offline");
  }

  u8g2.drawStr(2, 25, buf);

  // IP
  if (WiFi.status() == WL_CONNECTED) {
    snprintf(buf, sizeof(buf), "IP:%s", WiFi.localIP().toString().c_str());
  } else {
    snprintf(buf, sizeof(buf), "IP: --");
  }

  u8g2.drawStr(2, 36, buf);

  // Battery
  if (batteryPresent) {
    snprintf(buf, sizeof(buf), "Bat: %d.%02dV  %d%%",
             batteryMv / 1000, (batteryMv % 1000) / 10, batteryPct);
  } else {
    snprintf(buf, sizeof(buf), "Bat: not connected");
  }

  u8g2.drawStr(2, 47, buf);

  // Time until screen sleeps
  unsigned long idle = millis() - lastActivity;
  unsigned long remainingMin =
    (idle >= SLEEP_TIMEOUT_MS) ? 0 : (SLEEP_TIMEOUT_MS - idle) / 60000UL;

  snprintf(buf, sizeof(buf), "Sleep in: %lu min", remainingMin);

  u8g2.drawStr(2, 58, buf);
}

void renderCurrentPage() {

  if (displaySleeping) return;

  int totalPages = noteCount + 2;

  if (currentPage >= totalPages) currentPage = 0;

  refreshClock();

  u8g2.clearBuffer();

  if (currentPage == 0) {
    drawHomePage();
  } else if (currentPage == totalPages - 1) {
    drawInfoPage();
  } else {
    drawNotePage(currentPage - 1);
  }

  drawProgressBar();

  u8g2.sendBuffer();

  lastRender = millis();
}

// =================================================
// DISPLAY SLEEP / WAKE
// =================================================

void sleepDisplay() {

  if (displaySleeping) return;

  u8g2.clearBuffer();
  u8g2.sendBuffer();
  u8g2.setPowerSave(1);

  displaySleeping = true;

  Serial.println("Display sleeping");
}

void wakeDisplay() {

  if (!displaySleeping) return;

  u8g2.setPowerSave(0);

  displaySleeping = false;
  lastActivity = millis();

  renderCurrentPage();

  Serial.println("Display awake");
}

void checkSleepTimeout() {

  if (displaySleeping) return;

  if (millis() - lastActivity >= SLEEP_TIMEOUT_MS) {
    sleepDisplay();
  }
}

// =================================================
// MOTOR CONTROL
// =================================================

void stopMotors() {

  digitalWrite(AIN1, LOW);
  digitalWrite(AIN2, LOW);

  digitalWrite(BIN1, LOW);
  digitalWrite(BIN2, LOW);

  motorsRunning = false;

  Serial.println("Motors stopped");
}

// No Serial prints in the move functions: commands arrive
// every 150 ms while a button is held.

void moveForward() {

  digitalWrite(AIN1, HIGH);
  digitalWrite(AIN2, LOW);

  digitalWrite(BIN1, HIGH);
  digitalWrite(BIN2, LOW);

  motorsRunning = true;
}

void turnLeft() {

  digitalWrite(AIN1, LOW);
  digitalWrite(AIN2, HIGH);

  digitalWrite(BIN1, HIGH);
  digitalWrite(BIN2, LOW);

  motorsRunning = true;
}

void turnRight() {

  digitalWrite(AIN1, HIGH);
  digitalWrite(AIN2, LOW);

  digitalWrite(BIN1, LOW);
  digitalWrite(BIN2, HIGH);

  motorsRunning = true;
}

// =================================================
// WIFI CONNECTION
// =================================================

void connectWiFi() {

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.persistent(false);

  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  // Lower TX power fixes connection problems on many SuperMini boards
  WiFi.setTxPower(WIFI_POWER_8_5dBm);

  Serial.print("Connecting to Wi-Fi");
  showMessage("Wi-Fi", "Connecting...");

  unsigned long start = millis();

  while (
    WiFi.status() != WL_CONNECTED &&
    millis() - start < 20000
  ) {

    delay(250);
    Serial.print(".");
  }

  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {

    Serial.println("Wi-Fi connected");

    Serial.print("ESP32 IP: ");
    Serial.println(WiFi.localIP());

    showMessage("Wi-Fi connected", WiFi.localIP().toString());

  } else {

    wl_status_t st = WiFi.status();

    const char* reason =
      st == WL_NO_SSID_AVAIL  ? "Network not found" :
      st == WL_CONNECT_FAILED ? "Wrong password"    :
                                "No connection";

    Serial.print("Wi-Fi failed, status = ");
    Serial.println((int)st);

    showMessage("Wi-Fi failed", reason);
    delay(2500);
  }
}

void maintainWiFi() {

  if (WiFi.status() == WL_CONNECTED) {
    return;
  }

  if (millis() - lastReconnectAttempt >= 10000) {

    lastReconnectAttempt = millis();

    Serial.println("Reconnecting Wi-Fi...");

    WiFi.reconnect();
  }
}

// =================================================
// FIREBASE NOTE FETCHING
// =================================================
String idToken = "";
unsigned long tokenObtainedAt = 0;
const unsigned long TOKEN_LIFETIME_MS = 50UL * 60UL * 1000UL;   // tokens last 60 min

bool signInBot() {

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient https;
  https.setTimeout(7000);

  String url =
    String("https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=") +
    FIREBASE_API_KEY;

  if (!https.begin(client, url)) return false;

  https.addHeader("Content-Type", "application/json");

  DynamicJsonDocument req(512);
  req["email"] = BOT_EMAIL;
  req["password"] = BOT_PASSWORD;
  req["returnSecureToken"] = true;

  String body;
  serializeJson(req, body);

  int code = https.POST(body);

  if (code != HTTP_CODE_OK) {
    Serial.print("Bot sign-in HTTP error: ");
    Serial.println(code);
    https.end();
    return false;
  }

  String payload = https.getString();
  https.end();

  DynamicJsonDocument res(6144);

  if (deserializeJson(res, payload)) return false;

  idToken = res["idToken"].as<String>();
  tokenObtainedAt = millis();

  Serial.println("Bot signed in");

  return idToken.length() > 0;
}
bool fetchNotes() {

  // Downloading blocks the loop, so never drive during it
  stopMotors();

  if (WiFi.status() != WL_CONNECTED) {

    Serial.println("Wi-Fi disconnected");

    showMessage("Wi-Fi offline", "Cannot fetch notes");

    return false;
  }

  showMessage("Notes", "Refreshing...");
    // Sign in (or renew the token) before reading the database
  if (idToken.length() == 0 || millis() - tokenObtainedAt > TOKEN_LIFETIME_MS) {
    if (!signInBot()) {
      showMessage("Sign-in failed", "Check bot login");
      return false;
    }
  }

  WiFiClientSecure client;

  // Prototype testing only.
  // Validate the server certificate for production use.
  client.setInsecure();

  HTTPClient https;

  https.setTimeout(7000);

  String notesUrl = String(FIREBASE_URL) + "?auth=" + idToken;

  if (!https.begin(client, notesUrl)) {

    Serial.println("HTTPS connection failed");

    showMessage("Firebase error", "HTTPS failed");

    return false;
  }

  Serial.println("Fetching Firebase notes...");

  int httpCode = https.GET();

  if (httpCode != HTTP_CODE_OK) {
        if (httpCode == 401 || httpCode == 403) idToken = "";   // sign in again next time

    Serial.print("HTTP error: ");
    Serial.println(httpCode);

    https.end();

    showMessage("Firebase error", "HTTP request failed");

    return false;
  }

  String payload = https.getString();

  https.end();

  DynamicJsonDocument doc(20000);

  DeserializationError error = deserializeJson(doc, payload);

  if (error) {

    Serial.print("JSON error: ");
    Serial.println(error.c_str());

    showMessage("Firebase error", "JSON parsing failed");

    return false;
  }

  if (!doc.is<JsonObject>() && !doc.isNull()) {

    Serial.println("Unexpected Firebase format");

    showMessage("Firebase error", "Unexpected data");

    return false;
  }

  // Temporary storage preserves old notes
  // if parsing fails before this point.
  String newTexts[MAX_NOTES];
  String newDates[MAX_NOTES];
  String newTypes[MAX_NOTES];

  int newCount = 0;

  if (doc.is<JsonObject>()) {

    JsonObject notes = doc.as<JsonObject>();

    for (JsonPair pair : notes) {

      if (newCount >= MAX_NOTES) {
        break;
      }

      JsonObject note = pair.value().as<JsonObject>();

      String text = note["text"] | "";
      String dueDate = note["dueDate"] | "";
      String type = note["type"] | "note";

      if (text.length() == 0) {
        continue;
      }

      newTexts[newCount] = text;
      newDates[newCount] = dueDate;
      newTypes[newCount] = type;

      Serial.print("Note: ");
      Serial.print(text);

      Serial.print(" | Due: ");
      Serial.println(dueDate);

      newCount++;
    }
  }

  // Update note list
  noteCount = newCount;

  for (int i = 0; i < noteCount; i++) {

    noteTexts[i] = newTexts[i];
    noteDates[i] = newDates[i];
    noteTypes[i] = newTypes[i];
  }

  // Go back to the home page after refreshing
  currentPage = 0;

  Serial.print("Notes loaded: ");
  Serial.println(noteCount);

  renderCurrentPage();

  return true;
}

// =================================================
// PHYSICAL BUTTONS
// =================================================
//
// NEXT    : next page     (1/n -> 2/n -> ...)
// PREV    : previous page
// REFRESH : reload notes from Firebase
// Any press while the screen is asleep only wakes it up.

// Returns true once each time the button is pressed
bool buttonPressed(Button &b) {

  bool reading = digitalRead(b.pin);

  if (reading != b.lastReading) {
    b.lastChange = millis();
    b.lastReading = reading;
  }

  if (millis() - b.lastChange > DEBOUNCE_MS && reading != b.stableState) {

    b.stableState = reading;

    if (reading == LOW) {
      return true;
    }
  }

  return false;
}

void changePage(int direction) {

  int totalPages = noteCount + 2;

  currentPage = (currentPage + direction + totalPages) % totalPages;

  Serial.print("Page ");
  Serial.print(currentPage + 1);
  Serial.print("/");
  Serial.println(totalPages);

  renderCurrentPage();
}

void checkButtons() {

  bool next    = buttonPressed(btnNext);
  bool prev    = buttonPressed(btnPrev);
  bool refresh = buttonPressed(btnRefresh);

  if (!next && !prev && !refresh) return;

  lastActivity = millis();

  // First press only wakes the screen
  if (displaySleeping) {
    wakeDisplay();
    return;
  }

  if (next) {
    Serial.println("NEXT pressed");
    changePage(+1);
  } else if (prev) {
    Serial.println("PREV pressed");
    changePage(-1);
  } else if (refresh) {
    Serial.println("REFRESH pressed");
    fetchNotes();
  }
}

// =================================================
// WEB CONTROL PAGE (hold a button to move)
// =================================================

void sendControlPage() {

  String html = R"HTML(
<!DOCTYPE html>
<html>
<head>
<meta name="viewport"
content="width=device-width,initial-scale=1,user-scalable=no">
<title>Reminder Bot</title>
<style>
body {
  font-family: Arial;
  text-align: center;
  margin: 20px;
  -webkit-user-select: none;
  user-select: none;
  -webkit-touch-callout: none;
}
button {
  font-size: 18px;
  padding: 14px;
  margin: 5px;
  width: 100px;
  touch-action: none;
}
.hold { background: #dbeafe; }
</style>
</head>
<body>

<h2>Reminder Bot</h2>
<p>Hold a button to move</p>

<p><button class="hold" data-act="forward">Forward</button></p>

<p>
<button class="hold" data-act="left">Left</button>
<button id="stopBtn">Stop</button>
<button class="hold" data-act="right">Right</button>
</p>

<p><button id="notesBtn">Refresh Notes</button></p>

<p id="status">Ready</p>

<script>
const status = document.getElementById('status');
let timer = null;

function send(action) {
  fetch('/' + action, { cache: 'no-store' })
    .then(r => r.text())
    .then(t => status.textContent = t)
    .catch(() => status.textContent = 'Connection failed');
}

function press(action) {
  if (timer) return;
  send(action);
  timer = setInterval(() => send(action), 150);
}

function release() {
  if (!timer) return;
  clearInterval(timer);
  timer = null;
  send('stop');
}

document.querySelectorAll('.hold').forEach(b => {
  const act = b.dataset.act;
  b.addEventListener('pointerdown', e => { e.preventDefault(); press(act); });
  b.addEventListener('pointerup', release);
  b.addEventListener('pointercancel', release);
  b.addEventListener('pointerleave', release);
});

document.getElementById('stopBtn').onclick = () => { release(); send('stop'); };
document.getElementById('notesBtn').onclick = () => send('notes');

window.addEventListener('blur', release);
document.addEventListener('visibilitychange', release);
document.addEventListener('contextmenu', e => e.preventDefault());
</script>

</body>
</html>
)HTML";

  server.send(200, "text/html", html);
}

// =================================================
// WEB SERVER
// =================================================

void startWebServer() {

  if (serverStarted) {
    return;
  }

  server.on("/", HTTP_GET, sendControlPage);

  server.on("/forward", HTTP_GET, []() {
    moveForward();
    lastMotorCommand = millis();
    server.send(200, "text/plain", "Moving forward");
  });

  server.on("/left", HTTP_GET, []() {
    turnLeft();
    lastMotorCommand = millis();
    server.send(200, "text/plain", "Turning left");
  });

  server.on("/right", HTTP_GET, []() {
    turnRight();
    lastMotorCommand = millis();
    server.send(200, "text/plain", "Turning right");
  });

  server.on("/stop", HTTP_GET, []() {
    stopMotors();
    server.send(200, "text/plain", "Motors stopped");
  });

  server.on("/notes", HTTP_GET, []() {

    bool success = fetchNotes();

    server.send(
      success ? 200 : 500,
      "text/plain",
      success ? "Notes refreshed" : "Refresh failed"
    );
  });

  server.onNotFound([]() {
    server.send(404, "text/plain", "Unknown route");
  });

  server.begin();

  serverStarted = true;

  Serial.println("Web server started");

  Serial.print("Open: http://");
  Serial.print(WiFi.localIP());
  Serial.println("/");
}

// =================================================
// RTC INITIALIZATION
// =================================================

void initializeRTC() {

  rtc.Begin();

  RtcDateTime compiled(__DATE__, __TIME__);

  if (rtc.GetIsWriteProtected()) {
    rtc.SetIsWriteProtected(false);
  }

  if (!rtc.GetIsRunning()) {
    rtc.SetIsRunning(true);
  }

  // First run / battery lost: start from the compile time
  if (!rtc.IsDateTimeValid()) {

    Serial.println("DS1302 time invalid. Setting to compile time.");

    rtc.SetDateTime(compiled);
  }

  // Clock behind the compile time means it was never set correctly
  RtcDateTime now = rtc.GetDateTime();

  if (now < compiled) {

    Serial.println("DS1302 behind compile time. Updating.");

    rtc.SetDateTime(compiled);
  }
}

// =================================================
// SETUP
// =================================================

void setup() {

  Serial.begin(115200);

  delay(500);

  // Buttons
  pinMode(BTN_NEXT_PIN, INPUT_PULLUP);
  pinMode(BTN_PREV_PIN, INPUT_PULLUP);
  pinMode(BTN_REFRESH_PIN, INPUT_PULLUP);

  // Motor pins
  pinMode(AIN1, OUTPUT);
  pinMode(AIN2, OUTPUT);

  pinMode(BIN1, OUTPUT);
  pinMode(BIN2, OUTPUT);

  stopMotors();

  // Battery ADC (11dB = up to about 2.5V at the pin)
  analogSetPinAttenuation(BATTERY_PIN, ADC_11db);
  updateBattery(true);

  // OLED I2C
  Wire.begin(OLED_SDA, OLED_SCL);
  Wire.setClock(400000);

  u8g2.begin();

  showSplash();
  delay(1200);

  // RTC
  initializeRTC();

  // Wi-Fi
  connectWiFi();

  if (WiFi.status() == WL_CONNECTED) {

    startWebServer();

    fetchNotes();
  }

  lastActivity = millis();
  currentPage = 0;

  renderCurrentPage();

  Serial.println("Setup complete");
}

// =================================================
// MAIN LOOP
// =================================================

void loop() {

  maintainWiFi();

  // Start server after Wi-Fi reconnects
  if (WiFi.status() == WL_CONNECTED && !serverStarted) {

    startWebServer();

    fetchNotes();
  }

  // Handle website commands
  if (WiFi.status() == WL_CONNECTED && serverStarted) {

    server.handleClient();
  }

  checkButtons();

  updateBattery(false);

  checkSleepTimeout();

  // Refresh the screen every second (clock, battery, days left)
  if (!displaySleeping && millis() - lastRender >= 1000) {

    renderCurrentPage();
  }

  // Safety: stop if commands stop arriving (finger lifted, Wi-Fi lost)
  if (motorsRunning && millis() - lastMotorCommand > MOTOR_TIMEOUT_MS) {
    stopMotors();
  }

  delay(2);
}