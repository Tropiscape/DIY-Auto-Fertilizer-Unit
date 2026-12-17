#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <algorithm>
#include <TZ.h>

constexpr uint32_t SERIAL_BAUD_RATE = 115200;

// Initialize LCD. Adjust I2C address to match yours
constexpr uint8_t LCD_ADDRESS = 0x27;
constexpr uint8_t LCD_COLUMNS = 16;  // Number of characters that can fit in a row
constexpr uint8_t LCD_ROWS = 2;
constexpr uint8_t LCD_BUFFER_SIZE = LCD_COLUMNS + 1;  // Full text row + '\0' character
LiquidCrystal_I2C lcd(LCD_ADDRESS, LCD_COLUMNS, LCD_ROWS);

const char* const months[12] PROGMEM = { "Jan", "Feb", "Mar", "Apr", "May", "June", "July", "Aug", "Sept", "Oct", "Nov", "Dec" };
const char* const weekdayNames[7] PROGMEM = { "Sun", "Mon", "Tues", "Wed", "Thurs", "Fri", "Sat" };

// Maximum amount of doses in the schedule. Can be increased if needed
constexpr unsigned int MAX_DOSES = 64;
enum Weekday : int { SUNDAY = 0,
                     MONDAY,
                     TUESDAY,
                     WEDNESDAY,
                     THURSDAY,
                     FRIDAY,
                     SATURDAY };

struct DoseTime {
  int weekday;
  int hour;
  int minute;
  int second = 0;  // Optional
};

// -----------------------------------------------------------------------------------
// CHANGE THESE TO CUSTOMIZE SETTINGS

// Wi-Fi Settings
constexpr char ssid[] = "<WI-FI NETWORK NAME HERE>";
constexpr char password[] = "<PASSWORD HERE>";

// Timezone: copy a TZ_<NAME> from the ESP8266 core's TZ.h
// https://github.com/esp8266/Arduino/blob/master/cores/esp8266/TZ.h
// Must use #define as TZ_<NAME> uses PSTR(), which only works inside functions
#define TIMEZONE TZ_America_Edmonton

constexpr bool use24HourTime = false;
constexpr char ntpServer1[] = "time.cloudflare.com";  // Main Server to sync time with
constexpr char ntpServer2[] = "pool.ntp.org";         // Backup server 2
constexpr char ntpServer3[] = "ntp.netnode.se";       // Backup server 3

// Pump Calibration
constexpr float doseAmount = 1.0;           // Duration of the dose in Milliliters (ml).
constexpr float PUMP_CALIBRATION = 1.04;    // Pump calibration factor (for 1 mL/sec). Modify this when testing for accuracy against a certain length of time. The formula is (<x mL> / <total time tested in seconds>).
constexpr float PUMP_OVERSHOOT_ML = 0.1;    // Some pumps tend to overshoot dosage by 0.1 mL. This is a value to account for that. If you find that you are off by a different number, please change this!
constexpr float FAILSAFE_MARGIN_ML = 0.05;  // Upper limit of extra volume the failsafe allows past a normal dose before forcing the pump off
constexpr long DOSE_WINDOW = 300;           // How late a dose can fire. (in Seconds) Ex. 300 = 5 min

const DoseTime userSchedule[] = {
  // Format: { Day, Hour (24hr Format), Minute }
  // Ex. {SATURDAY, 13, 0} = Saturday @ 1:00 pm or 13:00.
  // Min Hour = 0; Max Hour = 23 (Hour 24 == 0)
  // Min Minute = 0; Max Minute = 59 (Minute 60 == 0)
  // Entries that are out of bounds are DROPPED!
  { SUNDAY, 9, 0 },
  { MONDAY, 9, 0 },
  { TUESDAY, 9, 0 },
  { WEDNESDAY, 9, 0 },
  { THURSDAY, 9, 0 },
  { FRIDAY, 9, 0 },
  { SATURDAY, 12, 0 },
};
// -----------------------------------------------------------------------------------

// Constants
constexpr int PUMP_PIN = D6;
constexpr int BUTTON_PIN = D7;
constexpr unsigned long DEBOUNCE_DELAY = 50;             // Delay for button debounce (in milliseconds)
constexpr unsigned long DISPLAY_UPDATE_INTERVAL = 1000;  // Interval for updating the display (in milliseconds)
constexpr unsigned int WIFI_POWER = 15;                  // Low-Power WiFi mode
constexpr uint8_t PUMP_ACTIVE_STATUS = HIGH;             // Relay/driver that turns the pump on
constexpr uint8_t PUMP_IDLE_STATUS = (PUMP_ACTIVE_STATUS == HIGH) ? LOW : HIGH;
constexpr uint8_t LCD_TOP_ROW = 0;
constexpr uint8_t LCD_BOTTOM_ROW = 1;
constexpr unsigned long PUMP_DURATION = ((doseAmount - PUMP_OVERSHOOT_ML) / PUMP_CALIBRATION) * 1000.0 + 0.5;
constexpr unsigned long FAILSAFE_MARGIN_MS = (FAILSAFE_MARGIN_ML / PUMP_CALIBRATION) * 1000.0 + 0.5;  // Failsafe stop time. Dose time + FAILSAFE_MARGIN_ML worth of pumping

constexpr uint8_t DAYS_IN_A_WEEK = 7;
constexpr unsigned long SECONDS_PER_MINUTE = 60;
constexpr unsigned long SECONDS_PER_HOUR = 3600;
constexpr unsigned long SECONDS_PER_DAY = 86400;
constexpr unsigned long SECONDS_PER_WEEK = 604800;
constexpr unsigned long WIFI_TIMEOUT = 30000;                       // 30 second timeout
constexpr unsigned long NTP_TIMEOUT = 45000;                        // 45 second timeout
constexpr unsigned long PUMP_MESSAGE_DURATION = 2000;               // Time to display message after successful pump

// Maximum pump runtime failsafe to prevent pump from injecting too much. Pump should never run more than 101% of the actual dose!
constexpr unsigned long MAX_PUMP_DURATION = PUMP_DURATION + FAILSAFE_MARGIN_MS;
constexpr time_t MIN_VALID_EPOCH = 946684800;                       // Jan 1, 2000 UTC => for NTP syncs in setup
constexpr uint32_t FAILSAFE_TICKS = MAX_PUMP_DURATION * 625UL / 2;  // TIM_DIV256 = 312.5 ticks per ms

constexpr DoseTime defaultSchedule[1] = {
  { SUNDAY, 12, 0 },
};

// Only the entries actually listed in userSchedule. Sorting the whole MAX_DOSES array would include zero-filled slots, which are valid {SUNDAY, 0, 0} doses.
constexpr unsigned int USER_DOSES = sizeof(userSchedule) / sizeof(userSchedule[0]);
static_assert(USER_DOSES <= MAX_DOSES, "userSchedule has more entries than MAX_DOSES!");
static_assert(sizeof(defaultSchedule) / sizeof(defaultSchedule[0]) <= MAX_DOSES, "defaultSchedule has more entries than MAX_DOSES!");  // This should always pass!

// Working copy of the schedule. Only the first numDoses entries are valid.
DoseTime doseSchedule[MAX_DOSES];

static_assert(PUMP_DURATION > 0.0, "PUMP_DURATION must be greater than zero!");
static_assert(PUMP_CALIBRATION > 0.0, "PUMP_CALIBRATION must be greater than zero!");
static_assert(PUMP_OVERSHOOT_ML >= 0.0, "PUMP_OVERSHOOT_ML must be greater than zero!");
static_assert(doseAmount > PUMP_OVERSHOOT_ML, "doseAmount must be greater than zero!");
static_assert(FAILSAFE_TICKS <= 8388607, "MAX_PUMP_DURATION is longer than Timer1 can count (~26.8 s)");
static_assert(LCD_COLUMNS >= 16, "Display text needs to be for at least 16 columns!");
static_assert(LCD_ROWS >= 2, "Display layout needs at least 2 rows!");
static_assert(FAILSAFE_MARGIN_MS >= 20, "FAILSAFE_MARGIN_ML is too small, normal stops may trip the failsafe!");

volatile bool failsafeTripped = false;

// Global variables
unsigned long lastDisplayUpdate = 0;
unsigned long pumpStartTime = 0;
int numDoses = 0;
int nextDoseIndex = 0;
int buttonState = HIGH;
bool pumpActivated = false;
bool doseFiredInWindow = true;  // Fresh boots should count as "dosed"
time_t nextDoseEpoch;

// -----------------------------------------------------------------------------------

void setup() {
  initPumpPins();
  Serial.begin(SERIAL_BAUD_RATE);  // For Serial Monitor
  printPumpPinsConfig();

  initLCD();
  initWiFi();
  initTime();
  initDoseSchedule();
}

void initLCD() {
  lcd.init();
  lcd.backlight();

  Serial.println(F("Starting setup..."));
  lcd.clear();

  printLcdLine(LCD_TOP_ROW, "starting");
  printLcdLine(LCD_BOTTOM_ROW, "Setup...");
}

void connectToWiFi() {
  Serial.println(F("Connecting to "));
  Serial.println(ssid);

  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("Connecting WiFi");

  WiFi.mode(WIFI_STA);              // Station Mode Only. Prevents the doser from acting like an access point.
  WiFi.setOutputPower(WIFI_POWER);  // using 15 dBm for lower power consumption.
  WiFi.begin(ssid, password);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED) {
    if (millis() - start >= WIFI_TIMEOUT) {
      Serial.println(F("\nWiFi timed out, rebooting..."));

      lcd.clear();
      lcd.setCursor(0, 0);
      lcd.print("WiFi Timed Out");
      lcd.setCursor(0, 1);
      lcd.print("Rebooting...");

      delay(3000);  // 3 second delay before rebooting
      ESP.restart();
    }

    // Delay for printing to serial.
    delay(500);
    Serial.print(F("."));
  }
}

void initWiFi() {
  connectToWiFi();

  Serial.print(F("\n"));
  Serial.println(F("IP Address:"));
  Serial.println(WiFi.localIP());

  long rssi = WiFi.RSSI();
  Serial.print(F("Signal Strength (RSSI): "));
  Serial.print(rssi);  // Higher negative values means weaker signal (Ex. -30 dBm is strong, -80 dBm is weak)
  Serial.print(F(" dBm "));
  Serial.print(getSignalQuality(rssi));
  Serial.print(F("\n"));
}

const char* getSignalQuality(long strength) {
  if (strength >= 1) {
    return "(No Signal)";
  }
  if (strength >= -50) {
    return "(Excellent)";
  }
  if (strength >= -60) {
    return "(Good)";
  }
  if (strength >= -70) {
    return "(Fair)";
  }
  if (strength >= -80) {
    return "(Weak)";
  }
  if (strength > -90) {
    return "(Very Weak)";
  }

  return "(Unstable)";
}

void initPumpPins() {
  digitalWrite(PUMP_PIN, PUMP_IDLE_STATUS);
  pinMode(PUMP_PIN, OUTPUT);
  pinMode(BUTTON_PIN, INPUT_PULLUP);
}

void printPumpPinsConfig() {
  Serial.print(F("\n"));
  Serial.println(F("================================================="));
  Serial.println(F("              INITIALIZING PUMP PINS             "));
  Serial.println(F("================================================="));
  Serial.print(F("Pump run time: "));
  Serial.print(PUMP_DURATION);
  Serial.println(F(" ms"));
  Serial.print(F("Pump failsafe: "));
  Serial.print(MAX_PUMP_DURATION);
  Serial.println(F(" ms"));
  Serial.print(F("================================================="));
  Serial.print(F("\n\n"));
}

void initTime() {
  configTzTime(TIMEZONE, ntpServer1, ntpServer2, ntpServer3);

  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("Syncing");
  lcd.setCursor(0, 1);
  lcd.print("NTP Time...");

  struct tm timeinfo;
  if (!getLocalTime(&timeinfo, NTP_TIMEOUT)) {
    Serial.println(F("NTP Sync failed. Restarting..."));
    lcd.clear();

    lcd.setCursor(0, 0);
    lcd.print("NTP Sync Failed");
    lcd.setCursor(0, 1);
    lcd.print("Restarting...");
    delay(2000);
    ESP.restart();
  }
}

void initDoseSchedule() {
  Serial.println(F("Loading schedule..."));

  // Since this is only happening on startup, clearing here won't cause any constant LCD text flashes
  lcd.clear();
  printLcdLine(LCD_TOP_ROW, "Loading");
  printLcdLine(LCD_BOTTOM_ROW, "Schedule...");
  loadUserSchedule();

  if (numDoses == 0) {
    loadDefaultSchedule();
    Serial.println(F("No valid doses found in userSchedule. Loaded default schedule"));
  }

  printSchedule();
  // initIndex(doseSchedule, numDoses);

  updateNextDose(getNowEpoch());
  Serial.println(F("================================================="));
  Serial.println(F("Next Dose:"));
  printDose(doseSchedule[nextDoseIndex]);
}

//----------------------------------------------------------------------------------------------
// Dose/Schedule Operations

bool isDateValid(const DoseTime& doseTime) {
  // Prevent any out of bounds weekDays
  if ((doseTime.weekday < SUNDAY) || (doseTime.weekday > SATURDAY)) {
    return false;
  }

  // Prevent any out of bounds hours
  if ((doseTime.hour < 0) || (doseTime.hour > 23)) {
    return false;
  }

  // Prevent any out of bounds minutes
  if ((doseTime.minute < 0) || (doseTime.minute > 59)) {
    return false;
  }

  return true;
}

tm* getNowTime() {
  time_t now = time(nullptr);
  return localtime(&now);
}

time_t getNowEpoch() {
  return time(nullptr);
}

long timeToSeconds(tm* timeinfo) {
  return timeinfo->tm_wday * SECONDS_PER_DAY
         + timeinfo->tm_hour * SECONDS_PER_HOUR
         + timeinfo->tm_min * SECONDS_PER_MINUTE;
}

long doseTimeToSeconds(DoseTime doseTime) {
  return doseTime.weekday * SECONDS_PER_DAY
         + doseTime.hour * SECONDS_PER_HOUR
         + doseTime.minute * SECONDS_PER_MINUTE;
}

// Coverts a doseTime to Epoch with respect to the current date
time_t doseTimeToEpoch(const DoseTime& doseTime, struct tm targetTime, uint8_t daysAhead) {
  targetTime.tm_mday += daysAhead;
  targetTime.tm_hour = doseTime.hour;
  targetTime.tm_min = doseTime.minute;
  targetTime.tm_sec = doseTime.second;
  targetTime.tm_isdst = -1;  // Let mktime() handle daylight savings

  return mktime(&targetTime);
}

// Moves valid doses to the front of the array, anything past the returned count is leftover. Returns the number of valid doses (0 if none are valid).
int removeInvalidDoses(DoseTime* schedule, int numberOfDoses) {
  int validCount = 0;
  for (int i = 0; i < numberOfDoses; i++) {
    const DoseTime& doseDate = schedule[i];

    if (isDateValid(doseDate)) {
      schedule[validCount] = schedule[i];
      validCount++;
    } else {
      Serial.print(F("Invalid dose entry dropped at index "));
      Serial.println(i);
      Serial.println(F("Entry: "));
      printDose(doseDate);
    }
  }

  return validCount;
}

// Sorts doses by weekday, then hour, then minute.
void sortSchedule(DoseTime* schedule, int numberOfDoses) {
  if (numberOfDoses <= 1) {
    return;  // Nothing to sort
  }

  // 'schedule + numberOfDoses' points one past the last dose
  std::sort(schedule, schedule + numberOfDoses, compareDoseTime);
}

// Schedule must be sorted first so duplicates are next to each other. Moves unique doses to the front of the array, anything past the returned count is leftover. Returns the number of unique doses.
int removeDuplicates(DoseTime* schedule, int numberOfDoses) {
  if (numberOfDoses <= 1) {
    return numberOfDoses;  // Nothing to compare
  }

  // std::unique() keeps the first of each group and returns a pointer one past the last unique dose
  DoseTime* uniqueEnd = std::unique(schedule, schedule + numberOfDoses, isSameDoseTime);
  int uniqueCount = uniqueEnd - schedule;

  if (uniqueCount < numberOfDoses) {
    Serial.print(F("Duplicate doses dropped: "));
    Serial.println(numberOfDoses - uniqueCount);
  }

  return uniqueCount;
}

// To be used in std::unique() to assist in finding unique DoseTime entries
bool isSameDoseTime(const DoseTime& date1, const DoseTime& date2) {
  return date1.weekday == date2.weekday
         && date1.hour == date2.hour
         && date1.minute == date2.minute;
}

bool compareDoseTime(const DoseTime& date1, const DoseTime& date2) {
  // Compare the day of the week first
  if (date1.weekday != date2.weekday) {
    return date1.weekday < date2.weekday;
  }

  // If weekday is the same, compare the hour
  if (date1.hour != date2.hour) {
    return date1.hour < date2.hour;
  }

  // If both weekday and hour are the same, compare the minute
  return date1.minute < date2.minute;
}

bool isCurrentDoseLastEntry() {
  if (nextDoseIndex + 1 >= numDoses) {
    return true;
  }

  return false;
}

time_t getNextDoseEpoch(const DoseTime& doseTime, time_t now, const struct tm& nowTime) {
  // struct tm currentTime = *localtime(&now); // Copy rather than pointer

  // How far the next dose is in terms of days
  uint8_t daysAhead = (doseTime.weekday - nowTime.tm_wday + DAYS_IN_A_WEEK) % DAYS_IN_A_WEEK;
  time_t doseEpoch = doseTimeToEpoch(doseTime, nowTime, daysAhead);

  if (doseEpoch <= now) {
    // Dose time already passed, advance to the next dose
    doseEpoch = doseTimeToEpoch(doseTime, nowTime, daysAhead + DAYS_IN_A_WEEK);
  }

  // uint8_t daysAhead = (doseTime.weekday - currentTime.tm_wday + DAYS_IN_A_WEEK) % DAYS_IN_A_WEEK;
  // time_t doseEpoch = doseTimeToEpoch(doseTime, currentTime, daysAhead);

  // if (doseEpoch <= now) {
  // // Dose time already passed, advance to the next dose
  // doseEpoch = doseTimeToEpoch(doseTime, currentTime, daysAhead + DAYS_IN_A_WEEK);
  // }

  return doseEpoch;
}

void printSchedule() {
  Serial.print(F("\n"));
  Serial.println(F("================================================="));
  Serial.println(F("                    SCHEDULE                     "));
  Serial.println(F("================================================="));
  Serial.print(F("Total Doses: "));
  Serial.println(numDoses);
  Serial.println(F("-------------------------------------------------"));

  for (int i = 0; i < numDoses; i++) {
    int hour = doseSchedule[i].hour;
    int minute = doseSchedule[i].minute;

    Serial.print(F("Dose "));
    Serial.print(i + 1);
    Serial.print(F(" of "));
    Serial.print(numDoses);
    Serial.print(F(" | "));
    Serial.print((const char*)pgm_read_ptr(&(weekdayNames[doseSchedule[i].weekday])));
    Serial.print(F(" @ "));

    if (!use24HourTime) {
      // 12-Hour Format
      uint8_t displayHour = (hour % 12) != 0 ? (hour % 12) : 12;
      const char* ampm = hour < 12 ? "AM" : "PM";
      Serial.print(displayHour);
      Serial.print(F(":"));

      if (minute < 10) Serial.print(F("0"));
      Serial.print(minute);
      Serial.print(F(" "));
      Serial.println(ampm);
    } else {
      // 24-Hour Format
      Serial.print(hour);
      Serial.print(F(":"));
      if (minute < 10) Serial.print(F("0"));
      Serial.println(minute);
    }
  }

  Serial.println(F("=================================================\n"));
}

// Obtain initial dose with respect to the current day. This is only ran once during setup.
// void initIndex(DoseTime* schedule, int size) {
//
// if (size <= 0) {
// Serial.println(F("initIndex() - Schedule needs to be larger than 0!"));
// return;
// }
//
// DoseTime dose;
// struct tm* timeinfo = getNowTime();
//
// dose.weekday = timeinfo->tm_wday;
// dose.hour = timeinfo->tm_hour;
// dose.minute = timeinfo->tm_min;
//
// // Find the first dose in the future.
// for (int i = 0; i < size; i++) {
// if (compareDoseTime(dose, schedule[i])) {
// nextDoseIndex = i;
// return;
// }
// }
//
// // Wrap around to the start of the week if no dose if found.
// nextDoseIndex = 0;
// }

// Obtain and update next dose with respect to the current date
void updateNextDose(time_t now) {

  if (numDoses == 0) {
    return;
  }

  struct tm nowTime = *localtime(&now);

  nextDoseIndex = 0;
  nextDoseEpoch = getNextDoseEpoch(doseSchedule[0], now, nowTime);

  // Check every dose and keep the soonest. While the list is sorted, the next entry may not exactly be the next dose due to DST changes or clock jumps
  for (uint8_t i = 1; i < numDoses; i++) {
    time_t doseEpoch = getNextDoseEpoch(doseSchedule[i], now, nowTime);

    if (doseEpoch < nextDoseEpoch) {
      nextDoseEpoch = doseEpoch;
      nextDoseIndex = i;
    }
  }

  // Print the next dose details
  Serial.print(F("Next Dose: "));
  printDose(doseSchedule[nextDoseIndex]);
}






void handleScheduledDose() {
  if (pumpActivated || numDoses == 0) {
    return;
  }

  time_t now = getNowEpoch();

  // Do nothing if it's not the dose time
  if (now < nextDoseEpoch) {
    return;
  }

  long timeDiff = ((timeToSeconds(getNowTime()) - doseTimeToSeconds(doseSchedule[nextDoseIndex])) + SECONDS_PER_WEEK) % SECONDS_PER_WEEK;

  if (timeDiff > DOSE_WINDOW) {
    doseFiredInWindow = false;  // Reset since we are outside the window now
    return;
  }

  if (doseFiredInWindow) {
    return;  // Skip if the dose has already ran within the dose window
  }

  doseFiredInWindow = true;
  runPump("Scheduled Dose!");
  updateNextDose(now);
}

void printDose(DoseTime dose) {
  Serial.println(F("-------------------------------------------------"));
  Serial.print(F("Day: "));

  if (dose.weekday <= SATURDAY && dose.weekday >= SUNDAY) {
    Serial.println((const char*)pgm_read_ptr(&(weekdayNames[dose.weekday])));
  } else {
    Serial.print(F("Invalid Weekday: ("));
    Serial.print(dose.weekday);
    Serial.println(F(")"));
  }

  Serial.print(F("Hour: "));
  Serial.println(dose.hour);
  Serial.print(F("Minute: "));
  Serial.println(dose.minute);
  Serial.print(F("=================================================\n\n"));
}

// A Timer1 interrupt for forcing the pump off if loop() hasn't stopped it via MAX_PUMP DURATION. Using IRAM_ATTR to keep it in RAM, so it can run while any flashing is busy
void IRAM_ATTR pumpFailsafeISR() {
  digitalWrite(PUMP_PIN, PUMP_IDLE_STATUS);
  failsafeTripped = true;
  timer1_disable();
}

// Starts a Timer1 countdown of MAX_PUMP_DURATION. Used after the pump has been turned on
// Heads up as analogWrite(), tone(), and Servo also use Timer1 and will break this
void armPumpFailsafe() {
  failsafeTripped = false;
  timer1_attachInterrupt(pumpFailsafeISR);
  timer1_enable(TIM_DIV256, TIM_EDGE, TIM_SINGLE);
  timer1_write(FAILSAFE_TICKS);
}

void loadUserSchedule() {
  memcpy(doseSchedule, userSchedule, sizeof(userSchedule));

  int validDoses = removeInvalidDoses(doseSchedule, USER_DOSES);
  sortSchedule(doseSchedule, validDoses);
  numDoses = removeDuplicates(doseSchedule, validDoses);
}

void loadDefaultSchedule() {
  memcpy(doseSchedule, defaultSchedule, sizeof(defaultSchedule));

  // This should always equal to 1. Size checking is in case default schedule is modified or somehow corrupted
  numDoses = sizeof(defaultSchedule) / sizeof(defaultSchedule[0]);
}

//----------------------------------------------------------------------------------------------
// Time Operations

// Get the current time in 24-hour format
void get24Time(char* timeStr, size_t size) {
  struct tm* timeinfo = getNowTime();

  int currentHour = timeinfo->tm_hour;
  int currentMin = timeinfo->tm_min;
  int currentSec = timeinfo->tm_sec;

  snprintf(timeStr, size, PSTR("%02d:%02d:%02d"), currentHour, currentMin, currentSec);
}

// Gets the current time in 12-hour format
void get12Time(char* timeStr, size_t size) {
  struct tm* timeinfo = getNowTime();

  int currentHour = timeinfo->tm_hour;
  int currentMin = timeinfo->tm_min;
  int currentSec = timeinfo->tm_sec;
  int displayHour = (currentHour % 12) != 0 ? (currentHour % 12) : 12;

  const char* ampm = currentHour < 12 ? "AM" : "PM";
  snprintf(timeStr, size, PSTR("%02d:%02d:%02d %s"), displayHour, currentMin, currentSec, ampm);
}

// Gets the current date (month and date) and stores it into a string.
// This is only used for displaying the current date on the LCD and nothing more.
void getDate(char* dateStr, size_t size) {
  struct tm* timeinfo = getNowTime();

  const char* dayName = (const char*)pgm_read_ptr(&(weekdayNames[timeinfo->tm_wday]));
  int currentDay = timeinfo->tm_mday;  // tm_mday for getting current day in the month, not in the week.
  const char* monthName;
  int currentMonth = timeinfo->tm_mon + 1;  // +1 is for indexing; Preventing off by one or out of bounds errors

  if (currentMonth >= 1 && currentMonth <= 12) {
    monthName = (const char*)pgm_read_ptr(&(months[currentMonth - 1]));
  } else {
    monthName = "Invalid month name";
  }

  snprintf(dateStr, size, PSTR("%s, %s. %02d"), dayName, monthName, currentDay);
}

//----------------------------------------------------------------------------------------------
// Pump Operations

void handlePumpOperation() {
  if (!pumpActivated) {
    return;
  }

  unsigned long elapsed = millis() - pumpStartTime;
  if (failsafeTripped) {
    Serial.println(F("Timer1 failsafe tripped! Pump was forced off!"));
    stopPump("Failsafe stop!");
  } else if (elapsed >= MAX_PUMP_DURATION) {
    Serial.println(F("Pump failsafe reached, stopping pump!"));
    stopPump("Failsafe loop");
  } else if (elapsed >= PUMP_DURATION) {
    Serial.println(F("Pump duration reached, stopping pump!"));

    // How far past the PUMP_DURATION the normal stop ran (caused via loop() timing)
    // Use the worst value seen to estimate FAILSAFE_MARGIN_ML, if needed
    Serial.print(F("Pump duration reached, stopping pump! Pump is late by "));
    Serial.print(elapsed - PUMP_DURATION);
    Serial.println(F(" ms"));
    stopPump("Dose Complete");
  }
}

void runPump(const char* reason) {
  if (pumpActivated) {
    Serial.println(F("Pump already active, ignoring activation request"));
    return;
  }

  Serial.println(F("Pump running!"));

  // Default reason message if nothing is passed for the reason parameter
  printLcdLine(LCD_BOTTOM_ROW, reason == nullptr ? "Pumping" : reason);

  pumpActivated = true;
  pumpStartTime = millis();

  // Make sure that the pump is never on without guarding it
  armPumpFailsafe();
  digitalWrite(PUMP_PIN, PUMP_ACTIVE_STATUS);
}

void stopPump(const char* reason) {
  if (!pumpActivated) {
    Serial.println(F("Pump not active, ignoring stop request"));
    return;
  }

  digitalWrite(PUMP_PIN, PUMP_IDLE_STATUS);
  timer1_disable();
  unsigned long pumpRuntime = millis() - pumpStartTime;

  // Default reason message if nothing is passed for the reason parameter
  if (reason == nullptr) {
    printLcdLine(LCD_TOP_ROW, "Pump Stopped");
    Serial.println(F("Pump Stopped!"));
  } else {
    printLcdLine(LCD_TOP_ROW, reason);
    Serial.println(reason);
  }

  char bottomLcdText[LCD_BUFFER_SIZE];
  float runtimeDuration = pumpRuntime / 1000.0;
  snprintf(bottomLcdText, sizeof(bottomLcdText), "Duration: %0.2fs", runtimeDuration);

  printLcdLine(LCD_BOTTOM_ROW, bottomLcdText);
  Serial.println(bottomLcdText);
  pumpActivated = false;

  // Use delay() to also block button presses
  // DOSE_WINDOW is the current workaround if a dose is schedules during the delay
  delay(PUMP_MESSAGE_DURATION);
  updateDisplay();
}

//----------------------------------------------------------------------------------------------
// Button Operations

// Be aware that manual doses do not have any 'dose caps'.
// You can just keep pumping until the button breaks
void handleButtonPress() {
  static unsigned long lastDebounceTime = 0;
  static int lastButtonState = HIGH;
  int reading = digitalRead(BUTTON_PIN);

  if (reading != lastButtonState) {
    lastDebounceTime = millis();
  }

  if ((millis() - lastDebounceTime) > DEBOUNCE_DELAY) {
    if (reading != buttonState) {
      buttonState = reading;
      if (buttonState == LOW && !pumpActivated) {
        runPump("Manual Release");
      }
    }
  }

  lastButtonState = reading;
}

//----------------------------------------------------------------------------------------------
// Display Operations

void updateDisplay() {
  char dateStr[LCD_BUFFER_SIZE];
  char timeStr[LCD_BUFFER_SIZE];

  lcd.clear();
  getDate(dateStr, sizeof(dateStr));

  if (!use24HourTime) {
    get12Time(timeStr, sizeof(timeStr));
  } else {
    get24Time(timeStr, sizeof(timeStr));
  }

  printLcdLine(LCD_TOP_ROW, dateStr);
  printLcdLine(LCD_BOTTOM_ROW, timeStr);

  Serial.println(dateStr);
  Serial.println(timeStr);
  Serial.println(F(""));
}


void handleDisplayUpdate() {
  static time_t lastShownTime = 0;
  time_t now = time(nullptr);

  if (now != lastShownTime && !pumpActivated) {
    updateDisplay();
    lastShownTime = now;
  }
}

void printLcdLine(uint8_t row, const char* text) {
  if (row >= LCD_ROWS) {
    Serial.println(F("printLcdLine() - Row parameter must be 0 (Top Row) or 1 (Bottom Row)!"));

    return;
  }

  if (text == nullptr) {
    Serial.println(F("printLcdLine() - Text is null. Using empty string..."));
    text = "";
  }

  char line[LCD_BUFFER_SIZE];
  snprintf(line, sizeof(line), "%-*s", LCD_COLUMNS, text);  // Pad any unused blocks with spaces to prevent leftover characters
  lcd.setCursor(0, row);
  lcd.print(line);
}

//----------------------------------------------------------------------------------------------

void loop() {
  handleButtonPress();
  handleScheduledDose();
  handlePumpOperation();
  handleDisplayUpdate();
}
