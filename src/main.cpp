#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <time.h>
#include <Preferences.h>
#include <ESPmDNS.h>

Preferences prefs;      // small storage that survives power off

const char* WIFI_NAME = "OPPO A57";
const char* WIFI_PASS = "";

const int DATA_PIN  = 6;
const int CLOCK_PIN = 7;
const int LATCH_PIN = 10;
const int DIGIT_PINS[4] = {1, 3, 4, 5};  // left to right
const int BTN_LEFT = 0;
const bool LEADING_ZERO = true;   // true = 06:56, false = 6:56
const int BUZZER = 20;
const int BTN_RIGHT  = 2;

int alarmHour = 5;    // 24-hour format, changed from the web page
int alarmMin  = 00;

bool alarmRinging = false;
int  lastRungDay  = -1;      // stops it ringing twice in one day

WebServer server(80);

// patterns for 0-9 (bit0=top ... bit6=middle, bit7=dot)
const byte DIGITS[10] = {
  0x3F, 0x06, 0x5B, 0x4F, 0x66,
  0x6D, 0x7D, 0x07, 0x7F, 0x6F
};

void show(byte pattern) {
  digitalWrite(LATCH_PIN, LOW);
  shiftOut(DATA_PIN, CLOCK_PIN, MSBFIRST, (byte)~pattern);  // inverted: common anode
  digitalWrite(LATCH_PIN, HIGH);
}

void showOn(int position, byte pattern) {
  show(pattern);
  digitalWrite(DIGIT_PINS[position], LOW);    // on
  delay(3);
  digitalWrite(DIGIT_PINS[position], HIGH);   // off
}

unsigned long revealStart = 0;   // when the locking-in began

// a random digit for each position, changing every 60 ms
byte randomDigit(int i) {
  static byte pattern[4];
  static unsigned long lastChange[4];
  if (millis() - lastChange[i] >= 60) {
    pattern[i] = DIGITS[random(10)];
    lastChange[i] = millis();
  }
  return pattern[i];
}

// hold both buttons: 3 animations in random order, then startup
void animate() {
  byte frame[4] = {0, 0, 0, 0};

  static unsigned long animStart = 0, lastCall = 0;
  static byte order[4] = {0, 1, 2, 3};     // 3 (startup) always stays last
  static int lastCycle = -1;

  if (millis() - lastCall > 100) {         // new press: restart
    animStart = millis();
    lastCycle = -1;
  }
  lastCall = millis();
  unsigned long elapsed = millis() - animStart;

  int cycle = elapsed / 16000;             // one round = 4 x 4 seconds
  if (cycle != lastCycle) {                // new round: shuffle the first 3
    lastCycle = cycle;
    for (int i = 2; i > 0; i--) {
      int j = random(i + 1);
      byte temp = order[i];
      order[i] = order[j];
      order[j] = temp;
    }
  }
  int which = order[(elapsed / 4000) % 4];

  if (which == 0) {                  // all four digits spin
    byte seg = 1 << ((millis() / 80) % 6);
    for (int i = 0; i < 4; i++) frame[i] = seg;
  } else if (which == 1) {           // snake around the whole display
    const byte digit[12] = {0, 1, 2, 3, 3, 3, 3, 2, 1, 0, 0, 0};
    const byte bits[12]  = {0, 0, 0, 0, 1, 2, 3, 3, 3, 3, 4, 5};
    int head = (millis() / 70) % 12;
    for (int t = 0; t < 4; t++) {    // 4 segments long
      int k = (head - t + 12) % 12;
      frame[digit[k]] |= 1 << bits[k];
    }
  } else if (which == 2) {           // scanner: dash bounces left and right
    const byte path[6] = {0, 1, 2, 3, 2, 1};
    frame[path[(millis() / 120) % 6]] = 0x40;
  } else {                           // startup: random digits lock into the time
    unsigned long t = elapsed % 4000;
    struct tm now;
    bool haveTime = getLocalTime(&now, 0);
    byte target[4] = {0, 0, 0, 0};

    if (haveTime) {
      int hour12 = now.tm_hour % 12;
      if (hour12 == 0) hour12 = 12;
      target[0] = (hour12 >= 10 || LEADING_ZERO) ? DIGITS[hour12 / 10] : 0x00;
      target[1] = DIGITS[hour12 % 10] | 0x80;
      target[2] = DIGITS[now.tm_min / 10];
      target[3] = DIGITS[now.tm_min % 10] | (now.tm_hour >= 12 ? 0x80 : 0x00);
    }

    for (int i = 0; i < 4; i++) {
      bool locked = haveTime && t >= 1000 + i * 500;   // left to right
      frame[i] = locked ? target[i] : randomDigit(i);
    }
  }

  for (int i = 0; i < 4; i++) showOn(i, frame[i]);
}

// ---------- TIMER ----------
const int MIN_STEP = 1;     // change these to 5, 1, etc.
const int SEC_STEP = 10;

enum TimerMode { T_OFF, T_SETTING, T_RUNNING, T_DONE };
TimerMode timerMode = T_OFF;
int timerMin = 0, timerSec = 0;
unsigned long countdownEnd = 0;

void showTime(int m, int s) {
  showOn(0, DIGITS[m / 10]);
  showOn(1, DIGITS[m % 10] | 0x80);
  showOn(2, DIGITS[s / 10]);
  showOn(3, DIGITS[s % 10]);
}

void addTime(int button) {       // 1 = left, 2 = right
  if (button == 1) timerMin = (timerMin + MIN_STEP) % 60;
  else             timerSec = (timerSec + SEC_STEP) % 60;
}

// returns true when the timer is using the display
bool handleTimer() {
  static bool bothUsed = false, waitRelease = false, repeated = false;
  static unsigned long pressStart = 0, bothStart = 0, lastRepeat = 0;
  static int held = 0;

  bool left  = digitalRead(BTN_LEFT) == LOW;
  bool right = digitalRead(BTN_RIGHT) == LOW;
  unsigned long ms = millis();

  if (timerMode == T_RUNNING && (long)(ms - countdownEnd) >= 0) {
    timerMode = T_DONE;
    countdownEnd = ms;               // now remembers when beeping began
  }

  // the clock alarm comes first
  struct tm t;
  if (getLocalTime(&t, 0) && t.tm_hour == alarmHour && t.tm_min == alarmMin &&
      (alarmRinging || t.tm_yday != lastRungDay)) {
    waitRelease = true;
    bothUsed = false;
    held = 0;
    return false;
  }

  if (waitRelease) {             // ignore buttons until let go
    if (!left && !right) waitRelease = false;
    if (timerMode == T_OFF) return false;
  }
  else if (timerMode == T_DONE) {
    if (left || right || ms - countdownEnd > 30000) {
      timerMode = T_OFF;
      digitalWrite(BUZZER, LOW);
      waitRelease = true;
    } else {
      digitalWrite(BUZZER, ms % 300 < 150 ? HIGH : LOW);
    }
    showTime(0, 0);
    return true;
  }
  else if ((left && right) || bothUsed) {
    if (!bothUsed) { bothUsed = true; bothStart = ms; }
    held = 0;
    if (!left && !right) {       // both let go
      bothUsed = false;
      if (ms - bothStart < 600) {
        if (timerMode == T_OFF) {
          timerMin = 0;
          timerSec = 0;
          timerMode = T_SETTING;
        } else if (timerMode == T_SETTING && timerMin + timerSec > 0) {
          countdownEnd = ms + (timerMin * 60 + timerSec) * 1000UL;
          timerMode = T_RUNNING;
        } else {
          timerMode = T_OFF;
        }
      }
    }
  }
  else if (timerMode == T_SETTING) {
    int button = left ? 1 : (right ? 2 : 0);
    if (button && !held) {
      held = button;
      pressStart = lastRepeat = ms;
      repeated = false;
    }
    if (held && button == held && ms - pressStart > 500 && ms - lastRepeat > 200) {
      addTime(held);             // holding: keep adding
      lastRepeat = ms;
      repeated = true;
    }
    if (held && !button) {       // short press: add once
      if (!repeated) addTime(held);
      held = 0;
    }
  }

  if (timerMode == T_OFF) return false;

  if (timerMode == T_RUNNING) {
    unsigned long secondsLeft = (countdownEnd - ms + 999) / 1000;
    showTime(secondsLeft / 60, secondsLeft % 60);
  } else {
    showTime(timerMin, timerSec);
  }
  return true;
}

// ---------- WEB PAGE ----------
const char PAGE_TOP[] = R"rawliteral(<!DOCTYPE html><html><head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Cyber Watch</title>
<style>
body{background:#000;color:#39ff14;font-family:monospace;text-align:center;margin:0;padding:16px}
.box{max-width:340px;margin:0 auto 20px;border:2px solid #39ff14;border-radius:12px;padding:20px;box-shadow:0 0 14px #39ff14}
h2{letter-spacing:4px;margin:0}
.big{font-size:72px;font-weight:bold;margin:12px 0;text-shadow:0 0 12px #39ff14}
input,button{box-sizing:border-box;width:100%;font:bold 22px monospace;padding:12px;margin-top:10px;border:2px solid #39ff14;border-radius:8px}
input{background:#000;color:#39ff14;text-align:center;color-scheme:dark}
button{background:#39ff14;color:#000}
button:active,.stop{background:#000;color:#39ff14}
.row{display:flex;gap:10px}
label{flex:1;margin-top:10px}
</style></head><body>
)rawliteral";

// the page your phone sees
void handleRoot() {
  char now[6];
  snprintf(now, sizeof(now), "%02d:%02d", alarmHour, alarmMin);

  String page = PAGE_TOP;
  page += "<div class='box'><h2>ALARM</h2><div class='big'>";
  page += now;
  page += "</div><form action='/set'><input type='time' name='t' required value='";
  page += now;
  page += R"rawliteral('><button>SET ALARM</button></form></div>

<div class="box"><h2>TIMER</h2><div class="big" id="left">--:--</div>
<div id="state">&nbsp;</div>
<form action="/timer">
<div class="row">
<label>MIN<input type="number" name="m" min="0" max="59" value="1" inputmode="numeric"></label>
<label>SEC<input type="number" name="s" min="0" max="59" value="0" inputmode="numeric"></label>
</div>
<button name="a" value="start">START</button>
<button name="a" value="stop" class="stop" formnovalidate>STOP</button>
</form></div>

<script>
// ask the watch for the timer once a second
async function update() {
  try {
    const text = await (await fetch('/status')).text();   // like "RUNNING,04:59"
    const parts = text.split(',');
    document.getElementById('state').textContent = parts[0];
    document.getElementById('left').textContent = parts[1];
  } catch (e) {
    document.getElementById('state').textContent = 'WATCH NOT REACHABLE';
  }
  setTimeout(update, 1000);
}
update();
</script></body></html>)rawliteral";

  server.send(200, "text/html", page);
}

// runs when you tap SET ALARM
void handleSet() {
  String t = server.arg("t");                  // looks like "07:12"
  if (t.length() == 5) {
    alarmHour = t.substring(0, 2).toInt();
    alarmMin  = t.substring(3, 5).toInt();
    prefs.putInt("hour", alarmHour);
    prefs.putInt("min", alarmMin);
    lastRungDay = -1;                          // allow it to ring today
    alarmRinging = false;
  }
  server.sendHeader("Location", "/");          // go back to main page
  server.send(303);
}

// runs when you tap START or STOP
void handleTimerWeb() {
  if (server.arg("a") == "start") {
    int m = constrain(server.arg("m").toInt(), 0, 59);
    int s = constrain(server.arg("s").toInt(), 0, 59);
    if (m + s > 0) {
      timerMin = m;
      timerSec = s;
      countdownEnd = millis() + (m * 60 + s) * 1000UL;
      timerMode = T_RUNNING;
      digitalWrite(BUZZER, LOW);
    }
  } else {
    timerMode = T_OFF;
    digitalWrite(BUZZER, LOW);
  }
  server.sendHeader("Location", "/");
  server.send(303);
}

// the page reads this to show the live timer
void handleStatus() {
  const char* state = "OFF";
  int m = 0, s = 0;
  if (timerMode == T_SETTING) {
    state = "SETTING ON WATCH";
    m = timerMin;
    s = timerSec;
  } else if (timerMode == T_RUNNING) {
    long msLeft = (long)(countdownEnd - millis());
    if (msLeft < 0) msLeft = 0;
    long secondsLeft = (msLeft + 999) / 1000;
    state = "RUNNING";
    m = secondsLeft / 60;
    s = secondsLeft % 60;
  } else if (timerMode == T_DONE) {
    state = "TIME UP";
  }
  char text[32];
  snprintf(text, sizeof(text), "%s,%02d:%02d", state, m, s);
  server.send(200, "text/plain", text);
}

void setup() {
  Serial.begin(115200);
  pinMode(BTN_RIGHT, INPUT_PULLUP);
  pinMode(BUZZER, OUTPUT);
  pinMode(BTN_LEFT, INPUT_PULLUP);
  pinMode(DATA_PIN, OUTPUT);
  pinMode(CLOCK_PIN, OUTPUT);
  pinMode(LATCH_PIN, OUTPUT);
  for (int i = 0; i < 4; i++) {
    pinMode(DIGIT_PINS[i], OUTPUT);
    digitalWrite(DIGIT_PINS[i], HIGH);        // off
  }

  WiFi.begin(WIFI_NAME, WIFI_PASS);
  WiFi.setTxPower(WIFI_POWER_8_5dBm);         // helps many SuperMini boards connect
  configTime(19800, 0, "pool.ntp.org");       // 19800 sec = India, UTC+5:30

  server.on("/", handleRoot);
  server.on("/set", handleSet);
  server.on("/timer", handleTimerWeb);
  server.on("/status", handleStatus);
  prefs.begin("watch", false);
  alarmHour = prefs.getInt("hour", 5);   // 5:00 if nothing saved yet
  alarmMin  = prefs.getInt("min", 0);
  server.begin();
}

bool mdnsStarted = false;

void loop() {
  // start the name once WiFi is connected
  if (!mdnsStarted && WiFi.status() == WL_CONNECTED) {
    if (MDNS.begin("cyberwatch")) {
      MDNS.addService("http", "tcp", 80);
      mdnsStarted = true;
    }
  }

  server.handleClient();                      // answer the phone

  // print the address every 3 seconds
  static unsigned long lastPrint = 0;
  if (WiFi.status() == WL_CONNECTED && millis() - lastPrint >= 3000) {
    lastPrint = millis();
    Serial.println(WiFi.localIP());
  }

  if (handleTimer()) return;

  // right button: date first, IP if held past 3 seconds
  static unsigned long rightSince = 0;        // when the press began
  // both buttons: animations (must be checked before the single buttons)
  if (digitalRead(BTN_LEFT) == LOW && digitalRead(BTN_RIGHT) == LOW) {
    alarmRinging = false;
    digitalWrite(BUZZER, LOW);
    rightSince = 0;
    animate();
    return;
  }

  if (digitalRead(BTN_RIGHT) == LOW) {
    alarmRinging = false;                     // still stops the alarm
    digitalWrite(BUZZER, LOW);
    if (rightSince == 0) rightSince = millis();

    struct tm today;
    if (millis() - rightSince < 3000 && getLocalTime(&today, 0)) {   // DD.MM
      int day = today.tm_mday;
      int month = today.tm_mon + 1;           // tm_mon starts at 0
      showOn(0, DIGITS[day / 10]);
      showOn(1, DIGITS[day % 10] | 0x80);
      showOn(2, DIGITS[month / 10]);
      showOn(3, DIGITS[month % 10]);
      return;
    }

    if (WiFi.status() != WL_CONNECTED) {      // not connected: ----
      for (int i = 0; i < 4; i++) showOn(i, 0x40);
      return;
    }

    IPAddress ip = WiFi.localIP();
    unsigned long heldFor = millis() - rightSince;
    unsigned long t = heldFor > 3000 ? heldFor - 3000 : 0;
    if (t % 1500 > 1200) return;              // short blank between parts

    int part = (t / 1500) % 4;                // 0, 1, 2, 3
    int n = ip[part];

    showOn(1, DIGITS[n / 100]);
    showOn(2, DIGITS[(n / 10) % 10]);
    showOn(3, DIGITS[n % 10] | (part < 3 ? 0x80 : 0x00));  // dot = more coming
    return;
  }
  rightSince = 0;                             // button released

  struct tm now;
  if (!getLocalTime(&now, 0)) {               // no time yet: random digits
    for (int i = 0; i < 4; i++) showOn(i, randomDigit(i));
    return;
  }

  int hours   = now.tm_hour;
  int minutes = now.tm_min;

  // start the alarm
  if (hours == alarmHour && minutes == alarmMin && now.tm_yday != lastRungDay) {
    alarmRinging = true;
    lastRungDay = now.tm_yday;
  }

  // stop on either button, or by itself after the minute ends
  if (digitalRead(BTN_LEFT) == LOW || digitalRead(BTN_RIGHT) == LOW || minutes != alarmMin) {
    alarmRinging = false;
  }

  // beep-beep while ringing
  digitalWrite(BUZZER, (alarmRinging && millis() % 500 < 250) ? HIGH : LOW);

  if (digitalRead(BTN_LEFT) == LOW) {         // hold for MIN:SEC
    int seconds = now.tm_sec;
    showOn(0, DIGITS[minutes / 10]);
    showOn(1, DIGITS[minutes % 10] | 0x80);
    showOn(2, DIGITS[seconds / 10]);
    showOn(3, DIGITS[seconds % 10]);
    return;
  }

  bool pm = hours >= 12;
  int hour12 = hours % 12;
  if (hour12 == 0) hour12 = 12;

  byte blinkDot = (millis() % 1000 < 500) ? 0x80 : 0x00;
  byte pmDot    = pm ? 0x80 : 0x00;

  byte finalPattern[4] = {
    (byte)((hour12 >= 10 || LEADING_ZERO) ? DIGITS[hour12 / 10] : 0x00),
    (byte)(DIGITS[hour12 % 10] | blinkDot),
    DIGITS[minutes / 10],
    (byte)(DIGITS[minutes % 10] | pmDot)
  };

  if (revealStart == 0) revealStart = millis();

  for (int i = 0; i < 4; i++) {
    bool locked = millis() - revealStart >= 1000 + i * 500;   // left to right
    showOn(i, locked ? finalPattern[i] : randomDigit(i));
  }
}