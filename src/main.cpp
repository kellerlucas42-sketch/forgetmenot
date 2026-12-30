#include <Arduino.h>
#include <GxEPD2_BW.h>
#include <SPI.h>
#include <Wire.h>
#include <esp_sleep.h>
#include "driver/rtc_io.h"

#define XPOWERS_CHIP_AXP2101
#include <XPowersLib.h>

#include <Fonts/FreeSans9pt7b.h>
#include <Fonts/FreeSans12pt7b.h>
#include <Fonts/FreeSansBold9pt7b.h>
#include <Fonts/FreeSansBold12pt7b.h>
#include <Fonts/FreeSansBold18pt7b.h>
#include <Fonts/FreeSansBold24pt7b.h>

// ---------------------------------------------------------------------------
// Waveshare ESP32-S3-ePaper-3.97 hardware
// ---------------------------------------------------------------------------
static constexpr int EPD_SCK_PIN  = 11;
static constexpr int EPD_MOSI_PIN = 12;
static constexpr int EPD_CS_PIN   = 10;
static constexpr int EPD_RST_PIN  = 46;
static constexpr int EPD_DC_PIN   = 9;
static constexpr int EPD_BUSY_PIN = 3;

static constexpr int BTN_UP_PIN   = 4;  // active low
static constexpr int BTN_FUNC_PIN = 5;  // active low
static constexpr int BTN_DOWN_PIN = 6;  // active low

static constexpr int PMU_SDA_PIN  = 41;
static constexpr int PMU_SCL_PIN  = 42;
static constexpr uint32_t kPwrPollMs = 120;

XPowersPMU gPmu;
bool gPmuReady = false;

static constexpr int kWidth  = 800;
static constexpr int kHeight = 480;

static constexpr uint32_t kDebounceMs       = 25;
static constexpr uint32_t kLongPressMs      = 700;
static constexpr int      kMaxPartialBeforeFull = 8;
static constexpr int      kTasksPerPage     = 5;
static constexpr int      kMaxTasksPerDay   = 8;

GxEPD2_BW<GxEPD2_397_GDEM0397T81, GxEPD2_397_GDEM0397T81::HEIGHT>
    display(GxEPD2_397_GDEM0397T81(EPD_CS_PIN, EPD_DC_PIN, EPD_RST_PIN,
                                   EPD_BUSY_PIN));

// ---------------------------------------------------------------------------
// Phase 1 mock data (will be replaced by the server sync later)
// ---------------------------------------------------------------------------
struct Task {
  const char *title;
  const char *time;  // empty string = no time shown
  bool done;
};

struct DayTasks {
  const char *shortLabel;
  const char *fullLabel;
  Task tasks[kMaxTasksPerDay];
  int count;
};

DayTasks gDays[7] = {
    {"Wed", "Today",
     {
         {"Take morning meds", "8:00 AM", false},
         {"Drink a glass of water", "", true},
         {"Go for a 10 minute walk", "10:30 AM", false},
         {"Call Sarah", "2:00 PM", false},
         {"Brush teeth before bed", "9:00 PM", false},
     },
     5},
    {"Thu", "Thursday",
     {
         {"Take morning meds", "8:00 AM", false},
         {"Laundry", "11:00 AM", false},
         {"Dinner with family", "6:00 PM", false},
     },
     3},
    {"Fri", "Friday",
     {
         {"Take morning meds", "8:00 AM", false},
         {"Pay the electric bill", "10:00 AM", false},
         {"Water the plants", "", false},
     },
     3},
    {"Sat", "Saturday",
     {
         {"Take morning meds", "8:00 AM", false},
         {"Walk outside", "10:00 AM", false},
         {"Read for 20 minutes", "", false},
     },
     3},
    {"Sun", "Sunday",
     {
         {"Take morning meds", "8:00 AM", false},
     },
     1},
    {"Mon", "Monday",
     {
         {"Take morning meds", "8:00 AM", false},
         {"Call the doctor", "9:30 AM", false},
     },
     2},
    {"Tue", "Tuesday",
     {
         {"Take morning meds", "8:00 AM", false},
         {"Grocery shopping", "11:00 AM", false},
     },
     2},
};

enum class View { Day, Week };

View gView = View::Day;
int gSelectedDay = 0;
int gSelectedTask = 0;
int gPartialUpdates = 0;

// ---------------------------------------------------------------------------
// Button debouncing
// ---------------------------------------------------------------------------
struct Button {
  int pin;
  bool stablePressed;
  bool lastRaw;
  uint32_t lastChangeMs;
};

Button gBtnUp, gBtnFunc, gBtnDown;

void init_button(Button &b, int pin) {
  pinMode(pin, INPUT_PULLUP);
  b.pin = pin;
  b.stablePressed = (digitalRead(pin) == LOW);
  b.lastRaw = b.stablePressed;
  b.lastChangeMs = millis();
}

// Returns 1 on stable press edge, -1 on stable release edge, 0 otherwise.
int poll_button(Button &b) {
  bool raw = (digitalRead(b.pin) == LOW);
  uint32_t now = millis();
  if (raw != b.lastRaw) {
    b.lastRaw = raw;
    b.lastChangeMs = now;
  }
  if ((now - b.lastChangeMs) >= kDebounceMs && raw != b.stablePressed) {
    b.stablePressed = raw;
    return raw ? 1 : -1;
  }
  return 0;
}

// ---------------------------------------------------------------------------
// Small drawing helpers
// ---------------------------------------------------------------------------
int text_width(const String &text, const GFXfont *font) {
  display.setFont(font);
  int16_t x1 = 0, y1 = 0;
  uint16_t w = 0, h = 0;
  display.getTextBounds(text.c_str(), 0, 0, &x1, &y1, &w, &h);
  return (int)w;
}

String fit_text(const String &text, int maxWidth, const GFXfont *font) {
  if (maxWidth <= 0) return "";
  if (text_width(text, font) <= maxWidth) return text;
  String t = text;
  while (t.length() > 0) {
    t.remove(t.length() - 1);
    String candidate = t + "...";
    if (text_width(candidate, font) <= maxWidth) return candidate;
  }
  return "...";
}

void draw_text(const String &text, int x, int baselineY, const GFXfont *font,
               uint16_t color) {
  display.setFont(font);
  display.setTextColor(color);
  display.setCursor(x, baselineY);
  display.print(text);
}

void draw_text_centered(const String &text, int baselineY, const GFXfont *font,
                        uint16_t color) {
  int x = (kWidth - text_width(text, font)) / 2;
  draw_text(text, x, baselineY, font, color);
}

void draw_text_right(const String &text, int rightX, int baselineY,
                     const GFXfont *font, uint16_t color) {
  int x = rightX - text_width(text, font);
  draw_text(text, x, baselineY, font, color);
}

void draw_thick_line(int x0, int y0, int x1, int y1, int thickness,
                     uint16_t color) {
  int half = thickness / 2;
  for (int dx = -half; dx <= half; dx++) {
    for (int dy = -half; dy <= half; dy++) {
      display.drawLine(x0 + dx, y0 + dy, x1 + dx, y1 + dy, color);
    }
  }
}

void draw_checkbox(int x, int y, int size, bool checked, uint16_t color) {
  for (int t = 0; t < 3; t++) {
    display.drawRect(x + t, y + t, size - 2 * t, size - 2 * t, color);
  }
  if (checked) {
    int p1x = x + size * 20 / 100;
    int p1y = y + size * 52 / 100;
    int p2x = x + size * 42 / 100;
    int p2y = y + size * 76 / 100;
    int p3x = x + size * 84 / 100;
    int p3y = y + size * 22 / 100;
    draw_thick_line(p1x, p1y, p2x, p2y, 4, color);
    draw_thick_line(p2x, p2y, p3x, p3y, 4, color);
  }
}

// ---------------------------------------------------------------------------
// Mock data helpers
// ---------------------------------------------------------------------------
int count_done(const DayTasks &day) {
  int done = 0;
  for (int i = 0; i < day.count; i++) {
    if (day.tasks[i].done) done++;
  }
  return done;
}

// ---------------------------------------------------------------------------
// Splash screen
// ---------------------------------------------------------------------------
void draw_forget_me_not(int cx, int cy, int radius) {
  const float degToRad = 0.0174532925f;
  const int petalCount = 5;
  const int petalRadius = (int)(radius * 0.46f);
  const int petalDist = (int)(radius * 0.55f);
  int px[petalCount];
  int py[petalCount];

  for (int i = 0; i < petalCount; i++) {
    float angle = (-90.0f + 72.0f * i) * degToRad;
    px[i] = cx + (int)(cosf(angle) * petalDist);
    py[i] = cy + (int)(sinf(angle) * petalDist);
    display.fillCircle(px[i], py[i], petalRadius, GxEPD_WHITE);
  }
  for (int i = 0; i < petalCount; i++) {
    for (int t = 0; t < 3; t++) {
      display.drawCircle(px[i], py[i], petalRadius - t, GxEPD_BLACK);
    }
  }

  // Center of the flower.
  display.fillCircle(cx, cy, (int)(radius * 0.23f), GxEPD_BLACK);
  display.fillCircle(cx - 5, cy - 5, 5, GxEPD_WHITE);
}

void draw_splash_screen() {
  display.fillScreen(GxEPD_WHITE);
  draw_forget_me_not(kWidth / 2, 150, 82);
  draw_text_centered("Forget Me Not", 330, &FreeSansBold24pt7b, GxEPD_BLACK);
  draw_text_centered("one thing at a time", 378, &FreeSans12pt7b, GxEPD_BLACK);
}

void draw_sleep_screen() {
  // Completely blank screen: clear to white before hibernating the panel.
  display.fillScreen(GxEPD_WHITE);
}

// ---------------------------------------------------------------------------
// AXP2101 PMIC (PWR button lives on the PMU, not on a GPIO)
// ---------------------------------------------------------------------------
bool init_pmu() {
  if (!gPmu.begin(Wire, AXP2101_SLAVE_ADDRESS, PMU_SDA_PIN, PMU_SCL_PIN)) {
    Serial.println("PMU init failed");
    return false;
  }
  gPmu.disableIRQ(XPOWERS_AXP2101_ALL_IRQ);
  gPmu.clearIrqStatus();
  gPmu.enableIRQ(XPOWERS_AXP2101_PKEY_SHORT_IRQ |
                 XPOWERS_AXP2101_PKEY_LONG_IRQ);
  gPmu.getIrqStatus();
  gPmu.clearIrqStatus();
  Serial.println("PMU ready");
  return true;
}

// Returns true once when the PWR key (short or long press) was pressed.
bool pwr_button_pressed() {
  if (!gPmuReady) return false;
  gPmu.getIrqStatus();
  bool pressed =
      gPmu.isPekeyShortPressIrq() || gPmu.isPekeyLongPressIrq();
  if (pressed) {
    gPmu.clearIrqStatus();
  }
  return pressed;
}

void configure_wake_pin(int pin) {
  rtc_gpio_init((gpio_num_t)pin);
  rtc_gpio_set_direction((gpio_num_t)pin, RTC_GPIO_MODE_INPUT_ONLY);
  rtc_gpio_pullup_en((gpio_num_t)pin);
  rtc_gpio_pulldown_dis((gpio_num_t)pin);
}

void enter_sleep() {
  Serial.println("Sleeping...");

  display.setFullWindow();
  display.firstPage();
  do {
    draw_sleep_screen();
  } while (display.nextPage());
  display.hibernate();

  configure_wake_pin(BTN_UP_PIN);
  configure_wake_pin(BTN_FUNC_PIN);
  configure_wake_pin(BTN_DOWN_PIN);
  const uint64_t wakeMask = (1ULL << BTN_UP_PIN) | (1ULL << BTN_FUNC_PIN) |
                            (1ULL << BTN_DOWN_PIN);
  esp_sleep_enable_ext1_wakeup(wakeMask, ESP_EXT1_WAKEUP_ALL_LOW);
  delay(50);
  esp_deep_sleep_start();
}

// ---------------------------------------------------------------------------
// Day view
// ---------------------------------------------------------------------------
void draw_footer_hints(bool weekView) {
  String hint = weekView
                    ? "UP/DOWN: choose day   FUNCTION: open day   HOLD FUNCTION: day view"
                    : "UP/DOWN: select   FUNCTION: done/undo   HOLD FUNCTION: week view";
  draw_thick_line(0, 442, kWidth - 1, 442, 1, GxEPD_BLACK);
  draw_text(hint, 24, 468, &FreeSans9pt7b, GxEPD_BLACK);
}

void draw_task_row(const Task &task, int rowOnPage, bool selected) {
  int y = 76 + rowOnPage * 72;
  uint16_t fg = selected ? GxEPD_WHITE : GxEPD_BLACK;

  if (selected) {
    display.fillRect(8, y + 2, kWidth - 16, 68, GxEPD_BLACK);
  }

  draw_checkbox(24, y + 20, 32, task.done, fg);

  int textX = 74;
  int titleBaseline = y + 34;
  String title =
      fit_text(String(task.title), kWidth - textX - 24, &FreeSansBold18pt7b);
  draw_text(title, textX, titleBaseline, &FreeSansBold18pt7b, fg);

  if (task.done) {
    int w = text_width(title, &FreeSansBold18pt7b);
    draw_thick_line(textX, titleBaseline - 12, textX + w, titleBaseline - 12,
                    3, fg);
  }

  if (task.time != nullptr && task.time[0] != '\0') {
    draw_text(String(task.time), textX, y + 58, &FreeSans9pt7b, fg);
  }
}

void draw_day_screen() {
  display.fillScreen(GxEPD_WHITE);
  DayTasks &day = gDays[gSelectedDay];

  draw_text(String(day.fullLabel), 24, 50, &FreeSansBold24pt7b, GxEPD_BLACK);

  String progress = String(count_done(day)) + " of " + String(day.count) + " done";
  if (day.count > kTasksPerPage) {
    int pages = (day.count + kTasksPerPage - 1) / kTasksPerPage;
    int page = gSelectedTask / kTasksPerPage;
    progress += "  (" + String(page + 1) + "/" + String(pages) + ")";
  }
  draw_text_right(progress, kWidth - 24, 43, &FreeSansBold12pt7b, GxEPD_BLACK);
  display.fillRect(0, 66, kWidth, 2, GxEPD_BLACK);

  if (day.count == 0) {
    draw_text_centered("No tasks today", 220, &FreeSansBold24pt7b, GxEPD_BLACK);
    draw_text_centered("Free time", 272, &FreeSans12pt7b, GxEPD_BLACK);
  } else {
    if (gSelectedTask >= day.count) gSelectedTask = day.count - 1;
    int page = gSelectedTask / kTasksPerPage;
    int first = page * kTasksPerPage;
    int last = min(day.count, first + kTasksPerPage);
    for (int i = first; i < last; i++) {
      draw_task_row(day.tasks[i], i - first, i == gSelectedTask);
    }
  }

  draw_footer_hints(false);
}

// ---------------------------------------------------------------------------
// Week view
// ---------------------------------------------------------------------------
void draw_week_screen() {
  display.fillScreen(GxEPD_WHITE);

  int totalTasks = 0;
  int totalDone = 0;
  for (int i = 0; i < 7; i++) {
    totalTasks += gDays[i].count;
    totalDone += count_done(gDays[i]);
  }

  draw_text("This week", 24, 50, &FreeSansBold24pt7b, GxEPD_BLACK);
  String overall = String(totalDone) + " of " + String(totalTasks) + " tasks done";
  draw_text_right(overall, kWidth - 24, 43, &FreeSansBold12pt7b, GxEPD_BLACK);
  display.fillRect(0, 66, kWidth, 2, GxEPD_BLACK);

  const int rowStart = 72;
  const int rowHeight = 52;
  for (int i = 0; i < 7; i++) {
    int y = rowStart + i * rowHeight;
    bool selected = (i == gSelectedDay);
    uint16_t fg = selected ? GxEPD_WHITE : GxEPD_BLACK;

    if (selected) {
      display.fillRect(8, y + 1, kWidth - 16, rowHeight - 4, GxEPD_BLACK);
    }

    String dayLabel = (i == 0) ? String("Today") : String(gDays[i].shortLabel);
    draw_text(dayLabel, 24, y + 34, &FreeSansBold12pt7b, fg);

    DayTasks &day = gDays[i];
    String summary;
    if (day.count == 0) {
      summary = "No tasks";
    } else {
      int done = count_done(day);
      if (done == day.count) {
        summary = String(done) + "/" + String(day.count) + " done  |  All done";
      } else {
        String nextTitle = "";
        for (int j = 0; j < day.count; j++) {
          if (!day.tasks[j].done) {
            nextTitle = day.tasks[j].title;
            break;
          }
        }
        summary = String(done) + "/" + String(day.count) + " done  |  " + nextTitle;
      }
    }
    summary = fit_text(summary, kWidth - 190 - 24, &FreeSansBold12pt7b);
    draw_text(summary, 180, y + 34, &FreeSansBold12pt7b, fg);
  }

  draw_footer_hints(true);
}

// ---------------------------------------------------------------------------
// Rendering / refresh handling
// ---------------------------------------------------------------------------
void render_current(bool forceFullRefresh) {
  bool full = forceFullRefresh || (gPartialUpdates >= kMaxPartialBeforeFull);
  if (full) {
    display.setFullWindow();
  } else {
    display.setPartialWindow(0, 0, kWidth, kHeight);
  }

  display.firstPage();
  do {
    if (gView == View::Day) {
      draw_day_screen();
    } else {
      draw_week_screen();
    }
  } while (display.nextPage());

  if (full) {
    gPartialUpdates = 0;
  } else {
    gPartialUpdates++;
  }
}

// ---------------------------------------------------------------------------
// Input handlers
// ---------------------------------------------------------------------------
void handle_up() {
  if (gView == View::Day) {
    DayTasks &day = gDays[gSelectedDay];
    if (day.count > 0) {
      gSelectedTask = (gSelectedTask + day.count - 1) % day.count;
      render_current(false);
    }
  } else {
    gSelectedDay = (gSelectedDay + 6) % 7;
    gSelectedTask = 0;
    render_current(false);
  }
}

void handle_down() {
  if (gView == View::Day) {
    DayTasks &day = gDays[gSelectedDay];
    if (day.count > 0) {
      gSelectedTask = (gSelectedTask + 1) % day.count;
      render_current(false);
    }
  } else {
    gSelectedDay = (gSelectedDay + 1) % 7;
    gSelectedTask = 0;
    render_current(false);
  }
}

void handle_func_short() {
  if (gView == View::Day) {
    DayTasks &day = gDays[gSelectedDay];
    if (day.count > 0) {
      gSelectedTask = min(gSelectedTask, day.count - 1);
      day.tasks[gSelectedTask].done = !day.tasks[gSelectedTask].done;
      render_current(false);
    }
  } else {
    // Open the highlighted day.
    gView = View::Day;
    gSelectedTask = 0;
    render_current(true);
  }
}

void handle_func_long() {
  if (gView == View::Day) {
    gView = View::Week;
    render_current(true);
  } else {
    gView = View::Day;
    gSelectedTask = 0;
    render_current(true);
  }
}

// ---------------------------------------------------------------------------
// Setup / loop
// ---------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("ForgetMeNot starting...");

  gPmuReady = init_pmu();

  init_button(gBtnUp, BTN_UP_PIN);
  init_button(gBtnFunc, BTN_FUNC_PIN);
  init_button(gBtnDown, BTN_DOWN_PIN);

  SPI.begin(EPD_SCK_PIN, -1, EPD_MOSI_PIN, EPD_CS_PIN);
  display.init(115200, true, 2, false);
  display.setRotation(0);
  display.setTextColor(GxEPD_BLACK);

  // Splash screen (full refresh).
  display.setFullWindow();
  display.firstPage();
  do {
    draw_splash_screen();
  } while (display.nextPage());
  gPartialUpdates = 0;

  delay(1500);

  // Enter the task view.
  render_current(true);
  Serial.println("Ready.");
}

void loop() {
  bool funcDown = false;
  bool funcLong = false;
  uint32_t funcDownMs = 0;
  uint32_t lastPwrPollMs = 0;

  while (true) {
    uint32_t nowMs = millis();
    if (gPmuReady && (nowMs - lastPwrPollMs) >= kPwrPollMs) {
      lastPwrPollMs = nowMs;
      if (pwr_button_pressed()) {
        enter_sleep();
      }
    }

    int eUp = poll_button(gBtnUp);
    int eDown = poll_button(gBtnDown);
    int eFunc = poll_button(gBtnFunc);

    if (eUp == 1) handle_up();
    if (eDown == 1) handle_down();

    if (eFunc == 1) {
      funcDown = true;
      funcLong = false;
      funcDownMs = millis();
    } else if (eFunc == -1) {
      funcDown = false;
      if (!funcLong) {
        handle_func_short();
      }
    }

    if (funcDown && !funcLong && (millis() - funcDownMs) >= kLongPressMs) {
      funcLong = true;
      handle_func_long();
    }

    delay(5);
  }
}
