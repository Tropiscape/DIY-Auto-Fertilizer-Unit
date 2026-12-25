#include <Arduino.h>
#include <Wire.h>
#include <RTClib.h>
#include <LiquidCrystal_I2C.h>

#ifndef __AVR__
#error "This sketch is for AVR boards (Uno, Nano, Mega). For the ESP8266, use Auto_Fert_Doser_ESP8266.ino"
#endif

constexpr bool debugPrint = false;       // Set to true for general printing to Serial
constexpr bool debugPrintClock = false;  // Set to true for printing DateTime to Serial for debugging

constexpr uint32_t SERIAL_BAUD_RATE = 115200;  // Serial Monitor must be set to the same speed

// Initialize LCD. Adjust I2C address to match yours
constexpr uint8_t LCD_ADDRESS = 0x27;
constexpr uint8_t LCD_COLUMNS = 16;  // Number of characters that can fit in a row
constexpr uint8_t LCD_ROWS = 2;
constexpr uint8_t LCD_BUFFER_SIZE = LCD_COLUMNS + 1;  // Full text row + '\0' character
LiquidCrystal_I2C lcd(LCD_ADDRESS, LCD_COLUMNS, LCD_ROWS);

RTC_DS1307 rtc;

const char* const months[12] PROGMEM = { "Jan", "Feb", "Mar", "Apr", "May", "June", "July", "Aug", "Sept", "Oct", "Nov", "Dec" };
const char* const weekdayNames[7] PROGMEM = { "Sun", "Mon", "Tues", "Wed", "Thurs", "Fri", "Sat" };

// Maximum amount of doses in the schedule. Each dose uses 12 bytes of RAM and the Uno only has 2048 bytes in total
constexpr unsigned int MAX_DOSES = 32;
enum Weekday : int { SUNDAY = 0,
                     MONDAY,
                     TUESDAY,
                     WEDNESDAY,
                     THURSDAY,
                     FRIDAY,
                     SATURDAY };

// -----------------------------------------------------------------------------------
// CHANGE THESE TO CUSTOMIZE SETTINGS

constexpr bool use24HourTime = false;

// Pump Calibration
constexpr float doseAmount = 1.0;           // Default dose in Milliliters (ml). Also used by the manual button.
constexpr float PUMP_CALIBRATION = 1.04;    // Pump calibration factor (for 1 mL/sec). Modify this when testing for accuracy against a certain length of time. The formula is (<x mL> / <total time tested in seconds>).
constexpr float PUMP_OVERSHOOT_ML = 0.1;    // Some pumps tend to overshoot dosage by 0.1 mL. This is a value to account for that. If you find that you are off by a different number, please change this!
constexpr float FAILSAFE_MARGIN_ML = 0.05;  // Upper limit of extra volume the failsafe allows past a normal dose before forcing the pump off
constexpr uint32_t DOSE_WINDOW = 300;       // How late a dose can fire. (in Seconds) Ex. 300 = 5 min

struct DoseTime {
  int weekday;
  int hour;
  int minute;
  int second;    // Optional
  float amount;  // in mL (default = whatever doseAmount is)

  // The Uno's compiler (C++11) needs a constructor for the optional values
  constexpr DoseTime(int weekday = SUNDAY, int hour = 0, int minute = 0, int second = 0, float amount = doseAmount)
    : weekday(weekday), hour(hour), minute(minute), second(second), amount(amount) {}
};

// PROGMEM keeps this list in flash instead of RAM
constexpr DoseTime userSchedule[] PROGMEM = {
  // Format: { Day, Hour (24hr Format), Minute, Second (optional), Amount in mL (optional) }
  // Ex. { SATURDAY, 13, 0 } = Saturday @ 1:00 pm or 13:00.
  // Ex. { SATURDAY, 13, 0, 0, 2.5 } = Same time, but doses 2.5 mL
  // Min Hour = 0; Max Hour = 23
  // Min Minute = 0; Max Minute = 59
  // Min Second = 0; Max Second = 59 | Default = 0
  // Amount must be more than PUMP_OVERSHOOT_ML; Max = 25 mL | Default = doseAmount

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
constexpr uint8_t PUMP_PIN = 9;
constexpr uint8_t BUTTON_PIN = 2;
constexpr unsigned long DEBOUNCE_DELAY = 50;        // Delay for button debounce (in milliseconds)
constexpr unsigned long CLOCK_READ_INTERVAL = 200;  // How often to read the RTC (in milliseconds)
constexpr uint32_t I2C_TIMEOUT_US = 25000;          // Stops a bad LCD/RTC connection from freezing the sketch (in microseconds)
constexpr uint8_t RTC_ADDRESS = 0x68;               // Fixed address of the DS1307
constexpr uint8_t PUMP_ACTIVE_STATUS = HIGH;        // Relay/driver that turns the pump on
constexpr uint8_t PUMP_IDLE_STATUS = (PUMP_ACTIVE_STATUS == HIGH) ? LOW : HIGH;
constexpr uint8_t LCD_TOP_ROW = 0;
constexpr uint8_t LCD_BOTTOM_ROW = 1;
constexpr unsigned long FAILSAFE_MARGIN_MS = (FAILSAFE_MARGIN_ML / PUMP_CALIBRATION) * 1000.0 + 0.5;  // Failsafe stop time. Dose time + FAILSAFE_MARGIN_ML worth of pumping
constexpr float MAX_DOSE_AMOUNT = 25.0;                                                               // in mL

constexpr uint8_t DAYS_IN_A_WEEK = 7;
constexpr uint32_t SECONDS_PER_MINUTE = 60;
constexpr uint32_t SECONDS_PER_HOUR = 3600;
// SECONDS_PER_DAY (86400) is already defined by RTClib
constexpr uint32_t SECONDS_PER_WEEK = 604800;
constexpr unsigned long PUMP_MESSAGE_DURATION = 2000;   // Time to display message after successful pump
constexpr unsigned long CLOCK_WARNING_DURATION = 5000;  // Time to display the clock reset warning

// Only the entries actually listed in userSchedule
constexpr unsigned int USER_DOSES = sizeof(userSchedule) / sizeof(userSchedule[0]);
static_assert(USER_DOSES <= MAX_DOSES, "userSchedule has more entries than MAX_DOSES!");

// Working copy of the schedule. Only the first numDoses entries are valid.
DoseTime doseSchedule[USER_DOSES];

static_assert(PUMP_CALIBRATION > 0.0, "PUMP_CALIBRATION must be greater than zero!");
static_assert(PUMP_OVERSHOOT_ML >= 0.0, "PUMP_OVERSHOOT_ML must not be negative!");
static_assert(doseAmount > PUMP_OVERSHOOT_ML, "doseAmount must be greater than PUMP_OVERSHOOT_ML!");
static_assert(doseAmount <= MAX_DOSE_AMOUNT, "doseAmount must not be greater than MAX_DOSE_AMOUNT!");
static_assert(LCD_COLUMNS >= 16, "Display text needs to be for at least 16 columns!");
static_assert(LCD_ROWS >= 2, "Display layout needs at least 2 rows!");
static_assert(FAILSAFE_MARGIN_MS >= 20, "FAILSAFE_MARGIN_ML is too small, normal stops may trip the failsafe!");

// Shared with the Timer1 interrupt
volatile bool failsafeTripped = false;
volatile unsigned long failsafeMsLeft = 0;

// Global variables
unsigned long pumpStartTime = 0;
unsigned long pumpDuration = 0;  // Runtime of the current dose in milliseconds
int numDoses = 0;
int nextDoseIndex = 0;
int buttonState = HIGH;
bool pumpActivated = false;
uint32_t nextDoseEpoch = 0;  // 0 = not calculated yet
DateTime currentTime;        // Last good reading from the RTC
bool clockValid = false;     // False if the last RTC reading failed

// -----------------------------------------------------------------------------------

void setup() {
  initPumpPins();
  Serial.begin(SERIAL_BAUD_RATE);  // For Serial Monitor
  printPumpPinsConfig();

  Wire.begin();
  Wire.setWireTimeout(I2C_TIMEOUT_US, true);

  initLCD();
  initTime();
  initDoseSchedule();
}

void initPumpPins() {
  digitalWrite(PUMP_PIN, PUMP_IDLE_STATUS);
  pinMode(PUMP_PIN, OUTPUT);
  pinMode(BUTTON_PIN, INPUT_PULLUP);
}

void printPumpPinsConfig() {
  Serial.println(F("\n================================================="));
  Serial.println(F("              INITIALIZING PUMP PINS             "));
  Serial.println(F("================================================="));
  Serial.print(F("Max Dose: "));
  Serial.print(MAX_DOSE_AMOUNT);
  Serial.println(F(" mL"));
  Serial.print(F("Failsafe Margin: "));
  Serial.print(FAILSAFE_MARGIN_MS);
  Serial.println(F(" ms"));
  Serial.println(F("=================================================\n"));
}

void initLCD() {
  lcd.init();
  lcd.backlight();

  Serial.println(F("Starting setup..."));
  lcd.clear();

  printLcdLine(LCD_TOP_ROW, "Starting");
  printLcdLine(LCD_BOTTOM_ROW, "Setup...");
}

void initTime() {
  if (!rtc.begin()) {
    Serial.println(F("RTC not found! Check the wiring, then press reset."));
    printLcdLine(LCD_TOP_ROW, "RTC not found!");
    printLcdLine(LCD_BOTTOM_ROW, "Check wiring");

    // Doses can't be scheduled without a clock
    while (true) {
      delay(1000);
    }
  }

  // The clock stops if it's brand new or if it lost power while its battery was dead
  if (!rtc.isrunning()) {
    rtc.adjust(DateTime(F(__DATE__), F(__TIME__)));

    // The compile time is only correct if the sketch was just uploaded
    Serial.println(F("RTC was not running! Set to the sketch's compile time."));
    Serial.println(F("If the time is wrong, check the RTC battery and re-upload."));
    printLcdLine(LCD_TOP_ROW, "Clock was reset!");
    printLcdLine(LCD_BOTTOM_ROW, "Check the time");
    delay(CLOCK_WARNING_DURATION);
  }

  readClock();
}

void initDoseSchedule() {
  Serial.println(F("Loading schedule..."));
  printLcdLine(LCD_TOP_ROW, "Loading");
  printLcdLine(LCD_BOTTOM_ROW, "Schedule...");
  loadUserSchedule();

  if (numDoses == 0) {
    loadDefaultSchedule();
    Serial.println(F("No valid doses found in userSchedule. Loaded default schedule"));
  }

  printSchedule();

  // If the clock can't be read yet, handleScheduledDose() does this later
  if (clockValid) {
    updateNextDose(currentTime);
  }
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

  // Prevent any out of bounds seconds
  if ((doseTime.second < 0) || (doseTime.second > 59)) {
    return false;
  }

  // Prevent any dose amounts out of bounds
  if (doseTime.amount <= PUMP_OVERSHOOT_ML || doseTime.amount > MAX_DOSE_AMOUNT) {
    return false;
  }

  return true;
}

// How long the pump has to run for a dose, in milliseconds
unsigned long doseToDuration(float amount) {
  return ((amount - PUMP_OVERSHOOT_ML) / PUMP_CALIBRATION) * 1000.0 + 0.5;
}

// Moves valid doses to the front of the array, anything past the returned count is leftover. Returns the number of valid doses (0 if none are valid).
int removeInvalidDoses(DoseTime* schedule, int numberOfDoses) {
  int validCount = 0;
  for (int i = 0; i < numberOfDoses; i++) {
    if (isDateValid(schedule[i])) {
      schedule[validCount] = schedule[i];
      validCount++;
    } else {
      Serial.print(F("Invalid dose entry dropped at index "));
      Serial.println(i);
      Serial.println(F("Entry: "));
      printDose(schedule[i]);
    }
  }

  return validCount;
}

// Sorts doses by weekday, hour, minute, then second. (Insertion sort, as the Uno doesn't have std::stable_sort)
// Entries with the same time stay in the order they were listed.
void sortSchedule(DoseTime* schedule, int numberOfDoses) {
  for (int i = 1; i < numberOfDoses; i++) {
    DoseTime current = schedule[i];
    int position = i;

    // Shift later doses to the right until the correct spot is found
    while (position > 0 && compareDoseTime(current, schedule[position - 1])) {
      schedule[position] = schedule[position - 1];
      position--;
    }

    schedule[position] = current;
  }
}

// Schedule must be sorted first so duplicates are next to each other. Keeps the first of each group and moves unique doses to the front of the array. Returns the number of unique doses.
int removeDuplicates(DoseTime* schedule, int numberOfDoses) {
  if (numberOfDoses <= 1) {
    return numberOfDoses;  // Nothing to compare
  }

  int uniqueCount = 1;  // The first entry is always unique
  for (int i = 1; i < numberOfDoses; i++) {
    if (!isSameDoseTime(schedule[uniqueCount - 1], schedule[i])) {
      schedule[uniqueCount] = schedule[i];
      uniqueCount++;
    }
  }

  if (uniqueCount < numberOfDoses) {
    Serial.print(F("Duplicate doses dropped: "));
    Serial.println(numberOfDoses - uniqueCount);
  }

  return uniqueCount;
}

bool isSameDoseTime(const DoseTime& date1, const DoseTime& date2) {
  return date1.weekday == date2.weekday
         && date1.hour == date2.hour
         && date1.minute == date2.minute
         && date1.second == date2.second;
}

// Returns true if date1 is earlier in the week than date2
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
  if (date1.minute != date2.minute) {
    return date1.minute < date2.minute;
  }

  // Otherwise, compare seconds
  return date1.second < date2.second;
}

// Number of seconds since midnight
uint32_t secondsIntoDay(int hour, int minute, int second) {
  return hour * SECONDS_PER_HOUR + minute * SECONDS_PER_MINUTE + second;
}

// Gets the next time a dose is due, always later than now.
// The RTC has no daylight savings, so every day is exactly SECONDS_PER_DAY long
uint32_t getNextDoseEpoch(const DoseTime& doseTime, const DateTime& now) {
  uint32_t nowEpoch = now.unixtime();
  uint32_t midnight = nowEpoch - secondsIntoDay(now.hour(), now.minute(), now.second());

  // How far the next dose is in terms of days
  uint8_t daysAhead = (doseTime.weekday - now.dayOfTheWeek() + DAYS_IN_A_WEEK) % DAYS_IN_A_WEEK;
  uint32_t doseEpoch = midnight + daysAhead * SECONDS_PER_DAY + secondsIntoDay(doseTime.hour, doseTime.minute, doseTime.second);

  if (doseEpoch <= nowEpoch) {
    // Dose time already passed, advance to next week
    doseEpoch += SECONDS_PER_WEEK;
  }

  return doseEpoch;
}

// Check every dose and keep the soonest
void updateNextDose(const DateTime& now) {
  if (numDoses == 0) {
    return;
  }

  nextDoseIndex = 0;
  nextDoseEpoch = getNextDoseEpoch(doseSchedule[0], now);

  for (int i = 1; i < numDoses; i++) {
    uint32_t doseEpoch = getNextDoseEpoch(doseSchedule[i], now);

    if (doseEpoch < nextDoseEpoch) {
      nextDoseEpoch = doseEpoch;
      nextDoseIndex = i;
    }
  }

  if (debugPrint) {
    // Print the next dose details
    Serial.print(F("Next Dose: "));
    printDose(doseSchedule[nextDoseIndex]);
  }

  Serial.print(F("Next Dose: "));
  printNextDoseEpoch(nextDoseEpoch);
  Serial.println(F("=================================================\n"));
}

void handleScheduledDose() {
  // Never dose off of a bad clock reading
  if (pumpActivated || numDoses == 0 || !clockValid) {
    return;
  }

  // Clock couldn't be read during setup, so the next dose still has to be found
  if (nextDoseEpoch == 0) {
    updateNextDose(currentTime);
    return;
  }

  uint32_t now = currentTime.unixtime();

  // Do nothing if it's not the dose time
  if (now < nextDoseEpoch) {
    return;
  }

  if (now - nextDoseEpoch <= DOSE_WINDOW) {
    runPump("Scheduled Dose!", doseSchedule[nextDoseIndex].amount);
  } else {
    Serial.println(F("Dose missed by more than DOSE_WINDOW, skipping..."));
  }

  updateNextDose(currentTime);
}

void printSchedule() {
  Serial.println(F("\n================================================="));
  Serial.println(F("                    SCHEDULE                     "));
  Serial.println(F("================================================="));
  Serial.print(F("Total Doses: "));
  Serial.println(numDoses);
  Serial.println(F("-------------------------------------------------"));

  for (int i = 0; i < numDoses; i++) {
    const DoseTime& dose = doseSchedule[i];
    char timeText[LCD_BUFFER_SIZE];
    formatTime(timeText, sizeof(timeText), dose.hour, dose.minute, dose.second);

    Serial.print(F("Dose "));
    Serial.print(i + 1);
    Serial.print(F(" of "));
    Serial.print(numDoses);
    Serial.print(F(" | "));
    Serial.print(getWeekdayName(dose.weekday));
    Serial.print(F(" @ "));
    Serial.print(timeText);
    Serial.print(F(" @ "));
    Serial.print(dose.amount);
    Serial.println(F(" mL"));
  }

  Serial.println(F("=================================================\n"));
}

void printDose(const DoseTime& dose) {
  Serial.println(F("\n-------------------------------------------------"));
  Serial.print(F("Day: "));

  if (dose.weekday <= SATURDAY && dose.weekday >= SUNDAY) {
    Serial.println(getWeekdayName(dose.weekday));
  } else {
    Serial.print(F("Invalid Weekday: ("));
    Serial.print(dose.weekday);
    Serial.println(F(")"));
  }

  Serial.print(F("Hour: "));
  Serial.println(dose.hour);
  Serial.print(F("Minute: "));
  Serial.println(dose.minute);
  Serial.print(F("Second: "));
  Serial.println(dose.second);
  Serial.print(F("Dose Amount: "));
  Serial.println(dose.amount);
  Serial.println(F("=================================================\n"));
}

void printNextDoseEpoch(uint32_t doseEpoch) {
  DateTime doseDate(doseEpoch);
  char dateText[LCD_BUFFER_SIZE];
  char timeText[LCD_BUFFER_SIZE];

  getDate(dateText, sizeof(dateText), doseDate);
  formatTime(timeText, sizeof(timeText), doseDate.hour(), doseDate.minute(), doseDate.second());

  Serial.print(dateText);
  Serial.print(F(" @ "));
  Serial.println(timeText);
}

void loadUserSchedule() {
  // memcpy_P() copies from flash (PROGMEM) to RAM
  memcpy_P(doseSchedule, userSchedule, sizeof(userSchedule));

  int validDoses = removeInvalidDoses(doseSchedule, USER_DOSES);
  sortSchedule(doseSchedule, validDoses);
  numDoses = removeDuplicates(doseSchedule, validDoses);
}

void loadDefaultSchedule() {
  doseSchedule[0] = DoseTime(SUNDAY, 12, 0);
  numDoses = 1;
}

//----------------------------------------------------------------------------------------------
// Time Operations

// Reads the RTC into currentTime. If the reading fails, currentTime keeps its old value and clockValid is false
void readClock() {
  Wire.clearWireTimeoutFlag();

  // rtc.now() can't report errors, so check that the RTC responds first
  Wire.beginTransmission(RTC_ADDRESS);
  if (Wire.endTransmission() != 0) {
    clockValid = false;
    return;
  }

  DateTime now = rtc.now();
  clockValid = !Wire.getWireTimeoutFlag() && now.isValid();

  if (clockValid) {
    currentTime = now;
  }
}

void handleClockUpdate() {
  static unsigned long lastClockRead = 0;

  // Skipped while pumping so that nothing delays the pump from stopping
  if (pumpActivated || millis() - lastClockRead < CLOCK_READ_INTERVAL) {
    return;
  }

  lastClockRead = millis();
  readClock();
}

const char* getWeekdayName(int weekday) {
  return (const char*)pgm_read_ptr(&(weekdayNames[weekday]));
}

// Formats the time in 12-hour or 24-hour format, depending on use24HourTime
void formatTime(char* timeStr, size_t size, int hour, int minute, int second) {
  if (use24HourTime) {
    snprintf_P(timeStr, size, PSTR("%02d:%02d:%02d"), hour, minute, second);
    return;
  }

  int displayHour = (hour % 12) != 0 ? (hour % 12) : 12;
  const char* ampm = hour < 12 ? "AM" : "PM";
  snprintf_P(timeStr, size, PSTR("%02d:%02d:%02d %s"), displayHour, minute, second, ampm);
}

// Formats the weekday, month and day. Ex. "Thurs, Sept. 05"
void getDate(char* dateStr, size_t size, const DateTime& date) {
  const char* monthName = (const char*)pgm_read_ptr(&(months[date.month() - 1]));  // -1 as months[] starts at 0
  snprintf_P(dateStr, size, PSTR("%s, %s. %02d"), getWeekdayName(date.dayOfTheWeek()), monthName, date.day());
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
  } else if (elapsed >= pumpDuration + FAILSAFE_MARGIN_MS) {
    Serial.println(F("Pump failsafe reached, stopping pump!"));
    stopPump("Failsafe loop");
  } else if (elapsed >= pumpDuration) {
    // How far past the dose's set amount the normal stop ran (caused via loop() timing)
    // Use the worst value seen to estimate FAILSAFE_MARGIN_ML, if needed
    if (debugPrint) {
      Serial.print(F("Pump duration reached, stopping pump! Pump is late by "));
      Serial.print(elapsed - pumpDuration);
      Serial.println(F(" ms"));
    }
    stopPump("Dose Complete");
  }
}

// Runs every 1 ms while the pump is on. Forces the pump off if loop() hasn't stopped it in time
ISR(TIMER1_COMPA_vect) {
  if (failsafeMsLeft > 0) {
    failsafeMsLeft--;
    return;
  }

  digitalWrite(PUMP_PIN, PUMP_IDLE_STATUS);
  failsafeTripped = true;
  TIMSK1 = 0;  // Turn off this interrupt
}

// Starts a countdown of maxDuration milliseconds.
//! Heads up as Servo and analogWrite() on pins 9 and 10 also use Timer1 and will break this!
void armPumpFailsafe(unsigned long maxDuration) {
  disarmPumpFailsafe();  // The interrupt must be off while changing its values
  failsafeTripped = false;
  failsafeMsLeft = maxDuration;

  TCCR1A = 0;                                   // Timer doesn't control any pins
  TCCR1B = _BV(WGM12) | _BV(CS11) | _BV(CS10);  // Restart the count on every match (CTC mode), clock / 64
  OCR1A = F_CPU / 64 / 1000 - 1;                // Match every 1 ms
  TCNT1 = 0;                                    // Start counting from 0
  TIFR1 = _BV(OCF1A);                           // Clear any old match
  TIMSK1 = _BV(OCIE1A);                         // Turn on the interrupt
}

void disarmPumpFailsafe() {
  TIMSK1 = 0;
}

void runPump(const char* reason, float amount) {
  if (pumpActivated) {
    Serial.println(F("Pump already active, ignoring activation request"));
    return;
  }

  Serial.println(F("\nPump running!"));

  // Default reason message if nothing is passed for the reason parameter
  printLcdLine(LCD_BOTTOM_ROW, reason == nullptr ? "Pumping" : reason);

  pumpDuration = doseToDuration(amount);
  pumpActivated = true;
  pumpStartTime = millis();

  // Make sure that the pump is never on without guarding it
  armPumpFailsafe(pumpDuration + FAILSAFE_MARGIN_MS);
  digitalWrite(PUMP_PIN, PUMP_ACTIVE_STATUS);
}

void stopPump(const char* reason) {
  if (!pumpActivated) {
    Serial.println(F("Pump not active, ignoring stop request"));
    return;
  }

  digitalWrite(PUMP_PIN, PUMP_IDLE_STATUS);
  disarmPumpFailsafe();
  unsigned long pumpRuntime = millis() - pumpStartTime;

  // Default reason message if nothing is passed for the reason parameter
  if (reason == nullptr) {
    reason = "Pump Stopped";
  }
  printLcdLine(LCD_TOP_ROW, reason);
  Serial.println(reason);

  // The Uno's snprintf() can't print floats, so dtostrf() turns it into text first
  char runtimeText[8];
  char bottomLcdText[LCD_BUFFER_SIZE];
  dtostrf(pumpRuntime / 1000.0, 0, 2, runtimeText);
  snprintf_P(bottomLcdText, sizeof(bottomLcdText), PSTR("Duration: %ss"), runtimeText);

  printLcdLine(LCD_BOTTOM_ROW, bottomLcdText);
  Serial.println(bottomLcdText);
  pumpActivated = false;

  // Use delay() to also block button presses
  // DOSE_WINDOW covers any dose that is scheduled during the delay
  delay(PUMP_MESSAGE_DURATION);
  readClock();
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
        // Use the doseAmount set
        runPump("Manual Release", doseAmount);
      }
    }
  }

  lastButtonState = reading;
}

//----------------------------------------------------------------------------------------------
// Display Operations

void updateDisplay() {
  if (!clockValid) {
    printLcdLine(LCD_TOP_ROW, "Clock error!");
    printLcdLine(LCD_BOTTOM_ROW, "Check RTC wiring");
    return;
  }

  char dateStr[LCD_BUFFER_SIZE];
  char timeStr[LCD_BUFFER_SIZE];

  getDate(dateStr, sizeof(dateStr), currentTime);
  formatTime(timeStr, sizeof(timeStr), currentTime.hour(), currentTime.minute(), currentTime.second());

  printLcdLine(LCD_TOP_ROW, dateStr);
  printLcdLine(LCD_BOTTOM_ROW, timeStr);

  if (debugPrintClock) {
    Serial.println(dateStr);
    Serial.println(timeStr);
    Serial.println();
  }
}

// Only redraws when the time or the clock's status changes
void handleDisplayUpdate() {
  static uint32_t lastShownTime = 0;
  static bool lastClockValid = true;

  if (pumpActivated) {
    return;
  }

  uint32_t now = currentTime.unixtime();
  if (now != lastShownTime || clockValid != lastClockValid) {
    updateDisplay();
    lastShownTime = now;
    lastClockValid = clockValid;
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

  // Pad any unused blocks with spaces to prevent leftover characters
  char line[LCD_BUFFER_SIZE];
  size_t length = strnlen(text, LCD_COLUMNS);
  memset(line, ' ', LCD_COLUMNS);
  memcpy(line, text, length);
  line[LCD_COLUMNS] = '\0';

  lcd.setCursor(0, row);
  lcd.print(line);
}

//----------------------------------------------------------------------------------------------

void loop() {
  handleClockUpdate();
  handleButtonPress();
  handleScheduledDose();
  handlePumpOperation();
  handleDisplayUpdate();
}
