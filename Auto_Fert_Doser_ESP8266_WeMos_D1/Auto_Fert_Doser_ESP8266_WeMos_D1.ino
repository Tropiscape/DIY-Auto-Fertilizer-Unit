#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <algorithm>
// #include <LittleFS.h>
// #include <ArduinoJson.h>
#include <TZ.h>

#define D6 12
#define D7 13

// TODO: Remove "magic numbers"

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
};

// -----------------------------------------------------------------------------------
// CHANGE THESE TO CUSTOMIZE SETTINGS

// Wi-Fi Settings
constexpr char ssid[] = "<WI-FI NETWORK NAME HERE>";
constexpr char password[] = "<PASSWORD HERE>";

// Timezones can be found here:
// https://github.com/nayarsystems/posix_tz_db/blob/master/zones.csv
// TODO(#11): Replace the raw POSIX string, whose sign is inverted ("<+06>+6" is actually UTC-6). Two built-in options:

//~   1) Named zone from the core's <TZ.h>, which handles DST: #define TIMEZONE TZ_America_Chicago, then configTzTime(TIMEZONE, ntpServer). Must be a #define, because TZ_* values are PSTR(), which only works inside functions.

constexpr char timezone[] = "<+06>+6";                // ex. GMT -6
constexpr char ntpServer1[] = "time.cloudflare.com";  // Main Server to sync time with
constexpr char ntpServer2[] = "pool.ntp.org";         // Backup server 2
constexpr char ntpServer3[] = "ntp.netnode.se";       // Backup server 3
constexpr int timeFormat = 0;                         // 0 for 12-hour; 1 for 24-hour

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

// Maximum pump runtime failsafe to prevent pump from injecting too much. Pump should never run more than 101% of the actual dose!
constexpr unsigned long MAX_PUMP_DURATION = PUMP_DURATION + FAILSAFE_MARGIN_MS;
constexpr unsigned long SECONDS_PER_MINUTE = 60;
constexpr unsigned long SECONDS_PER_HOUR = 3600;
constexpr unsigned long SECONDS_PER_DAY = 86400;
constexpr unsigned long SECONDS_PER_WEEK = 604800;
constexpr unsigned long WIFI_TIMEOUT = 30000;                       // 30 second timeout
constexpr unsigned long NTP_TIMEOUT = 45000;                        // 45 second timeout
constexpr unsigned long PUMP_MESSAGE_DURATION = 2000;               // Time to display message after successful pump
constexpr time_t MIN_VALID_EPOCH = 946684800;                       // Jan 1, 2000 UTC => for NTP syncs in setup
constexpr uint32_t FAILSAFE_TICKS = MAX_PUMP_DURATION * 625UL / 2;  // TIM_DIV256 = 312.5 ticks per ms

// constexpr char scheduleFile[] = "/schedule.json";
// constexpr char tempFile[] = "/schedule.tmp";
// constexpr char crcKey[] = "crc";
// constexpr char dosesKey[] = "doses";
// constexpr char weekdayKey[] = "weekday";
// constexpr char hourKey[] = "hour";
// constexpr char minuteKey[] = "minute";

// constexpr char currentIndexFile[] = "/currentDoseIndex.json";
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
static_assert(timeFormat == 0 || timeFormat == 1, "timeFormat must be 0 (12-hour) or 1 (24-hour)!");
static_assert(LCD_COLUMNS >= 16, "Display text needs to be for at least 16 columns!");
static_assert(LCD_ROWS >= 2, "Display layout needs at least 2 rows!");
static_assert(FAILSAFE_MARGIN_MS >= 20, "FAILSAFE_MARGIN_ML is too small, normal stops may trip the failsafe!");

volatile bool failsafeTripped = false;

// Global variables
// TODO(#12): Remove the commented-out globals below.
// unsigned long lastDebounceTime = 0;
unsigned long lastDisplayUpdate = 0;
// unsigned long lastNTPUpdate = 0;
unsigned long pumpStartTime = 0;
int numDoses = 0;
int currentDoseIndex = 0;
// uint32_t currentScheduleHash = 0;
// int lastButtonState = HIGH;
int buttonState = HIGH;
bool pumpActivated = false;
bool doseFiredInWindow = true;  // Fresh boots should count as "dosed"

// -----------------------------------------------------------------------------------

void setup() {
  initPumpPins();
  Serial.begin(115200);  // For Serial Monitor
  printPumpPinsConfig();

  initLCD();

  // if (!initFS()) {
  // ESP.restart();
  // }

  initWiFi();
  initTime();
  initDoseSchedule();
}

void initLCD() {
  lcd.init();
  lcd.backlight();

  Serial.println(F("Starting setup..."));
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("Starting");
  lcd.setCursor(0, 1);
  lcd.print("Setup...");
}

// bool initFS() {
// if (!LittleFS.begin()) {
// Serial.println(F("Failed to mount LittleFS"));
// lcd.clear();
// lcd.setCursor(0, 0);
// lcd.print("Storage Error!");
// delay(5000);
// return false;
// }
//
// return true;
// }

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
  configTzTime(timezone, ntpServer1, ntpServer2, ntpServer3);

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
  // currentScheduleHash = createHash(doseSchedule, numDoses);

  if (numDoses == 0) {
    loadDefaultSchedule();
    Serial.println(F("No valid doses found in userSchedule. Loaded default schedule"));
  }

  // if (numDoses == 0) {
  // loadDefaultSchedule();
  // Serial.println(F("No valid doses found in userSchedule. Loaded default schedule"));
  // } else if (loadSchedule()) {
  // // Schedule should essentially already be sorted, but still sort just in case.
  // sortSchedule(doseSchedule, numDoses);
  // Serial.println(F("Loaded schedule from flash!"));
  // }
  // else {
  // // Corrupted file, no file, or schedule has been changed.
  // loadUserSchedule();
  // if (saveSchedule()) {
  // Serial.println(F("Created new schedule and stored in flash"));
  // } else {
  // Serial.println(F("Created new schedule, but saving failed!"));
  // }
  // }

  printSchedule();
  initIndex(doseSchedule, numDoses);
  Serial.println(F("================================================="));
  Serial.println(F("Next Dose:"));
  printDose(doseSchedule[currentDoseIndex]);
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
  if (currentDoseIndex + 1 >= numDoses) {
    return true;
  }

  return false;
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

    if (timeFormat == 0) {
      int displayHour = (hour % 12) != 0 ? (hour % 12) : 12;
      const char* ampm = hour < 12 ? "AM" : "PM";
      Serial.print(displayHour);
      Serial.print(F(":"));
      if (minute < 10) Serial.print(F("0"));
      Serial.print(minute);
      Serial.print(F(" "));
      Serial.println(ampm);
    } else {
      Serial.print(hour);
      Serial.print(F(":"));
      if (minute < 10) Serial.print(F("0"));
      Serial.println(minute);
    }
  }

  Serial.println(F("=================================================\n"));
}

// Obtain initial dose with respect to the current day. This is only ran once during setup.
void initIndex(DoseTime* schedule, int size) {

  if (size <= 0) {
    Serial.println(F("initIndex() - Schedule needs to be larger than 0!"));
    return;
  }

  DoseTime dose;
  struct tm* timeinfo = getNowTime();

  dose.weekday = timeinfo->tm_wday;
  dose.hour = timeinfo->tm_hour;
  dose.minute = timeinfo->tm_min;

  // Find the first dose in the future.
  for (int i = 0; i < size; i++) {
    if (compareDoseTime(dose, schedule[i])) {
      currentDoseIndex = i;
      return;
    }
  }

  // Wrap around to the start of the week if no dose if found.
  currentDoseIndex = 0;
}

// Obtain and update next dose
void updateNextDose() {

  if (numDoses == 1) {
    return;
  }

  // Wrap around to the first scheduled dose if at the end of schedule list.
  if (isCurrentDoseLastEntry()) {
    currentDoseIndex = 0;
  } else {
    currentDoseIndex++;
  }

  // Print the next dose details
  DoseTime nextDose = doseSchedule[currentDoseIndex];
  Serial.print(F("Next Dose: "));
  printDose(nextDose);
}

void handleScheduledDose() {
  if (pumpActivated || numDoses == 0) {
    return;
  }

  long timeDiff = ((timeToSeconds(getNowTime()) - doseTimeToSeconds(doseSchedule[currentDoseIndex])) + SECONDS_PER_WEEK) % SECONDS_PER_WEEK;

  if (timeDiff > DOSE_WINDOW) {
    doseFiredInWindow = false;  // Reset since we are outside the window now
    return;
  }

  if (doseFiredInWindow) {
    return;  // Skip if the dose has already ran within the dose window
  }

  doseFiredInWindow = true;
  runPump("Scheduled Dose!");
  updateNextDose();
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

//----------------------------------------------------------------------------------------------
// LittleFS/Storage Operations

// bool validateFile(const File& f) {
// if (!f) {
// Serial.println(F("Error opening LittleFS schedule file!"));
// return false;
// }
//
// return true;
// }
//
// bool saveSchedule() {
// // Saves the entire schedule rather than a single entry.
// // Returns true if save successful, otherwise false (obviously).
//
// if (numDoses <= 0) {
// Serial.println(F("saveSchedule() - Number of doses cannot be less than or equal to zero!"));
// return false;
// }
//
// JsonDocument doc;
// JsonArray jArray = doc[dosesKey].to<JsonArray>();
//
// for (int i = 0; i < numDoses; i++) {
// JsonObject dose = jArray.add<JsonObject>();
//
// dose[weekdayKey] = doseSchedule[i].weekday;
// dose[hourKey] = doseSchedule[i].hour;
// dose[minuteKey] = doseSchedule[i].minute;
// }
//
// File temp = LittleFS.open(tempFile, "w");
// if (!validateFile(temp)) {
// return false;
// }
//
// currentScheduleHash = createHash(doseSchedule, numDoses);
// doc[crcKey] = currentScheduleHash;
//
// size_t bytesWritten = serializeJson(doc, temp);
// temp.close();
//
// if (bytesWritten != measureJson(doc)) {
// Serial.println(F("saveSchedule() - incomplete write!"));
// LittleFS.remove(tempFile);
// return false;
// }
//
// if (!LittleFS.rename(tempFile, scheduleFile)) {
// Serial.println(F("saveSchedule() - rename failed!"));
// LittleFS.remove(tempFile);
// return false;
// }
//
// return true;
// }
//
// uint32_t createHash(DoseTime* schedule, unsigned int doseCount) {
// return crc32(schedule, doseCount * sizeof(schedule[0]));
// }
//
// bool isScheduleModified(JsonDocument doc) {
// // Checks for any schedule modifications
// uint32_t savedHash = doc[crcKey].as<uint32_t>();
// if (currentScheduleHash != savedHash) {
// Serial.println(F("loadSchedule() - compiled schedule has changed! Schedule needs to be rebuilt..."));
// return false;
// }
//
// return true;
// }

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

// bool loadSchedule() {
// // Loads the full schedule. This is only ran once during startup.
// // Returns true on load success, otherwise false.
//
// File file = LittleFS.open(scheduleFile, "r");
//
// if (!validateFile(file)) {
// Serial.println(F("loadSchedule() - Error loading schedule file!"));
// return false;
// }
//
// JsonDocument doc;
// DeserializationError error = deserializeJson(doc, file);
// file.close();
//
// if (error) {
// Serial.println(F("loadSchedule() - Error deserializing Schedule"));
// return false;
// }
//
// JsonArray schedule = doc[dosesKey].as<JsonArray>();
// if (!schedule) {
// Serial.println(F("/schedule.json: 'doses' is missing or not an array. Assigning defaults"));
// return false;
// }
//
// if (isScheduleModified(doc)) {
// // Rebuilding happens in initDoseSchedule() where this is called
// Serial.println(F("/schedule.json: Schedule has been modified and needs to be rebuilt!"));
// return false;
// }
//
// unsigned int count = 0;
// numDoses = 0;  // Reset number in case schedule has been modified
//
// for (JsonObject dose : doc[dosesKey].as<JsonArray>()) {
// // Guarding against writing past the end of doseSchedule
// if (count >= MAX_DOSES) {
// Serial.println(F("loadSchedule() - Max amount of Doses Reached!"));
// return false;
// }
//
// DoseTime entry;
//
// // Using 'dose[] | -1' to catch any missing JsonArray keys
// entry.weekday = dose[weekdayKey] | -1;
// entry.hour = dose[hourKey] | -1;
// entry.minute = dose[minuteKey] | -1;
//
// if (!isDateValid(entry)) {
// Serial.println(F("loadSchedule() - Dose is missing a key. Skipping dose."));
// } else {
// doseSchedule[count] = entry;
// count++;
// }
// }
//
// if (count == 0) {
// Serial.println(F("loadSchedule() - no valid doses found in file"));
// return false;
// }
//
// numDoses = count;
// return true;
// }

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


  if (timeFormat == 0) {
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
  snprintf(line, sizeof(line), "%-s", text);  // Pad any unused blocks with spaces to prevent leftover characters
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
